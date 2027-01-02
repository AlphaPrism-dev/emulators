# Default-on hardware models: decision history and model list

Moved out of `AGENTS.md` section 10 on 2026-12-14 to keep that file under its 12,288-byte cap
(section 8). The rules in section 10 stay in force; this file is history only.

## Decisions

- **2026-12-08 (E9605, owner decision):** pure hardware models are default ON; `=off` is the
  flag-off control. Pure hardware models are those whose behaviour is derived from the firmware's
  own register accesses.
- **2026-12-10 (owner decision, early-phase rule):** a new hardware model needs one
  firmware-derived contract, not repeated proof, and is integrated default ON at once (with
  `=off`). Revert when the emulator matures.
- **2026-12-13 (owner decision):** what the real camera has on is default ON, stand-ins and the
  scanout tap included (inert without prerequisite). Off: PROBE/LOOKAHEAD, debug/trace,
  boot-mode alternatives, unused stand-ins.

## Pure hardware model list at the 2026-12-08 decision

`gpe-*`, `hwtimer-irq`, `sysv-clock`, `adc-complete`, `gpio-model`, `pcie-ep`, `pciedma*`,
`ldec`, `cp-link-*` transport, `cp-gpe`, `cp-ospi-model`, `cp-vph-*`, `cp-hs-latch`, ...

Classification of every option: `tests/test_a6700_default_on.py`.
