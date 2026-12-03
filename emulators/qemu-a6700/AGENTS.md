# ILCE-6700 (sony-a6700) agent instructions

Applies to work on `emulators/qemu-a6700/`, `tools/research/a6700_*.py`, `docs/a6700-cp/`,
`docs/A6700_*.md`, `docs/map/qemu-a6700.md` and the a6700 evidence records. The root
file `AGENTS.MD` (uppercase) applies too. Where a rule here conflicts with it, the root file
wins and this file needs fixing.

Start with [docs/A6700_SESSION_SETUP.md](../../docs/A6700_SESSION_SETUP.md) (checklist,
Ghidra ports, strmap, probe conventions, parallel agents) and
[docs/a6700-cp/NEXT_SESSION.md](../../docs/a6700-cp/NEXT_SESSION.md) (current frontier). Run
`python -m tools.research.a6700_preflight` first (QEMU binary age, running QEMU, Ghidra ports).

Labels in every claim: **[O]** observed, **[I]** inference, **[A]** assumption, **[U]** unknown,
**[O-neg]** negative observation. Keep them apart in records.

## 1. Scope and safety

- Full tool index with every invocation: [docs/A6700_TOOLS.md](../../docs/A6700_TOOLS.md).
  Core tools (`venv/bin/python -m tools.research.<name>`):
  - `a6700_run`: QEMU runner; the observer-free run for stop claims.
  - `a6700_cp_run`: co-processor runner (same early-exit gates as `a6700_run`, on `cp-uart.log`).
  - `a6700_preflight`: read-only start-of-session checks.
  - `a6700_strmap`: string maps (callers, vtables).
  - `a6700_calls`: call-graph sidecars for the strmaps.
  - `a6700_disasm`: Capstone disassembly and direct-reference scan.
  - `a6700_address_map`: THE tool for address conversion.
  - `knowledge_map`: subject lookup of evidence (`query <term>`).
  - `gdb_rsp`: GDB client; an observer, never a stop-claim run.
- Simulator work is host-only: no camera, USB, SD, service mode, `/dev/mem`, or firmware write.
  The root standing authorizations cover the camera, not the simulator.
- Firmware captures and `artifacts/` are inputs; never edit them. Each run gets a fresh qcow2
  overlay; never boot the base image or reuse an overlay.
- A claim that execution stops, blocks or idles needs one observer-free run first (E9211,
  E9342): `a6700_run` (or `a6700_cp_run`) with no gdbstub, `-S`, single-stepping, `--trace-int`
  or HMP sampling. Label every other probe an observer: gdb (`gdb_rsp.py`), HMP `stop`/`xp`,
  TCG trace, `artifacts/a6700-boot/analysis/hwtimer_probe.py` (untrusted for stop claims).
- Silence after a marker is not an idle or looping CP. Say [U] unless a PC or queue observation
  shows it.
- Never sample the early window (guest about 4.5 s) with HMP `stop` + `xp`; the run ends.
- Unsafe guest reads: `cat /proc/osal/minfo` (oopses the kernel), `/proc/udm/dmm_global_que`
  (dequeues on read), any write to `/proc/udm/dmm_log`. Full list in setup section 3.

## 2. Run discipline

- End runs at gates, not long timeouts: `a6700_run` and `a6700_cp_run` take `--stop-on-uart`,
  `--fail-on-uart` (repeatable), `--stall-after S` and `--max-wall S` (backstop); the link harness
  passes them with `--ap-extra`/`--cp-extra`. The CP prints nothing on `cp-uart.log` yet, so its
  `--stall-after` is a wall gate.
- Use event-driven stops (UART marker, breakpoint hit, quiescence), never a guessed sleep.
- AP runs start from the snapshot ladder (auto in runctl mode); `--cold` only when the boot itself is
  under test, with the reason in the record. Lockstep co-sims (`a6700_link_harness --timebase
  lockstep`) start from the latest matching pair rung (E9413, auto); save one per QEMU build
  (details: [setup 5.1](../../docs/A6700_SESSION_SETUP.md)).
- Deterministic cold boots (E9463): binaries with `patch_icount_det.py` (`bins/current` is
  `det-b69f3fc7`) give identical cold and loaded runs, so a mismatch is a finding. Runners pin
  `-rtc base=2026-01-01T00:00:00,clock=vm`; the RTC base is part of every snapshot and pair identity.
