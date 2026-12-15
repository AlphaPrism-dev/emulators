# Milestone 14c static pass (2026-12-02)

Static work only. No emulator was started, nothing was committed, and nothing in `firmware/` or in the clip
folders was changed.

**Sources.** `lib/libmpr.so`, `lib/appFw.so` and `kmod/upm.ko` under
`firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/`. Also the existing
disassembly `~/fx2-work/dis/libmpr.dis`, Ghidra through the `rea` tools, `plugins/cp_responder.c`, the Backup images
in `~/fx2-work/snaps/*/backup.bin` and `~/fx2-work/r2c/bk_dci24*.bin`, and the run logs in `~/fx2-work/<run>/`.

**Addresses.**
- For `.so` files: the ELF virtual address as `llvm-objdump` prints it. This is also the file offset.
- Ghidra/rea numbers are 0x100000 higher. Ghidra 0x21dda0 = objdump 0x11dda0.
- For `.ko` files: the `.text` offset.
- The `ltrace=` words below are the 32-bit instruction words read from the files. The plugin uses them to check the
  patch.

**Helper scripts.** These were written for this pass. Copies are in the repo at
`emulators/qemu-fx2/harness/r3/static/` (the local work-folder copies can vanish):
- `bkid.py`: rebuilds appFw's Backup id-to-name table (6511 names).
- `bkdiff.py`: names the differences between two Backup images record by record.
- `imm.py`: scans for `mov`+`movk` 32-bit constants.

## Summary

| # | Question | Finding | Confidence |
|---|---|---|---|
| 1 | FHD 119.88p stops at encoder ~1916 with 1878 frames written | The stop is an `EncStop` that libmpr sends itself. Only 5 call sites in libmpr can send it, all through `EnqueueExecEncStop`. Their conditions are traced below. The trigger depends on the frame count (sp2's 4K ES and lt30's FHD ES both stop at 1878 frames). So it is not a byte limit and not the 2 GiB / 4 GiB file limit. Which of the 5 fires: **[not traced]** when this note was written. One run with 5 `ltrace` points settles it (recipe below). [Settled by STATUS Milestone 14c Runs 3: only 0xd8bcc (RecError) fires.] [Cause found in STATUS 14d Runs C 1: the writer's 10 s audio wait times out at the plugin's `mcahead=40` cap; inference.] [Round 4 closeout, 2026-12-03: disproved. With the new plugin option `mcaudfree=1` audio kept coming (about 697 entries pending at the end), yet the writer still stopped after 1878 frames, now with error 0xb. See STATUS 14d "Round 4 closeout". Cause open.] | High for the code paths. Which one fires: settled by Run 3. |
| 2 | How the shooting mode (still/movie) is chosen at boot | It follows the Still/Movie/S&Q **switch**, which reaches appFw as input key `0x71c9` (MODE_MAIN). It is not a free Backup choice. The Backup copy `SHOOT_MODE_SWITCH_POSITION` (id 0x2cf1167, **file offset 0xa60d2**, 0/1/2 = still/movie/S&Q) is the last known position. `bk_dci24.bin` already has 1 (movie) there. Its boot still stopped at `dlg_set132_001` ("shooting mode changed while the power was OFF") [inference: no switch position matching movie was reported at boot]. A Backup edit alone cannot fix this. The emulator must also report the switch as movie at boot. | Medium |
| 3 | APO-disable flag 0x920000 | Backup id 0x920000 = **file offset 0x6686e, 1 byte**. upm.ko reads it once at init into upm+0x50. When it is non-zero, `k_upm_mss_apo_cb` drops the APO timer's fire message (id 2), so the UPM "factor 8" power-off request is never sent. To set it: write 01 at 0x6686e in the Backup image used for the **boot**, then save a new snapshot. A snapshot that is already saved keeps the old upm+0x50. | High |
| 4 | Why sinkpass hurts full boots but helps snapshot loads | See the item 4 section. sinkpass frees **only** the one-way messages from static queue 0x8280074d to 0x9281074e, in full boots and in snapshot loads alike. av-cam's requests to 0x9281074e (sources 0x828061c9..d7) are answered, not freed, in both cases. All 3 full boots with sinkpass failed and all 3 without it reached REC (fail1 also lacked INJ2, so 2 comparable failures at the time of this note; STATUS Milestone 14c counts 3 of 3 comparable after r3_fb_sp). The queue that fills in the early oom was not captured: uipc_stat_kernel.txt was never read, and the klog dumps were taken before the oom. **[not traced]** [Round 3 Run 1 read uipc_stat_kernel.txt for r3_fb_sp: oom on qid 0x910042, fblock free=0; owner still not traced.] [Round 4 (STATUS 14d Runs C 4): the heading and "all 3 failed" are out of date. r4c_fb_sink, with sinkpass, had no oom. With sinkpass 3 of 5 boots hit the oom, without 7 of 21 (lower bounds). Queue 0x3E0 holds 7355 of about 7680 messages in both dumps. sinkpass is not needed for the oom.] | Low (cause). n = 2 comparable vs 3 for the correlation at the time of this note. |
| 5 | TC/UB display type | Backup id **0x2cf047d `BKID_APP_SETTING_TC_UB_DISP_SETTING`, file offset 0x95ed8, 1 byte**: 0 = Counter, 1 = TC, 2 = U-Bit. It is 01 in f2, f3, c2 and n1. Type 3 (hidden) is not a value of this setting: it is the view's "TC/UB not displayed" state. The menu key path was not derived statically [not traced]; STATUS Milestone 14c Runs 3 found it on screen. Recipe: edit the Backup byte and save a snapshot. | High (location). Menu path: found by Run 3. |

