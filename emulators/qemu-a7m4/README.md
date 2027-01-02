# qemu-a7m4

Full-system QEMU 11.1.4 machines for the Sony ILCE-7M4 (A7 IV) on the CXD90057 (BIONZ XR) SoC, which pairs a 4-core Cortex-A35 AP with a 4-core Cortex-A9 CP.

The ILCE-7M4 shares the CXD90057 SoC with the ILCE-6700. This directory builds two machines on top of sibling [`../qemu-a6700/`](../qemu-a6700/) under GPL-2.0-or-later:

- `sony-a7m4` in [`hw/arm/sony-a7m4.c`](hw/arm/sony-a7m4.c). Subtype of `sony-a6700` with 4 CPUs and 4 GiB RAM by default, plus CXD90057 hardware models aligned with pull request #9.
- `sony-a7m4-cp` in [`hw/arm/sony-a7m4-cp.c`](hw/arm/sony-a7m4-cp.c). Subtype of `sony-a6700-cp` with the `cp-live-windows` and `cp-memcfg4-device` CP MMU windows.
- `sony-a6700-darwin` from `../qemu-a6700/`. Cortex-M3 Darwin sub-MCU machine (`darwin_core.bin`) attached to AP SIO channel 0 (`darwin-link`).

ILCE-7M4 peripherals, key maps, dials, touch controller, BCM4339 SDIO Wi-Fi and Bluetooth H4 HCI model, and generic PCIe DMA link code live in `hw/arm/sony-a7m4.c`, `hw/arm/sony-a7m4-cp.c`, and `hw/misc/a7m4-bcm4339.c`. During staging, `build.sh` connects them to `../qemu-a6700/` with [`patches/a6700-a7m4-hooks.patch`](patches/a6700-a7m4-hooks.patch) without modifying `emulators/qemu-a6700/`.

