# Milestone 14 static follow-ups (2026-12-02)

Static work only: no emulator was started. Sources: the firmware files under
`firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/` (`lib/libmpr.so`,
`lib/appFw.so`, `lib/libObj.so`, `kmod/upm.ko`, `kmod/mmc_drv.ko`), the Backup images in `~/fx2-work/snaps/*/backup.bin`
and `~/fx2-work/bk_ntsc_*.bin`, and the run logs in `~/fx2-work/<run>/`. Nothing in `firmware/` or in existing artifact
folders was changed.

**Addresses.** For `.so` files, addresses are ELF virtual addresses as `llvm-objdump` prints them. Ghidra (and the
`rea` tools) load these libraries at +0x100000, so Ghidra 0x30d8c0 = objdump 0x20d8c0. Earlier STATUS entries that say
"appFw Ghidra 0x..." or "appFw.so 0x1c51970" use the Ghidra numbers: STATUS 0x1c51970 = objdump 0x1b51970. For `.ko`
files, addresses are `.text` offsets. Helper scripts (adrp/add xref scan, BL scan, imm32 scan, Backup id-to-name map) were
kept in a local work folder. They are not part of the repo.

## Summary

| Item | Result | Evidence | Still open? |
|---|---|---|---|
| avcC constraint byte in libmpr | **From the mode, not the SPS.** `libXavcMp4::CnvRecAttrToAvcProfCompati(RecAttribute&)` computes it: 0x10 when RecAttribute+0x34 == 1, 0x40 for heights 360/480/270, otherwise 0 | libmpr 0x220a24 (avcC config builder). The serializer 0x20d8c0 only copies struct bytes | No. That +0x34 is the intra flag is an [assumption] (S-I clips give 0x10) |
| Payload of 0x8280074d | Partly resolved. 0x8280074d is a static sender id used by two senders: appFw 0x1ac89d4 ("send OK/NG" helper: caller's payload, dst 0x9088076b) and libObj grm `UIPCMessage<MpOsdTransConfirmCpWidgetInfo, 0x8288076c, 0x8280074d>` (12-byte body, u16 0x1002, u32 0x1003 or 0x1005 at +8) | libObj 0xf7504, 0xf781c; appFw 0x1ac89d4 | Which of the two sends the leaked messages to 0x9281074e [not traced]. The plugin does not log the payload of passed messages |
| TC regen value across clips | appFw sends `sys_set_timecode_regen_tc` once per slot. The value comes from a 4-entry table matched by media id (+0x18 slot 1, +0x88 slot 2). Mode word +0x168: 0 = send zeros, 1 = per-slot match, 2 = same value for both | appFw 0x381c700 loop, 0x381be74 table scan, call 0x385e00c | The table's source and the names of the mode values [not traced]. 0:0:0:0 in the emulator means mode 0 or no matching media entry [inference] |
| 2-frame HEVC edit-list offset | Not resolved. Found only the `elst` serializer: a list of {u64 segment_duration, u64 media_time, i16 rate, i16 0}, version 1 or 0 | libmpr 0x1f7568 (elst), 0x1f7244 (entries), 0x1f7630 / 0x1f77a0 (edts) | Yes: the code that fills media_time is [not traced] |
| Why HS 4K is held at 50p in PAL | Not resolved. Backup `MOVIE_REC_FRAME_RATE_XAVC_HS_4K` is 1 in PAL and 0 in NTSC. NTSC HS 4K also offers no 29.97p, so the gap matches in both regions: a firmware rate-table property, not the emulated state [inference] | Backup diff f2 vs n1 | Yes: the rate list and the `dlt04` condition [not traced] |
| Senders of 0x920204 that reload the APO timer | **Every one of them.** In MSS state 2, message 0x920204 calls `k_mss_reload_timer_nr`. That stops the timer, re-arms every request (APO id 2 included) and restarts from the earliest one. Senders: upm.ko `k_upm_api_off_factor_async`, the upm 0x80920572 path, appFw `infra_wrapper_upm::detail::power_save_reload` (from `sequence_power_save_control::run` and six HDMI/SDI connect/disconnect sequences), appFw 0x393f4cc direct to MSS (from `sequence_movie_trick_play::run`), libObj `VdfCh::DispSetHdmiInputComp`, libInfraBluetoothLowEnergy 0x5715c | upm.ko 0x2158 -> 0x2270 -> 0x2288, 0x14d0; appFw 0x393f2a0, 0x38702a4, callers listed below | Which sender fired at +35 s in f2 [not traced] |
| Backup flag 0x920000 and Auto Power Off | **Yes (static).** upm.ko init 0x640 reads Backup 0x920000 into upm+0x50 (a failed read sets 1). `k_upm_mss_apo_cb` 0x6b0 returns without the APO notify when upm+0x50 != 0. A 0x920114 message with word1 0x920000 updates it at run time | upm.ko 0x640..0x690, 0x6d8..0x6e0, 0x20ec..0x2100 | Value 0 (APO on) in Backup.bin, c1, f2, f3, n1 (byte 0x6686e). Not tried in a run |
| The 6 other Backup bytes in the shutdown track | The original before/after dump is lost (`shut2/README.txt`). f2 -> f3 (f3 comes from that run's Backup) maps to: `MENU_LAST_SELECTING_ITEM_ID_SHOOT` / `GROUP_ID_SHOOT`, `TOP_DISPLAY_LAYER_SCREEN_ID`, `BODY_VERSION`, `EXTERN_MENU_BT_SETTING`, `BLUETOOTH_FUNCTION`, `SHOOT_MODE_SWITCH_POSITION`, `EXTERN_EXPOSURE_MODE`, `CONTENTS_INFO_LIST_*_TIME_SLOT11`, the AF custom heights, Wi-Fi, access-authentication hashes | appFw BKID name table (16-byte entries {u32 index, u32 strlen+1, char*}). 0x50 = `BKID_APP_SETTING_START_POWER_SAVING` = byte 0x91e02, which checks the map | Which 6 of these changed inside the menu step: lost with the dump. The menu-cursor ids explain the "counter-like" bytes [inference] |
| Why av-cam sends cmd 0x2001 ~5 times a second | Not resolved. Requests come from av-cam's dynamic queues 0x828061cb / 0x828061d6 to 0x9281074e with payload {0x2001, 0, -, 0x40e/0x40f/...}. No 0x9281074e or 0x2001 constant in lib/ or kmod/ | x_cf25 cp.log counts | Yes: av-cam (LIRO, raw binary, no symbols) [not traced] |
| Why S-I needs the second encoder close answered | **Not specific to S-I.** Each setting change that changes the encoder (format, then frame rate) does one close (cmd 4) + EncOpen (cmd 0). After a snapshot load, av-cam acks only the first cmd 4. Runs that change format and rate need two cycles. mo_n4k24 (XAVC S, rate change) also did two cycles. x_si25 (default 25p) did one | cp.log of mo_nsi30 vs mo_nsi30b, mo_n4k24, mo_psi50, x_si25 | Why av-cam ignores the second close [not traced] |
| '577 frames twice' | **Coincidence, not a limit.** In both runs the encoder stop follows the REC stop key: key then "encoder stop after 577" (mo_nsi60 cp.log lines 3329/3449, mo_nsi30b 3431/3441). Frames per host second were alike. x_si25 reached 590 and mo_nsi24 542 | run logs | No |
| What mo_sdhs_badkeys shows | REC started (encoder start, frames 1..25) but the writer never read a frame (rp 0). mcahead=40 and only ~25-27 frames were made before the run ended. No stop key was pressed. Key path: keys 21-23 `D E .` did nothing visible, key 24 `E` reopened the File Format list (scr7001_1003 -> 1005), then `rep_shooting`. verify.txt looked for `mo_sdhs/card` (the folder was renamed after the run) | mo_sdhs_badkeys/cp.log, con.log, .out | No |
| dlg_etc051 on HS on SD | An information notice. `dlg_etc051_controller` handles only `EVENT_INPUT_TACT_ENTER_ON` (close). The text is the 4:2:2 playback notice from STATUS. It does not block recording (mo_sdhs2 recorded) | appFw strings `dlg_etc051_controller::open_screen`, `::process_EVENT_INPUT_TACT_ENTER_ON` | No |
| 240 Mbps media rate | libmpr `RateCheck::GetMediaTransferRateInh` takes the rate from `Fsys_GetDriveInfo` (field at frame +0x29c) and compares it with 80 / 120 / 400 (helper 0x1056a4) | libmpr 0x105730, 0x1057f0, 0x105864, 0x105884 | Who fills that field from the card's reply (Fsys / storage driver) [not traced]. The earlier [assumption] stands |
| SDR104 -> SDR50 step-down | **The driver's error recovery.** `mmc_set_uhs_mode_limit` (mmc_drv.ko 0x660) lowers the UHS mode limit by 1 and logs `[SPEED_LIMIT] ... limit: %d -> %d`. It is called from `do_mmc_standard_mount` on a mount error (0xb04) and from `trans_err_code` on a UHS-I transfer error (0x6688), each followed by unmount + remount. Two failures give 8 -> 7 -> 6 | mmc_drv.ko 0x660..0x700, 0xb04..0xb10, 0x6678..0x668c | Which command fails at SDR104 in the emulated card [not traced] |
| NTSC region flag location | **Backup id 0x10704fd, file offset 0x73bcc, 1 byte: 0 = PAL, 1 = NTSC.** appFw `lib::backup_set_ntsc_pal` writes it. libmpr (0x13886c) and libInfraAvbbc (0x13f2a8) also use that id. f2 has 0, n1 has 1, bk_ntsc_min (booted PAL) has 0 | appFw 0x3949f08..0x3949f30 (write), 0x3949f5c (read) | No. A boot with only this byte changed was not run |
| dlg_rec_249_slot1 meaning | Not resolved. It is one of the per-slot REC dialogs `dlg_rec_242..249_slot1/2` (246 = S-I refused on SD). It has no controller class of its own and its text is not in the binaries searched | appFw strings 54401-54414 | Yes [not traced] |
| Who sends the extra early request (STATUS ~1521) | Already answered in STATUS ("The random System Error" section): the extra early `udtr_ufp_exit` command 4 to 0x912503d0 is a consequence of the early Bluetooth divergence (libObj `PsmGpsMainEvtBluetoothChgState`). BACKUP_BT=off removes it | STATUS lines 1521-1560 | Why a Bluetooth state change leads to the updater module exit [not traced] |
| Counter display type 0/1/2 | **Confirmed from code: block type = the setting value.** translator 0x2739478 maps setting s -> view +0x2a8 = {0->2, 1->0, 2->1}. `view_mp_tcub::send_to_mp_distributor` 0x1b51970 maps the view value -> type {2->0, 0->1, 1->2}, and 3 when +0x2a4 == 0. So type 0/1/2 = setting 0/1/2. appFw's enum name table 0x55f0050 lists COUNTER, TC, U_BIT, PRM_ALL for values 0..3 | appFw 0x27394b0..0x2739564, 0x1b51a48..0x1b51b24, constructor default 0x1b51ba0 | Matching translator +0x30 to view +0x2a8 rests on the shared field layout (view = translator output + 0x278) [inference]. The names come from the enum name table, not from code |
| Second 64 MiB write unit (FHD 119.88p, 1878 frames) | Not resolved. Logs (sp2): the writer kept up (read pointer about 40 frames, = mcahead, behind the writer at frame 1900). The stop is libmpr's own EncStop (`mcsim cmd 3`) at 1920 frames (= 16.0 s at 119.88p). So it is not a ring overrun. The file holds unit 1 only (1878 frames) | sp2/cp.log end; `KkaDataMgr::SetWriteUnitInfo` exists in libmpr | Yes: the libmpr branch [not traced] |

## Details

### avcC constraint byte (libmpr)
- `avcC` box writer 0x20dc4c -> body serializer 0x20d8c0 (Ghidra FUN_0030d8c0). It writes config bytes from a struct: +8
  version, +9 profile, +0xa compatibility (constraint), +0xb level, +0xc lengthSize, +0x10 SPS list, +0x20 PPS list,
  +0x30 has-extension, +0x34 chroma, +0x35/+0x36 bit depth - 8, +0x38 SPS-ext list.
- The struct is filled at 0x220a24. The assert strings in this code name
  `ff4_uint8_t libXavcMp4::CnvRecAttrToAvcProfCompati(libXavcMp4::RecAttribute&)` (libXavcMp4.h line 3014). It fills:
  - byte 0 = 1;
  - profile = 77 when height (RecAttribute+0x28) == 720, otherwise 122 when chroma (+0x18) == 2, otherwise 100;
  - compatibility = 0x10 when +0x34 == 1, otherwise 0x40 for heights 0x168/0x1e0/0x10e, otherwise 0;
  - level = 0x21ef60(RecAttribute);
  - lengthSizeMinusOne = 3;
  - extension flag = profile is 100 or 122;
  - chroma = +0x18, bit depth = +0x1c - 8.
- HEVC uses the same scheme: `CnvRecAttrToHevcProfCompati` (0x220b54) builds the compatibility flags from chroma
  (0x08000000 for 4:2:2, 0x20000000 for 4:2:0), which matches the measured hvcC.

### TC regen (appFw)
- Function at 0x381b914 (log file string at 0x4a53deb, "Fail sys_set_timecode_regen_tc", line 0x355).
- 0x381be74..0x381beb8 scans 4 entries {valid byte, media id, TC u32, flag byte}. The entry whose media id equals
  [obj+0x18] gives the slot 1 value; [obj+0x88] gives the slot 2 value.
- Mode [obj+0x168]: 0 -> arrays zeroed, then the loop (0x381c700) sends zeros. 1 -> 0x381c7b8 stores the matched
  values. 2 -> 0x381c7e8 uses the same value for both slots, with a flag at +0xdc.
- Each loop pass calls 0x385e00c (`infra_wrapper_bb::detail::sys_set_timecode_regen_tc`) with
  {tc, ?, flag, id slot 1, id slot 2}.

### MSS / APO (upm.ko, appFw)
- **MSS message handler** (in the `k_mss_dump_all` symbol range, 0x1f38..):
  - 0x920118 = add request (`k_mss_add_request_nr`, then `k_mss_reload_timer_nr`);
  - 0x920119 = delete request;
  - 0x920203 = add stopper;
  - 0x920202 = delete stopper;
  - 0x920204 in state 2 (0x214c..0x2158 -> 0x2270) = `k_mss_reload_timer_nr` (0x14d0): stop the timer, set
    request +0x18 = 1 on every request, find the earliest one, start it. That reloads APO request id 2 like every
    other request.
- **APO callback** `k_upm_mss_apo_cb` 0x6b0: acts only on fire message 0x920205 with id & 0xfff == 2 and
  [upm+0x50] == 0. If id == 2 exactly it sends {0x920141, 8 (= UPM factor 8), 0x1a, 0x80920021} to 0x80920021; otherwise it also needs
  [upm+0x54] != 0 and [upm+0x60] == 0.
- **upm init 0x640:** `Backup_read(0x920000, upm+0x50)`; a failed read sets upm+0x50 = 1. `Backup_read(0x92002d,
  upm+0x54)`; a failed read sets it to 0.
- **Run-time update:** message 0x920114 with word1 == 0x920000 stores word2 in upm+0x50 (0x20ec..0x2100).
- **appFw senders of 0x920204:**
  - `infra_wrapper_upm::detail::power_save_reload` 0x393f2a0 sends {0x920204, kind 1..3, requester qid, 0} to
    0x80920572. Its API wrapper is 0x387027c.
  - Callers of 0x387027c: `sequence_hdmi_connect::hdmi_connect` 0x348f770, `::hdmi_disconnect` 0x348fa30,
    `sequence_power_save_control::run` 0x3771910, `sequence_sdi1_sdi2_hdmi_connect::hdmi_connect_proc_internal`
    0x37b829c, `::hdmi_disconnect_proc_internal` 0x37b853c, `sequence_sdi_hdmi_connect::hdmi_connect` 0x37bab14,
    `::hdmi_disconnect` 0x37bade4 (two call sites each).
  - 0x393f4cc (wrapper 0x38702fc) sends 0x920204 directly to the MSS queue 0x80924220. Called from
    `sequence_movie_trick_play::run` 0x3747300.

### Backup ids (appFw name table)
- The appFw .data table holds {u32 index, u32 strlen+1, char* "BKID_APP_..."} entries, 6511 of them. The index is
  the low half of the group-0x2cf Backup id. Checked against the known byte: 0x2cf0050 = `START_POWER_SAVING` at 0x91e02.
- **f2 -> n1 (NTSC switch):**
  - frame-rate settings for every format (MOVIE/SQ/TL `*_REC_FRAME_RATE_*`), `SQ_FRAME_RATE`, `OUTPUT_FORMAT`,
    `NTSC_PAL_SELECTOR` (0xa140c, 1 -> 0), `LAST_RECFORMAT_FREQ`, `EXTERN_SYSTEM_FREQUENCY` (4 -> 3);
  - outside group 0x2cf: 0x1070000 (counter), 0x1070001 (0 -> 8), **0x10704fd (0 -> 1)**, 0x2f90016 / 0x2f90019
    (large blocks), 0x3190001 (also changes in the PAL f3, so it is not the region).
- bk_ntsc_min (24 group-0x2cf changes, `NTSC_PAL_SELECTOR` included) booted PAL. That rules out the 0x2cf settings.
  appFw `lib::backup_set_ntsc_pal` writes 0x10704fd.

### SD speed (mmc_drv.ko, libmpr)
- **Step-down:** `mmc_set_uhs_mode_limit(slot, mode)` 0x660. If mode < `mmc_hwconf_get_speed_mode_max()` it lowers
  the limit at slot+0x18 by one: first time from max ("is turned ON", string +0xc8), later from the current limit
  ("is ON", +0x110).
  - Caller 1: `do_mmc_standard_mount` 0xb04, on the error path when the card is not UHS-II ([x19+0x153] == 0).
  - Caller 2: `trans_err_code` 0x6688, on a transfer error with card type 1 and [card+0x38] == 2. It is followed by
    `do_mmc_standard_unmount` + `do_mmc_standard_mount`.
- **Rate:** libmpr `RateCheck::GetMediaTransferRateInh` 0x1056c4 calls `Fsys_GetDriveInfo` (0x105730), then compares
  the rate word with 80 / 120 / 400 through 0x1056a4 and sets InhBit 0x800 / 0x1000 / 0x2000.

### Counter display type (appFw)
- **translator** 0x2739478 (x20 = setting block, x19 = view data):
  - [x20+0]: 1 -> +0x30 = 0, 0 -> 2, 2 -> 1;
  - [x20+0x20] -> +0x34;
  - [x20+0x40] != 0 -> +0x3c;
  - [x20+0xa0] -> +0x46, [x20+0xc8] -> +0x44, [x20+0xe8] -> +0x47.
- **view** 0x1b51970 reads +0x2a8: 1 -> 2, 0 -> 1, 2 -> 0. It sets 3 when byte +0x2a4 == 0. It writes the type at
  block +0x14 (type 0x14, size 0x1c) and sends with 0x1aca660 / 0x1aca6d0.
- The view also uses +0x2ac, +0x2b4, +0x2bc..+0x2bf, which match translator +0x34, +0x3c, +0x44..+0x47 at offset
  0x278. The constructor (0x1b51b7c) sets +0x2a8 = 2, i.e. setting 0.
- ct1 logged type 1 and `tc_ub_disp[1]`, so the snapshots have setting 1 = TC.

### Logs
- **mo_nsi60:** REC stop key at cp.log 3329/3365, "encoder stop after 577" at 3449.
- **mo_nsi30b:** key at 3431/3437, stop at 3441.
- **x_si25:** 590 frames. **mo_nsi24:** 542 frames. **mo_psi50:** 421 frames.
- **mo_sdhs_badkeys:**
  - one REC key (cp.log 3081/3088), `mcsim encoder start` 3176, last "mcsim frame 25 ... rp v=0";
  - options mcahead=40, mcsim=eshevc/h422.bin, mcfps=50;
  - con.log screens: ... scr7001_1005 -> dlg_etc051 -> scr7001_1003 -> scr7001_1005 (twice) -> rep_shooting.
- **sp2:** "mcsim frame 1900: wi v=819 ... rp v=779", then `mcsim cmd 3`, "encoder stop after 1920 frames", cmd 4.
- **cmd 0x2001 (x_cf25 cp.log):** 604 requests with word 3 = 0x40e and 337 with 0x40f from 0x828061cb, 86 from
  0x828061d6, plus a few other word 3 values.