## 1. FHD 119.88p stops by itself after ~16 s

### What the logs give
- **r2b_lt30** (FHD ES `esfhd/mcsim_fhd.bin`, thread=multi):
  - `mcsim cmd 3` at cp.log line 3633, then "encoder stop after 1916 frames";
  - the last progress line before it (frame 1900) shows the write index 819 and the read index 780;
  - MEDIAPRO dur and the packets are 1878.
- **sp2** (4K ES `mcsim_es.bin`): "encoder stop after 1920", and **also 1878 frames**. Its MP4 is 67,193,335 bytes,
  the same size as lt30's.
- The writer stops at the same frame count while the video sizes per frame differ by ~1.5 KB. So the limit is not
  bytes. Each frame holds about 31.8 KB: meta 29,696 + audio 1,601.6 + video. This was measured on the 1169-frame
  speed clip `2026-12-02-m14-speed-ntsc-fhd-11988p-100m-420`.
- The card is 32 GiB (`snaps/*/card.raw` = 34,359,738,368 bytes). So "card full" is not the cause either
  [inference].
- The cmd 3 lands ~38-42 frames after the last written frame. That gap is the plugin's `mcahead=40`. So the writer
  stopped consuming at 1878, then libmpr stopped the encoder.

### The EncStop call sites in libmpr
`mpr::EnqueueExecEncStop` (0xd81b4, through PLT 0x7b2d0) is called from exactly 5 places:

| Call site | Function | Why it stops | ltrace word |
|---|---|---|---|
| 0xd845c | `RecvWriterEvtReachRecordableTime` (0xd8340) | The writer reported event 0x40000005 | `97fe8b9d` |
| 0xd85d0 | `NotifyMovieEncError` (0xd84a8) | Codec error; called from `CallbackPointForCodec` 0xdc5ac | `97fe8b40` |
| 0xd8bcc | `NotifyMovieRecError` (0xd89d0) | Recording error | `97fe89c1` |
| 0xda04c | `RecStop` (0xd9d00) | User stop (the REC key) | `97fe84a1` |
| 0xda7b0 | `NotifyMovieRecMediaFull` (0xda394) | Called from 0x12b894 when the remaining recordable time computed per slot is 0 | `97fe82c8` |

`Codec::SetUserInfoByForceEncStop` (0x27e410) is only bookkeeping inside `Codec::EncStop`/`EncStop2`. It is not a
separate trigger.

### The writer's own stop events (XavcsMovieWriter::FillStreamBuffer, 0x11dda0)
The writer reports to libmpr through a callback pointer at writer+0x38: `blr x6` with w1 = event. libmpr's
`CallbackPointForMovieWriter` (0xdbff8) dispatches these events:
- 0x40000001 → `RecvWriterEvtStopCmp`;
- 0x40000003 → `RecvWriterEvtNeedDivideCmp` (0xda7b8);
- 0x40000005 → `RecvWriterEvtReachRecordableTime` (0xd8340).

