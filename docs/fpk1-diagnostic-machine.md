# FPK1 diagnostic QEMU machine

This is an **experimental machine skeleton**, not a working FPK1 emulator.
It instantiates the existing `Tegra30State`, maps 256 KiB IRAM at
`0x40000000` and DRAM at `0x80000000`, and starts the AVP with an
**explicitly supplied** entry address. It does **not** reconstruct FPK1
BootROM, BCT, NOR, Quickboot, board peripherals, display or QNX service
startup. In particular, the MHI2 BootROM handoff must not be treated as
FPK1 data.

Build as for the existing QEMU ARM target. After building, check:

```sh
./build/qemu-system-arm -machine help | grep fpk1
./build/qemu-system-arm -machine fpk1 -display none
# Expected: missing load=... diagnostic (before any guest boot).
```

A diagnostic raw image may be loaded **only** into DRAM. Both its physical
address and entry PC are mandatory; entry must be aligned and within the
loaded image. Example syntax (addresses are placeholders, not discoveries):

```sh
./build/qemu-system-arm -machine fpk1,load=0x80010000,entry=0x80010000 \
  -m 512M -bios /path/to/validated-raw-arm-test-image.bin \
  -nographic -d guest_errors,unimp -D fpk1-qemu.log
```

Do **not** pass `stage1_ifs.img` (the signed update component), its
HSP-stripped data or `qb_primary.img` directly as the test image: their
actual executable entry, relocation/handoff and startup context are unknown.
A successfully instantiated QEMU machine is not proof of working QNX.

## Research requirements