This machine requires the CP GPE CMF command ring and AP GPE op `0x01` 16-bit and 32-bit blit dispatch in `../qemu-a6700/` (proposed in AlphaPrism-dev/emulators#10).

Legal notice. This directory contains no Sony firmware, binaries, keys, or camera dumps. Supply your own legally obtained firmware files and camera data under `inputs/`, which `.gitignore` excludes.

## Feature support

| Category | Status | Details |
| --- | --- | --- |
| AP Linux and userspace (`sony-a7m4`) | Working | 4-core Cortex-A35 boots stock v6.02 kernel, `init2`, `im.elf`, `av-cam` (LIRO), and `AppFw` and `MPR` with 202 of 226 `im.elf` threads active. |
| CP RTOS co-simulation (`sony-a7m4-cp`) | Working | 4-core TOPPERS (`cpapp-b.bin`) runs in lockstep with AP over PCIe DMA (`cp-link-generic`) and reaches the shooting screen (`rep_shooting -> scr0132_0002`). |
| AP display OSD overlay | Working | Live AP GPE OSD alpha framebuffer renders in the browser through `tools/osd_web.py`. |
| CP live view and video plane | Partial | `cp-disp-latch`, `cp-vout-ready`, and VPH frame-sync models (`cp-vph-ext-window`, `cp-vph-u2-compare`, `cp-vph-sync-frame`) are active from pull request #3. Virtual sensor input and composited CP video scanout remain open for M6. |
| Camera sensor, ISP, and lens | Not implemented | No virtual image sensor input, ISP pipeline, shutter capture, or E-mount lens protocol exists yet (M6). |
| Physical controls and touch | Working | AP keys (`OK`, arrows, joystick, `C1`), CP keys (`REC`, `C2`, `C3`, `Fn`, `C4`, plus `MENU` and `PLAY` over the SIO channel 5 Front sub-MCU peer), front and rear dials, control wheel, Still, Movie, and S&Q collar, partial mode dial, I2C touch panel (`0x20`, INTID `0x134`), and the browser panel (`tools/osd_web.py`). |
| Storage and settings | Working | Dual UHS-I Class 10 U3 V30 SD slots (`sd-slots=on` with `mmc0` Slot 2, `mmc1` Slot 1, SDHCI Auto-CMD23, and SCU card detect), CFexpress Type A DesignWare PCIe RC with Synopsys PHY wrapper, MSI, and hotplug (`pcie-m0=on`, NVMe Gen3 x1, `GPIO 17.20`), and CP Front sub-MCU SIO5 media events with live RTC (`cp-camv-sync=on,cp-sio-xfer=on,cp-sio-peer-bonobo=on`). |
| Wi-Fi, Bluetooth, and USB | Partial | Broadcom BCM4339 SDIO Wi-Fi and SDHCI host (`sdio-host=on`, `bcmdhd.ko` probes with `ULOGIO_FLTA=0`), Bluetooth 4.1 H4 HCI and HCD firmware loader (`uart3` and `/dev/ttyBT`), and DWC3 USB gadget (`dwc3-gadget=on`) are modelled. Host-bridged radio and USB transport are not wired yet. |
| Offline firmware updater | Not implemented | The `nflasha1` updater kernel and FDAT flashing flow are not wired end to end yet (M7). |

## Prerequisites and build

Install these tools and source trees before building:

- Standard QEMU build toolchain (`meson`, `ninja`, `pkg-config`, `glib2`, `pixman`, Python 3.9 or newer).
- `dosfstools` (`mkfs.fat`) to build the virtual eMMC image (`brew install dosfstools` on macOS, `apt install dosfstools` on Debian or Ubuntu).
- The `qemu-11.1.4.tar.xz` source tarball.
- [`AlphaPrism-dev/prism-research`](https://github.com/AlphaPrism-dev/prism-research) checked out as a sibling repository (`../../../prism-research`), under `third_party/prism-research`, or referenced by `PRISM_RESEARCH=/path/to/prism-research`. Both `tools/cosim.py` and `tools/mk_cp_fixtures.py` import helpers from it.

Download QEMU 11.1.4, unpack it, and build `qemu-system-aarch64`:

```sh
mkdir -p third_party
curl -L https://download.qemu.org/qemu-11.1.4.tar.xz -o third_party/qemu-11.1.4.tar.xz
tar -xf third_party/qemu-11.1.4.tar.xz -C third_party
./build.sh
```

`build.sh` installs `../qemu-a6700/` into `third_party/qemu-11.1.4/`, copies `hw/arm/sony-a7m4.c`, `hw/arm/sony-a7m4-cp.c`, and `hw/misc/a7m4-bcm4339.{c,h}`, enables `CONFIG_DESIGNWARE_I2C` and `CONFIG_PL022`, applies `patches/*.patch`, and builds `third_party/qemu-11.1.4/build/qemu-system-aarch64`. Set `QEMU_SRC=/path/to/qemu-11.1.4` to build in another source directory, or set `A6700_DIR=/path/to/qemu-a6700` to override the sibling base directory.

## Preparing firmware inputs

Place your extracted ILCE-7M4 firmware and camera files under `inputs/`:

| Path | Description |
| --- | --- |
| `inputs/vmlinux.bin` | AP Linux kernel image |
| `inputs/initrd.img` | AP initrd (`nflasha3`) |
| `inputs/cxd90057.dtb` | Device tree blob |
| `inputs/kemco.txt` | Kernel command line |
| `inputs/av-cam.bin` | AV-CAM (LIRO) binary |
| `inputs/cp/cpapp-b.bin` | CP TOPPERS binary for co-simulation |
| `inputs/cp/bonobo.bin` | Bonobo IS and lens DSP image extracted from `nflasha3` at `0x00c38000` and preloaded at `0x09108000` for SIO channel 4 |
| `inputs/Backup.bin` | Camera backup and calibration store |
| `inputs/fw602/` | Decoded firmware update payload (`plain.bin`, `partinf.conf`, `mount.conf`, `nflasha*`) |
| `inputs/camera/setting/` | Optional camera `/setting` directory for real settings and `nflasha1` `dat2` and `dat3` |

### 1. Extract the `0800_appli` overlay from `plain.bin`

```sh
python3 tools/mk_appli.py inputs/fw602/plain.bin inputs/fw602/appli
```

This command unpacks fonts, `/etc/passwd`, and lens assets that `libObj` (`TextRM_loadFont`) and `AppFw` read.

### 2. Build the virtual eMMC image (`inputs/emmc.img`)

```sh
SETTING_DIR=inputs/camera/setting APPLI_DIR=inputs/fw602/appli tools/mk_emmc.sh
```

`tools/mk_emmc.sh` creates the Sony `8246` partition table from `partinf.conf`, populates update partitions, copies `dat2` and `dat3` into `nflasha1` when present under `inputs/camera/nflasha1`, and copies the `0800_appli` tree into `nflasha10` and `nflasha18`.

### 3. Build CP fixtures for co-simulation

```sh
python3 tools/mk_cp_fixtures.py
```

## Running

### Interactive session CLI

Cold booting lockstep AP and CP co-simulation to the first OSD frame takes 60 to 90 seconds. Pass `--fast` to run hybrid mode (AP 4-thread MTTCG with `x-cnt-no-bql=on` and CP `-icount shift=1` with `cp-rr-slice-ns=2000000`), which boots in 44 to 48 seconds. Boot once with `tools/emu.py start`, keep the session running, and send keys or capture PNG screenshots in 1 to 2 seconds per turn.

```sh
# 1. Boot once in the background and wait until OSD is ready (idempotent if already running)
python3 tools/emu.py start --name demo
# Optional flags: --fast --inputs <dir> --sd1 <img1> --sd2 <img2> --cfx <img3> --web-port 8765 --restart

# 2. Interact and inspect PNG screenshots (auto-waits for OSD update and prints PNG path)
python3 tools/emu.py key MENU
python3 tools/emu.py key DOWN DOWN OK
python3 tools/emu.py dial FRONT+ 2       # FRONT+/-, REAR+/-, WHEEL+/-
python3 tools/emu.py touch 360 240       # 0..719 x 0..479
python3 tools/emu.py shot /tmp/osd.png   # capture PNG without sending input
python3 tools/emu.py screens             # list AP 'open screen:' transitions
python3 tools/emu.py gsh "ps"            # run a shell command inside guest AP
python3 tools/emu.py status              # list active sessions

# 3. Stop when done (sessions also auto-stop after --idle-timeout, default 30 min)
python3 tools/emu.py stop --name demo
```

### Raw AP and CP co-simulation (`tools/cosim.py`)

Use `tools/cosim.py` for fixed-duration boot runs or full per-packet bridge and slot logs:

```sh
AP_OPTS=",sdio-host=on" LOCKSTEP=2000000 KEEP_ON_CRASH=1 python3 tools/cosim.py 500 runs/demo
```

Logs and sockets are written under `runs/demo/`:

- `runs/demo/ap/uart0.log` stores the AP kernel and userspace console log.
- `runs/demo/ap/console.sock` exposes the interactive guest shell socket (`python3 tools/gsh.py runs/demo/ap "ps"`).
- `runs/demo/ap/monitor.sock` and `runs/demo/cp/monitor.sock` expose the QEMU HMP sockets (`python3 tools/hmp.py ...`).

### Live OSD browser panel

While a co-simulation run is active, start the built-in web UI (Python standard library only):

```sh
python3 tools/osd_web.py runs/demo/ap --port 8765
```

Open `http://127.0.0.1:8765` in a browser to view the live AP OSD overlay and send button, joystick, dial, keyboard, or touch inputs.

### Storage cards (SD and CFexpress Type A)

Create a 32 GiB sparse exFAT card image on macOS:

```sh
./tools/make_card.sh inputs/card.img
```

Pass card images to `run.sh` or `tools/cosim.py` through environment variables:

- `SD1_IMG=<path>` attaches Slot 1 SD (`mmc1`, `0xF10D4000`, SPI 182, `IF_SD` index 2) and enables `sd-slots=on`.
- `SD2_IMG=<path>` attaches Slot 2 SD (`mmc0`, `0xF10D2000`, SPI 180, `IF_SD` index 1) and enables `sd-slots=on`.
- `CFX_IMG=<path>` attaches Slot 1 CFexpress Type A (`pcie_m0` NVMe with `x-msi-only=on`) and enables `pcie-m0=on`.
- `PERSIST_CARDS=1` writes card changes back to the image instead of using QEMU `snapshot=on`.

### Standalone AP boot

```sh
SMP=4 MACHINE_OPTS=",crypt-window-wait=on,pcie-link-gen3=on" ./run.sh 120 runs/ap-only
```

Set `QLOG=unimp` to enable verbose unimplemented-device logging. Set `PERSIST=1` to write eMMC changes back to `inputs/emmc.img` instead of using QEMU `snapshot=on`. Standalone AP boots through kernel, `init2`, `im.elf`, `av-cam`, USB, and `stella` heap setup, then waits for CP.

## Repository layout

```text
.
├── build.sh                     # Installs machines, applies patches, builds qemu-system-aarch64
├── run.sh                       # Standalone AP launcher (sony-a7m4)
├── hw/
│   ├── arm/
│   │   ├── sony-a7m4.c          # Sony ILCE-7M4 AP machine, CXD90057 live models, board peripherals
│   │   └── sony-a7m4-cp.c       # Sony ILCE-7M4 CP machine, live MMU windows, keys, dials, ADC, I2C touch
│   └── misc/
│       ├── a7m4-bcm4339.c       # Broadcom BCM4339 SDIO Wi-Fi + BT H4 HCI/HCD controller
│       └── a7m4-bcm4339.h       # BCM4339 device interface
├── patches/
│   ├── a6700-a7m4-hooks.patch             # Minimal hook points bridging ../qemu-a6700 to sony-a7m4*.c
│   ├── qemu-a7m4-dw-i2c-stuck-timeout.patch # DesignWare I2C stuck-bus recovery registers
│   ├── qemu-a7m4-sdhci-acmd23.patch       # SDHCI v3/v4 Auto-CMD23, v4 32-bit blkcnt, event-driven crypt-wait
│   ├── qemu-a7m4-sdhci-read-pump.patch    # Read-side crypt FIFO ADMA pump helper for SDHCI
│   ├── qemu-fx2-arm-cnt-no-bql.patch      # Opt-in lock-free generic timer (x-cnt-no-bql) for MTTCG
│   ├── qemu-fx2-nvme-msi.patch            # Plain 64-bit MSI mode (x-msi-only) for QEMU NVMe
│   ├── qemu-fx2-pl330-mfifo.patch         # Per-channel PL330 MFIFO, O(1) tag_cnt, TRM DAR/CCR flush
│   ├── qemu-fx2-sd-1-ssr-speed.patch      # SD Status speed class, UHS grade, and video class (C10/U3/V30)
│   ├── qemu-fx2-sd-2-uhs-i.patch          # SD UHS-I (S18A, CMD11 1.8V switch, SDR50/SDR104, CMD23)
│   ├── qemu-fx2-sdhci-vmstate.patch       # Migrate SDHCI HOSTCTL2 across savevm and loadvm
│   ├── qemu-fx2-wfe-exclusive-yield.patch # Yield on WFE with exclusive monitor under RR TCG only
│   ├── qemu-icount-div.patch              # QEMU core icount divider option (A7M4_ICOUNT_DIV)
│   └── qemu-rr-kick.patch                 # QEMU core round-robin timeslice option (A7M4_RR_KICK_NS)
└── tools/
    ├── emu.py                   # Persistent AP+CP session CLI (boot once, interactive input + PNG shots)
    ├── emu_lib.py               # Shared HMP, input dispatch, and stdlib PPM to PNG helpers
    ├── cosim.py                 # Lockstep AP + CP co-simulation launcher
    ├── osd_web.py               # Browser OSD viewer and interactive control panel
    ├── make_card.sh             # 32 GiB sparse exFAT SD/CFexpress card image builder (macOS)
    ├── mk_appli.py              # Self-contained UDTRFIRM 0800_appli extractor
    ├── mk_emmc.sh               # Sony 8246 eMMC image builder
    ├── mk_cp_fixtures.py        # CP memory and loader fixture generator
    ├── cp_run.sh                # Standalone CP launcher (sony-a7m4-cp)
    ├── cp_log_trace.c           # A7 IV TCG trace plugin (AArch32/AArch64 and signal probes)
    ├── gsh.py                   # Run shell commands over guest console.sock
    ├── hmp.py                   # Send commands to QEMU HMP monitor socket
    ├── imdiff.sh                # Compare guest im.elf threads against camera reference
    └── apcrash.py, cplog.py, sigs.py, slots.py  # Crash and log diagnostics
```

## Milestones

- M1 (done). Stock firmware boots to `im.elf` without crashing. Real `/setting` and `SMP=4` avoid the duplicate `osal_ulogio` proc node and `dmm.ko` BUG, MWF fixed-area handoff works, and event-driven `crypt-window-wait=on` keeps encrypted eMMC writes intact without ADMA timeouts.
- M2 (done). Multi-core AP (`SMP=4`), hardware timers, `av-cam` (LIRO), and TOPPERS CP (`cpapp-b.bin`) linked over PCIe reach `rep_shooting -> scr0132_0002` with 202 `im.elf` threads and stay up.
- M3 (done). AP GPE OSD framebuffer scanout renders live in `tools/osd_web.py`.
- M4 (done). AP and CP buttons (`qom-set /machine key <name> press|release`), front and rear dials and control wheel (`jog`), Still, Movie, and S&Q collar and partial mode dial (`adc`), FocalTech I2C touch (`0x20`, INTID `0x134`), and the browser control panel work.
- M5 (done). Dual UHS-I SD slots (`sd-slots=on`, `SDR104` with Auto-CMD23) and CFexpress Type A PCIe RC (`pcie-m0=on` with NVMe Gen3 x1 and `GPIO 17.20`) mount through the CP Front sub-MCU SIO5 peer (`cp-camv-sync=on,cp-sio-xfer=on,cp-sio-peer-bonobo=on`), and `crypt-window-wait=on` preserves `/setting/Backup.bin`.
- M6 (open). Virtual camera sensor and ISP input plus composited CP live-view video scanout under the AP OSD alpha overlay.
- M7 (open). End-to-end `nflasha1` offline updater flow writing FDAT and rebooting.

## Known limitations and stand-ins

Temporary stand-ins in the C models carry `LOOKAHEAD` comments:

- No live view or camera input. Only the AP OSD alpha plane renders, so the background behind OSD elements stays blank until CP live view and sensor input are modelled (M6).
- Partial mode dial positions. `adc 1 4 0x80` and `adc 1 5 0x3ff` with the collar on photo select Intelligent Auto. Other mode-dial ADC bands are not mapped yet.
- Touch calibration stand-in. VGA touch calibration multipliers (`0x1484D3E` and `0x1484D46`, from Backup `0x7B0018` and `0x7B0019`) are injected on the first touch because the CP fixture does not populate that Backup block yet.
- No host network or USB peer bridge. `sdio-host=on` models BCM4339 SDIO Wi-Fi and Bluetooth H4 HCI so `bcmdhd.ko` and `libWlanResource` probe with `ULOGIO_FLTA=0`, but external host bridges are not wired yet.

## License and credits

- Machine C sources (`hw/arm/sony-a7m4.c`, `hw/arm/sony-a7m4-cp.c`, and `hw/misc/a7m4-bcm4339.{c,h}`) are licensed under GPL-2.0-or-later (see [`LICENSE`](LICENSE)).
- Built on top of [`../qemu-a6700/`](../qemu-a6700/) with CXD90057 hardware models aligned with [pull request #9](https://github.com/AlphaPrism-dev/emulators/pull/9) and requiring [pull request #10](https://github.com/AlphaPrism-dev/emulators/pull/10).
- SD UHS-I and SSR, CFexpress PCIe NVMe MSI, PL330 MFIFO, and TCG patches are ported or adapted from [`../qemu-fx2/`](../qemu-fx2/) ([pull request #8](https://github.com/AlphaPrism-dev/emulators/pull/8)).
