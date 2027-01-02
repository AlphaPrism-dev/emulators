# Agent instructions for qemu-a7m4

These rules apply under `emulators/qemu-a7m4/`. They add to the repository root [AGENTS.md](../../AGENTS.md), which wins on conflict.

## Boot once and operate interactively (`tools/emu.py`)

Cold booting lockstep AP and CP co-simulation to the first OSD frame takes 60 to 90 seconds of wall time.

- Never write one-shot scripts that boot `tools/cosim.py`, send a hardcoded HMP key sequence, dump one screenshot, and exit.
- Never reboot QEMU to press another button or inspect another menu page.
- Always use the persistent session CLI [`tools/emu.py`](tools/emu.py) so QEMU boots once and stays running while you send keys, dials, or touch input and inspect PNG screenshots in 1 to 2 seconds per turn.
- Restart (`emu.py start --restart`) only after rebuilding firmware inputs (`emmc.img`, `cpapp-b.bin`, `vmlinux.bin`) or changing machine flags.

## Standard verification loop

1. Check for a running session before starting a new one:

   ```sh
   python3 tools/emu.py status
   ```

   Reuse an existing session when its `inputs_dir` matches the inputs under test.

2. Start a persistent session and wait for OSD ready (idempotent when the same name and inputs are already running):

   ```sh
   python3 tools/emu.py start --name verify --inputs /path/to/inputs
   ```

   This command sets `LOCKSTEP=2000000`, `sdio-host=on`, `display-scanout=on`, `KEEP_ON_CRASH=1`, quiet bridge logs, and `cp front idle`. It waits until `scr0132` and OSD render, writes `boot_ready.png`, and stays alive in the background with a 30-minute default idle timeout.

   Optional flags include `--fast` (4-thread AP MTTCG and CP `icount shift=1` with `cp-rr-slice-ns=2000000`, 44 to 48 s cold boot), `--sd1`, `--sd2`, `--cfx`, `--ap-opts`, `--cp-opts`, `--web-port 8765`, and `--restart`.

3. Send inputs one step at a time and inspect the returned PNG before choosing the next action:

   ```sh
   python3 tools/emu.py key MENU            # captures PNG and prints path and screen name
   python3 tools/emu.py key DOWN DOWN OK    # sends sequence, captures PNG after final key
   python3 tools/emu.py dial FRONT+ 2       # FRONT+/-, REAR+/-, WHEEL+/-
   python3 tools/emu.py touch 360 240       # 0..719 x 0..479 controller coordinates
   python3 tools/emu.py adc 1 4 0x80        # CP pbl_adc (mode dial and Still/Movie/S&Q collar)
   python3 tools/emu.py shot /tmp/out.png   # grabs PNG without sending input
   python3 tools/emu.py screens             # shows AP uart0.log 'open screen:' transitions
   python3 tools/emu.py gsh "ps"            # runs a shell command inside guest AP
   ```

   Every `key`, `dial`, `touch`, and `adc` command waits for the OSD frame to change (`--wait-change 2.5`) and writes a PNG. Pass `--no-shot` to skip capture or `--shot /path/to/out.png` to choose the output path. Read the returned PNG before deciding the next button press instead of guessing blind sequences.

4. Stop the session when verification finishes:

   ```sh
   python3 tools/emu.py stop --name verify
   ```

## Emulator notes

- AP keys: `OK` (`ENTER`), `UP`, `DOWN`, `LEFT`, `RIGHT`, `C1`, `MS_UP`, `MS_DOWN`, `MS_LEFT`, `MS_RIGHT`, `MS_PUSH`.
- CP keys: `MENU`, `PLAY`, `FN`, `REC`, `C2`, `C3`, `C4`.
- Use `tools/cosim.py` directly only when debugging boot bring-up, PCIe DMA and CP-link transport, or full per-packet `bridge.log` and `slots.log` traces (or pass `--full-logs` to `emu.py start`).
- Keep all firmware binaries under `inputs/` and run outputs under `runs/` (both git-ignored). Never commit proprietary Sony firmware or dumps.