See [firmware research](https://github.com/mlb-evo/au736_evo/blob/main/docs/firmware/firmware-research.md) in au736_evo. Next steps:
1. Validate Stage1 startup and its actual load/entry address.
2. Establish flash layout and FPK1-specific boot handoff (BCT/IRAM/AVP).
3. Add necessary board peripherals based on trace evidence.
4. Only then attempt original `procnto` startup and application services.

The profile deliberately does not modify `mhi2-harman` behavior.

## Firmware-free smoke test

The existing `.github/workflows/mhi2-build.yml` now calls
`python3 tools/fpk1/check_machine.py --qemu <path-to-qemu-system-arm>`
immediately after building QEMU. This reuses the already running Linux/macOS
ARM build job rather than adding a second expensive build.

The smoke test checks:
- `fpk1` appears in `-machine help`;
- missing mandatory addresses result in a nonzero exit;
- an entry point outside a four-byte image is rejected;
- a generated, non-proprietary ARM A32 branch-to-self binary starts without
  an immediate fatal error (the test terminates it by a two-second timeout).

These are **machine initialization** checks, not proof of executing FPK1
firmware or booting QNX. This PR has not yet passed a QEMU compile/run
in the current environment; rely on the existing CI once it executes.

## Verified decoded primary Stage1 experiment

The primary Stage1 ZV/LZF stream can now be decoded with matching CRC32 and QNX
startup/imagefs checksums. Use `tools/fpk1/probe_stage1_startup.py` for bounded
experiments; it handles temporary decoded bytes and deletes them afterward.
The header-consistent stub load/PC is `0x80a00800`, branching to `0x80a06b98`.
This applies to the **decoded** image, not the signed component or raw payload.

The existing diagnostic machine executes startup but reaches a Data Abort
(DFAR `0x3`). A command-line CBAR override moves progress to another Data Abort
(DFAR `0xff7`); neither experiment boots QNX. See the latest complete Stage1
section in [firmware research](https://github.com/mlb-evo/au736_evo/blob/main/docs/firmware/firmware-research.md) for commands and evidence.

## Synthetic CPU0 and memory handoff

The default AVP profile remains the baseline. To reproduce the measured entry
into `procnto`, opt into CPU0 and supply the memory description expected by the
BSP. The probe changes per-run QOM reset properties and loads synthetic ATAGs;
it does not change this machine's default or patch the firmware.

```sh
python3 tools/fpk1/probe_stage1_startup.py <firmware.zip> \
  --qemu ./build-fpk1/qemu-system-arm --boot-cpu cpu0 --memory-handoff \
  --tcg-thread single --run-ms 2000 --json /tmp/fpk1-kernel-handoff.json
```

The exact kernel entry `0xfe054a58` is traced, and CPU0/CPU1 are sampled inside
kernel code without the earlier Data Aborts. The console remains empty; running
startup-script commands and services is still unverified. These are synthetic
handoff experiments, not a reconstruction of the real FPK1 bootloader.


The corrected ARM64 CSSC backend and an explicit instruction-count clock now
allow matching execution of early startup.script programs, including
sifsloader. For this newer bounded profile use `--kernel-state --icount-shift 0
--trace-limit-kib 8192` in addition to the CPU0/memory/single-TCG options above.
See the firmware research notes for byte-level entry evidence and the distinction
between program entry and service readiness. The independent regression is:

```sh
python3 tools/fpk1/check_tcg_shifts.py --qemu ./build-fpk1/qemu-system-arm
```

## Board identity, eMMC and Stage3

The machine accepts an optional eMMC on SDMMC4 via
`-drive if=sd,index=0,format=raw,file=...` (absent by default). With the
synthetic Quickboot-style command line (`nvsku=699-61852-0005-200 ...`) and an
eMMC assembled from the update archive, the original scripts boot through
Stage2 to the Stage3 fallback; gtf2 fails at the unemulated NVIDIA graphics.

```sh
python3 tools/fpk1/create_fpk1_emmc.py <firmware.zip> /tmp/fpk1-emmc.img
python3 tools/fpk1/run_stage1_console.py <firmware.zip> \
  --qemu ./build-fpk1/qemu-system-arm --icount-shift 0 --board-info \
  --emmc /tmp/fpk1-emmc.img --seconds 240 --json /tmp/fpk1-console.json
```

See "Bootloader command line, eMMC and boot to Stage3" in the
[firmware research](https://github.com/mlb-evo/au736_evo/blob/main/docs/firmware/firmware-research.md) for evidence and limits.

## Quick start: build once, then `run.sh`

Like MHI2's `build_audi.py`, `tools/fpk1/build_fpk1.py` prepares a new
directory with everything needed to watch FPK1 boot:

```sh
python3 tools/fpk1/build_fpk1.py \
  --archive /path/to/AU_C1_AU736_0378_1280_prod_8S0906961AK_Q7_2018.zip \
  --output "$PWD/../fpk1-build"        # add --qemu build-fpk1/qemu-system-arm to reuse a build
bash ../fpk1-build/run.sh              # console in the terminal, frames in a window
```

To supply the panel's 20-byte long coding without a coding UI:

```sh
bash ../fpk1-build/run.sh --coding 008500E07C98000801A369602000600000000000
```

The KSS peer extracts the bit fields and sends seven ConfigM RTE signals to
`gss_ipc` before application run, repeating them with alive traffic. Their
IDs and wire values appear in `kss.log`. Internal coding, vehicle type and
drivetrain need separate KSS data; this option alone does not establish a
fully configured HMI startup.

The Qt interface lives in `tools/fpk1/ui/`; its inputs, presets and codecs
live in `tools/fpk1/hmi/`. Inspectors and firmware experiments live in
au736_evo `research/` and use this runtime through `QEMU_MHI2_DIR`.
Regression tests live in `tools/fpk1/tests/`. The existing `view_frames.py`
command remains a thin compatibility launcher for `ui.viewer`.

`run.sh` always opens the viewer. The viewer is also the KSS peer
(`kss_peer.py` in a thread on the `kss` chardev): its log is shown under the
frame and saved as `kss.log`. Closing the window stops the KSS link.
The steering-wheel panel sends short clicks and single roller ticks through
`MFL_Tasten_Kon_01` (RTE dataID 0x1cc) on this link, rather than typing on
the serial console. VIEW, left/right, OK, BACK and roller up/down are enabled
with `--kss`. Click after the HMI has started; early clicks can be dropped
before its IPC client connects. Long holds and simultaneous combinations
are not implemented. See the recovered wire format in
[firmware research](https://github.com/mlb-evo/au736_evo/blob/main/docs/firmware/firmware-research.md).
Below the wheel, six checkable buttons show the front left/right doors,
rear left/right doors, bonnet and boot as `Closed` or `Open`. Click a button
to toggle it; checked means open. Initial state is all closed. States are
independent, can be selected before HMI startup, and repeat with KSS alive
traffic through `CarOutline_HMI` (dataID 0x10). Without KSS, controls are
disabled. This local fixture leaves the rear window and fuel flap closed.
An open selection also sends `CarOutline_HMI_Active` (0x1c2); closing all six
clears it. The local warning fixture also sends `ZPM_HMI_Info` (0x272),
WarnID 0xa800 while open and 0 when all closed. It does not select or override
the cluster design.

The main UI has two tabs: **Лог и руль** (log, wheel and doors) and
**Driver assist**. Driver assist is embedded in the same window. Choose a
scenario to apply its related states and transmit them together; no separate
Transmit steps are needed. Scenarios cover ACC, a vehicle ahead, time gap,
lane lines, combined ACC/lane, cruise and limiter. **Выключить ассистенты**
sends neutral states for the previous scenario instead of leaving them latched.

**Расширенный режим — отдельные поля** reveals the existing ACC, Lane/lamps,
cruise/limiter, signs, Night Vision and warning controls: 126 fields from 16
recovered RTE inputs. Enable **Transmit** for each message to send
its selected state immediately and repeat it with KSS alive traffic. Changing
fields before enabling only prepares the state. Single-bit fields are toggles;
multibit fields use raw numeric selections, including reserved/error encodings
whose meanings are not yet recovered. Speed/distance values are raw values,
without assumed physical units. Unchecking Transmit stops updates and leaves
the last guest value; change the fields while transmitting to change that value.

Warnings provides all 582 WarnIDs in the original gtf2 database, identified
by hexadecimal ID and text/layout metadata. This includes the ZPM warning
route used by Side Assist, but does not emulate its separate BAP operating
status/settings session. When warning transmission is enabled, the closure
fixture yields the ZPM channel so it cannot overwrite the selected warning.
Stopping warning transmission restores the current door-warning fixture.
These controls leave system-presence coding unchanged; the guest may suppress
an unavailable system or a view gated by other vehicle conditions.

The output holds `qemu/qemu-system-arm`, the GLES `bridge/` (guest shim and
`glhost`), `media/emmc.img`, a `venv/` with `lzokay` (sharing system PySide6)
and `build-manifest.json`. The archive is referenced, not copied; the output
directory must not exist. Each run writes logs, `result.json` and frames to
`runs/<time>/`. `run.sh` accepts `--seconds N` (default 1800) and any
`run_stage1_console.py` option; Ctrl-C stops it.

Requirements: `arm-none-eabi-gcc`, Mesa/NVIDIA EGL and GLES development files,
FFmpeg (`libavcodec-dev`, `libavutil-dev`, `libswscale-dev`), `liblzo2`,
`python3-venv` and, for the window, `python3-pyside6.qtcore`, `.qtgui` and
`.qtwidgets`. Building QEMU also needs `ninja-build` and the usual QEMU build
dependencies.

What to expect: Stage1/2 boot, then the Stage3 fallback after about 65 s;
roughly two minutes in, the viewer follows `grengme`'s service menu ("Main",
"Debugging", "GSS"). The cluster HMI (`gtf2`) does not draw, and the guest
display controller stays black: see the firmware research notes for why.

## LVDS input (test picture)

`-machine fpk1,lvds-lock=on` drives `csi_lock` (GPIO I5) high, a locked
LVDS link from the head unit. `kdgui_2dmgr` then starts CSI capturing
through `devg-nvcapture`, which programs VI (host1x class 0x30) and ISP
(class 0x31) through the channels. The host1x model keeps those writes and
plays the capture hardware: each single-shot PPA capture writes a test
picture (eight colour bars over a grey ramp, a moving white square) into
the ISP output buffer and increments the frame-end syncpoint one frame
later. The register meanings are inferred from the writes, not from a
register manual.

`kdgui_2dmgr` shows the captured frames in display window B, under the HMI
in window A. The display controller model blends several enabled windows
by their BLEND registers (fixed weight, alpha, dependent, premultiplied
alpha; colour keys not modelled), so the picture shows where the HMI's
alpha is below one, as in the KDK hole. The GL bridge accepts the capture
buffers' NvRm surfaces (layout 1, pitch-linear).

`TEGRA_VI_DEBUG=1` logs the VI/ISP writes and frames, `TEGRA_DC_WINDOWS=1`
the display windows' state. `TEGRA_DC_DUMP=DIR` writes the blended picture
once a virtual second as `DIR/dc_NNNNN.ppm`, also without a display
window.
