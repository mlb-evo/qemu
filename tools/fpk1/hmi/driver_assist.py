"""Local persistent Driver Assist inputs, including the OnlineFunctions fixture."""
import sys
sys.dont_write_bytecode = True
from queue import Empty
import time

import gss_ipc_frames as ipc
from hmi.assist_catalog import SIGNALS


def limits(bits, signed=False):
    width = len(bits)
    return (-(1 << (width - 1)), (1 << (width - 1)) - 1) if signed else (0, (1 << width) - 1)


def pack(name, values):
    _, size, fields = SIGNALS[name]
    word = 0
    for field, bits, signed in fields:
        value = values.get(field, 0)
        lo, hi = limits(bits, signed)
        if not isinstance(value, int) or not lo <= value <= hi:
            raise ValueError(f'{name}.{field}: expected {lo}..{hi}')
        value &= (1 << len(bits)) - 1
        for n, bit in enumerate(bits):
            word |= ((value >> n) & 1) << bit
    return word.to_bytes(size, 'little')


def valid_command(name, field, value):
    if name == '@tpms' and field is None:
        from hmi.tpms import valid_profile
        return valid_profile(value)
    if name == '@navigation' and field is None:
        from hmi.navigation import valid_profile
        return valid_profile(value)
    if name == '@media' and field is None:
        from hmi.media import valid_profile
        return valid_profile(value)
    if name == '@board' and field is None:
        from hmi.board_computer import valid_profile
        return valid_profile(value)
    if name == '@driving' and field is None:
        from hmi.driving import valid_profile
        return valid_profile(value)
    if name == '@telltales' and field is None:
        from hmi.telltales import PRESETS
        return isinstance(value,str) and value in PRESETS
    if name == '@scenario' and field is None:
        from hmi.assist_scenarios import LABELS
        return isinstance(value, str) and value in LABELS
    if name not in SIGNALS:
        return False
    if field is None:
        return isinstance(value, bool)
    for key, bits, signed in SIGNALS[name][2]:
        if key == field:
            lo, hi = limits(bits, signed)
            return isinstance(value, int) and lo <= value <= hi
    return False