1. **0x40000005, "reach recordable time"** (fires at 0x120a4c):
   ```
   1209b4  ucvtf s1, w0              ; w0 = Codec::GetEncStatusVideoFrameCounter() (status block +0, = plugin enc.frame)
   1209b8  ldrh  w2, [x27,#0x24]     ; N = u16 writer+0x24
   1209c4  umaddl x0, w0(=60), w2, x1(=-60)   ; limit = 60*N - 60 seconds
   1209c8  fdiv  s1, s1, s8          ; s8 = frame rate from ConvertFrameRateToNumerAndDenom([writer+0x55c]) (0x11ea10)
   1209d0  fcmpe s1, s0 ; b.lt skip  ; fire when frames / fps >= 60*N - 60
   ```
   - Guards: it fires once (`[sp+0x108]`), and only when writer+0x444 == 0.
   - N is set in the writer init (0x11a6d8) from the init block +0x18. That block comes from
     `mpr::IntegRecordMovieInit(u32, u32 const*, u32, u16)` (0xd77fc), whose 4th argument is N.
   - At 119.88 fps, firing at ~16 s would need 60*N - 60 ≈ 16, which no whole N gives. So this path fits only if s8
     or N is not what it seems [inference: unlikely trigger].
   - The libmpr handler calls `KkaDataMgr::SetWriteUnitInfo`'s helpers 0xfdc5c / 0xfe024 per slot, then
     `EnqueueExecEncStop`.
2. **0x40000003, "need divide"** (fires at 0x121cc0):
   ```
   120a74  ldr  w0, [x27,#0x908]     ; limit in units of 1,000,000 bytes (0xf4240); -1 = off
   120a88  ldr  x2, [sp,#0x160]      ; bytes accumulated (0x120984 adds each pass's size)
   120a98  udiv x1, x2, #1000000
   120a9c  cmp  x0, x1 ; b.ls divide ; 120aa8 cmp x0-x1, #0x13 ; b.ls divide   ; divide when <= 19 MB are left
   121c30  bl   0x11aa20 ; returns 1 if the video ES room (writer+0x468 minus pending sizes) < needed -> no divide
   ```
   - The handler (0xda7b8) closes the clip (`EnqueueExecEncClose`, `EnqueueExecEventMovieWriteFinished`) and opens
     the next one (record counter, `GetFilePathAndClipUmid`, `EnqueueExecEventMovieRecMediaChanged`).
   - It does **not** call EncStop. A divide would show as cmd 4 + EncOpen, not as cmd 3. So this path does not
     explain the logs. It is also byte-based, and the stop is not [inference].
3. **0x40000001, "stop complete"**: the normal end, after the type 7 entry.

### `KkaDataMgr::SetWriteUnitInfo` and the 64 MiB unit
- The unit size is writer+0x90c = 0x4000000 (STATUS, check at 0x11f210).
- At 0x11f204..0x11f2a8 the writer loops while the bytes it holds are >= one unit. Each time it calls 0x117834 (unit
  write) and takes 0x4000000 off the count.
- The 1878-frame file still has a single 64 MiB `mdat` (0x4000010 bytes, as in every clip) plus the moov. So the
  writer had not crossed into unit 2 at 1878 frames: 59.8 MB < 67.1 MB.
- So "the second unit never starts" is **not** what happens.

### Can the plugin lift it? Does the real camera hit it?
- Not decided until the firing site is known.
- If it is `NotifyMovieRecMediaFull` (remaining time 0 from `MovieRemain` / `Fsys_GetDriveInfo`), the cause is
  emulated Fsys/card state, and a plugin or card-model fix would be legitimate. The real camera records FHD 119.88p
  far longer than 16 s [assumption, product behaviour].
- If it is `ReachRecordableTime`, the value to look at is N (writer+0x24). It comes from appFw through
  `IntegRecordMovieInit`, not from the plugin.
- No reply value or buffer size the plugin reports was found that feeds a frame-count limit of 1878.

