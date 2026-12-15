# Test harness (copied from the local work folder, 2026-12-02)

These are copies of the scripts and settings used for the REC / CFexpress / snapshot runs in STATUS.md
Milestones 12-13. The originals lived in a temporary folder that a reboot can clear.

- `snap.sh`, `snap_cfx.sh`, `snap_cfa.sh`, ...: save / load a pre-REC snapshot (qcow2 overlays, `-loadvm prerec`),
  press REC, stop, read the card. `rtcrun*.sh`, `keyrun*.sh`: full boots with key presses.
- `args*.txt`, `*_opts.txt`, `*_extra*.txt`: plugin option sets (`args_pcidone.txt` is the base for REC runs).
- `msg_2040.bin`: the synthetic notify 0x2040 message used by `lpatch=` (see `notes/payload_2040.md`).
- `qmpc.py` (HMP over QMP), `iprobe.py` (guest shell steps), `readcard.sh` (list the card image).
- `verify_clip.sh <run dir>`: the checks a clip claim needs (binary from con.log line 1, MEDIAPRO, ffprobe, ffmpeg
  error lines for video and audio).
- `hvcc_check.py <C0001.MP4> <mcsim es>`: ftyp brands and the hvcC of an XAVC HS clip, compared with the ES's
  VPS/SPS/PPS; `es2annexb.py <es> <out>`: mcsim ES to Annex B for a standalone ffmpeg decode. `hs_opts.txt` /
  `hs422_opts.txt`: menu_extra04.txt with the HEVC 4:2:0 / 4:2:2 ES (`mcsim_es.py --hevc [--422]`).
- `avcc_check.py <C0001.MP4> [mcsim es]`: the avcC of an XAVC S / S-I clip (header bytes, SPS/PPS, High-profile
  extension) compared field by field with the SPS it carries (profile, constraint byte, level, chroma format, bit
  depths), any in-band SPS/PPS in the first sample, and byte for byte with the ES; exit 0 only if all match.
  Matching ES per mode: `mcsim_es.py <out> [w h] --422 --level <n>` (4:2:2 10-bit) or `--level <n>` (4:2:0).
- `make_thm.sh`: writes `thm/main.jpg` (1280x720) and `thm/small.jpg` (160x120), flat mid-gray, for the plugin
  option `mcthm=` (stand-in thumbnail JPEG data in `THMBNL/C0001T01.JPG`). The run scripts also copy `*.JPG` off
  the card into `<tag>/card/`. `snap_menu_w3.sh` with `BKDUMP=1` keeps the Backup RAM (PA 0x404000000, 2 MiB)
  after each key; `snap_cfa.sh save` with `BACKUP_SRC=<image>` boots from such an image (NTSC snapshot n1).
- `analysis/`: small one-off analysis helpers (disassembly lookups, ulog parsing, MP4 checks).
- Speed track (2026-12-02, STATUS "Speed"): `snap_menu_speed.sh` / `snap_speed.sh` are snap_menu.sh / snap.sh with
  env `QDIR` (QEMU tree), `PLUG` (plugin dylib), `ACCEL` (default `-accel tcg,thread=single`), `DBGOPT` (default
  `-d unimp,guest_errors`, empty = no -d log), `PROF=1 PROFAT=<s>` (macOS `sample` of the qemu process for 10 s,
  <s> after REC, into `<tag>/sample.txt`), and they write `<tag>/fps.log` (unix time + last `mcsim frame` line,
  every 2 s). `speedrun.sh <tag>` = the 50p f2 recipe, `speed120.sh <tag>` = the FHD 119.88p n1 recipe (FHD ES,
  `W2` env, default 90). `fps.sh <tag>`: frame progress from fps.log. `analysis/leaf.py <sample.txt> <thread
  substring> [n]`: self samples per function in one thread; `analysis/holders.py <sample.txt>`: samples inside
  MMIO handlers (BQL held) by handler. `analysis/fifo_test.c`: old vs new PL330 MFIFO code (patch
  `qemu-v11.1.3-pl330-mfifo-tag-count.patch`); it includes `old_fifo.inc` / `new_fifo.inc`, made from the two
  pl330.c versions with: `awk '/^typedef struct PL330Fifo/,/^} PL330Fifo;/' pl330.c; awk '/^static int
  pl330_fifo_post_load/,/^}/' pl330.c; awk '/MFIFO Implementation/,/Read-Write Queue implementation/' pl330.c |
  sed '$d'` (concatenated, one file per version); `cc -O2 -w fifo_test.c && ./a.out`.
