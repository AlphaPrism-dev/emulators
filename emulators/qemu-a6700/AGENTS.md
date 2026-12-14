# ILCE-6700 (sony-a6700) agent instructions

Applies to work on `emulators/qemu-a6700/` (this repository, `AlphaPrism-dev/emulators`) and on
`tools/research/a6700_*.py`, `docs/a6700-cp/`, `docs/A6700_*.md`, `docs/map/qemu-a6700.md` and the
a6700 evidence records, which live in `AlphaPrism-dev/prism-research`. Every `docs/`, `tools/`,
`tests/` and `artifacts/` path below is relative to the prism-research checkout unless it says
`emulators/`; clone both repositories side by side (`prism-research/` and `emulators/`) and run the
tools from prism-research. Precedence (workspace rule): inside this repository this file wins; for
prism-research paths, its root `AGENTS.md` and `docs/a6700-cp/AGENTS.md` win on conflict.

This file is the canonical home of: run discipline (section 2), contract rules (3), a6700 tests (6),
work division (8) and the default-on policy (10). Labels, ids, commits, subagents, Ghidra use and
standing owner decisions live in prism-research `docs/a6700-cp/AGENTS.md`.

Directory-only tests (patch scripts, source contracts, the panel) live in
`emulators/qemu-a6700/tests/` (`python -m unittest discover -s emulators/qemu-a6700/tests`); tests that
need the research tools stay in prism-research.

Machine code, QEMU patches, plugins and the panel change here; runners, tests, records and the
knowledge map change in prism-research. A change that spans both is two linked pull requests:
merge the emulators one first, then the prism-research one that cites its commit.

Start: `python -m tools.research.a6700_preflight` (QEMU binary age, running QEMU, Ghidra ports), then
[docs/a6700-cp/NEXT_SESSION.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/a6700-cp/NEXT_SESSION.md)
(current state, regression heads). [A6700_SESSION_SETUP.md][s51] is a reference: open the section you
need, never the whole file.

## 1. Scope and safety

- Tool index: [docs/A6700_TOOLS.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/A6700_TOOLS.md).
  `a6700_run`/`a6700_cp_run` are the observer-free runners; `a6700_address_map` is THE address conversion.
- Simulator work is host-only: no camera, USB, SD, service mode, `/dev/mem`, or firmware write.
  The root standing authorizations cover the camera, not the simulator.
- Firmware captures and `artifacts/` are inputs; never edit them. Each run gets a fresh qcow2
  overlay; never boot the base image or reuse an overlay.
- A claim that execution stops, blocks or idles needs one observer-free run first (E9211,
  E9342): `a6700_run` (or `a6700_cp_run`) with no gdbstub, `-S`, single-stepping, `--trace-int`
  or HMP sampling. Label every other probe an observer: gdb (`gdb_rsp.py`), HMP `stop`/`xp`,
  TCG trace, `artifacts/a6700-boot/analysis/hwtimer_probe.py` (untrusted for stop claims).
- Silence after a marker is not an idle or looping CP: say [U] unless a PC or queue observation shows it.
  Never sample the early window (guest about 4.5 s) with HMP `stop` + `xp`.
- Unsafe guest reads: `cat /proc/osal/minfo` (oopses the kernel), `/proc/udm/dmm_global_que`
  (dequeues on read), any write to `/proc/udm/dmm_log`. Full list in setup section 3.

## 2. Run discipline

- **Binary first.** `bins/current` (`det-b69f3fc7`, 2026-12-02) lags this repository's HEAD. Before a
  run, confirm the binary has the options under test (`strings $QBIN | rg '<name>'`); a run against an
  old binary is no receipt for new code. Record the exact command, QEMU SHA-256, machine options and
  `summary.json` per run. Preserve failed runs; never overwrite a run directory.
- **Regression head.** After each build (and each ladder build, which can be non-canonical, E9431)
  check the `boot-uart` icount against NEXT_SESSION "Regression heads" (default and `=off` values).
- End runs at gates, not long timeouts: `a6700_run` and `a6700_cp_run` take `--stop-on-uart`,
  `--fail-on-uart` (repeatable), `--stall-after S` and `--max-wall S` (backstop); the link harness
  passes them with `--ap-extra`/`--cp-extra`. The CP prints nothing on `cp-uart.log` yet, so its
  `--stall-after` is a wall gate. Use event-driven stops, never a guessed sleep.