### Run recipe (one run, ~3 min, same as r2b_lt30 plus ltrace)
`ltrace=` given twice replaces the first list, so the new points go into a copy of the opts file:
```
cd ~/fx2-work
sed 's/,ltrace=\([^,]*\)/,ltrace=\1:d845c\/97fe8b9d:d85d0\/97fe8b40:d8bcc\/97fe89c1:da04c\/97fe84a1:da7b0\/97fe82c8:12b88c\/35000060:1209c8\/1e281821/' modes/o_fhd420_l51.txt > r3/o_fhd420_l51_lt.txt
DT=1 ACCEL="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on" DBGOPT="" SETTLE=3 W2=30 W3=120 MAX=600 \
  ./r2b/runb.sh r3_lt30x n1 "MLLUUUUURRE.DE.DE.E.E." r3/o_fhd420_l51_lt.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
grep -a "ltrace +d845c\|ltrace +d85d0\|ltrace +d8bcc\|ltrace +da04c\|ltrace +da7b0" r3_lt30x/cp.log
grep -a "ltrace +12b88c" r3_lt30x/cp.log | tail -3   # x0 = remaining recordable time just before the MediaFull test
grep -a "ltrace +1209c8" r3_lt30x/cp.log | tail -3   # before the fdiv: x0 = 60*N-60 (the limit), x2 = N
```
- Expected: exactly one EncStop site fires just before `mcsim cmd 3`. That site names the trigger.
- If 0x12b88c shows x0 = 0 → media full.
- If 0xd845c fires, the 0x1209c8 lines give the limit and N.
- The clip itself will fail the check, as lt30 did. Do not save it as a clip folder.
- [Settled by STATUS Milestone 14c Runs 3 (r3u_lt30x): only 0xd8bcc (RecError) fires; 0x12b88c x0 = 0x766, so not
  media full; 0x1209c8 N = 0x30c, so not the recordable-time limit.]
- [Cause found in STATUS Milestone 14d Runs C 1: the writer's 10 s audio wait times out because the plugin's
  `mcahead=40` cap also stops audio [inference: a real audio encoder is not held back].]
- [Round 4 closeout, 2026-12-03: that cause is disproved. Runs r4z_fh120_af and r4z_fh120_afb used the new plugin
  option `mcaudfree=1`, so audio entries kept coming while the video cap blocked. The writer still stopped after
  1878 frames (same MP4 md5 192802036a1abba5...). It still sat in the "audio not accumulated" branch (`11f51c x0=0`)
  with audio plentiful, and the error was now 0xb (`fdd54 x1=b`) after about 5 s. What the check at
  0x11f510-0x11f524 tests is [not traced]. See STATUS 14d "Round 4 closeout".]

## 2. Shooting mode at boot (24.00p / S-I DCI 4K)

### Code
- **Event source.** STATUS Milestone 11: input key `0x71c9` (index 0x1c5) becomes `EVENT_INPUT_OTHER_MODE_MAIN`
  (0x2240002). The status word goes in the event's +0x14.
- **Mapping.** `controller_api::convert_dial_position_from_main_mode_status` (appFw 0x1bc93a8, assert string
  0x3ae2168): 1 → 0 (still), 2 → 1 (movie), 3 → 2 (S&Q). Any other value asserts (controller line 0x1c3f).
  - Callers: 0x1de2518 and 0x1de2cac (MODE_MAIN event handlers) and 0x23a7bfc.
  - Each compares the new position with the model's current one (getter 0x2c14ce4).
- **`get_exposure_status`** (0x1e1c028, MODE_MAIN branch 0x1e1c220..0x1e1c2bc): value 1 → position 0, 2 → 1,
  3 → 2. **Value 0 leaves the position unchanged.**
- **Backup copy.** Getter 0x394bf2c: `Backup_read(0x2cf1167, buf, 4)` through 0x1990c70. Name from appFw's id table:
  `BKID_APP_SHOOT_MODE_SWITCH_POSITION`.
- Related strings (all appFw):
  - `model::model_api::detail::is_cross_24_00p_by_mode_dial_operation(shoot_mode_switch_position_t, shoot_mode_dial_position_t)`
    (0x4901c90): the 24.00p check depends on the switch position;
  - `dlg_set132_001_controller` (0x3f89fe8);
  - `dlg_set113_002_controller` (0x3f89f68).

