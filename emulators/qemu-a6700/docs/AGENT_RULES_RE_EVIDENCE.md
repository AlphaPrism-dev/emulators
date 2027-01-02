# ILCE-6700 agent rules: reverse engineering and evidence

Moved verbatim from `../AGENTS.md` sections 4 and 5 (F-162, size cap). These rules bind like the main file.
Edited 2026-12-14: rules whose canonical home is prism-research `docs/a6700-cp/AGENTS.md` (Ghidra use,
ids, who writes notes and records) are now pointers; the earlier text contradicted it.

## 4. Reverse-engineering workflow

- Strmap first: `python -m tools.research.a6700_strmap` (query CLI, setup section 2.10), with
  callers and vtable resolution. Then `a6700_calls` side-cars for call edges, `a6700_disasm`
  for bytes.
- The strmap has gaps (it missed the `[ADF]` strings, E9341): when a search is empty, grep the raw binary.
- Ghidra MCP is shared and read-only; closing, saving and analysis rules (H22): prism-research
  `docs/a6700-cp/AGENTS.md`, hard rules.
- Ports 8089-8092 and the pinned MCP servers `ghidra`, `ghidra-appfw`, `ghidra-cp` (never
  `connect_instance`): [setup 5.1](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/A6700_SESSION_SETUP.md); `ghidra_mcp status --all`.
- Addresses: appFw ELF VA + `0x100000` for `.so`/`.ko` programs. Convert with
  [docs/A6700_ADDRESS_MAP.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/A6700_ADDRESS_MAP.md), not by hand.
- Zero xrefs or callers is not absence (H24): register-indirect stores and indirect calls are invisible.
- Sender decodes cite: function address, queue, pid, length, reply buffer, blocking, and the
  call chain to the send primitive.

## 5. Evidence and map discipline

- IDs: lane ids from `python -m tools.research.knowledge_map next-ids`, allocated by the coordinator
  (`E67NNNNN`, file `67NNNNN-a6700-<slug>.md`; full rule: prism-research `docs/a6700-cp/AGENTS.md`).
- Map: edit `docs/map/sources/qemu-a6700.toml`, then run
  `python -m tools.research.knowledge_map build` and `... check`. Never hand-edit the generated
  `docs/map/*.md` or `docs/map/index.json`. The toml is shared; merge carefully.
- Look up a subject first: `python -m tools.research.knowledge_map query <term>`. Do not act on a
  claim the map marks retracted or refuted.
- A record has: inputs and identities (SHA-256), method with observer labels, run and observation,
  findings, limits, repeatability and next boundary, commands (shape: E9340, E9342).
- E-record only for a new build/run, a contract change, or a retraction. Partial, negative or intermediate static notes go to `artifacts/a6700-boot/analysis/notes/<finding-id>/` with a line in its `README.md` index, never the session scratchpad or `docs/evidence`. NEXT_SESSION gets one-line pointers only.
- Subagents return findings as text; the coordinator or a tasked persister writes the notes and records
  (prism-research `docs/a6700-cp/AGENTS.md`, "Subagents, notes and commits").
- Preserve failed receipts; mark superseded conclusions in place.
- `artifacts/` is git-ignored: summarize artifact-based conclusions in tracked records, never link them in docs.
