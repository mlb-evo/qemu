"""Local KSS status presets and actual Qt queue/rollback behaviour."""
import os
os.environ.setdefault('QT_QPA_PLATFORM','offscreen')
import unittest
import time
from pathlib import Path
from queue import Queue
from unittest.mock import patch
from hmi.telltales import PRESETS,preset
from hmi.driver_assist import pack,valid_command
import kss_peer

class Checks(unittest.TestCase):
    def test_all_presets_pack_and_are_independent_copies(self):
        for key in PRESETS:
            self.assertTrue(valid_command('@telltales',None,key))
            for name,values in preset(key).items():pack(name,values)
        a=preset('light_high')
        a['TelltaleHMI_Display'].clear()
        self.assertTrue(preset('light_high')['TelltaleHMI_Display']['tt_highBeam_b'])
        self.assertFalse(valid_command('@telltales',None,'invalid'))
        self.assertEqual(pack('TelltaleHMI_Display',preset('light_high')['TelltaleHMI_Display']),b'\x40\x01')
        self.assertEqual(pack('TelltaleHMI_Blink',{'rdk_hmi':2}),b'\x02\x00')
        self.assertEqual(pack('ActTest_CommonSoftLEDs',{'SeatBelt':1}),b'\x10\x00')

    def test_light_presets_survive_assist_changes_and_clear_only_their_fields(self):
        commands=Queue()
        peer=kss_peer.Kss(lambda text:None,assist_commands=commands)
        peer.application_running=True
        now=[time.monotonic()+1.]
        def apply(command):
            while peer.outbox:peer.delivered(peer.next_frame())
            peer.assist.inflight=None
            commands.put(command)
            now[0]+=1.
            with patch('time.monotonic',return_value=now[0]):peer.assist.tick()
        apply(('@scenario',None,'acc'))
        desired=peer.assist.values['ACC_HMI_Display']['acc_desiredSpeed_uint16']
        apply(('@telltales',None,'light_high'))
        self.assertEqual(peer.assist.values['ACC_HMI_Display']['acc_desiredSpeed_uint16'],desired)
        apply(('@scenario',None,'lane'))
        self.assertEqual(peer.assist.values['TelltaleHMI_Display']['tt_highBeam_b'],1)
        apply(('@telltales',None,'warning_esp'))
        apply(('@telltales',None,'light_off'))
        self.assertEqual(peer.assist.values['TelltaleHMI_Display']['tt_highBeam_b'],0)
        self.assertEqual(peer.assist.values['TelltaleHMI_Display']['tt_esp_b'],1)

    def test_real_qt_panel_queue_and_failed_command_rolls_back(self):
        from PySide6.QtWidgets import QApplication
        from ui.viewer import KssPeer
        from ui.telltales import TelltalesPanel
        app=QApplication.instance() or QApplication([])
        peer=KssPeer(Path('/unused'))
        panel=TelltalesPanel(peer,lambda text:None)
        combo=panel.controls['light']
        index=combo.findData('light_auto_high')
        if index<0:index=combo.findData('light_high')
        combo.setCurrentIndex(index)
        key=combo.currentData()
        self.assertEqual(peer.assist_commands.get_nowait(),('@telltales',None,key))
        peer.stopped=True
        combo.setCurrentIndex(combo.findData('light_off'))
        self.assertEqual(combo.currentData(),key)
        self.assertTrue(peer.assist_commands.empty())
        panel.close()

if __name__=='__main__':unittest.main()