- A ladder build can be non-canonical (E9431): after each build check `boot-uart` icount 145,058,138.
- Rolling rungs: `--pair-save-every` (E9517); rebuilt binary: `A6700_REBIND_QEMU`/`_CP_ARGS` (E9551).
- Minimum runs: one run per question, no routine repeats or controls. Start runs detached with
  `--max-wall S`, stop with SIGTERM, verify with `ps`.
- One QEMU-owning agent per run directory and per gdb port. Free ports come from
  `free_gdb_port()`, never a hardcoded `-s` or 1234.
- Kill only your own QEMU, never by name or pattern. Ad-hoc scripts: `a6700_run._detach_kwargs()`
  and `a6700_run.terminate_tree(proc)` in `finally`. Stop a runner with SIGTERM (it then stops its
  QEMU); SIGKILL on a runner orphans QEMU. After each run, verify with `ps`.
- Host RAM is not a blocker: full guest RAM, parallel QEMU is fine. Never skip, shorten or
  memory-limit a run, and do not check host RAM.
- Short run-directory names (AF_UNIX limit about 104 bytes), drain console sockets from `connect()`
  (prefer `-serial file:`), keep logs bounded and about 6 GiB free, no gdb single-stepping over hot
  breakpoints: [setup 5.1](../../docs/A6700_SESSION_SETUP.md).
- Build in your own tree, never the shared one (parallel ninja runs corrupt it). QEMU 11.1.4 is the
  default (`bins/current`, E9460); 10.0.0 trees are frozen. Trees: `q11.1.4` (G14, AP-only probe) and
  `q11.1.4b` (M6a, co-sim). Incremental builds only: rerun
  `sh emulators/qemu-a6700/build_qemu.sh ~/qemu-a6700-build/qemu-11.1.4 ~/qemu-a6700-build/q11.1.4[b]`,
  never a fresh tree without a reason in the record. Run with `QBIN=<printed path>`. Confirm a new
  property (`strings $QBIN | rg '<name>'`); a run against an old binary is no receipt for new code.
- Record the exact command, QEMU SHA-256, machine options and `summary.json` per run. Preserve
  failed runs; never overwrite a run directory.

## 3. Emulator contract rules (`sony-a6700.c`)

- Every new contract is an opt-in property, default off. With the flag off, the boot must still
  stop at the same head as before (the regression control, for example `r32-ctl` in E9338).
- ACK-only and fail-closed. Match exact words: pid, length, dst, src, type, `w1`, `w2`. A
  neighbouring or mixed word refuses. Refusal is a stop, not a guess.
- Only a sender that is decoded as send-only (NULL reply, no wait) may be acked. Decode the
  sender first and cite its address.
- Never fabricate a reply for a reply-required row or a hardware-dependent status (E9339, E9341):
  no zero reply until the handler's status is decided. Record the reply contract and stop.
- Sequence rows: accept exactly the expected sequence word. Do not accept a range or
  an increasing family (E9326).
- Row handler order: match, then act. The action stays out of `need_msg`. Keep an ack bound and
  a default-off property check.
- The CP ring has 62 slots and wraps. Count heads across the wrap; a second-lap head is not the
  first-lap head (E9320 head-index offset).
- Write the expected next row (pid, length, w1, sender) into the record before the run, then
  compare it with the receipt.

## 4. Reverse-engineering workflow

- Strmap first: `python -m tools.research.a6700_strmap` (query CLI, setup section 2.10), with
  callers and vtable resolution. Then `a6700_calls` side-cars for call edges, `a6700_disasm`
  for bytes.
- Coverage gaps exist (the strmap missed the `[ADF]` log strings of E9341). When a string search
  comes back empty, grep the raw binary too.
- Ghidra MCP is shared; use read-only queries. Never `close_program` with `save:false` or `save_all_programs`
  on a shared program (H22: E9301 lost unsaved analysis). No project-wide re-analysis, and no
  renames or retypes without owner agreement.
- Ports 8089-8092 and the pinned MCP servers `ghidra`, `ghidra-appfw`, `ghidra-cp` (never
  `connect_instance`): [setup 5.1](../../docs/A6700_SESSION_SETUP.md); `ghidra_mcp status --all`.
- Addresses: appFw ELF VA + `0x100000` for `.so`/`.ko` programs. Convert with
  [docs/A6700_ADDRESS_MAP.md](../../docs/A6700_ADDRESS_MAP.md), not by hand.