### Backup records that change with the reboot dialog
Diff of `r2c/bk_dci24.bin` (written just before the DCI reboot) and `r2c/bk_dci24_after_ok.bin` (written after OK on
`dlg_set132_001`). Names come from appFw's table:

| Id | File offset | Name | bk_dci24 | after OK |
|---|---|---|---|---|
| 0x2cf1167 | 0xa60d2 | SHOOT_MODE_SWITCH_POSITION | 01 (movie) | 00 (still) |
| 0x2cf125b | 0xa6672 | EXTERN_SETTINGSAVE_SHOOTING_MODE | 01 | 00 |
| 0x2cf11c8 | 0xa62d6 | EXTERN_EXPOSURE_MODE | 0x1b | 0x04 |
| 0x2cf1043 | 0xa44b0 | SHOOT_MODE_WITH_DIAL_GUIDE | 05 | 04 |
| 0x2cf124f | 0xa6558 | EXTERN_DCI_4K_REC_FRAME_RATE | 07 | 08 |
| 0x2cf0050 | 0x91e02 | START_POWER_SAVING | 04 | 00 |

Other rows (counters, AF heights, contents-info times, 0x2f90017) are not related to the mode. f3's backup.bin also
has 0x2cf1167 = 01 (it was saved in movie mode).

### Reading
- The camera keeps the last switch position in Backup. At boot it compares that with the position the switch
  reports.
- In bk_dci24 the stored position is movie, but the boot raised "changed while the power is OFF". After OK it
  rewrote the stored position to still.
- So the boot saw a switch position different from movie [inference]. The emulator's input.ko has no `0x71c9` line
  (STATUS Milestone 11). [Corrected in round 4: this note first said the only movie switch report comes from
  `keymap=66>71c9=2` on a C1 press. That was wrong.] The plugin already has `keymap=66>71c9@2` (Milestone 12), which
  rewrites every message of that key, the boot-time report included; `=2` rewrites presses only.
- Where the boot reads the switch, and the code path that opens `dlg_set132_001`: **[not traced]**. The only code
  reference to the string `dlg_set132_001` is at 0x2a8d488, a screen-id table.
- Conclusion: a Backup image alone cannot boot into movie mode in 24.00p. The emulator must also report the switch as
  movie (MODE_MAIN value 2) during boot, and that must agree with 0xa60d2 = 01.

### Run recipe
- No plugin change is needed: use `keymap=70f8>1ab:66>71c9@2:718c>1f0` in PA2 (STATUS Milestone 14c Run 3,
  snapshot d2). [This note first said a plugin change was needed; that was wrong, see above.]
  - Milestone 11 tried a boot-time switch report once, in 2 boots, and both ended in "System Error" at ~105 s.
  - That was before the Bluetooth cause of the random System Error was found (STATUS 2026-12-01, `BACKUP_BT=off`).
    So the old result does not rule the idea out [inference].
- Then boot from `r2c/bk_dci24_psoff.bin` with `BACKUP_BT=off`, the same way ns1 was built:
  `FX2_QEMU_DIR=~/sony-fx2-qemu-cfx BACKUP_SRC=$HOME/fx2-work/r2c/bk_dci24_psoff.bin ./snap_shut_bk.sh save d2`.
  Before round 4, BACKUP_SRC had to be absolute: the scripts cd first, and with a relative path the copy failed and
  the boot ran with no Backup (`~/fx2-work/r3/save_n2_fail1.out`).
  [Round 4, 2026-12-03: this was true before round 4. Fix C1 makes the save scripts resolve BACKUP_SRC with `realpath` and stop when the file is missing (`~/fx2-work/r4/c1_test.log`; tested on logs only, not yet in a real save).]
- Pass if:
  - the boot shows neither `dlg_set132_001` nor `dlg_set113_002`;
  - the shooting screen is the movie screen at 24.00p;
  - Backup 0xa60d2 stays 01 in a BKDUMP.
- [Round 4, 2026-12-03: on snapshot d2, REC enqueues sequence 0x41 but it never starts. Scheduler run 0xf6 is still
  open from the save (`runs_open.py` on `snaps/d2/cp.log`). 0x41 waits behind 0xf6 [inference]. See STATUS
  Milestone 14d Runs C 3.]

## 3. APO-disable flag 0x920000