- Fewest runs (owner, 2026-12-02): answer from existing data first; one run per question, no routine
  repeats or controls; every run is also the run for the next question. AP runs start from the
  snapshot ladder (auto in runctl mode); `--cold` only when the boot itself is under test, with the
  reason in the record. Lockstep co-sims (`a6700_link_harness --timebase lockstep`) start from the latest
  matching pair rung (E9413, auto); save one per QEMU build (details: [setup 5.1][s51]).
- Deterministic cold boots (E9463): binaries with `patch_icount_det.py` give identical cold and loaded
  runs, so a mismatch is a finding. Runners pin `-rtc base=2026-01-01T00:00:00,clock=vm`; the RTC base
  is part of every snapshot and pair identity.
- Rolling rungs: `--pair-save-every` (E9517); rebuilt binary: `A6700_REBIND_QEMU`/`_CP_ARGS` (E9551).
- Start detached with `--max-wall S`, stop with SIGTERM (it then stops its QEMU; SIGKILL on a runner
  orphans QEMU), verify with `ps`. Kill only your own QEMU, never by name or pattern. Ad-hoc scripts:
  `a6700_run._detach_kwargs()` and `a6700_run.terminate_tree(proc)` in `finally`.
- One QEMU-owning agent per run directory and per gdb port. Free ports come from
  `free_gdb_port()`, never a hardcoded `-s` or 1234.
- Host RAM is not a blocker: full guest RAM, parallel QEMU is fine; never shorten or memory-limit a run.
- Short run-directory names (AF_UNIX limit about 104 bytes), `-serial file:`, bounded logs, about 6 GiB
  free, no gdb single-stepping over hot breakpoints: [setup 5.1][s51].
