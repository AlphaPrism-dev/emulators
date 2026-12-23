# dmm_get_unit_size / alloc_core ret_code 0xFFFF8000: analysis

## Answer in one paragraph

No firmware check returns 0xFFFF8000. The emulator makes it. appFw's two
`[INFRA_WRAPPER]` DMM wrappers do not call dmm.ko, an ioctl or a user
library. Each one sends an osal message to the companion chip's (CP) DMM
service, on the public queue **0x9061003c**, and reads the s16 at reply+2 as
`ret_code`. On this machine no companion chip exists, so the cp_responder TCG
plugin answers that queue. The launch line's rule `or=9061003c@0@80000000`
ORs 0x80000000 into reply word 0 after the status words are zeroed. Reply
bytes 2..3 become 0x8000, `ldrsh` turns that into -32768, and the wrapper
logs it and returns -1023 (0xfffffc01, the osal_err that follows in the log).
The missing piece is therefore the companion's DMM server. It is not a dtb
node, a memrsv region, dmm.ko state, a /dev node or a hardware register.
dmm.ko never sees these requests, which is why the kernel log shows no dmm
errors.

## Call chain, down to the failing check (appFw.so, file offset == vaddr)

1. Caller of get_unit_size: `bl 0x38edea8` at **0x3869344** (the only one).
   The alloc_core callers go through two thunks, **0x38ed6a0** and
   **0x38ed8dc**. Each loads w0=[x0] (unit) and w1=[x0,#4] (selector) from
   a caller struct, sets w2 = 0 or 1 (`mov w2,#0` at 0x38ed6a8, `mov w2,#1`
   at 0x38ed8e4; stored as the u16 at msg+0x16), and branches with
   `bl 0x38ed2ec`.
2. **Choosing the queue:**
   - dmm_get_unit_size 0x38edea8: `ldr w0,[x22,#4]` (0x38ededc), `cmp w0,#1`
     (0x38edeec), `csel w20,w20,w0,ne` (0x38edefc). The queue is
     0x0061003c (local dmm.ko) unless struct[4] == 1, which gives
     0x9061003c.
   - alloc_core 0x38ed2ec: `mov w20,w1` (0x38ed308), `cmp w20,#1`
     (0x38ed330), `csel w21,w21,w0,ne` (0x38ed33c).
   - free_core 0x38ed4fc (log tag x2 = 0x4a871c0 = "free_core", cmd 0x23 at
     0x38ed5a8): `tst x21,#0x8000` (0x38ed534), `csel w20,w20,w0,eq`
     (0x38ed540). Here the test is bit 15 of the handle: a set bit sends to
     0x9061003c. (One earlier finding called this function "dmm_open", and
     another called it "close_core". Both labels are wrong.)
3. **Request** (40-byte block, `osal_valloc_msg_wait(dst,&msg,0x28,1)`):
   - get_unit_size: u16 cmd **0x18** at +0 (0x38edf64/70) and u32 unit at +4
     (0x38edf78/80, from struct[0]).
   - alloc_core: u16 cmd **0x20** at +0 (0x38ed3b8/c0), u32 unit at +4
     (0x38ed3c4), u32 0xffffffff at +0xc (0x38ed3d4) and u16 flag at +0x16
     (0x38ed3cc). The rest is zero.
   - Each wrapper then calls `osal_set_msg_src` (reply queue), `osal_snd_msg`
     (0x38edf98 / 0x38ed3ec) and `osal_rcv_msg_tmo(..,-1)` (0x38edfec /
     0x38ed440).
4. **Transport:** osal_uipc.ko `osal_snd_msg` (+0x3bf8) sees a public id and
   calls pcie-if's transport hook (`blr x2` at +0x3d94). Without the
   companion chip, cp_responder takes the hook (cp_responder.c header, lines
   1-20).
5. **Emulator reply** (cp_responder.c): status words 1 and 2 are zeroed
   (`status=1:2`, line 462), set= rules apply (line 468), then the or= rule
   ORs into word 0 (lines 471-476): `w | 0x80000000`. The block goes back to
   the reply queue (line 481 onward).
6. **Failing check:**
   - get_unit_size: `ldrsh w5,[x20,#0x2]` at **0x38ee02c**, then
     `tbz w5,#31,0x38ee084` at 0x38ee030. With the bit set it falls through
     to the log at line 0x222 = 546 (0x38ee050) and returns -0x3ff
     (0x38ee054).
   - alloc_core: `ldrsh w5,[x21,#0x2]` at **0x38ed480**, then `tbz` at
     0x38ed484. It logs line 0x72 = 114 (0x38ed4a4) and returns -0x3ff
     (0x38ed4ac).
   - The format strings are at 0x4a86f3c and 0x4a87045, with the tags
     "dmm_get_unit_size" at 0x4a87150 and "alloc_core" at 0x4a871a0.
7. **Fields read on success:**
   - get_unit_size: u32 reply+0x10 goes to *out (0x38ee084/88).
   - alloc_core: u64 +0x18 goes to out+8 (address), u32 +0x20 to out+0x10
     (size), and u32 +0xc to out+4 (handle) (0x38ed4e0..4f4).
   - The returned address is later mapped through the mmap helper, which
     uses open(O_RDWR|O_SYNC). /dev/mem is appFw's only memory-device string.
   - Downstream, the failed allocations are followed by `model_user_lut_files
     ERR` and then by the assert at sequence_mode_transition.cpp:15497 (error
     0xe) in common_preparation_sequence_of_face_registration. This link is
     based on log order only: the callers were not traced back to the LUT
     loader.

## Why dmm.ko is not involved and cannot produce this value

- dmm.ko receives only on 0x0061003c (dmm.dis 0x218/0x21c `mov w0,#0x3c;
  movk w0,#0x61,lsl#16` -> `osal_rcv_msg_tmo` at 0x228, R_AARCH64_CALL26).
  dmm.ko contains no 0x9061 immediate.
- dmm.ko does implement the same protocol locally. Its jump table at
  .rodata+0x110 sends cmd 0x18 to .text+0x5c00, cmd 0x20 to .text+0x54f8,
  cmd 0x23 to 0x51b8 and cmd 0x24 to 0x5348.
- Its status mapper 0x4db0 can return only -1, -5, -4..-2, 0..7 and
  -13..-7, and it maps -32768 to -1. dmm_unit_ctrl_GetUnitSize returns only
  0 or -3 (0x9fa8/0x9fbc/0x9fd0).
- dmm_unit_ctrl_MakeHandle clears bit 15 (`and w0,w0,#0x7fff` at 0xa09c),
  so local handles never route free_core to the companion.

## Evidence that this is the current boot

The newest run, work folder run cfx/e3 (2026-12-01 12:42), shows the same picture:
- Its con.log launch line has `or=9061003c@0@80000000+9281074e@0@80000000`
  and `status=1:2`.
- Its cp.log shows the same requests to dst=9061003c:
  - #10 and #11: alloc unit 0x63a;
  - #88: get_unit_size, word 0x00050b58;
  - #97: alloc unit 0x62a.

  In the older run t16, #162 was alloc unit 0x1d9.

STATUS.md lines 423-425 (and 505-508, which depend on them) mislabel this as
"icdt open". 0x38ed2ec is infra_wrapper_memory alloc_core, and 0x9061003c is
the CP DMM queue. Please correct them.

## Fixes, ranked (all in the emulator, none touches the firmware)

### 0. Experiment first: fixed success reply (launch-line change only)

Change the plugin arguments in the launch line (STATUS.md 452/482/1365 and the
cfxrun scripts):
- `or=9061003c@0@80000000+9281074e@0@80000000` becomes
  `or=9281074e@0@80000000`
- add `set=9061003c@3@00008001+9061003c@4@<SIZE>+9061003c@6@<PA_LO>+9061003c@7@<PA_HI>+9061003c@8@<SIZE>`

Why these words (set= runs after the zeroing, at line 468):
- word 3 (+0xc) is the alloc handle. Bit 15 is set, so free_core (cmd 0x23,
  test at 0x38ed534) also comes back to the plugin and gets status 0.
  Without bit 15 it would go to dmm.ko with a handle dmm.ko never issued.
- word 4 (+0x10) is the get_unit_size result.
- words 6 and 7 (+0x18) are the alloc address (u64).
- word 8 (+0x20) is the alloc size.

The cmd 0x18 and cmd 0x20 replies use different words, so one rule serves
both.

The PA and SIZE are emulator choices: the real CP values are unknown, and
this note does not pick them. The PA must be guest RAM that /dev/mem can map
and that no driver uses. Every region in kemco between 0x400000000 and
0x500000000 is already a Sony memrsv: 0xCFC00000@0x430400000:uc covers the
top, and probably feeds dmm.ko's own pools (not verified). To find a free
region, run `cat /proc/iomem` and dmm's procfs (see Verify) in the guest.
Then either use a part of a :uc carve-out that nothing maps, or add a new
`memrsv=<size>@<pa>:uc` through run.sh's `APPEND`. Every allocation gets the
same address, so this is only a test of whether the face-registration assert
goes away.

Note: deleting the or= entry without adding set= rules does not work. The
wrapper then reads size 0, handle 0xffffffff (echoed) and address 0.

### 1. Likely correct: forward 0x9061003c to the real dmm.ko (about 12 lines in cp_responder.c)

Add an option `fwd=<qid>><qid>`. In the ack path, before the cp/status
loops (near line 455), do what the `inject=` path already does (lines
394-409) without rewriting the payload:
- keep `payload-0xc = src` (it is already the requester's reply queue);
- record the target in `pending_src[]`;
- `wr_reg(0, 0x0061003c); wr_reg(2, base + OFF_SND_MSG); return;`

dmm.ko then answers cmds 0x18, 0x20 and 0x23 with its own dispatch, real
pool addresses and its own handles. Those handles have bit 15 clear, so
later frees stay local and consistent. Use it as `fwd=9061003c>61003c`, and
drop the 9061003c or= entry.

Checks before relying on it:
- (a) DmmCfg.bin should list the units. It contains u32 0x63a (six times, at
  a 20-byte stride, offsets 11228-11328), 0x62a at 64760 and 0x1d9 at 57836,
  but not 0x50b58. So get_unit_size may get -3 (status 0xfffd, passed through
  by 0x4db0) unless 0x50b58 is decoded as something else.
- (b) dmm_uipc_RcvMsg frees with `osal_free_msg(0x61003c, buf)` at dmm
  0x8354. If osal refuses a block allocated for 0x9061003c, RcvMsg returns
  -1 (0x83ac), dmm_ctrl_Main drops the request (0x725c/0x7260), and appFw
  waits forever in rcv(-1). In that case the plugin must copy the payload
  into a block allocated for 0x61003c.
- (c) That dmm.ko replies to the header source queue is not verified.
- (d) On real hardware these buffers live in the companion's memory. Here
  they come from main-SoC DDR, which is functionally fine for an emulator.

### 2. Fallback: a dedicated CP-DMM responder in cp_responder.c

If 1 fails on (a) or (b), switch on the u16 cmd at +0:
- 0x18: status 0, size at +0x10;
- 0x20: status 0, a handle with bit 15 set at +0xc, an address from a bump
  allocator over a reserved :uc window at +0x18, size at +0x20;
- 0x23 and other cmds: status 0.

This is more code, and the addresses are invented, so label them as such.

### Not fixes

A dtb, memrsv or guest-side command change cannot help. The remote queue is
chosen by appFw's caller data (struct[4] == 1, csels at 0x38edefc and
0x38ed33c).

## Verify at runtime

- **Plugin log (cp.log):** with fix 0, the `ack ... dst=9061003c` lines stay
  and the appFw ulog loses `dmm_get_unit_size ERROR` and `alloc_core ERROR`.
  With fix 1, add a log line in the fwd path and check that no ack for
  9061003c remains.
- **appFw success paths, plugin `ltrace=`:**
  - `ltrace=38ee088/b90002a0` fires only on get_unit_size success, with
    x0 = unit size.
  - `ltrace=38ed4e4/f9000660` fires only on alloc_core success, with
    x0 = address.
  - `ltrace=38ee030/36f802a5:38ed484/36f802e5` fires on every reply (the tbz
    after ldrsh). The status sits in w5, which is not logged, so compare its
    hit count with the success hits above.
- **dmm.ko, fix 1, kernel `ktrace=`:** in the guest shell (iprobe.py step),
  run `cat /sys/module/dmm/sections/.text` to get the .text VA. Then use
  `ktrace=<text+0x5c00>/a9be7bfd` (cmd 0x18 handler, `stp x29,x30,[sp,#-0x20]!`)
  and `ktrace=<text+0x54f8>/a9bc7bfd` (cmd 0x20 handler,
  `stp x29,x30,[sp,#-0x40]!`). Confirm both opcodes with
  `xxd -s <off> -l4 -e dmm.ko` against the .text file offset first, because
  they were derived from the mnemonic. A hit proves forwarding reached dmm.ko.
- **Guest shell (iprobe.py):**
  - `ls /proc/udm* /proc/driver 2>/dev/null` finds dmm's procfs (the path is
    not verified) and shows whether units 0x63a, 0x62a and 0x1d9 exist and
    which pools they use.
  - `cat /proc/iomem` is needed to choose the PA for fix 0.
- **End check:** `model_user_lut_files ERR` and the assert at
  sequence_mode_transition.cpp:15497 disappear, and no System Error follows.

## Open questions

- What the get_unit_size word 0x00050b58 is (struct[0] at the caller
  0x3869344; not decoded).
- Whether a 0x9061003c block can be freed through 0x61003c in osal_uipc
  (fix 1, risk b).
- The real CP-DMM address space, and the unit sizes the LUT loader expects.
- The causal link from these failures to the face-registration assert has
  not been traced through code.