```
upm.ko k_upm_Backup_read_mss 0x640:
 644  mov w0,#0x920000 ; 654 add x1,x19,#0x50 ; 658 bl Backup_read     ; upm+0x50 = Backup 0x920000
 65c  tbnz w0,#31,0x688 ; 688 mov w0,#1 ; str w0,[x19,#0x50]          ; a failed read also disables APO
 660  Backup_read(0x92002d, upm+0x54); a failed read sets upm+0x54 = 0
k_upm_mss_apo_cb 0x6b0:
 6b4..6bc  only the MSS fire message 0x920205
 6c8..6d4  only request id & 0xfff == 2 (the APO timer)
 6dc  ldr w2,[x1,#0x50] ; 6e0 cbnz w2, return                          ; flag set -> no APO action
 (id == 2: sends {0x920141, 8, 0x1a, 0x80920021} to 0x80920021 = UPM factor 8, power off)
run-time update, MSS handler 0x20ec..0x2100:
 message 0x920114 with word1 == 0x920000 -> upm+0x50 = word2
```
- **What it does.** It blocks only the APO power-off notify. The MSS timer still runs and is still reloaded by
  0x920204 (m14_static_followups). Other MSS requests are not affected [inference].
- **appFw sender of 0x920114.** Around 0x393f188 (near `power_save_reload` 0x393f2a0). It sends
  {0x920114, w19, w20, 0} to upm queue 0x80920572. Which caller passes word1 = 0x920000: [not traced].
- **Location.** Backup id 0x920000 = file offset **0x6686e**, 1 byte (`bk.py`). It is 00 in f3 and in
  bk_dci24_psoff.bin. id 0x92002d = 0x66a24 (01 in f3).
- **How to set it.**
  1. `cp snaps/f2/backup.bin r3/bk_apo_off.bin; printf '\x01' | dd of=r3/bk_apo_off.bin bs=1 seek=$((0x6686e)) conv=notrunc`
  2. Boot from it and save a snapshot:
     `FX2_QEMU_DIR=~/sony-fx2-qemu-cfx BACKUP_SRC=$HOME/fx2-work/r3/bk_apo_off.bin ./snap_shut_bk.sh save a1`
     (Before round 4, BACKUP_SRC had to be absolute: the scripts cd first; a relative path made the boot run with no
     Backup, `~/fx2-work/r3/save_n2_fail1.out`.
     [Round 4, 2026-12-03: this was true before round 4. Fix C1 makes the save scripts resolve BACKUP_SRC with `realpath` and stop when the file is missing (`~/fx2-work/r4/c1_test.log`; tested on logs only, not yet in a real save).])
  3. Check: leave Power Save Start Time at 1 Min (byte 0x91e02 = 04, as in f2) and hold the camera idle for over
     300 s with `NOREC=1 HOLD=1`. Pass: no `scr0039_shutdown`.
     [Round 4, 2026-12-03: done. Snapshot a1 held idle 533 s (r3_a1_hold) and 600.7 s (r4_a1_hold) of guest time
     with no shutdown. Full boot r4_fb_apo held idle 428 s with no shutdown; its control r4_fb_apoctl shut down.
     n=1 each for the full boots.]
- Loading an existing snapshot with a patched backup.bin does not work: upm+0x50 lives in the snapshot's RAM. The
  0x920114 message route needs the sender found first.

## 4. sinkpass=9281074e on full boots vs snapshot loads

### What the plugin does (cp_responder.c)
- The send hook runs these rules in this order: cpwidget, inject arming, noreply/noreplyw drops, the **mccomp carrier
  delivery**, inject, then the sink/answer logic.
- `sinkpass` is the last branch. A message that would be "passed to the transport" is freed with
  `osal_free_msg(dst)` instead (lines 1408-1416).
- So a carrier or inject trigger message to 0x9281074e is used before sinkpass can free it.
- Only one-way messages reach that branch: no reply-queue source, or a filtered one.

### What it frees (counts from cp.log)
- **r2_fb_sd (no sinkpass, passed).** Messages to 0x9281074e:
  - av-cam requests from 0x828061ca 1105×, 0x828061cd 71×, 0x828061d6 56× and others: all **acked**;
  - "passed dst=9281074e x1262": all from **0x8280074d**.