- Build in your own tree, never the shared one (parallel ninja runs corrupt it). QEMU 11.1.4 is the
  default (E9460); 10.0.0 trees are frozen. `sh emulators/qemu-a6700/build_qemu.sh <base tree> <private dir>`
  (build root from `project_paths`; macOS: prism-research `artifacts/toolchains/qemu-a6700-build/`); a copied
  tree needs a fresh `build/` (its build.ninja points at the donor's sources, E9605). Run with `QBIN=<path>`.

## 3. Emulator contract rules (`sony-a6700.c`)

- A new contract is default ON with an `=off` control (section 10). With it `=off`, the boot must still
  stop at the same head as before (the regression control, e.g. `r32-ctl`, E9338).
- ACK-only and fail-closed. Match exact words: pid, length, dst, src, type, `w1`, `w2`. A
  neighbouring or mixed word refuses. Refusal is a stop, not a guess.
- Only a sender that is decoded as send-only (NULL reply, no wait) may be acked. Decode the
  sender first and cite its address.
- Never fabricate a reply for a reply-required row or a hardware-dependent status (E9339, E9341):
  no zero reply until the handler's status is decided. Record the reply contract and stop.
- Sequence rows: accept exactly the expected sequence word. Do not accept a range or
  an increasing family (E9326).
- Row handler order: match, then act. The action stays out of `need_msg`. Keep an ack bound and
  a property check with an `=off` control.
- The CP ring has 62 slots and wraps. Count heads across the wrap; a second-lap head is not the
  first-lap head (E9320 head-index offset).
- Write the expected next row (pid, length, w1, sender) into the record before the run, then
  compare it with the receipt.
- Time-base models (timer, sync, V-period): before the first run, read how the firmware computes the value
  it writes (for a timer: `latch + k * interval`, a compare value, not a delay) and which period it expects
  (the timing records in rung RAM, `a6700_ram --words`), and take both from there. A contract error in either
  only shows in the firmware's reaction and costs whole runs (F-196, E9767: `cp-camv-sync` needed three runs).

## 4. Reverse-engineering workflow and 5. Evidence and map discipline

Full rules (strmap first, address conversion, record contents, map edits) are in
[docs/AGENT_RULES_RE_EVIDENCE.md](docs/AGENT_RULES_RE_EVIDENCE.md) and bind like this file. Short form:
look up a subject with `knowledge_map query <term>` first; zero xrefs is not absence; E-record only for a
new build/run, a contract change or a retraction; preserve failed receipts.

## 6. Testing

- Test only what is meaningful (a parser, a row predicate, a contract refusal), not one per change.
- No Python twins of C logic, no pins of constants or description strings.
- Focused run: `venv/bin/python -m tools.research.a6700_tests` (`--with-pins` before a doc commit). One
  module: `venv/bin/python -m unittest tests.test_a6700_<name> -q`. Real-QEMU receipt tests run only with
  `A6700_QEMU_TESTS=1`.
- Never run the full suite; run only the focused modules for the change (`unittest discover`
  only with a narrow `-p`).
- Generated fixtures go under `artifacts/tests/`.

## 7. Cross-platform

- Linux, macOS and Windows are equal. Windows interpreter: `.\venv\Scripts\python.exe`;
  macOS/Linux: `venv/bin/python`. Run modules from the repository root with `python -m`.
  Host shell rules: setup section 2.8.
- No `sed -i` in Bash edits (BSD sed on macOS). Use the Edit tool, or Write for whole files.
- POSIX-only calls (`killpg`, `start_new_session`, AF_UNIX) need a Windows fallback or an explicit
  skip reason; check touched code before committing.
- The prism-research root file is lowercase `AGENTS.md` (case matters on Linux); add no second root file.

## 8. Work division and commits

- The orchestrator owns scope and risk, and owns the shared files: `sony-a6700.c`,
  `tools/research/a6700_run.py`, `tools/research/gdb_rsp.py`, `emulators/qemu-a6700/`, the
  shared toml and the Ghidra servers. Workers propose diffs for those files.
- Hand a worker a whole goal with its files named; it reports run directories, pids and findings
  as text.
- Do not stop as "unresolved": switch approach; stop after 3+ different approaches, naming the
  single missing fact and the cheapest way to get it.
- Keep output bounded (`| head`, `cut -c1-240`); never `cat` a whole record.
- Commits: explicit paths only (full rule: prism-research `docs/a6700-cp/AGENTS.md`).
- Size cap: keep this file under 12,288 bytes (`wc -c`). Move history to `docs/archives/`.

## 9. Hardware waits: emulate the device

- A hardware wait (register poll, missing interrupt, stuck status bit) needs a device model, not a
  documented stall: decode the driver, model its register contract, cite the driver address. Sensor
  and lens use a host-side source. Every model is fail-closed and labelled (default per section 10)
  [O]/[I]/[A]; no canned replies or fabricated status; a software wait is not a device wait.
  Full text: [setup 5.1][s51].

## 10. Default-on hardware models (owner decisions; ILCE-6700 only; canonical)

- Pure hardware models (behaviour derived from the firmware's own register accesses) are default ON;
  `=off` is the flag-off control (E9211 applies). What the real camera has on is default ON,
  stand-ins and the scanout tap included (inert without prerequisite). Off: PROBE/LOOKAHEAD,
  debug/trace, boot-mode alternatives, unused stand-ins. Classification:
  prism-research `tests/test_a6700_default_on.py`.
- Early-phase rule: a new hardware model needs one firmware-derived contract, not repeated proof,
  and is integrated default ON at once (with `=off`). Revert when the emulator matures.
- A defaulted option whose prerequisite is absent stays inert (one log line); an explicit `=on` still refuses.
- Rungs saved before a flip load through their `layout-rebind.json`. Keep a model change
  layout-neutral (E9771, F-206): saved-state-derived output needs no new struct field or qdev
  property (either makes every pinned rung refuse); use a file-scope variable. A new default-on
  option is still "not inert" for older rungs: load them with
  `A6700_REBIND_QEMU=<rung qemu sha256>`, then save and pin a new rung.
- Option groups (`a6700_options.json`), `models=verified|none`, the `a6700-options:` start line and the
  subsection rule for opt-in state (E2): README.md "Option groups and snapshot subsections".
- Decision history and the model list: docs/archives/agents-default-on-history.md.

[s51]: https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/A6700_SESSION_SETUP.md