class DriverAssist:
    SETTLE = .15

    def __init__(self, peer, commands):
        self.peer, self.commands = peer, commands
        self.values = {name: {} for name in SIGNALS}
        self.transmit = set()
        self.telltale_fields = {}
        self.inflight = None
        self.next_at = 0.
        self.blink_next_at = 0.
        self.blink_phase = 0
        self.blink_running = False
        from hmi.traffic_lights import TrafficLights
        self.traffic = TrafficLights(peer)
        from hmi.tpms import Tpms
        self.tpms = Tpms(peer)
        from hmi.navigation import Navigation
        self.navigation = Navigation(peer)
        from hmi.media import Media
        self.media = Media(peer)
        from hmi.driving import Driving
        self.driving = Driving(peer)
        from hmi.board_computer import BoardComputer
        self.board = BoardComputer(peer, self.driving)

    def enabled(self, name):
        return name in self.transmit

    def delivered(self, frame):
        if frame == self.inflight:
            self.inflight = None
            self.next_at = time.monotonic() + self.SETTLE

    def send(self, names=None, log=False, force=False):
        if self.inflight is not None or not self.peer.application_running:
            return
        stream = bytearray()
        selected = list(SIGNALS if names is None else names)
        if self.tpms.profile is not None:
            for message in ('TelltaleHMI_Display','TelltaleHMI_Blink'):
                if message not in selected:selected.append(message)
        for name in selected:
            tpms_lamp = name in ('TelltaleHMI_Display','TelltaleHMI_Blink') and self.tpms.profile is not None
            if name not in self.transmit and not force and not tpms_lamp:
                continue
            values = dict(self.values[name])
            if tpms_lamp:
                if name=='TelltaleHMI_Display':
                    values['tt_rdk_b'] = self.tpms.profile['lamp']
                elif 'rdk_hmi' not in self.telltale_fields.get(name,set()):
                    values['rdk_hmi'] = self.tpms.profile['lamp']
            value = pack(name, values)
            data_id = SIGNALS[name][0]
            if name == 'ConfigM_Application_Coding':
                # Resend the whole RTE record, preserving every field that
                # the fixture did not explicitly override.
                base = next((raw for _, key, raw in self.peer.config_signals if key == data_id),
                            bytes(len(value)))
                mask = pack(name, {field: 1 for field in values})
                value = bytes((old & ~bits) | new for old, bits, new in zip(base, mask, value))
            stream += ipc.l4c_message(data_id, value + b'\0')
            if log:
                self.peer.log(f'tx RTE Assist {name} id={data_id:#05x} value={value.hex()} status=0')
        before = len(self.peer.outbox)
        if stream:
            self.peer.queue(ipc.LUN_RTE, 0, stream)
        self.traffic.send()
        self.tpms.send()
        self.navigation.send()
        self.media.send()
        if len(self.peer.outbox) > before:
            self.inflight = self.peer.outbox[-1]

    def tick(self):
        self.driving.tick()
        self.board.tick()
        self.media.tick()
        if self.inflight is not None or time.monotonic() < self.next_at:
            return
        try:
            name, field, value = self.commands.get_nowait()
        except Empty:
            self.tick_telltale_phase()
            return
        if not valid_command(name, field, value):
            self.peer.log('Assist: invalid command ignored')
            return
        if name == '@tpms':
            queued_before = len(self.peer.outbox)
            self.tpms.select(value)
            self.peer.log(f'TPMS profile: {value}')
            self.send(['TelltaleHMI_Display'], log=True, force=True)
            if self.inflight is None and len(self.peer.outbox) > queued_before:
                self.inflight = self.peer.outbox[-1]
            return
        if name == '@driving':
            self.driving.select(value)
            self.peer.log(f'Driving preset: {value}')
            return
        if name == '@board':
            self.board.select(value)
            self.peer.log('Board computer: ' + ('off' if value is None else
                          f'range {value["range"]} km, live={value["live"]}'))
            return
        if name == '@navigation':
            queued_before = len(self.peer.outbox)
            self.navigation.select(value)
            self.peer.log(f'Navigation profile: {value}')
            self.navigation.send()
            if self.inflight is None and len(self.peer.outbox) > queued_before:
                self.inflight = self.peer.outbox[-1]
            return
        if name == '@media':
            queued_before = len(self.peer.outbox)
            self.media.select(value)
            self.peer.log(f'Media profile: {value}')
            self.media.send()
            if self.inflight is None and len(self.peer.outbox) > queued_before:
                self.inflight = self.peer.outbox[-1]
            return
        if name == '@telltales':
            from hmi.telltales import preset
            profile=preset(value)
            for message,fields in profile.items():
                self.values[message].update(fields)
                self.telltale_fields.setdefault(message,set()).update(fields)
                self.transmit.add(message)
            self.peer.log('Telltale preset: '+value)
            self.send(list(profile),log=True,force=True)
            return
        if name == '@scenario':
            from hmi.assist_scenarios import scenario
            profile = scenario(value)
            queued_before = len(self.peer.outbox)
            self.traffic.select(value)
            changed = self.transmit | set(profile)
            retained={message:{field:self.values[message].get(field,0) for field in fields}
                      for message,fields in self.telltale_fields.items()}
            self.values = {key: dict(profile.get(key, {})) for key in SIGNALS}
            self.transmit = set(profile)
            for message,fields in retained.items():
                self.values[message].update(fields)
                self.transmit.add(message)
            changed.update(retained)
            self.peer.log(f'Assist scenario: {value}')
            self.send([key for key in SIGNALS if key in changed], log=True, force=True)
            if self.inflight is None and len(self.peer.outbox) > queued_before:
                self.inflight = self.peer.outbox[-1]
            return
        if field is None:
            if value:
                self.transmit.add(name)
            else:
                self.transmit.discard(name)
            self.peer.log(f'Assist {name}: transmit={value}')
        else:
            self.values[name][field] = value
            self.telltale_fields.get(name,set()).discard(field)
            self.peer.log(f'Assist {name}.{field}={value}')
        self.send([name], log=True)

    def tick_telltale_phase(self):
        if not self.peer.application_running or self.peer.outbox:
            return
        if 'SyncM_HMI_BlinkTrigger' in self.transmit:
            return  # The advanced editor owns the phase while enabled.
        blink = self.values['TelltaleHMI_Blink'].get('rdk_hmi', 0)
        explicit_rdk = 'rdk_hmi' in self.telltale_fields.get('TelltaleHMI_Blink', ())
        if self.tpms.profile is not None and not explicit_rdk:
            blink = self.tpms.profile['lamp']
        emergency = self.values['TelltaleHMI_Display'].get('tt_emergencyBrake_b', 0)
        active = blink == 2 or bool(emergency)
        now = time.monotonic()
        if not active and not self.blink_running:
            return
        if active and self.blink_running and now < self.blink_next_at:
            return
        phase = 1 - self.blink_phase if active else 0
        frame = ipc.l4c_message(0xe2, bytes((phase, 0)))
        self.peer.queue(ipc.LUN_RTE, 0, frame)
        self.blink_phase = phase
        self.blink_running = active
        # Simulator cadence. The HMI follows incoming edges only.
        self.blink_next_at = now + .5