- **r2_f3 / r2_long (sinkpass, snapshot).** av-cam requests acked (0x828061cc 1033× / 6461×). 0x8280074d freed:
  "passed to transport" 23 / 35 in all, with no 0x9281074e entry.
- **r2_fb_sd_fail2 (sinkpass, full boot).** First free at cp.log line 1351, the same point where r2_fb_sd logged its
  first pass (line 1300). The run never reached av-cam's steady traffic: only 2 acks to 0x9281074e, then the oom at
  231 s.
- So sinkpass frees the same kind of message in both cases. Only the 0x8280074d one-way messages are freed, never
  av-cam's requests.

### The boot comparison
Full boots: inject trigger, sinkpass, mccomp list, result:

| Run | First inject trigger | sinkpass | mccomp 3rd list | Result |
|---|---|---|---|---|
| r2_fb_sd_fail1 | 0x90280964 | on | @1:3 | still mode, APO shutdown 176.9 s (also no INJ2) |
| r2_fb_sd_fail2 | 0x90280964 | on | @1:3 | C1 no effect, oom 231 s |
| r2_fb_cfx_fail1 | 0x90280964 | on | @1:3 | movie mode, REC ignored, oom 334 s |
| r2_fb_cfx_t2 | 0x902808ad | off | @1:3 | REC ran (117 frames), no cmd 4 |
| r2_fb_cfx_t3 | 0x90280964 | off | @0:1:3:4 | clip |
| r2_fb_sd | 0x902808ad | off | @0:1:3:4 | clip |

- 3 of 3 boots with sinkpass failed. 3 of 3 without it reached REC. (fail1 also lacked INJ2, so 2 comparable
  failures at the time of this note. STATUS Milestone 14c: 3 of 3 comparable after r3_fb_sp.)
  [Round 4, 2026-12-03: no longer true. Over all full-boot run folders, 3 of 5 boots with sinkpass hit the oom and
  7 of 21 without it (lower bounds; STATUS Milestone 14d Runs C 4). sinkpass is not needed for the oom.]
- t2 rules out "@1:3 alone stops REC". t3 rules out "0x90280964 first stops REC".
- The early "extra" `912503d0` request (`payload 00000004 0000007f`, the Bluetooth divergence marker) occurs in
  fail1, fail2 and t3. So it does not separate the groups.
- Untested so far: sinkpass together with `@0:1:3:4`. [Tested in STATUS Milestone 14c Run 1 (r3_fb_sp, W3=200):
  oom at guest 222.3 s, REC never started.] [Round 4, 2026-12-03: r4c_fb_sink (sinkpass, `@0:1:3:4`, W3=200) had
  no oom to guest 367 s (the boot then ended in Auto Power Off, `scr0039_shutdown`) and wrote 90 frames. n=1.] [Round 4 closeout: it passed the round-4 pass check and is saved as
  `2026-12-02-r4-fb-cfx-sinkpass-mccomp0134-w3-200` (md5 99800a34...).]

### What fills the pool
**[not traced]**
- [Round 4, 2026-12-03: in both oom dumps (r3_fb_sp `uipc_stat_kernel.txt`, r4c_fb_nosink
  `uipc_stat_kernel_full.txt`) queue id 0x3E0 holds 7355 messages, of 7681 and 7679 in all. 0x3E0 matches qid
  0x5503e0 [inference]. Its receiver is [not traced]. See STATUS Milestone 14d Runs C 4.]
- The klog dumps of the failed boots were taken at ~60-73 s and hold only the usual `free_dynamic_msgq_id` errors,
  which also appear in r2_fb_sd.
- The console has only "uipc_stat_kernel.txt Created". That file was not read.
- One hypothesis, not proven: in a full boot, freeing 0x8280074d's messages against 0x9281074e's pool while that
  queue object is not set up yet mis-counts osal's "normal vblock" pool. In a snapshot the queue already exists.
  Freed this way the pool stays flat (r2_long: 0x78400 ± 0x180 for 1000 s).