- Shutdown track (2026-12-02, STATUS.md "Idle shutdown = Auto Power Off"): `snap_menu_w3_sd.sh` = `snap_menu_w3.sh`
  plus `PLUGIN=<dylib>` (default `libcp_responder_cur.dylib`), `HOLD=1` (after the keys the VM keeps running until
  `<tag>/stop` exists or MAX ends; a ulog dump `ulog_end.bin` is kept); `sdkey.sh <run dir> <keys>` sends the same
  key letters to a running HOLD run and keeps `x<n>.raw/.png` and the Backup RAM `xbk<n>.bin` after each key;
  `snap_shut.sh` = `snap.sh` whose `save` takes `BACKUP_SRC=<image>` (used for snapshot c2).
- Counter track (2026-12-02, STATUS.md "The REC time code display is a companion widget"): `snap_menu_counter.sh` =
  `snap_menu.sh` plus `PLUG=<dylib>` and, during REC, a copy of the surface (`r<n>.raw`) and of the plugin's
  `cpwidget=` plane (`c<n>.raw`) every `DT` s (default 5). Compose with
  `tools/gpe_surface_png.py r<n>.raw out.png --over 404040 --cp c<n>.raw`.
- Modes track (2026-12-02, STATUS.md "Recording-mode table"): in the work folder these live in `modes/` as `run.sh`,
  `save.sh`, `shots.sh`. `modes_run.sh <script> <snap> <tag> <keys> <opts file> <extra>` runs one of the snap
  scripts, then `verify_clip.sh` and the plugin's "encoder stop" line into `<tag>/verify.txt`. `modes_save.sh <tag>
  <name> <es|-> [hevc]` adds the thumbnail decode, `avcc_check.py`/`hvcc_check.py` against the ES and frame0.png, then
  copies the clip to `artifacts/qemu-fx2/clips/2026-12-02-<name>/`. `modes_shots.sh <tag> <k...>` turns `k<n>.raw`
  into PNGs plus a contact sheet.
- Milestone 14 (2026-12-02, STATUS.md "Milestone 14: finishing pass"): `menu_extra14.txt` = the standard option
  string from now on: `menu_extra04.txt` with `mcsim=` = `es_match/h422_l51.bin` (matches the default 4K 25p
  140M 4:2:2 mode) plus `mcahead=40`, `mcthm=thm/main.jpg@thm/small.jpg` and `sinkpass=9281074e` (needed for runs
  past ~800 s uptime, see the shutdown section); for other modes swap `mcsim=` for that mode's ES (table in the
  Milestone 14 section). `cpwidget=<run dir>/cpw.raw` is per run, so the runner adds it.
  `snap_menu_m14.sh` = `snap_menu_counter.sh` plus optional `FX2_QEMU_DIR` (default the cfx tree), `WAITPCIE=1`
  (wait for the pcie_n removal before the keys, as `snap_menu_w3.sh`), `ACCEL` (default `-accel tcg,thread=single`)
  and `DBGOPT` (default `-d unimp,guest_errors`); with none set it runs exactly like `snap_menu_counter.sh`.
  Speed mode (opt-in, see the speed section for the risk): `ACCEL="-accel tcg,thread=multi -global
  cortex-a35-arm-cpu.x-cnt-no-bql=on" DBGOPT=""`. `m14_run.sh <tag> <snap> <keys> <opts file> <extra> <es|->
  [hevc]` (work folder `m14/run.sh`) = one run with `,sinkpass=9281074e,cpwidget=<tag>/cpw.raw` added, then the
  whole clip check into `<tag>/verify.txt` (verify_clip.sh, encoder stop, frames per host second, thumbnail decode,
  avcC/hvcC vs ES, frame0 stats, SEGV/STALL counts) and `rec<n>.png` (surface + cpwidget plane every `DT` s of REC).
  `m14_queue.sh` (`m14/queue.sh`) = the regression matrix, one emulator at a time; `m14_queue_speed.sh` = the two
  speed-mode runs; `m14_save.sh <tag> <name> [n]` copies a checked run (and one `rec<n>.png`, named after its TC) to
  `artifacts/qemu-fx2/clips/2026-12-02-m14-<name>/`. `hvcc_check.py` now exits 1 unless the hvcC arrays and
  profile_tier_level bytes equal the ES (it always exited 0 before; Milestone 14b adds the SPS chroma / bit-depth
  comparison). `menu_extra14.txt` contains `sinkpass=`: snapshot loads only, never full boots (Milestone 14b).
- Milestone 14b (2026-12-02, STATUS.md "Milestone 14b: review fixes"):
  - `m14_run.sh` now adds `,sinkpass=9281074e` only when the opts file has no `sinkpass=` (menu_extra14.txt has one).
  - `avcc_check.py` always compares chroma and bit depths with the SPS (4:2:0 8-bit assumed, and printed, when the
    avcC has no High extension). `hvcc_check.py` parses the H.265 SPS too; exit 0 needs the arrays and
    profile_tier_level bytes equal to the ES and the hvcC chroma / luma / chroma bit depths equal to the SPS.
  - `tools/mcsim_es.py` (not in harness/) rejects unknown or malformed arguments with the usage text and exit 1.
  - **Do not use menu_extra14.txt (or any `sinkpass=`) for full boots:** with sinkpass on from power-on, two full
    boots never started REC and hit the osal oom at 231 s and 334 s [not traced]. It is for snapshot loads.
  - Full boot with REC: the fb1 line in STATUS no longer works as written. Working form, from the work folder:
    `NOSINK=1 MCCMD=0:1:3:4 W3=200 r2/fb.sh <tag> <QEMU tree>` (runs `rtcrun_ev.sh` with the INJ2 inject rules,
    mccomp `@0:1:3:4`, W3=200, no sinkpass; full option string in `<tag>.pa`).
  - Scripts of this round (copied here in round 3; the work folder keeps the originals at the same relative paths,
    and the scripts still `cd ~/fx2-work`, so run them from there):
    - `r2/` (Runs A): `fb.sh <tag> <QEMU tree>` full boot with REC (env above); `check.sh <run dir> <es|-> [hevc]`
      the m14_run.sh clip check for a finished run; `long.sh <tag> [hold s]` long uptime on f3 with sinkpass;
      `shut.sh <tag>` re-make of the shut2 Auto Power Off evidence (f2, BKDUMP=1, no sinkpass); `save.sh <run dir>
      <name>` copy a passing clip to a NEW `clips/2026-12-02-r2-<name>/` folder; `queue2.sh` the f3 / c2 runs.
    - `r2b/` (Runs B): `runb.sh` = m14_run.sh plus `NOCPW=1` (no cpwidget) and an `uptime` log every 10 s;
      `queue.sh` the speed and repeat queue.
    - `r2c/` (Runs C): `runc.sh` = a copy of r2b/runb.sh; `save.sh <tag> <name> <k index> [rec png index]`;
      `queue1.sh`..`queue6.sh` the Runs C stages (each waits for the previous stage's `Q<n>_DONE` file);
      `d1_ok_dump.sh` Backup RAM dumps after OK on the DCI 24.00p reboot dialog; `o_si_*.txt` option files with the
      S-I ES for DCI 4K (level 51 / 52) and HD (level 41 / 42 / 50). The ES files they name (`r2c/si_*.bin`) are not
      copied: regenerate them with `tools/mcsim_es.py`.
    - `snap_shut_bk.sh`: snap_shut.sh with the 0x7C703 assert relaxed to (0, 1), so `BACKUP_SRC` can be a
      camera-written dump; used for snapshot ns1 (NTSC on SD).
    - `snap_cfa_ok.sh`: snap_cfa.sh that presses OK once on the boot dialog `dlg_set132_001` (S-I DCI 4K tries).
  - MEDIAPRO `mediaKind` is "AffordableMemoryCard" on CFexpress and SD alike: check the card type in con.log
    (`-device nvme` = CFexpress).
- Milestone 14c (round 3, 2026-12-02, STATUS.md "Milestone 14c: closing pass"). Copies in `r3/`; the work folder
  keeps the originals at `~/fx2-work/r3/...` (and `snap_menu_m14_hold.sh` at its top level). Run them from there.
  - **`BACKUP_SRC=` must be an absolute path** (snap_cfa.sh, snap_shut_bk.sh, snap_cfa_dci.sh change folder first; a
    relative path boots with no backup). Round 4: the save scripts now resolve it and stop on a
    missing file, see below.
  - Full boot with REC, preferred form: `NOSINK=1 MCCMD=0:1:3:4 r2/fb.sh <tag> <QEMU tree>` (W3=120 is enough with
    `@0:1:3:4`; W3=200 is only needed with the old `@1:3`). Never sinkpass in a full boot.
  - `r3/` (Runs 1): `recheck.py` re-checks every older clip folder (decodes, JPG, avcc/hvcc vs the ES found from
    the run or STATUS); `queue1.sh` the full-boot runs; `fbpool.sh <tag> <QEMU tree>` = r2/fb.sh plus a pool log
    every 30 s and a guest RAM dump (4 x 1 GiB, relative names) at the first `uipc_stat_kernel.txt Created`;
    `queue2.sh` the n2 save, Backup diff and REC; `save.sh` = r2/save.sh with the r3 folder prefix;
    `apo_hold.sh <snap> <tag> <hold s>` idle hold that logs shutdown lines; `snap_menu_m14_hold.sh` =
    snap_menu_m14.sh with HOLD=1 (keys sent by hand with sdkey.sh).
  - `r3/runs2/` (Runs 2): `queue.sh`..`queue4.sh` (one `m14/run.sh` line per setting, pgrep + load-average gate);
    `save.sh <tag> <name> [k]` copies a clip and deletes the card MP4 only when the md5 matches; `pass.sh` save
    plus a table row; `check.sh`; `o_fhd420_l40.txt`, `o_hs420_l150.txt` option files (make the ES with
    `tools/mcsim_es.py <out> 1920 1080 --level 40` and `--hevc --level 150`).
  - `r3/runs3/` (Runs 3): `queue.sh`..`queue8.sh` (each waits for the previous `QUEUE*_DONE`); `check.sh <tag>` one
    PASS/FAIL line from verify.txt; `run_w.sh` and `snap_menu_w.sh` = m14/run.sh and snap_menu_m14.sh with
    `WAITPAT=` (wait for that con.log text, e.g. `rep_shooting -> scr0132_0001` for NTSC on SD); not the same
    file as `harness/snap_menu_w.sh`; `snap_cfa_dci.sh` snap_cfa.sh save without the C1 press, refuses to save on a
    dlg_set1*/dlg_rec_* dialog and waits (up to 240 s) until no mccomp completion is pending, else refuses to save
    (round 4; snapshot d2, S-I DCI 4K);
    `o_fhd420_l51_lt*.txt` the FHD 119.88p ltrace option files.
- Round 4 script fixes (2026-12-02; backups `~/fx2-work/r4/backups/*.before_r4`; test logs in `~/fx2-work/r4/`):
  - `snap_cfa.sh`, `snap_cfa_ok.sh`, `snap_shut.sh`, `snap_shut_bk.sh`, `r3/runs3/snap_cfa_dci.sh` (save mode):
    `BACKUP_SRC` is resolved with `realpath` before the old snapshot is removed and before the cd, so a relative path
    now works; a missing image or a failed Backup copy stops the save (exit 1) instead of booting with no Backup.
    `../run.sh` also stops when `BACKUP=` is set to a file that does not exist.
  - `r3/runs3/snap_cfa_dci.sh`: refuses to save (exit 1) when the last mccomp line is not a delivery after the 240 s
    wait, and checks again after `hmp stop`.
  - `r3/apo_hold.sh`: waits for the first kernel timestamp after the load before it starts the hold timer, so
    hold.log records guest times and the hold ends on time; no MENU key when the VM is already gone.
  - `m14_run.sh` and `r3/runs3/run_w.sh`: verify.txt gets `header check ES: <ES> (plugin mcsim=<ES>)`; the header
    check fails (exit 1) when the two differ.
  - `r3/runs2/save.sh`: writes `run.txt` into the new clip folder (run folder, binary, plugin ES, header-check ES,
    queue line with options file and keys, md5, con.log line 1). `r3/save.sh` prints `md5 MISMATCH` on a mismatch.
  - `r3/runs3/check.sh`: PASS also needs SEGV/assert = 0, YAVG 512 or 128, and captureFps = the plugin `mcfps=`
    rate (not checked when the run has no `mcfps=`).
  - `avcc_check.py`: header comment only (a missing High extension fails profiles 100/110/122/144).
  - `r3/static/`: `bkid.py`, `bkdiff.py`, `imm.py` from the round-3 static pass (`../notes/m14c_static.md`).
  - Round-3 clip provenance (md5 -> run -> binary -> ES): `../notes/r3_clip_provenance.md`.
- Milestone 14d (round 4 runs, 2026-12-02/03, STATUS.md "Milestone 14d"). Copies in `r4/`; the originals are in
  `~/fx2-work/r4/`. Run them from `~/fx2-work`. Not copied: `bk_fw_apo_off.bin` (firmware/Backup.bin with byte
  0x6686e = 01; make it with one byte edit), run logs, cards.
  - `r4/fb4.sh <tag> <QEMU tree>`: r2/fb.sh with NOSINK=1 and MCCMD=0:1:3:4 fixed, plus options `BK=` (Backup
    image), `BTOFF=0` (image already has Bluetooth off), `ES=`, `MCFPS=`, `CFA=1` (CFexpress the snap_cfa.sh way, SD
    slot empty), `W1=`, `W2=`, `W3=`, `MAX=`. `r4/fb4b.sh` = fb4.sh plus `SETTLE=` and `BOOTPAT=` (e.g.
    `BOOTPAT=SDR104_Low SETTLE=15`: press C1 15 s after that console line; the NTSC full boot needed it).
    `r4/keyrun4.sh` = keyrun_ev.sh plus `CARDPRES`, `BOOTPAT`, `BOOTMAX`.
  - `r4/pass.sh <run dir> <es> <expected tree substring> [mcfps]`: the round-4 pass check (Milestone 14b check plus header-check ES = con.log `mcsim=`, YAVG,
    0 SEGV/assert, captureFps = `mcfps=`), one PASS/FAIL report. `r4/save.sh` = r3/save.sh with the r4 prefix.
  - `r4/runsA/queue*.sh`: the Runs A queues (queue2.sh repeats two lines of queue.sh; their DONE files made them skip).
  - `r4/runsB/`: `snap_rec2.sh` = r3/runs3/snap_menu_w.sh plus `REC2=1` (a second REC in the same session);
    `run_b.sh` = run_w.sh calling snap_rec2.sh; `passc.sh <run dir> <es> <tree> <mcfps> [hevc]` the pass check for clip C000$CLIP
    (default 1), AVC or HEVC; `savec.sh <run dir> <name> <pass file>` copies a passing clip and deletes the card copy once the md5 matches; `queue.sh`, `queue2.sh`.
  - `r4/runsC/`: `w.sh <lib> <off>...` prints the objdump off/word pair for an ltrace entry; `runs_open.py
    <cp.log>` lists appFw scheduler runs (ltrace +35a4084 / +35a40a8) that started and never ended; `fb.sh`,
    `fbpool.sh` = r2/fb.sh and r3/fbpool.sh with a settable `MAX`; `o_fhd_lt_c.txt`, `o_fhd_lt_c2.txt` the FHD
    119.88p writer-loop ltrace lists; `imm.py`, `imm2.py`, `encl.py` constant scan and enclosing-function lookup;
    `queue.sh`, `queue2.sh`.
  - Round-4 check tools: `c4_test.sh`, `c5_test.sh`, `c6_test.sh` (tests of the script fixes on saved logs),
    `es_regen.sh` (regenerate and md5 the ES files), `provenance.py` (writes `../notes/r3_clip_provenance.md`),
    `strip_highext.py` (removes the avcC High extension from an MP4 copy, to test avcc_check.py).
  - Round 4 closeout (2026-12-03, STATUS.md "Round 4 closeout"): `r4/runsC/queue2.sh` now logs the save's own exit
    code (`rc=$?` right after the save); `avcc_check.py` stops with FAIL (exit 1) on an ES with fewer than 2 NALs.
    New plugin option `mcaudfree=1` in `../plugins/cp_responder.c` (default off, needs `mcsim=`): while only the
    `mcahead` video cap blocks, audio entries keep coming, paced by host time. Diagnosis only (it can fill the audio
    ring). It did not move the FHD 119.88p stop. `plugins/build/` was not rebuilt: the dylib in `~/fx2-work`
    (md5 9e70188a...) was built by hand into `~/fx2-work/r4/close/`; the previous one is
    `~/fx2-work/r4/close/libcp_responder_r4.dylib` (md5 43267ed6...).
- `notes/`: two analysis notes (DMM error code, 0x2040 payload). The Milestone 14b static note is
  `../notes/m14_static_followups.md`; the round 3 one is `../notes/m14c_static.md`.

Work folder: run the scripts from `~/fx2-work` (permanent since 2026-12-02; an older temporary folder was wiped by a reboot). `SP` = the folder of the script;
`R` = the repo checkout: `$FX2_REPO`, or the repo the script sits in when run in place (set `FX2_REPO` when running a copy from `~/fx2-work`). Option files (`*_opts.txt`, `*_extra*.txt`, `o_*.txt`) write paths as `$HOME/...`; the run scripts expand it. They expect next to them: `libcp_responder_cur.dylib`
(copy of `plugins/build/libcp_responder.dylib`; rm then cp, never overwrite in place), `card-mbr.img`, `snaps/`.
Not copied (regenerable or firmware-derived): snapshots, run logs, card images, symbol/disassembly dumps.
