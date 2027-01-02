# ILCE-6700 machine and device sources (`hw/`): agent rules

Applies under `emulators/qemu-a6700/hw/`. It adds to [../AGENTS.md](../AGENTS.md) and to the root
`AGENTS.md` of this repository, which win on conflict. Section numbers are those of the parent file, so
"section 10" below is its section 10.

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
- Fast by design (owner, 2026-12-24): every new or changed model is written for host speed from the start, without
  changing what the guest sees.
  - Large data (frames, DMA, storage): resolve the address range once and work on whole lines or blocks through a RAM
    pointer or `address_space_read/write`; no per-byte or per-word calls, no allocation or copy per line that can be reused.
  - Nothing runs without a reason: no free-running timer while the firmware has not started the unit, one timer per
    event instead of a polling timer, no interrupt update when the level did not change.
  - A register the firmware polls answers cheaply; a device that ends its job at a known guest time uses a timer, so that
    the poll loop ends. A poll loop that never ends is a missing model, and it costs all cores.
  - Skip work whose inputs did not change (same frame, same table), if the result is provably the same.
  - No log line per access, line or frame by default: the first few, then a count.
  - New state is in the boot checkpoint (next rule), so that the fast start stays the default for every run.
  - The report of a package names the host seconds per guest second before and after when the model runs in live view,
    at boot or on large data. A slowdown over 5 % needs a reason. Compare two resumed runs made directly after each other
    (`host_time` in `summary.json`): with other agents' runs beside it the same work took up to twice the wall and CPU
    seconds, so a number from an earlier run says nothing.
  - Speed-ups are default on. No option that has to be set to get the fast path.
- Boot checkpoint: a new `.c` file in `sources.txt` includes `a6700-ckpt.h` after QEMU's headers and before the machine's
  own. Variables that change at run time must not point to memory GLib or QEMU allocated (`GString`, `GArray`, `FILE`,
  `g_strdup()`); otherwise the save refuses and names them. Rules: the header's first comment.