- Zero xrefs, callers or strmap references is not absence (H24): register-indirect stores and
  indirect calls are invisible to the reference table. Say so in the record.
- Sender decodes cite: function address, queue, pid, length, reply buffer, blocking, and the
  call chain to the send primitive.

## 5. Evidence and map discipline

- IDs: use the range the owner assigned; otherwise `python -m tools.research.knowledge_map
  next-ids` right before writing (no reservation). Files `NNNN-a6700-<slug>.md`, title `# EXXXX - ...`.
- Map: edit `docs/map/sources/qemu-a6700.toml`, then run
  `python -m tools.research.knowledge_map build` and `... check`. Never hand-edit the generated
  `docs/map/*.md` or `docs/map/index.json`. The toml is shared; merge carefully.
- Look up a subject first: `python -m tools.research.knowledge_map query <term>`. Do not act on a
  claim the map marks retracted or refuted.
- A record has: inputs and identities (SHA-256), method with observer labels, run and observation,
  findings, limits, repeatability and next boundary, commands (shape: E9340, E9342).
- Workers write their own records; never copy another agent's numbers.
- E-record only for a new build/run, a contract change, or a retraction. Partial, negative or intermediate static notes go to `artifacts/a6700-boot/analysis/notes/<finding-id>/` with a line in its `README.md` index, never the session scratchpad or `docs/evidence`. NEXT_SESSION gets one-line pointers only.
- Preserve failed receipts. Mark superseded conclusions in place.
- `artifacts/` is git-ignored: summarize artifact-based conclusions in tracked records.
- No references to git-ignored artifacts in user-facing docs.

## 6. Testing

- Test only what is meaningful (a parser, a row predicate, a contract refusal), not one per change.
- No Python twins of C logic, no pins of constants or description strings (729bccbd removed
  those for the cp-adf rows).
- Focused run: `venv/bin/python -m unittest discover -s tests -p 'test_a6700_*.py' -q`. One module:
  `venv/bin/python -m unittest tests.test_a6700_<name> -q`. Real-QEMU receipt tests run only with
  `A6700_QEMU_TESTS=1`.
- Never run the full suite; run only the focused modules for the change (`unittest discover`
  only with a narrow `-p`).
- Generated fixtures go under `artifacts/tests/`.

## 7. Cross-platform

- Linux, macOS and Windows are equal. Windows interpreter: `.\venv\Scripts\python.exe`;
  macOS/Linux: `venv/bin/python`. Run modules from the repository root with `python -m`.
- No `sed -i` in Bash edits (BSD sed on macOS). Use the Edit tool, or Write for whole files.
- POSIX-only calls (`killpg`, `start_new_session`, AF_UNIX) need a Windows fallback or an explicit
  skip reason; check touched code before committing.
- The root file is `AGENTS.MD` (case matters on Linux); add no second root file.

## 8. Work division and commits

- The orchestrator owns scope and risk, and owns the shared files: `sony-a6700.c`,
  `tools/research/a6700_run.py`, `tools/research/gdb_rsp.py`, `emulators/qemu-a6700/`, the
  shared toml and the Ghidra servers. Workers propose diffs for those files.
- Hand a worker a whole goal with its files named. A worker reports its run directories, the
  pids it started and stopped, and the reports it wrote.
- Do not stop as "unresolved": switch approach. Stop only after 3+ concretely different
  approaches with results, then name the single missing fact and the cheapest way to get it.
- Keep output bounded (`| head`, `cut -c1-240`, offset/limit reads); never `cat` a whole record.
- Commit with explicit paths only: `git commit -m "..." -- <paths>`. Never stage another agent's
  files, artifacts, or `docs/map/index.json` unless you regenerated it. Check `git diff --stat`.
- Size cap: keep this file under 12,288 bytes (`wc -c`). Move history to `docs/archives/`.
- Instruction-file edits need no evidence record (precedent: f43ae030).

## 9. Hardware waits: emulate the device

- A hardware wait (register poll, missing interrupt, stuck status bit) needs a device model, not a
  documented stall: decode the driver, model its register contract, cite the driver address. Sensor
  and lens use a host-side source. Every model is opt-in, default off, fail-closed, labelled
  [O]/[I]/[A]; no canned replies or fabricated status; a software wait is not a device wait.
  Full text: [setup 5.1](../../docs/A6700_SESSION_SETUP.md).