### Run recipe
A full boot with sinkpass and the passing mccomp list. That makes it a 1-factor test against r2_fb_sd. Add a pool log
like `r2/long.sh`:
```
cd ~/fx2-work
MCCMD=0:1:3:4 W3=200 r2/fb.sh r3_fb_sink $HOME/sony-fx2-qemu-11.1.3 &   # fb.sh keeps sinkpass when NOSINK is unset
# in a second loop, every 30 s once qmp.sock exists:
#   python3 qmpc.py r3_fb_sink/qmp.sock "x /2wx 0xffffff80005d7730"   (+0x30 free bytes, +0x34 low-water)
```
- The pool address is the one long.sh uses for snapshots. It is a static kernel address, so it should hold for a
  full boot too [assumption].
- Compare the free-byte curve with r2_fb_sd (no sinkpass).
- If it falls fast, also run with `sinkpass` limited to messages after the shooting screen. That needs a plugin
  change: arm sinkpass on the first `mcsim EncOpen`.
- If the new boot passes, the earlier failures came from the @1:3 + sinkpass combination, not from sinkpass alone.
- [Result, STATUS Milestone 14c Run 1: r3_fb_sp failed (oom); the pool at 0xffffff80005d7720 stayed flat, so the
  "normal vblock" pool did not run out, so the "arm sinkpass on the first EncOpen" branch above does not apply.]

## 5. TC/UB display type

- **Setting.** `BKID_APP_SETTING_TC_UB_DISP_SETTING` = Backup id **0x2cf047d**, file offset **0x95ed8**, 1 byte.
  - The values follow appFw's enum strings `VAL_setting_tc_ub_disp_setting_TC_UB_DISP_SETTING_COUNTER`, `_TC`,
    `_U_BIT`, `PRM_ALL`: 0 = Counter, 1 = TC, 2 = U-Bit.
  - f2, f3, c2 and n1 all have 01. That matches ct1's logged type 1.
  - Code that uses the id (`mov`/`movk` 0x2cf047d): appFw 0x329db2c, 0x3310280, 0x33292c8, 0x333f378, 0x3353278,
    0x3368bf4, 0x337c028, 0x33a89d4, 0x33b9d14.
  - The model sequence is `model::sequence_set_tc_ub_display_setting::run` (strings
    `sequence/sequence_set_tc_ub_display_setting.cpp`, log "TCUB sequence_set_tc_ub_display_setting ...").
- **Block type** (m14_static_followups): type = setting value 0/1/2. Type 3 is sent when view byte +0x2a4 == 0
  ("is_display_tc_ub" off). The custom-key function `FUNC_toggle_set_tc_ub_disp_seq`
  (`EVENT_FUNC_CUSTOM_TC_UB_DISP_SWITCH_ON/OFF`) also switches the display.
- **Menu path.** **[not traced]**: the menu tree is not in a form this pass could read. STATUS's
  "Setup > TC/UB > TC/UB Disp. Setting" is an [assumption]. Sony's FX menus often place it under Shooting > TC/UB
  [assumption, from other bodies]. [Found in STATUS Milestone 14c Runs 3: MENU > Setup > 8 Display Option > TC/UB
  Disp. Setting.]

### Run recipe (no menu needed)
```
cd ~/fx2-work
for v in 0 2; do cp snaps/f3/backup.bin r3/bk_tcub$v.bin
  printf "\\x0$v" | dd of=r3/bk_tcub$v.bin bs=1 seek=$((0x95ed8)) conv=notrunc
  FX2_QEMU_DIR=~/sony-fx2-qemu-cfx BACKUP_SRC=$HOME/fx2-work/r3/bk_tcub$v.bin ./snap_shut_bk.sh save tcub$v; done
```
- Before round 4, BACKUP_SRC had to be absolute: the scripts cd first; a relative path made the boot run with no
  Backup (`~/fx2-work/r3/save_n2_fail1.out`).
  [Round 4, 2026-12-03: this was true before round 4. Fix C1 makes the save scripts resolve BACKUP_SRC with `realpath` and stop when the file is missing (`~/fx2-work/r4/c1_test.log`; tested on logs only, not yet in a real save).] [Round 3 did not use this recipe: it set the type in the menu instead.]
- The f3 image was written by the camera itself. Only one byte changes.
- Then run m14/run.sh on `tcub0` / `tcub2`, with cpwidget on.
- Pass: the cp.log block type 0 (Counter) or 2 (U-Bit), and the cpwidget plane shows that type.
- For type 3: assign the TC/UB display switch to a custom key, or find the menu page with a step-by-step menu run
  (screenshot per key). Not derivable here.
