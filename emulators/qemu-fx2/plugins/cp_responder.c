/*
 * cp_responder: opt-in TCG plugin that stands in for the FX2 companion chip (CP).
 *
 * Contract (osal_uipc.ko from nflasha15, loaded at 0xffffff80005c9000 on every boot of
 * this machine; module offsets below):
 *   osal_snd_msg(qid, payload) at +0x3bf8. For a public id (bit 31 and bits 28..30 set)
 *   it calls the transport hook registered by pcie-if.ko with `blr x2` at +0x3d94, with
 *   x0 = destination qid and x1 = payload. The message header precedes the payload; the
 *   reply queue set by osal_set_msg_src is the u32 at payload - 0xc.
 *   With no companion chip and no PCIe endpoint the transport never delivers, so every
 *   requester that waits in osal_rcv_msg_tmo(.., -1) on its reply queue blocks forever
 *   (libupdaterufp udtr_ufp_exit, libmpr SendCapIdTblCommand, ...).
 *
 * Model ("echo-ack"): when the hook is about to run for a message that names a reply
 * queue (src != 0, src not public), the plugin writes 0 to payload word `status=` (default
 * 1, after the command word) and redirects the call to osal_snd_msg(src, payload): the
 * request buffer itself is delivered back to the requester as the acknowledgement
 * {command, 0}. That is the reply format libupdaterufp checks (reply[0] == request
 * command, reply[1] == 0). Messages without a reply queue (one-way notifications such as
 * the kernel's own logs) go to the transport unchanged. No command is interpreted.
 * This is an assumption about the companion's protocol, not a model of the chip: a
 * service that expects data in its reply gets its own request back.
 *
 * appFw's generic request helper (appFw.so 0x387bdbc, 99 call sites, 66 with a 12-byte reply)
 * uses a second format: request {u16 category, u16 command, u16 length, u16 flags, params},
 * reply copied 12 bytes, result u32 at byte 8 (word 2), 0 = OK. init_hdmi's request to
 * 0x92840747 is one of them; with only word 1 zeroed it reads its own parameter byte (1)
 * back as the result and asserts. status=1:2 zeroes both words, so both formats read OK.
 * Message blocks come from fixed-size pools, so word 2 is inside the block even for a
 * 10-byte request.
 *
 * One-way messages: the transport hook keeps a public message it cannot deliver, so a
 * steady one-way sender leaks message blocks. libObj.so sends 1504-byte messages
 * (commands 0x2301..0x2303, src = dst) to 0x92b4086f: 317 by ~345 s, then osal reports
 * "oom triggered by qid:0x92b4086f" and senders block in osal_valloc_msg_wait.
 * sink=92b4086f frees them, as a transport that delivered them would.
 *
 * Arguments: base=<osal_uipc load address> (hex), log=<file>, status=<word>[:<word>...],
 *            only=<qid>[:<qid>...] (respond only to these destinations),
 *            deny=<qid>[:<qid>...] (never respond to these destinations),
 *            set=<qid>@<word>@<hex>[+...] (write a reply word; with raw= this builds a
 *            specific reply. libmpr capidtbl::SendCapIdTblCommand (queue 0x9004015e,
 *            24 bytes) needs word 0 = 1, word 1 = its command unchanged and, for command
 *            0x1000, a non-zero u64 table address at byte 8 that libmpr later opens through
 *            /dev/mem: raw=9004015e,set=9004015e@0@1+9004015e@2@<addr>+9004015e@3@0.
 *            The address is the caller's choice; the companion's real one is unknown),
 *            cp=<qid>@<from>@<to>[+...] (before zeroing, copy request word <from> to reply
 *            word <to>; e.g. cp=909c015b@2@3: sequence_hdmi_ctrl's "set" request (appFw
 *            0x3886dd8) needs result 0 at byte 8 and its own value echoed at byte 12),
 *            or=<qid>@<word>@<hex>[+...] (after zeroing, OR a value into a reply word for
 *            that destination; e.g. or=9061003c@0@80000000 makes the companion DMM reply's s16 status at
 *            byte 2 negative: "request failed", the answer of a companion with no media),
 *            raw=<qid>[:<qid>...] (echo these destinations unchanged, no status zeroing:
 *            dataflow-infra messages {reply qid, 0xa0a0a0a0, u16 1, u16 size, ...} keep
 *            their header in words 0..2),
 *            also=<qid>[:<qid>...] (with user=on, answer these destinations even when the
 *            reply queue is a static one; e.g. 90040193: infra_wrapper_imaging's
 *            execute_infra_cmd_i replies arrive on IWrapperImaging's queue 0x80020002),
 *            noreply=<qid>:<cmd>[:<cmd>...] (messages to <qid> whose u16 command at payload
 *            byte 2 is listed are freed, not answered. appFw's send-only helper 0x387cc64
 *            (10 call sites) sets a reply queue and never reads it; an echo left there
 *            makes the queue's release fail and the next scoped_qid assert. Its commands:
 *            noreply=92840747:116:11b:145:150:154:155:159:42a:42c),
 *            noreplyw=<qid>@<word>@<hex>[:<hex>...] (messages to <qid> whose payload word
 *            <word> (decimal index) holds one of the values are freed, not answered: libmpr
 *            capidtbl sends commands 0x1003 and 0x1005 to 0x9004015e without waiting (libmpr
 *            SendCapIdTblCommand 0x1325d4); echoes of them piled up in the caller's queue and
 *            the next 0x1001/0x1002 wait read a stale echo and failed (mpr error 2):
 *            noreplyw=9004015e@1@1003:1005),
 *            syncok=<qid>[:<qid>...] (a sync send to a local queue that exists but has no
 *            callback returns 0 instead of -1020, e.g. 4b024e = the updater service that
 *            appFw's model::get_current_version asks; no server for it is in this
 *            firmware, the reply is the request itself: status 0, version 0.00; every
 *            no-callback sync send is logged as "sync qid=..."),
 *            keymap=<from>><to>[=<value>][:...] (hex key codes; rewrites the code word of
 *            input.ko's key messages {code, 0, value, opt, 1} to InfraInput's queue
 *            0x807a0020 at osal_snd_msg entry, so a modelled key reaches the UI as another
 *            key, e.g. 70f8>1ab = ADC unit 0 port 6 arrives as MENU (0x1ab; appFw code->index
 *            table at file 0x3a53fc8). With =<value> (hex) only presses (value != 0) are
 *            rewritten, code and value; releases and input.ko's boot-time state report
 *            (value 0) pass unchanged, e.g. 70f8>71c9=2 = the shoot-mode switch status key
 *            0x71c9 reports position 2 (movie; see STATUS.md Milestone 11).
 *            With @<value> (hex) instead of =<value>, every message of that key is rewritten
 *            to that code and value, the boot-time state report and releases included: a
 *            status key held in one position, e.g. 66>71c9@2 = the shoot-mode switch reads
 *            movie from boot, as a camera whose dial is on movie (no still->movie transition;
 *            STATUS.md Milestone 12, reel-number flag). An
 *            emulator-side substitution: on this FX2 input.ko table no modelled line
 *            produces these codes, and their real source is not known),
 *            rtc=<YYYYMMDDhhmmss> (stand-in for the clock the companion chip keeps: udate.ko
 *            only learns the date from a "set date" request (cmd 0 on its kernel queue 0x90013d)
 *            that the companion sends on a real camera; without it udate's stored date stays
 *            0000-00-00 and libmpr's MediaProfile rejects the creation time (STATUS.md
 *            Milestone 12, "Root cause of DB_DAMAGED"). With rtc= the reply of udate's cmd 2
 *            ("get local time", udate.ko .text +0x1698 = `ldp x19, x20` after
 *            `strh w0, [x19, #2]`) gets status 0, this date and state 0 (LOCAL), but only while udate's own
 *            date is still all zero. Found by that 3-instruction sequence at page offset 0x698
 *            (udate.ko's .text starts page-aligned), so no load address is needed),
 *            uhook=<va>[:<va>...] (diagnostic: log x0..x2 and the text at x1 when user code
 *            at these addresses below 4 GiB runs, e.g. im.elf's module calls),
 *            ktrace=<va>[/<opcode>][:...] (diagnostic: like trace= but absolute addresses, for
 *            other kernel modules (load address from /proc/modules + .text offset) or user
 *            libraries (boot with APPEND=norandmaps, base from /proc/<pid>/maps); /<opcode> =
 *            the expected little-endian instruction word, so other processes' code mapped at
 *            the same address is ignored),
 *            mccomp=<carrier>[:...]@<mid>[:...][@<cmd>[:...]] (stand-in for av-cam MC codec
 *            completions, see mccomp_q below; e.g. mccomp=92b4086f:9281074e@0 completes EncOpen;
 *            the optional @<cmd> list = libmpr commands answered entirely, see mccomp_full),
 *            mcsim=<file>[@<n>] (with mccomp=...@...@1:3: fake encoder output into libmpr's rings
 *            between EncStart and EncStop, file from tools/mcsim_es.py, see enc_start; n =
 *            filler bytes added to every frame so libmpr's 64 MiB write unit fills up, see
 *            mcsim_pad),
 *            mcahead=<n> (with mcsim=: at most n VideoInfo entries ahead of libmpr, default 4),
 *            mcaudfree=1 (with mcsim=: audio entries continue while only the mcahead cap blocks,
 *            default off, see mcsim_audfree),
 *            mcfps=<n> (with mcsim=: frame rate of the fake stream, default 25; must match the
 *            selected Rec Frame Rate, e.g. 50 for XAVC S 4K 50p, or <num>/<den> such as
 *            24000/1001 for 23.98p, see mcsim_fps),
 *            mcalign=on (with mcsim=: frames padded to 256 bytes, for XAVC S-I, see mcsim_align),
 *            mcthm=<main.jpg>[@<small.jpg>] (stand-in thumbnail JPEG data written into
 *            THMBNL/C*T01.JPG after libmpr's Exif header, see on_mpr_thmwrite),
 *            mcapi=<12 hex words> (with mcsim= after -loadvm: the AvbbcApi_EncOpen words the
 *            plugin could not see because EncOpen ran before the snapshot),
 *            lwalk=on (with ltrace=: also log lr and the user x29 frame chain),
 *            fwd=<from>><to>[:...] (send requests for an absent companion queue to a local
 *            server instead; the source word is kept, so the server replies to the requester.
 *            Not for the companion DMM queue 0x9061003c: dmm.ko serves such allocs from its own
 *            local pools, and in runs df3/df4 the next local alloc of unit 0x63a then waited for
 *            ever (dmm 0x4eb0 returned 3 -> dmm_ctrl_CmdEnqueue); use cpdmm= there),
 *            cpdmm=<qid>@<pa>@<len>@<blk>[@<n>] (n = allocs already made, for -loadvm; stand-in for the companion's DMM service, appFw
 *            infra_wrapper_memory requests with selector 1: get_unit_size cmd 0x18 gets size
 *            <blk> at +0x10; alloc_core cmd 0x20 gets the next <blk> bytes of the window
 *            <pa>..<pa>+<len> as u64 at +0x18, size <blk> at +0x20 and handle 0x8000|n at +0xc
 *            (bit 15 sends free_core's cmd 0x23 back here, where it is acked); status s16 at +2
 *            stays 0, or 0x8000 (failed) once the window is used up. The window and size are
 *            emulator choices, the companion's own memory is not known; the window must be RAM
 *            that /dev/mem can map, e.g. cpdmm=9061003c@fe800000@800000@80000 (eSRAM, above
 *            libmpr's table at 0xfe600000; 0x80000 is what dmm.ko gives unit 0x63a)),
 *            pcidone=<va>@<cb> (stand-in for the PCIe eDMA done path: at pcidma_transfer_async
 *            (<va>, vmlinux ksymtab; first insn 0xb4000b00) requests whose callback [req+0x18]
 *            is <cb> (icdt .text 0xd0 + icdt load address) are copied SAR->DAR at once and
 *            the callback runs with status 0, e.g.
 *            pcidone=ffffff80083220c8@ffffff80009fc0d0. Other modules' DMA is untouched),
 *            lpatch=<off>/<opcode>/x<n>+<add>/<cond_off>=<u16>/<file> (write a binary file at
 *            register+add when the u16 there at cond_off matches; e.g. fill appFw's copy of the
 *            IWrapperImaging notify 0x2040 after its memcpy: 38c7c68/f94002a0/x21+8/2=2040/<f>),
 *            lset=<off>/<opcode>/x<n>=<hex> (emulator policy: before that user-library instruction
 *            runs, x<n> (n = 0..3) = <hex>; e.g. the CFexpress media rate, see on_lset),
 *            ltrace=<offset>/<opcode>[:...] (diagnostic: an instruction of a user library at an
 *            unknown base: matches any user address with the same page offset and opcode and
 *            logs "ltrace +<offset> base=<va - offset>" with x0..x3; hits from other code show
 *            other bases; <opcode>@<r> (r = 0..3 or 19) also logs 40 words at x<r>),
 *            syncdump=<qid>[:<qid>...] (diagnostic: log header and first 32 words of each
 *            __osal_snd_sync_msg to these queues at entry ("sreq") and return ("srep", x0 =
 *            status; the reply is in the same buffer), e.g. 80cf016d = InfraMediaConfig; ids with bit 15 set, such as
 *            InfraMediaMount's 0xb08170, are delivered inside the process and never get here),
 *            who=<qid>[:<qid>...] (diagnostic: for answered messages to these queues, and for
 *            failed sync sends to them (no callback), log
 *            the kernel return addresses and the user-space PC/LR/SP of the sender; see
 *            log_sender),
 *            trace=<off>[:<off>...] (diagnostic: log x0..x3, [x1] and [x0] at these module
 *            offsets, e.g. 4178:4190 = osal_snd_sync_msg entry and return),
 *            sink=<qid>[:<qid>...] (one-way messages to these destinations are freed with
 *            osal_free_msg (+0x4650) instead of going to the transport),
 *            sinkpass=<qid>[:<qid>...] (messages to these destinations that would be passed to
 *            the transport, i.e. not sunk and not answered, are freed with osal_free_msg(<qid>)
 *            instead. Measured 2026-12-02 (snapshot f3, idle): one-way messages to 0x9281074e
 *            with source 0x8280074d (a static queue: the sink= rule skips sources with bit 31,
 *            user=on does not answer static ones) are kept by the transport, one 128-byte block
 *            of osal's shared "normal vblock" pool each, about one per av-cam cmd 0x2001 request
 *            (3,824 passed by 899 s uptime); the pool is empty at ~900 s and osal reports "oom
 *            triggered by qid:0x80920871", then the guest hangs. Nothing answered these
 *            messages before either, so freeing them changes no reply. e.g. sinkpass=9281074e),
 *            cpwidget=<file> (stand-in for the companion's TC/UB/counter widget: the mp_tcub block
 *            appFw sends to 0x9088076b selects Counter/TC/U-Bit, the value comes from the mcsim
 *            frame count; writes a 640x480 RGBA4444 plane to <file>, see cpw_parse),
 *            inject=<trigger>[:<trigger>...]><target>@<hex bytes> (the first one-way message to a
 *            <trigger> that
 *            reaches the transport is overwritten with <hex bytes>, gets <trigger> as its
 *            source and is delivered to the local queue <target> instead: an unsolicited
 *            message from a sub-micro that is not modelled. E.g. the Front micro's media
 *            state for mcmn_drv's RM thread (queue 0x8028017c, >= 7 bytes, source != 0xd9;
 *            byte 3 = valid bit per port 0/1/2, bytes 4/5/6 = that port's state: bit 1 =
 *            mcmnd_rm_getportstate, bits 0..1 == 3 = "hold"): inject=902808ad>8028017c@...
 *            Triggers: the boot-time one-way messages to the Front queues 0x902808ad and
 *            0x90280964 (in 1 of 6 boots only the second was sent): inject=902808ad:90280964>...
 *            The byte values are an assumption, see STATUS.md Milestone 12.
 *            Several rules are joined with '+', each fires once; /<src> after the target sets
 *            the source word instead of the trigger, e.g. the companion LIRO sequencer's
 *            NID_LIROSEQUENCER_END (api 0x20a3, result 0) to IWrapperImaging's queue, which
 *            sequence_boot waits for with no timeout:
 *            +91170319>80020002/90bf0274@0600a3200000000000000000.
 *            !<dst>.<api> after the target (and /<src>) arms the rule: it fires on the first
 *            trigger message after each request to <dst> whose u16 at payload +2 is <api>
 *            (once per such request), e.g. the imaging "done" notify 0x2040 that waits for command 0x4073:
 *            +92b4086f>80020002/90030001!90030001.4073@060040200000000000000000),
 *            user=on (respond only when the reply queue is a process-local dynamic queue,
 *            low 16 bits 0x6000..0x7fff, i.e. a user-space requester; kernel modules use
 *            static queues such as 0x80920021 and are passed through).
 * Measured: acknowledging every request with a reply queue also acked kernel-module
 * requests (17x 0x9092083f from 0x80920021, ...) and the boot then died in an eMMC
 * timeout / "ALFReD : Fatal Error!" panic; acknowledging only user requesters did not.
 */
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define OFF_SND_MSG   0x3bf8
#define OFF_PUBLIC_BLR 0x3d94
#define OFF_FREE_MSG  0x4650
#define OFF_SND_HAVE_Q 0x3c78   /* osal_snd_msg: x19 = qid, x20 = queue object */
#define OFF_SYNC_ENTRY 0x3f18   /* __osal_snd_sync_msg(qid, payload, ..) */
#define OFF_SYNC_RET1  0x3f60   /* __osal_snd_sync_msg's two rets: x0 = status, sp as at entry */
#define OFF_SYNC_RET2  0x401c
#define OFF_SYNC_NOCB  0x40fc   /* after `mov w22, #-1020`: queue exists, no callback */

static uint64_t base = 0xffffff80005c9000ULL;
static GArray *status_words;   /* payload word indexes zeroed in the echo (default {1}) */
static FILE *logf;
static GArray *only, *deny, *sink, *trace, *syncok, *also, *raw, *keymap, *who, *uhook;
static GArray *ktrace;        /* ktrace=<va>: absolute kernel addresses (u64) */
static GArray *ktrace_op;
static bool lwalk;            /* lwalk=on: ltrace also prints the x29 frame chain */
static uint32_t rtc_w[3];     /* rtc=: reply words at payload +4, +8, +12; [0] = 0 if off */
static GArray *ltrace;        /* ltrace=<off>/<opcode>: {off, opcode} pairs, any user base */     /* expected 32-bit opcode per ktrace entry, 0 = any */
static GArray *syncdump;      /* syncdump=<qid>: request and reply of sync sends */
static struct { uint64_t sp, payload; uint32_t qid; } sd_pend[64];
static GArray *noreply;
static GArray *noreplyw;      /* [0] = qid, [1] = payload word index, then values */       /* [0] = qid, then u16 command codes (payload bytes 2..3) */
static uint32_t last_sync_qid[64];
static struct qemu_plugin_register *reg_x22, *reg_x19, *reg_x20, *reg_x21, *reg_x23, *reg_x25;
static uint32_t pending_src[64];   /* reply queues of echoes on their way to osal_snd_msg */
static GArray *sinkpass;           /* sinkpass=: messages that would be passed are freed */
static uint64_t n_sinkpass;

/* mccomp=<carrier>[:<carrier>...]@<mid>[:<mid>...]: stand-in for the codec completion that av-cam's
 * MC (category 0x2003) sends after its acknowledgement. When libInfraAvbbc receives an MC ack
 * (dataflow message: {0, 0xa0a0a0a0, u16 count, u16 0x14, u32 offset of the first message, ..};
 * that message has header u16 0x2003, u16 0x8201 and its raw mid u16 at +0xa in <mid>), a copy with
 * mid + 1 (midConvTableFromMc: ack 0x8501 -> comp 0x8502 for EncOpen) is queued for the receiving
 * queue and delivered on the next one-way message to a <carrier> queue, like inject=. Seen in
 * BizDataflowInfraReceiver::ReceiveASync at its memcpy of the osal message (.so offset 0x140ca8:
 * x1 = message, x2 = size, w21 = own queue, [x19 + 0x10] = source); av-cam's send does not pass
 * osal_uipc's osal_snd_msg. */
#define AVBBC_RCV_OFF 0x140ca8u
#define AVBBC_RCV_OP  0x97fd6dceu   /* bl memcpy */
static GArray *mccomp_carrier, *mccomp_mid;
static struct { uint32_t dst, src, len; uint8_t b[0x80]; } mccomp_q[16];
/* mccomp=...@<mid>[:...]@<cmd>[:...] (third field, optional): libmpr command codes (PayloadMpr
 * +2 of an MC command 0x02012003 sent by AVBBC's InfraAvbbcMsgManager::OsalSndMsg, .so offset
 * 0x1391b4, x1 = queue, x2 = message) that the plugin answers on its own with the ack (raw mid
 * 2 * cmd) and the comp (2 * cmd + 1), because av-cam's MC never answers them (EncStart = cmd 1,
 * REC blocker 2). Raw mid = 2 * cmd follows midConvTableFromMc (0/1 EncOpen, 2/3 EncStart,
 * 6/7 EncStop, 8/9 EncClose). Both replies are built from the last MC ack av-cam itself sent
 * (mc_tpl: its dataflow header and payload; EncOpen's ack arrives before any EncStart), with
 * status (payload +0x14) 0, msgid (+0x24) 0x4e0 and the request's view id (+0x1a), which
 * findSeqManagerByResponsePayload / isMatchViewId compare. Nothing is encoded. */
#define AVBBC_SND_OFF 0x1391b4u
#define AVBBC_SND_OP  0xd10683ffu   /* sub sp, sp, #0x1a0 */
static GArray *mccomp_full;
static struct { uint32_t dst, len, off; uint8_t b[0x80]; } mc_tpl;
static int mccomp_n;
static uint64_t mccomp_seen;
static GArray *fwd;           /* fwd=<from>><to>[:...]: {from, to} pairs */
static struct { uint32_t qid, n; uint64_t pa, len, blk; } cpdmm;   /* cpdmm=: n = allocs */
static struct { uint64_t fn, cb, hits; } pcidone;   /* pcidone=<pcidma_transfer_async>@<icdt cb> */
static GArray *set_rules;     /* {qid, word, value} triples, applied last */
static GArray *cp_rules;      /* {qid, from word, to word} triples, applied before zeroing */
static GArray *or_rules_g;      /* {qid, word, value} triples */
static bool user_only;
#define MAX_INJECT 4
static struct inject_rule {      /* inject=<rule>[+<rule>...] */
    GArray *trigger;
    uint32_t target, src;        /* src 0 = the trigger queue */
    uint32_t arm_dst, arm_api;   /* !<dst>.<api>: fire only after such a request was seen */
    GByteArray *bytes;
    bool done, armed;
} inject[MAX_INJECT];
static int n_inject;
static GMutex lock;
static uint64_t n_ack, n_pass, n_sink;
static GHashTable *pass_by_qid;

static struct qemu_plugin_register *reg_x[4], *reg_x29, *reg_x30, *reg_sp;

static bool is_public(uint32_t q)
{
    return (q & 0x80000000u) && (q & 0x70000000u);
}

static bool in_list(GArray *a, uint32_t q)
{
    for (guint i = 0; a && i < a->len; i++) {
        if (g_array_index(a, uint32_t, i) == q) {
            return true;
        }
    }
    return false;
}

static bool wanted(uint32_t q)
{
    return (!only || in_list(only, q)) && !in_list(deny, q);
}

static GArray *parse_qids(const char *v)
{
    g_auto(GStrv) q = g_strsplit(v, ":", -1);
    GArray *a = g_array_new(FALSE, FALSE, sizeof(uint32_t));

    for (int j = 0; q[j]; j++) {
        uint32_t x = g_ascii_strtoull(q[j], NULL, 16);
        g_array_append_val(a, x);
    }
    return a;
}

static uint64_t rd_reg(int i)
{
    g_autoptr(GByteArray) b = g_byte_array_new();
    uint64_t v = 0;

    if (qemu_plugin_read_register(reg_x[i], b) && b->len >= 8) {
        memcpy(&v, b->data, 8);
    }
    return v;
}

static void wr_reg(int i, uint64_t v)
{
    g_autoptr(GByteArray) b = g_byte_array_new();

    g_byte_array_append(b, (const guint8 *)&v, 8);
    qemu_plugin_write_register(reg_x[i], b);
}

static bool rd_u32(uint64_t va, uint32_t *v)
{
    g_autoptr(GByteArray) b = g_byte_array_new();

    if (!qemu_plugin_read_memory_vaddr(va, b, 4) || b->len < 4) {
        return false;
    }
    memcpy(v, b->data, 4);
    return true;
}

static uint64_t rd_handle(struct qemu_plugin_register *h);

static uint64_t rd_u64(uint64_t va)
{
    uint32_t lo = 0, hi = 0;

    rd_u32(va, &lo);
    rd_u32(va + 4, &hi);
    return (uint64_t)hi << 32 | lo;
}

/*
 * who=<qid>: log who sent a message to that queue: kernel return addresses from the frame
 * chain (x29) and, for a user-space sender, its PC/LR/SP from the pt_regs at the top of the
 * 16 KiB kernel stack (Linux 4.9 arm64: sizeof(pt_regs) = 0x140, pc at +0x100, x30 at +0xf0,
 * sp at +0xf8, x29 at +0xe8; user frames follow the x29 chain). Must be called with the lock held.
 */
static void log_sender(uint32_t dst)
{
    uint64_t sp = rd_handle(reg_sp), fp = rd_handle(reg_x29);

    fprintf(logf, "who   dst=%08x kernel", dst);
    for (int i = 0; i < 8 && fp >= 0xffffff8000000000ull; i++) {
        fprintf(logf, " %llx", (unsigned long long)rd_u64(fp + 8));
        fp = rd_u64(fp);
    }
    if (sp >= 0xffffff8000000000ull) {
        uint64_t regs = (sp | 0x3fffull) + 1 - 0x140;

        uint64_t ufp = rd_u64(regs + 0xe8);

        fprintf(logf, " | user pc=%llx lr=%llx sp=%llx frames", (unsigned long long)rd_u64(regs + 0x100),
                (unsigned long long)rd_u64(regs + 0xf0), (unsigned long long)rd_u64(regs + 0xf8));
        for (int i = 0; i < 12 && ufp && ufp < 0x8000000000ull; i++) {
            fprintf(logf, " %llx", (unsigned long long)rd_u64(ufp + 8));
            ufp = rd_u64(ufp);
        }
    }
    fprintf(logf, "\n");
}

static bool wr_u32(uint64_t va, uint32_t v)
{
    g_autoptr(GByteArray) b = g_byte_array_new();

    g_byte_array_append(b, (const guint8 *)&v, 4);
    return qemu_plugin_write_memory_vaddr(va, b);
}

static void hexlog(const char *tag, const uint8_t *b, uint32_t len)
{
    fprintf(logf, "%s", tag);
    for (uint32_t i = 0; i + 4 <= len; i += 4) {
        uint32_t w;

        memcpy(&w, b + i, 4);
        fprintf(logf, " %08x", w);
    }
    fprintf(logf, "\n");
}

/* queue one dataflow-wrapped MC message for delivery on the next carrier; lock held */
static void mc_queue(uint32_t dst, uint32_t src, const uint8_t *b, uint32_t len)
{
    if (mccomp_n >= 16) {
        if (logf) {
            fprintf(logf, "mccomp queue full (16): message for %08x dropped\n", dst);
        }
    } else {
        mccomp_q[mccomp_n].dst = dst;
        mccomp_q[mccomp_n].src = src;
        mccomp_q[mccomp_n].len = len;
        memcpy(mccomp_q[mccomp_n].b, b, len);
        mccomp_n++;
    }
}

static void enc_start(void);
static void enc_stop(void);

/* mccomp=...@...@<cmd>: AVBBC sends an MC command to av-cam (0x805700f9, or 0x805720f9 for view 1) */
static void on_avbbc_snd(unsigned int vcpu, void *udata)
{
    uint32_t dst = rd_reg(1), w0 = 0, w2 = 0, wv = 0, cmd;
    uint64_t m = rd_reg(2);

    if ((dst & ~0x2000u) != 0x805700f9u || !rd_u32(m, &w0) || w0 != 0x02012003u || !rd_u32(m + 8, &w2)) {
        return;
    }
    cmd = w2 >> 16;
    rd_u32(m + 8 + 0x18, &wv);
    g_mutex_lock(&lock);
    if (!mc_tpl.len) {
        /* no av-cam ack seen (e.g. -loadvm after EncOpen): use the EncOpen ack av-cam sent in
         * runs ms1..ms4 (to AVBBC's receiver 0x80550122, 72 bytes: dataflow header, offset 0x18,
         * then 82012003 00010030 ..., raw mid 0); only mid/status/view/msgid are rewritten */
        static const uint32_t tpl[18] = { 0x805700f9, 0xa0a0a0a0, 0x00480001, 0x18, 0x48, 0, 0x82012003,
                                          0x00010030, 0, 0, 0, 0, 0, 0, 0x20, 5, 0, 0x4e0 };

        mc_tpl.dst = 0x80550122u;
        mc_tpl.off = 0x18;
        mc_tpl.len = sizeof(tpl);
        memcpy(mc_tpl.b, tpl, sizeof(tpl));
    }
    if (logf) {
        fprintf(logf, "mcsim cmd %u to %08x view %u%s\n", cmd, dst, wv >> 16,
                !in_list(mccomp_full, cmd) ? " (left to av-cam)" : "");
    }
    if (cmd == 1 && in_list(mccomp_full, cmd)) {
        enc_start();
    } else if (cmd == 3) {
        enc_stop();       /* end entries go out before the EncStop ack/comp */
    }
    for (uint32_t raw = 2 * cmd; in_list(mccomp_full, cmd) && raw <= 2 * cmd + 1; raw++) {
        uint8_t b[0x80];
        uint32_t p = mc_tpl.off + 8, z = 0, msgid = 0x4e0;
        uint16_t r16 = raw, v16 = wv >> 16;

        memcpy(b, mc_tpl.b, mc_tpl.len);
        memcpy(b + mc_tpl.off + 0xa, &r16, 2);
        if (p + 0x28 <= mc_tpl.len) {
            memcpy(b + p + 0x14, &z, 4);
            memcpy(b + p + 0x1a, &v16, 2);
            memcpy(b + p + 0x24, &msgid, 4);
        }
        mc_queue(mc_tpl.dst, dst, b, mc_tpl.len);
        if (logf) {
            fprintf(logf, "mcsim queued raw %u for %08x src=%08x (%d pending)\n", raw, mc_tpl.dst, dst, mccomp_n);
        }
    }
    if (cmd == 1 && in_list(mccomp_full, cmd) && mc_tpl.len >= mc_tpl.off + 8 + 0x28) {
        /* the "dot thumbnail" done event libmpr waits for before it finalises a clip
         * (RecvWriterEvtStopCmp .so 0xdbe00: ThnmbnailControl +0x140 set, +0x15c not yet -> no
         * ProcessWriterEvtStopCmp; RecvCodecEvtDotThmEncCmp 0xdc108 runs it later): event 0x3002 =
         * ConvertAvconEvent(0x4e0, 0x48) (.so 0x27d7fc). Sent straight to libmpr's AVBBC queue
         * 0x80c70047 (where AVBBC forwards its 0x2c-byte notices, ExecCmd_Notify) as the payload
         * of the template with cmd 0x48, status 0 [assumed: on the camera a JPEG unit encodes the
         * thumbnail of the first frame; which AVBBC sequence sends this is not traced, and the
         * source queue 0x8055001f (AVBBC's own) is a guess]. Byte +0x1d = ThnmbnailControl id,
         * 0 in the template (compared with RecMngInfo +0x8b4 at 0xdc304). No thumbnail image is
         * produced here. */
        uint8_t t[0x2c] = { 0 };
        uint16_t c48 = 0x48;
        uint32_t z = 0;

        memcpy(t, mc_tpl.b + mc_tpl.off + 8, 0x28);
        memcpy(t + 2, &c48, 2);
        memcpy(t + 0x14, &z, 4);
        mc_queue(0x80c70047u, 0x8055001fu, t, sizeof(t));
        if (logf) {
            fprintf(logf, "mcsim queued thumbnail-done (0x4e0 cmd 0x48) for 80c70047 (%d pending)\n", mccomp_n);
        }
    }
    if (logf) {
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

/* libmpr Codec::EncOpen, memcpy of AvbbcApi_EncOpen into the message (.so 0x2810f4, x1 = struct,
 * fields already DMM physical addresses): +0 video ES, +8 size; +0x10 audio ES, +0x18 size;
 * +0x20 MetaInfo ring, +0x28 u16 count; +0x30 VideoInfo ring, +0x38 count; +0x40 AudioInfo ring,
 * +0x48 count; +0x50 libmpr read block (0x294); +0x58 encoder status block (0x330). */
#define MPR_ENCOPEN_OFF 0x2810f4u
#define MPR_ENCOPEN_OP  0x97f7e8afu  /* bl memcpy */
static uint64_t enc_api[12];

/* mcsim=<es file> (with mccomp=...@...@1:3): fake encoder output, so libmpr's XavcsMovieWriter has
 * something to write. The file (tools/mcsim_es.py) is a list of NALs with 4-byte big-endian
 * lengths: SPS, PPS, gray IDR, P-skip frame_num 1..15 (HEVC: VPS first, see mcsim_hevc). From EncStart (cmd 1) to EncStop (cmd 3)
 * the plugin fills the rings named by AvbbcApi_EncOpen (enc_api, guest physical addresses), at
 * most mcfps (default 25) frames per host second and never past libmpr's read indices:
 *   VideoInfo (0x60 bytes): +0 type (4 = parameter sets, 0 = IDR, 1 = P, 7 = end), +8 PA of the
 *     data in the video ES ring, +0x10 size, +0x18 u64 timestamp (90 kHz; FillStreamBuffer .so
 *     0x11f318 reads +0x18 as the low and +0x1c as the high word), +0x20 u64 second timestamp
 *     [assumed DTS, = PTS here since there are no B frames; earlier versions wrote the 32-bit
 *     value into all four words, so libmpr saw ts * (2^32 + 1)],
 *     +0x5a MetaInfo index; type 4 = parameter sets, read by libmpr .so 0x11beb8 (the loop that
 *     calls XavcsMovieWriter::GetParameterSetPerInfo 0x11bbac): data at +8, three groups one after
 *     the other, group g used only when flag bit g of +1 is set and its u8 count is not 0;
 *     A (ParameterSetType 2): u16 bytes +0x28, u8 count +0x2a, u8 id +0x2b; B (type 0, SPS):
 *     bytes +0x2c, count +0x2e, id +0x2f; C (type 1, PPS): bytes +0x30, count +0x32, id +0x33.
 *     The reader skips A's bytes (+0x28) to find B and B's bytes (+0x2c) to find C; it never reads
 *     +0x30. Each set inside a group is a 4-byte big-endian length + NAL (GetParameterSetPerInfo
 *     reads 4 bytes, byte-swaps them, then copies that many). An id already seen in the writer's
 *     per-group table (0x1176a8) is skipped. Here: A empty, B = SPS, C = PPS, +1 = 6;
 *   AudioInfo (0x48): +0 type, +8 u64 timestamp, +0x10 PA, +0x18 size (one entry per video
 *     frame, 1/mcfps s of 48 kHz 16-bit stereo LPCM zero bytes [assumed format], see enc_ainfo;
 *     WaitForAudioInfoAccumulation .so 0x11d1c0 derives each entry's duration from its size);
 *   MetaInfo (0x680): all zero (type 0), type 7 at the end;
 *   status block (enc_api[11]): +0 frame counter, +4/+8/+0x29c video/audio/meta write index
 *     (inclusive: index of the last written entry); read block (enc_api[10]) +0/+4/+0x290 =
 *     libmpr's read indices.
 * At EncStop the plugin writes a type 7 entry to all three rings before the ack/comp, so the
 * writer sees the end of the stream (a type 7 VideoInfo with marker bits 0 stops every user).
 * Entry 0 of each ring is filled as well (type 4 / zero audio / zero meta), in case a user's
 * read index starts at -1 instead of 0 [not traced]. Layouts from the libmpr disassembly
 * (STATUS Milestone 12); the stream format is a guess, nothing is really encoded. The default ES
 * (no --si/--hevc) is High 4:2:0 8-bit, while libmpr writes the camera mode (High 4:2:2 10-bit, profile 122) into the
 * avcC header [mismatch accepted: decoders follow the SPS]. Every IDR has idr_pic_id 0; H.264
 * only requires different ids for two IDR access units in a row, and P frames sit between them. */
static GPtrArray *mcsim_nal;
/* HEVC stream (XAVC HS): the mcsim file holds 19 NALs, the first an H.265 VPS (nal_unit_type 32),
 * from tools/mcsim_es.py --hevc. The type-4 VideoInfo then also fills group A (+1 = 7): libmpr's
 * hvc1 path (.so 0x21f6a4) maps ParameterSetType 2 -> hvcC array NAL 32 (VPS), 0 -> 33 (SPS),
 * 1 -> 34 (PPS); its avc1 path asserts on type 2, so H.264 files keep group A empty (+1 = 6).
 * One set per group: GetParameterSetPerInfo's skip path advances only 4 bytes, so count > 1 would
 * misalign. Picked from the file, not an option: the 18-NAL H.264 files behave as before. */
static bool mcsim_hevc;
/* filler data NAL header: H.264 type 12 (1 byte 0x0c); H.265 type 38 (2 bytes 0x4c 0x01:
 * layer 0, temporal_id_plus1 1) */
static void mcsim_filler_hdr(uint8_t *f)
{
    f[0] = mcsim_hevc ? 0x4c : 0x0c;
    if (mcsim_hevc) {
        f[1] = 0x01;
    }
}
static uint32_t mcsim_pad;     /* mcsim=<file>@<n>: n filler bytes (decimal) added to every IDR/P access unit */
/* At most this many VideoInfo entries ahead of libmpr's read index (read block +0). The writer
 * (XavcsMovieWriter::FillStreamBuffer) takes one frame per pass and each pass copies every
 * pending entry, so a backlog makes each pass slower (runs ms2..ms4, s6: 5 frames in the first
 * second, then one pass per 1, 2, 4, 6 s at 25 fps input). With this limit run s13 produced 78
 * frames in about 19 host seconds (about 4 per second), so the clip is recorded slower than
 * real time; its timestamps still say 25 fps. mcahead=<n> changes it: with XAVC S-I (run m4) the
 * writer read nothing with 4, because XavcsMovieWriter::WaitForVideoInfoAccumulation (.so 0x117994)
 * returns only once more than <its w2 argument> type 0/1 VideoInfo entries are pending
 * [that count for S-I was not read; 4 is below it]. */
static uint32_t mcsim_ahead = 4;
/* mcaudfree=1: while only the mcahead video cap blocks, keep writing audio entries at the stream
 * rate (enc.afr runs ahead of enc.frame; frames whose audio is already written skip it). Run
 * r4c_fh120b: at FHD 119.88p the writer waited for audio while the cap held video and audio, until
 * libmpr's 10 s timeout. [inference] A real audio encoder is not held back by the video backlog.
 * Default off: enc.afr then equals enc.frame at every enc_ainfo call, as before. */
static bool mcsim_audfree;
/* mcfps=<n>: frames per second of the fake stream. Timestamps step by 90000 / n, audio entries
 * hold 1/n s, and the plugin makes at most n frames per host second. libmpr computes the video
 * duration of a pass from the frame count and its own frame rate (WaitForVideoInfoAccumulation
 * .so 0x117aa4: count * 90000 * scale / rate) and matches audio to it by timestamp, so a 25 fps
 * stream under 50p settings disagrees with it (runs m13..m15: XAVC S 4K 50p wrote 2 frames).
 * [Assumed mechanism, static reading only: enc_start's extra audio entry keeps audio one entry
 * ahead; libmpr's LPCM path computes video - audio unsigned (0x11cdd0), which is 0 only while one
 * audio entry equals one frame.] Not detected from the guest: pass it for every non-25p mode. */
static uint32_t mcsim_fps = 25;
/* mcfps=<num>/<den>: fractional rates (24000/1001 for XAVC HS "24p", which libmpr's ConvertVPCToLevel
 * accepts only as 23.976 for HEVC 4K). 24000/1001 gives 8008 bytes = 2002 samples per frame; for
 * 30000/1001, 60000/1001 and 120000/1001 one frame is not whole samples and the audio entry sizes
 * alternate (see enc_ainfo), as real NTSC-rate LPCM does. Timestamps 90000 * n * den / num are
 * rounded down (3753 or 3754 ticks per frame at 23.976). */
static uint32_t mcsim_fps_den = 1;
/* mcalign=on: pad every IDR/P access unit with a filler NAL to a multiple of 256 bytes, the
 * alignment es_put leaves between frames in the ES ring. Needed for XAVC S-I (runs m5, m6): that
 * writer stored the ring bytes from the first frame on as one block (padding included) while the
 * sample table assumes back-to-back frames, so every sample after the first pointed into padding
 * [the S-I copy routine itself was not traced; long GOP copies per frame and needs no padding]. */
static bool mcsim_align;
static struct {
    bool on;
    uint32_t frame, vwi, awi, mwi;
    uint32_t afr;          /* audio entries made; = frame unless mcaudfree=1 */
    uint64_t ves, aes;
    int64_t t0;
} enc;

static void hw_wr(uint64_t pa, const void *p, uint32_t len)
{
    g_autoptr(GByteArray) b = g_byte_array_new();

    g_byte_array_append(b, p, len);
    if (qemu_plugin_write_memory_hwaddr(pa, b) != QEMU_PLUGIN_HWADDR_OPERATION_OK && logf) {
        fprintf(logf, "mcsim write failed at %" PRIx64 "\n", pa);
    }
}

static uint32_t hw_rd32(uint64_t pa)
{
    g_autoptr(GByteArray) b = g_byte_array_new();
    uint32_t v = 0;

    if (qemu_plugin_read_memory_hwaddr(pa, b, 4) == QEMU_PLUGIN_HWADDR_OPERATION_OK) {
        memcpy(&v, b->data, 4);
    }
    return v;
}

/* copy len bytes into an ES ring (base, size), contiguous (wraps to the start); returns the PA */
static uint64_t es_put(uint64_t *pos, uint64_t base, uint64_t size, const void *p, uint32_t len)
{
    if (len > size) {          /* would run past the ring into other DMM memory: write nothing */
        if (logf) {
            fprintf(logf, "mcsim: %u bytes do not fit the ES ring (size %" PRIx64 "), not written\n", len, size);
        }
        return base;
    }
    if (*pos + len > size) {
        *pos = 0;
    }
    uint64_t pa = base + *pos;

    if (p) {
        hw_wr(pa, p, len);
    } else {
        g_autofree void *z = g_malloc0(len);

        hw_wr(pa, z, len);
    }
    *pos += (len + 0xff) & ~0xffull;
    return pa;
}

static uint32_t ring_n(int i)
{
    return (uint32_t)(enc_api[i] & 0xffff);
}

/* write VideoInfo entry idx of type t; lock held */
static void enc_vinfo(uint32_t idx, uint8_t t)
{
    uint8_t e[0x60] = { t };
    uint64_t ts = 90000ull * mcsim_fps_den * enc.frame / mcsim_fps;
    uint32_t sz = 0;
    uint64_t pa = 0;

    if (t == 4) {          /* [group A = VPS,] group B = SPS, group C = PPS, each with its 4-byte length */
        GByteArray *v = mcsim_hevc ? g_ptr_array_index(mcsim_nal, 0) : NULL;
        GByteArray *s = g_ptr_array_index(mcsim_nal, mcsim_hevc), *p = g_ptr_array_index(mcsim_nal, 1 + mcsim_hevc);
        g_autoptr(GByteArray) b = g_byte_array_new();
        uint16_t lb = s->len;

        if (v) {
            uint16_t la = v->len;

            g_byte_array_append(b, v->data, v->len);
            memcpy(e + 0x28, &la, 2);
            e[0x2a] = 1;
        }
        g_byte_array_append(b, s->data, s->len);
        g_byte_array_append(b, p->data, p->len);
        sz = b->len;
        pa = es_put(&enc.ves, enc_api[0], enc_api[1], b->data, sz);
        uint16_t lp = p->len;

        e[1] = v ? 7 : 6;
        memcpy(e + 0x2c, &lb, 2);
        e[0x2e] = 1;
        memcpy(e + 0x30, &lp, 2);   /* not read by libmpr (see above), filled for consistency */
        e[0x32] = 1;
    } else if (t <= 1) {
        GByteArray *n = g_ptr_array_index(mcsim_nal, 2 + mcsim_hevc + enc.frame % 16);
        g_autoptr(GByteArray) b = g_byte_array_new();

        g_byte_array_append(b, n->data, n->len);
        if (mcsim_pad >= 8) {
            /* filler data NAL (type 12: 0x0c, 0xff..., rbsp stop bit 0x80) with its 4-byte length,
             * so the AU is mcsim_pad bytes longer; libmpr only writes to the card once a whole
             * write unit ([writer+0x90c], checked at .so 0x11f210) of stream data is buffered */
            uint32_t fl = mcsim_pad - 4, be = GUINT32_TO_BE(fl);
            g_autofree uint8_t *f = g_malloc(fl);

            memset(f, 0xff, fl);
            mcsim_filler_hdr(f);
            f[fl - 1] = 0x80;
            g_byte_array_append(b, (guint8 *)&be, 4);
            g_byte_array_append(b, f, fl);
        }
        if (mcsim_align && b->len % 256) {
            uint32_t fl = 256 - b->len % 256, be;

            fl += fl < 6u + mcsim_hevc ? 256 : 0;  /* 4-byte length + filler header + 0x80 at least */
            be = GUINT32_TO_BE(fl - 4);
            g_autofree uint8_t *f = g_malloc(fl - 4);

            memset(f, 0xff, fl - 4);
            mcsim_filler_hdr(f);
            f[fl - 5] = 0x80;
            g_byte_array_append(b, (guint8 *)&be, 4);
            g_byte_array_append(b, f, fl - 4);
        }
        sz = b->len;
        pa = es_put(&enc.ves, enc_api[0], enc_api[1], b->data, sz);
    }
    uint16_t mi = enc.mwi;

    memcpy(e + 8, &pa, 8);
    memcpy(e + 0x10, &sz, 4);
    memcpy(e + 0x18, &ts, 8);
    memcpy(e + 0x20, &ts, 8);
    memcpy(e + 0x5a, &mi, 2);
    hw_wr(enc_api[6] + 0x60ull * idx, e, sizeof(e));
}

static void enc_ainfo(uint32_t idx, uint8_t t)
{
    uint8_t e[0x48] = { t };
    uint64_t ts = 90000ull * mcsim_fps_den * enc.afr / mcsim_fps;
    /* sample count of frame n = S(n+1) - S(n), S(n) = 48000 * n * den / num rounded down: constant when 1/fps s
     * is whole samples (every rate accepted before, so their sizes are unchanged), otherwise it alternates
     * (59.94p: 800/801 samples, 801 * 4 + 800 = 4004 per 5 frames), so audio keeps pace with the timestamps */
    uint64_t s0 = 48000ull * mcsim_fps_den * enc.afr / mcsim_fps;
    uint32_t sz = t == 7 ? 0 : (48000ull * mcsim_fps_den * (enc.afr + 1) / mcsim_fps - s0) * 4;
    uint64_t pa = t == 7 ? 0 : es_put(&enc.aes, enc_api[2], enc_api[3], NULL, sz);

    memcpy(e + 8, &ts, 8);
    memcpy(e + 0x10, &pa, 8);
    memcpy(e + 0x18, &sz, 4);
    hw_wr(enc_api[8] + 0x48ull * idx, e, sizeof(e));
}

static void enc_minfo(uint32_t idx, uint8_t t)
{
    g_autofree uint8_t *e = g_malloc0(0x680);

    e[0] = t;
    hw_wr(enc_api[4] + 0x680ull * idx, e, 0x680);
}

static void enc_publish(void)
{
    uint32_t c = enc.frame;

    hw_wr(enc_api[11] + 4, &enc.vwi, 4);
    hw_wr(enc_api[11] + 8, &enc.awi, 4);
    hw_wr(enc_api[11] + 0x29c, &enc.mwi, 4);
    hw_wr(enc_api[11], &c, 4);
}

/* free entries in a ring with write index wi and libmpr read index at read block + roff */
static uint32_t ring_free(int i, uint32_t wi, uint32_t roff)
{
    uint32_t n = ring_n(i), rp = hw_rd32(enc_api[10] + roff);

    return n ? n - 1 - (wi + n - rp % n) % n : 0;
}

/* lock held */
static void enc_start(void)
{
    if (!mcsim_nal || !enc_api[11] || !ring_n(5) || !ring_n(7) || !ring_n(9)) {
        if (logf) {
            fprintf(logf, "mcsim encoder not started (no EncOpen api seen or no mcsim= file)\n");
        }
        return;
    }
    enc.vwi = hw_rd32(enc_api[11] + 4);
    enc.awi = hw_rd32(enc_api[11] + 8);
    enc.mwi = hw_rd32(enc_api[11] + 0x29c);
    enc.frame = 0;
    enc.afr = 0;
    enc.t0 = g_get_monotonic_time();
    if (!enc.vwi && !enc.awi && !enc.mwi) {
        enc_vinfo(0, 4);
        enc_ainfo(0, 0);
        enc_minfo(0, 0);
    }
    enc.on = true;
    if (logf) {
        fprintf(logf, "mcsim encoder start: wi v=%u a=%u m=%u, rp v=%u a=%u m=%u, rings n=%u/%u/%u, ES %" PRIx64
                " size %" PRIx64 " / %" PRIx64 " size %" PRIx64 "\n", enc.vwi, enc.awi, enc.mwi,
                hw_rd32(enc_api[10]), hw_rd32(enc_api[10] + 4), hw_rd32(enc_api[10] + 0x290),
                ring_n(7), ring_n(9), ring_n(5), enc_api[0], enc_api[1], enc_api[2], enc_api[3]);
    }
}

static void enc_tick(void)
{
    if (!enc.on) {
        return;
    }
    g_mutex_lock(&lock);
    for (int k = 0; enc.on && k < 4 && (g_get_monotonic_time() - enc.t0) * mcsim_fps / mcsim_fps_den / 1000000 >= enc.frame; k++) {
        bool gop = !(enc.frame % 16);

        if (ring_free(7, enc.vwi, 0) < (gop ? 2u : 1u) || ring_free(9, enc.awi, 4) < 1 ||
            ring_free(5, enc.mwi, 0x290) < 1) {
            break;                              /* libmpr has not caught up yet */
        }
        if (ring_n(7) - 1 - ring_free(7, enc.vwi, 0) >= mcsim_ahead) {
            if (mcsim_audfree && (g_get_monotonic_time() - enc.t0) * mcsim_fps / mcsim_fps_den / 1000000 >= enc.afr) {
                enc.awi = (enc.awi + 1) % ring_n(9);
                enc_ainfo(enc.awi, 0);
                enc.afr++;
                enc_publish();
                if (logf && !(enc.afr % 25)) {
                    fprintf(logf, "mcsim audio-only %u (frame %u): wi v=%u a=%u, rp v=%u a=%u\n", enc.afr, enc.frame,
                            enc.vwi, enc.awi, hw_rd32(enc_api[10]), hw_rd32(enc_api[10] + 4));
                    fflush(logf);
                }
                continue;
            }
            break;                              /* libmpr has not caught up yet */
        }
        if (gop) {
            enc.vwi = (enc.vwi + 1) % ring_n(7);
            enc_vinfo(enc.vwi, 4);
        }
        enc.mwi = (enc.mwi + 1) % ring_n(5);
        enc_minfo(enc.mwi, 0);
        enc.vwi = (enc.vwi + 1) % ring_n(7);
        enc_vinfo(enc.vwi, gop ? 0 : 1);
        if (enc.afr <= enc.frame) {             /* mcaudfree=1 may have written it already */
            enc.awi = (enc.awi + 1) % ring_n(9);
            enc_ainfo(enc.awi, 0);
            enc.afr = enc.frame + 1;
        }
        enc.frame++;
        enc_publish();
        if (logf && (enc.frame <= 3 || !(enc.frame % 25))) {
            fprintf(logf, "mcsim frame %u: wi v=%u a=%u m=%u, rp v=%u a=%u m=%u\n", enc.frame, enc.vwi, enc.awi,
                    enc.mwi, hw_rd32(enc_api[10]), hw_rd32(enc_api[10] + 4), hw_rd32(enc_api[10] + 0x290));
            fflush(logf);
        }
    }
    g_mutex_unlock(&lock);
}

/* lock held */
static void enc_stop(void)
{
    if (!enc.on) {
        return;
    }
    enc.on = false;
    enc.vwi = (enc.vwi + 1) % ring_n(7);
    enc_vinfo(enc.vwi, 7);
    enc.awi = (enc.awi + 1) % ring_n(9);
    enc_ainfo(enc.awi, 7);
    enc.mwi = (enc.mwi + 1) % ring_n(5);
    enc_minfo(enc.mwi, 7);
    enc_publish();
    if (logf) {
        fprintf(logf, "mcsim encoder stop after %u frames: type 7 at v=%u a=%u m=%u\n", enc.frame, enc.vwi,
                enc.awi, enc.mwi);
    }
}

/* XavcsMovieWriter::DataCopy (.so 0x118344), at its final memcpy (0x118410, ldr x1, [x23]): the
 * DMA (DmacLib vtable +0x10 add, +0x20 run) from the ES ring areas to the bounce buffer has
 * returned success, and the bounce buffer is copied to the caller. Only GetParameterSetPerInfo
 * uses DataCopy (to read each parameter set's 4-byte length, then its bytes). Measured (run p1):
 * the 4-byte length read gave 0 although the VideoInfo entry and the ES held the SPS, so the
 * avcC got one SPS of length 0 and no PPS. This libmpr DMA path is not modelled by the machine
 * [which DMAC DmacLib drives is not traced]. Stand-in (with mcsim=): do the copy here. Registers:
 * x25 = vector of areas (0x18 bytes: +0 address, +8 size, +0x10 offset; DMA source = +0 - +0x10,
 * the guest physical address, as DataCopy passes it), x23 = bounce area (+0 user VA, which the
 * memcpy reads). The areas are written one after the other from the bounce start. */
#define MPR_DATACOPY_OFF 0x118410u
#define MPR_DATACOPY_OP  0xf94002e1u  /* ldr x1, [x23] */
static void on_mpr_datacopy(unsigned int vcpu, void *udata)
{
    uint64_t v = rd_handle(reg_x25), bva = rd_u64(rd_handle(reg_x23)), o = 0;
    uint64_t a = rd_u64(v), end = rd_u64(v + 8);
    static int logged;

    for (int i = 0; a < end && i < 16; a += 0x18, i++) {
        uint64_t src = rd_u64(a) - rd_u64(a + 0x10), n = rd_u64(a + 8);
        g_autoptr(GByteArray) b = g_byte_array_new();

        if (!n || n > 0x100000 ||
            qemu_plugin_read_memory_hwaddr(src, b, n) != QEMU_PLUGIN_HWADDR_OPERATION_OK) {
            break;
        }
        qemu_plugin_write_memory_vaddr(bva + o, b);
        if (logf && logged < 8) {
            uint32_t w = 0;

            memcpy(&w, b->data, n < 4 ? n : 4);
            g_mutex_lock(&lock);
            fprintf(logf, "mcsim datacopy %" PRIx64 " -> va %" PRIx64 ", %" PRIu64 " bytes, first word %08x\n", src,
                    bva + o, n, GUINT32_FROM_BE(w));
            fflush(logf);
            g_mutex_unlock(&lock);
            logged++;
        }
        o += n;
    }
}

/* mcthm=<main.jpg>[@<small.jpg>]: stand-in for the thumbnail JPEG encoder. libmpr writes
 * THMBNL/C0001T01.JPG in stillrecord::record_xavc_thm (.so 0xe2ea8) with one Fsys_Write (0xe3080,
 * x1 = buffer VA, x2 = size): SOI + APP1 Exif (main image 1280x720 in the Exif IFD, IFD1 thumbnail
 * offset/length 0x201/0x202), then the encoder's JPEG data. Measured (runs fh100, fh25): the APP1
 * is valid, everything after it (and the IFD1 thumbnail area) is zero, because no JPEG unit is
 * modelled and the plugin's "thumbnail done" notice (see on_avbbc_snd) carries no image.
 * Here, only when the buffer starts with ff d8 ff e1 and the first 16 bytes after the APP1 are
 * zero: the main file minus its SOI/APP0/COM goes right after the APP1, the small file (whole,
 * minus APP0/COM) into the IFD1 area when it fits; the zeros after EOI stay (decoders stop at EOI).
 * shortcut: written at the file write, not where the encoder would put it (that buffer and the
 * size field libmpr reads at RecvCodecEvtDotThmEncCmp 0xdc240, [MovieRecInfo+0x910]+0x40, are not
 * traced), so the file keeps libmpr's fixed size; upgrade when the encoder output area is known. */
#define MPR_THMWRITE_OFF 0xe3080u
#define MPR_THMWRITE_OP  0x97fe6398u  /* bl Fsys_Write */
static GByteArray *mcthm_main, *mcthm_small;

/* JPEG file -> segments after SOI without APP0 (JFIF) and COM; NULL if not a JPEG */
static GByteArray *mcthm_strip(const guint8 *d, gsize len)
{
    gsize i = 2;
    GByteArray *b;

    if (len < 4 || d[0] != 0xff || d[1] != 0xd8) {
        return NULL;
    }
    while (i + 4 <= len && d[i] == 0xff && (d[i + 1] == 0xe0 || d[i + 1] == 0xfe)) {
        i += 2 + (d[i + 2] << 8 | d[i + 3]);
    }
    if (i + 4 > len || d[i] != 0xff) {
        return NULL;
    }
    b = g_byte_array_new();
    g_byte_array_append(b, d + i, len - i);
    return b;
}

static void on_mpr_thmwrite(unsigned int vcpu, void *udata)
{
    uint64_t va = rd_reg(1);
    uint32_t size = rd_reg(2), app1, off, tiff = 12, ifd, n, t1o = 0, t1n = 0;
    g_autoptr(GByteArray) h = g_byte_array_new();
    const guint8 *d;
    bool small = false;

    if (!qemu_plugin_read_memory_vaddr(va, h, size < 0x10000 ? size : 0x10000) || h->len < 0x40) {
        return;
    }
    d = h->data;
    app1 = d[4] << 8 | d[5];
    off = 4 + app1;
    if (d[0] != 0xff || d[1] != 0xd8 || d[2] != 0xff || d[3] != 0xe1 || off + 16 > h->len ||
        (uint64_t)off + mcthm_main->len > size) {
        return;
    }
    for (int i = 0; i < 16; i++) {
        if (d[off + i]) {
            return;                             /* something already wrote image data */
        }
    }
    qemu_plugin_write_memory_vaddr(va + off, mcthm_main);
    /* IFD1 (little-endian TIFF after "Exif\0\0"): next-IFD pointer of IFD0, tags 0x201/0x202 */
    if (mcthm_small && !memcmp(d + 6, "Exif\0\0II", 8)) {
        /* all offsets in 64 bits (the 32-bit IFD fields come from the file and could wrap a 32-bit sum) */
        uint64_t p = tiff + (uint64_t)(d[tiff + 4] | d[tiff + 5] << 8 | d[tiff + 6] << 16 | (uint32_t)d[tiff + 7] << 24);

        if (p + 2 <= off) {
            n = d[p] | d[p + 1] << 8;
            p += 2 + 12 * (uint64_t)n;
            ifd = p + 4 <= off ? d[p] | d[p + 1] << 8 | d[p + 2] << 16 | (uint32_t)d[p + 3] << 24 : 0;
            p = tiff + (uint64_t)ifd;
            if (ifd && p + 2 <= off) {
                n = d[p] | d[p + 1] << 8;
                for (uint32_t k = 0; k < n && p + 2 + 12 * ((uint64_t)k + 1) <= off; k++) {   /* checked before e[] is read */
                    const guint8 *e = d + p + 2 + 12 * k;
                    uint32_t tag = e[0] | e[1] << 8, v = e[8] | e[9] << 8 | e[10] << 16 | (uint32_t)e[11] << 24;

                    if (tag == 0x201) {
                        t1o = v;
                    } else if (tag == 0x202) {
                        t1n = v;
                    }
                }
            }
        }
        if (t1o && mcthm_small->len <= t1n && (uint64_t)tiff + t1o + t1n <= off) {
            qemu_plugin_write_memory_vaddr(va + tiff + t1o, mcthm_small);
            small = true;
        }
    }
    g_mutex_lock(&lock);
    if (logf) {
        fprintf(logf, "mcthm wrote %u-byte JPEG at file offset 0x%x of %u, IFD1 thumbnail %s (0x%x, 0x%x)\n",
                mcthm_main->len, off, size, small ? "written" : "not written", t1o, t1n);
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

/* cpwidget=<plane file>: stand-in for the companion's TC/UB/counter widget (cpapp-b.bin
 * cpActTcubWidgetService). appFw draws no counter itself: view_mp_tcub::send_to_mp_distributor
 * (appFw.so 0x1c51970) stores a 28-byte block of type 0x14 in the mp distributor table
 * (0x1bca6d0), and 0x1bca780 sends the whole table to the CP queue 0x9088076b as {u32 0, u32
 * total} then {u32 type, u32 size, data} entries; cpapp-b's CP_Distributor hands it to its widget
 * services, which draw on the CP's own OSD plane (mixed with the main OSD by the CP's display
 * output, cpapp-b "Mix Addr"). Block words: +0x14 = display type 0/1/2 (= appFw's
 * tc_ub_display_setting, through translator_mp_tcub 0x2839478 and the switch in 0x1c51970) or 3 =
 * hidden. The plugin keeps the last block and writes a 640x480 RGBA4444 plane (the GPE surface
 * format, alpha 0 = transparent) with the text to <plane file> whenever the text changes;
 * tools/gpe_surface_png.py --cp composes it over the surface.
 * [assumption] type 0 = Counter, 1 = TC, 2 = U-Bit (the menu's order); Counter = mcsim frames of
 * the current/last clip / mcfps (the CP counts the frames it records, cpapp-b "rec_frame_cnt");
 * TC = the same frames from 00:00:00:00 (appFw sends regen TC 0:0:0:0 at REC, ulog), frame
 * field in 25/30 units; U-Bit = 00 00 00 00. Position, 5x7 font and colours are the plugin's own
 * [not traced: cpapp-b widget_layout / cpImg.dat]. */
static char *cpw_path;
static uint32_t cpw_tcub[7];
static bool cpw_have;
static char cpw_last[16] = "?";
static const uint8_t cpw_font[12][7] = {   /* 5x7, bit 4 = left column: 0-9, ':', ' ' */
    {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14}, {14, 17, 1, 2, 4, 8, 31},
    {31, 2, 4, 2, 1, 17, 14}, {2, 6, 10, 18, 31, 2, 2}, {31, 16, 30, 1, 1, 17, 14},
    {6, 8, 16, 30, 17, 17, 14}, {31, 1, 2, 4, 8, 8, 8}, {14, 17, 17, 14, 17, 17, 14},
    {14, 17, 17, 15, 1, 2, 12}, {0, 12, 12, 0, 12, 12, 0}, {0, 0, 0, 0, 0, 0, 0},
};

/* payload of a message to 0x9088076b: keep the type 0x14 block. Called with `lock` held (cpw_tcub,
 * cpw_last and logf are shared between vCPUs under -accel tcg,thread=multi) */
static void cpw_parse(uint64_t payload)
{
    uint32_t total = 0, off = 8;

    rd_u32(payload + 4, &total);
    if (total > 0x4000) {
        return;
    }
    while (off + 8 <= total + 8) {
        uint32_t type = 0, size = 0;

        rd_u32(payload + off, &type);
        rd_u32(payload + off + 4, &size);
        if (size > total) {
            return;
        }
        if (type == 0x14 && size >= 28) {
            uint32_t w[7] = {0};

            for (int i = 0; i < 7; i++) {
                rd_u32(payload + off + 8 + 4 * i, &w[i]);
            }
            w[6] &= 0xff;
            if (!cpw_have || memcmp(w, cpw_tcub, sizeof(w))) {
                memcpy(cpw_tcub, w, sizeof(w));
                cpw_have = true;
                if (logf) {
                    fprintf(logf, "cpwidget tcub block: %08x %08x %08x %08x %08x type=%u %02x (total %u)\n", w[0],
                            w[1], w[2], w[3], w[4], w[5], w[6], total);
                    fflush(logf);
                }
            }
        }
        off += 8 + size;
    }
}

/* cpwidget= text step, with `lock` held: builds the text; returns 0 when it is unchanged since the last
 * call, else a new sequence number, with the text in t[16] and the log line in msg[96] */
static uint32_t cpw_seq, cpw_wseq;   /* cpw_seq under `lock`; cpw_wseq under cpw_wlock */
static GMutex cpw_wlock;
static uint32_t cpw_update(char *t, char *msg)
{
    uint32_t f = enc.frame, fps = (mcsim_fps + mcsim_fps_den / 2) / mcsim_fps_den, base = fps ? fps : 25;
    uint32_t s = fps ? f / fps : 0;

    t[0] = 0;
    while (base > 30) {
        base /= 2;      /* 50/100 -> 25, 60/120 -> 30 */
    }
    if (cpw_have && cpw_tcub[5] == 0) {
        snprintf(t, 16, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
    } else if (cpw_have && cpw_tcub[5] == 1) {
        snprintf(t, 16, "%02u:%02u:%02u:%02u", s / 3600 % 24, s / 60 % 60, s % 60,
                 fps ? f % fps / (fps / base) : 0);
    } else if (cpw_have && cpw_tcub[5] == 2) {
        snprintf(t, 16, "00 00 00 00");
    }
    if (!strcmp(t, cpw_last)) {
        return 0;
    }
    strcpy(cpw_last, t);
    snprintf(msg, 96, "cpwidget drew \"%s\" (frame %u, mcfps %u/%u, rec %d)\n", t, f, mcsim_fps, mcsim_fps_den,
             enc.on);
    return ++cpw_seq;
}

/* cpwidget= draw step, WITHOUT `lock` held (about one plane file write per frame in TC mode): draws t
 * into a 640x480 plane and writes it, unless a newer text (higher seq) was written already */
static void cpw_write(uint32_t seq, const char *t, const char *msg)
{
    enum { W = 640, H = 480, SC = 3, X0 = 320, Y0 = 350 };   /* [assumption] position */
    static uint16_t p[W * H];                                /* under cpw_wlock */
    int n = strlen(t), cw = 6 * SC, x0 = X0 - n * cw / 2;

    g_mutex_lock(&cpw_wlock);
    if (seq <= cpw_wseq) {
        g_mutex_unlock(&cpw_wlock);
        return;
    }
    cpw_wseq = seq;
    memset(p, 0, sizeof(p));
    for (int pass = 0; pass < 2; pass++) {          /* black 1-px outline, then white */
        for (int i = 0; i < n; i++) {
            int g = t[i] == ':' ? 10 : t[i] == ' ' ? 11 : t[i] - '0';

            for (int r = 0; r < 7 * SC; r++) {
                for (int c = 0; c < 5 * SC; c++) {
                    if (!(cpw_font[g][r / SC] >> (4 - c / SC) & 1)) {
                        continue;
                    }
                    for (int dy = pass ? 0 : -1; dy <= (pass ? 0 : 1); dy++) {
                        for (int dx = pass ? 0 : -1; dx <= (pass ? 0 : 1); dx++) {
                            int x = x0 + i * cw + c + dx, y = Y0 + r + dy;

                            if (x >= 0 && x < W && y >= 0 && y < H) {
                                p[y * W + x] = pass ? 0xffff : 0x000f;
                            }
                        }
                    }
                }
            }
        }
    }
    g_file_set_contents(cpw_path, (const char *)p, sizeof(p), NULL);
    g_mutex_lock(&lock);                            /* order: cpw_wlock, then lock (never the reverse) */
    if (logf) {
        fputs(msg, logf);
        fflush(logf);
    }
    g_mutex_unlock(&lock);
    g_mutex_unlock(&cpw_wlock);
}

static void on_mpr_encopen(unsigned int vcpu, void *udata)
{
    uint64_t a = rd_reg(1);

    g_mutex_lock(&lock);
    for (int i = 0; i < 12; i++) {
        enc_api[i] = rd_u64(a + 8 * i);
    }
    if (logf) {
        fprintf(logf, "mcsim EncOpen api:");
        for (int i = 0; i < 12; i++) {
            fprintf(logf, " +%x=%" PRIx64, 8 * i, enc_api[i]);
        }
        fprintf(logf, "\n");
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

static void on_snd_mccomp(unsigned int vcpu, void *udata)
{
    uint64_t pl = rd_reg(1);
    uint32_t dst = rd_handle(reg_x21), size = rd_reg(2), w1 = 0, off = 0, w0 = 0, w2 = 0, src = 0;

    if (!rd_u32(pl + 4, &w1) || w1 != 0xa0a0a0a0u || !rd_u32(pl + 0xc, &off) || off > size || size - off < 0xc ||
        !rd_u32(pl + off, &w0) || w0 != 0x82012003u || !rd_u32(pl + off + 8, &w2)) {
        return;
    }
    if (mccomp_full && size <= sizeof(mc_tpl.b) && !((w2 >> 16) & 1)) {   /* keep the last ack as template */
        g_mutex_lock(&lock);
        bool first = !mc_tpl.len;

        mc_tpl.dst = dst;
        mc_tpl.len = size & ~3u;
        mc_tpl.off = off;
        for (uint32_t i = 0; i < mc_tpl.len; i += 4) {
            uint32_t w = 0;

            rd_u32(pl + i, &w);
            memcpy(mc_tpl.b + i, &w, 4);
        }
        if (logf && first) {
            hexlog("mcsim template", mc_tpl.b, mc_tpl.len);
        }
        g_mutex_unlock(&lock);
    }
    if (!in_list(mccomp_mid, w2 >> 16)) {
        return;
    }
    rd_u32(rd_handle(reg_x19) + 0x10, &src);
    g_mutex_lock(&lock);
    mccomp_seen++;
    if (mccomp_n < 16 && size >= 0xc && size <= sizeof(mccomp_q[0].b)) {
        mccomp_q[mccomp_n].dst = dst;
        mccomp_q[mccomp_n].src = src;
        mccomp_q[mccomp_n].len = size;
        for (uint32_t i = 0; i < size; i += 4) {
            uint32_t w = 0;

            rd_u32(pl + i, &w);
            memcpy(mccomp_q[mccomp_n].b + i, &w, 4);
        }
        mccomp_q[mccomp_n].b[off + 0xa]++;   /* ack mid (even) -> comp mid */
        mccomp_n++;
    }
    if (logf) {
        fprintf(logf, "mccomp ack dst=%08x src=%08x mid=%x size=%u -> comp queued (%d pending)\n", dst, src,
                w2 >> 16, size, mccomp_n);
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

static void on_public_blr(unsigned int vcpu, void *udata)
{
    uint32_t dst = rd_reg(0);
    uint64_t payload = rd_reg(1);
    uint32_t src = 0, w0 = 0, w1 = 0, w2 = 0, w3 = 0;

    rd_u32(payload - 0xc, &src);
    rd_u32(payload, &w0);
    rd_u32(payload + 4, &w1);
    rd_u32(payload + 8, &w2);
    rd_u32(payload + 12, &w3);

    enc_tick();       /* mcsim=: one-way sends are frequent enough to pace the fake encoder */
    if (cpw_path) {   /* cpwidget=: before any rule reuses the message buffer; text under the lock, file write outside */
        char cpw_t[16], cpw_msg[96];
        uint32_t cpw_s;

        g_mutex_lock(&lock);
        if (dst == 0x9088076bu) {
            cpw_parse(payload);
        }
        cpw_s = cpw_update(cpw_t, cpw_msg);
        g_mutex_unlock(&lock);
        if (cpw_s) {
            cpw_write(cpw_s, cpw_t, cpw_msg);
        }
    }
    g_mutex_lock(&lock);
    for (int r = 0; r < n_inject; r++) {
        if (inject[r].arm_dst == dst && (w0 >> 16) == inject[r].arm_api) {
            inject[r].armed = true;
            if (logf) {
                fprintf(logf, "inject rule %d armed by dst=%08x api=%04x\n", r, dst, w0 >> 16);
            }
        }
    }
    if (noreply && noreply->len && g_array_index(noreply, uint32_t, 0) == dst) {
        for (guint i = 1; i < noreply->len; i++) {
            if (g_array_index(noreply, uint32_t, i) == (w0 >> 16)) {
                /* the sender does not wait for a reply: consume the message */
                n_sink++;
                if (logf) {
                    fprintf(logf, "drop  dst=%08x cmd=%04x (no-reply command)\n", dst, w0 >> 16);
                }
                g_mutex_unlock(&lock);
                wr_reg(2, base + OFF_FREE_MSG);
                return;
            }
        }
    }
    if (noreplyw && noreplyw->len > 2 && g_array_index(noreplyw, uint32_t, 0) == dst) {
        uint32_t w = 0;

        rd_u32(payload + 4 * g_array_index(noreplyw, uint32_t, 1), &w);
        for (guint i = 2; i < noreplyw->len; i++) {
            if (g_array_index(noreplyw, uint32_t, i) == w) {
                n_sink++;
                if (logf) {
                    fprintf(logf, "drop  dst=%08x word=%08x (no-reply value)\n", dst, w);
                }
                g_mutex_unlock(&lock);
                wr_reg(2, base + OFF_FREE_MSG);
                return;
            }
        }
    }
    if (mccomp_n && in_list(mccomp_carrier, dst)) {
        uint32_t size = 0;

        rd_u32(payload - 8, &size);
        if (size >= mccomp_q[0].len) {     /* the carrier block must hold the message */
            g_autoptr(GByteArray) b = g_byte_array_new();
            uint32_t to = mccomp_q[0].dst, from = mccomp_q[0].src, len = mccomp_q[0].len;

            g_byte_array_append(b, mccomp_q[0].b, len);
            memmove(mccomp_q, mccomp_q + 1, sizeof(mccomp_q[0]) * --mccomp_n);
            n_sink++;
            for (int i = 0; i < 64; i++) {
                if (!pending_src[i]) {
                    pending_src[i] = to;
                    break;
                }
            }
            if (logf) {
                fprintf(logf, "mccomp deliver on dst=%08x (size %u) -> %08x src=%08x, %u bytes\n", dst,
                        size, to, from, len);
                fflush(logf);
            }
            g_mutex_unlock(&lock);
            qemu_plugin_write_memory_vaddr(payload, b);
            wr_u32(payload - 8, len);
            wr_u32(payload - 0xc, from);
            wr_reg(0, to);
            wr_reg(2, base + OFF_SND_MSG);
            return;
        }
        static bool said_small;    /* first time only: carriers are frequent */

        if (logf && !said_small) {
            said_small = true;
            fprintf(logf, "mccomp carrier dst=%08x too small (%u < %u), message kept\n", dst, size, mccomp_q[0].len);
        }
    }
    for (int r = 0; r < n_inject; r++) {
        struct inject_rule *ij = &inject[r];
        uint32_t size = 0, isrc;

        if (ij->done || (ij->arm_dst && !ij->armed) || !in_list(ij->trigger, dst)) {
            continue;
        }
        /* inject=: reuse this undeliverable one-way message as the unsolicited one. An armed
         * rule fires once per arming request (each 0x4073 gets its own "done" notify; a
         * notify with no waiter is ignored by the receiver), an unarmed one only once. */
        if (ij->arm_dst) {
            ij->armed = false;
        } else {
            ij->done = true;
        }
        isrc = ij->src ? ij->src : dst;
        n_sink++;
        rd_u32(payload - 8, &size);
        if (logf) {
            fprintf(logf, "inject dst=%08x (size %u) -> %08x, %u bytes, src=%08x\n", dst, size,
                    ij->target, ij->bytes->len, isrc);
            fflush(logf);
        }
        for (int i = 0; i < 64; i++) {    /* count the block on the target queue, as for echoes */
            if (!pending_src[i]) {
                pending_src[i] = ij->target;
                break;
            }
        }
        g_mutex_unlock(&lock);
        {
            g_autoptr(GByteArray) b = g_byte_array_new();

            g_byte_array_append(b, ij->bytes->data, ij->bytes->len);
            qemu_plugin_write_memory_vaddr(payload, b);
        }
        if (size < ij->bytes->len) {
            /* shortcut: grows the size field in place, assuming pool blocks of >= 16 bytes */
            wr_u32(payload - 8, ij->bytes->len);
        }
        wr_u32(payload - 0xc, isrc);      /* source: /<src> or the queue the message was for */
        wr_reg(0, ij->target);            /* osal_snd_msg(target, payload) */
        wr_reg(2, base + OFF_SND_MSG);
        return;
    }
    for (guint i = 0; fwd && i + 1 < fwd->len; i += 2) {
        uint32_t to = g_array_index(fwd, uint32_t, i + 1);

        if (g_array_index(fwd, uint32_t, i) != dst) {
            continue;
        }
        /* fwd=: deliver the request to a local queue instead of the absent companion; the
         * source word (the requester's reply queue) is kept, so the local server replies
         * there. osal counts a block on the queue object of qid & 0x7fff (valloc +1, free -1),
         * and the server frees it against <to>: when <from> and <to> share that object
         * (9061003c / 61003c) the count already balances; otherwise count it on <to>.
         * shortcut: then <from>'s object keeps the +1 of the valloc, revisit if osal reports
         * that queue as exhausted. */
        n_sink++;
        if (logf) {
            fprintf(logf, "fwd   dst=%08x -> %08x src=%08x payload=%08x %08x\n", dst, to, src, w0, w1);
            fflush(logf);
        }
        for (int k = 0; k < 64 && ((dst ^ to) & 0x7fff); k++) {
            if (!pending_src[k]) {
                pending_src[k] = to;
                break;
            }
        }
        g_mutex_unlock(&lock);
        wr_reg(0, to);
        wr_reg(2, base + OFF_SND_MSG);
        return;
    }
    if (in_list(sink, dst) && !((src & 0x80000000u) && !is_public(src))) {
        /* one-way message to a sink: free it as a delivered transport would */
        n_sink++;
        g_mutex_unlock(&lock);
        wr_reg(2, base + OFF_FREE_MSG);   /* osal_free_msg(dst, payload) */
        return;
    }
    /* a reply queue has bit 31 set (0x80..., 0x81...); one-way messages carry other data there */
    if (!(src & 0x80000000u) || is_public(src) || !wanted(dst) ||
        (user_only && !in_list(also, dst) && cpdmm.qid != dst &&
         ((src & 0xffff) < 0x6000 || (src & 0xffff) >= 0x8000))) {
        uint64_t key = dst;
        gpointer c = g_hash_table_lookup(pass_by_qid, &key);
        uint64_t *k;

        if (in_list(sinkpass, dst)) {
            /* sinkpass=: free it (against dst, its pool) instead of leaving it to the transport */
            n_sink++;
            if (logf && !n_sinkpass++) {
                fprintf(logf, "sinkpass dst=%08x src=%08x freed instead of passed (first only logged)\n", dst, src);
                fflush(logf);
            }
            g_mutex_unlock(&lock);
            wr_reg(2, base + OFF_FREE_MSG);
            return;
        }

        n_pass++;
        if (!c) {
            k = g_new(uint64_t, 1);
            *k = dst;
            g_hash_table_insert(pass_by_qid, k, GUINT_TO_POINTER(1));
            if (logf) {
                fprintf(logf, "pass  dst=%08x src=%08x first time (one-way)\n", dst, src);
            }
        } else {
            g_hash_table_replace(pass_by_qid, g_memdup2(&key, sizeof(key)),
                                 GUINT_TO_POINTER(GPOINTER_TO_UINT(c) + 1));
        }
        g_mutex_unlock(&lock);
        return;
    }
    n_ack++;
    if (logf && in_list(who, dst)) {
        log_sender(dst);
    }
    if (logf) {
        fprintf(logf, "ack   #%" PRIu64 " dst=%08x src=%08x payload=%08x %08x %08x %08x -> status words zeroed\n",
                n_ack, dst, src, w0, w1, w2, w3);
        fflush(logf);
    }
    g_mutex_unlock(&lock);

    for (guint i = 0; cp_rules && i + 2 < cp_rules->len; i += 3) {
        uint32_t w, *r = &g_array_index(cp_rules, uint32_t, i);

        if (r[0] == dst && rd_u32(payload + 4 * r[1], &w)) {
            wr_u32(payload + 4 * r[2], w);
        }
    }
    for (guint i = 0; i < status_words->len && !in_list(raw, dst); i++) {
        wr_u32(payload + 4 * g_array_index(status_words, uint32_t, i), 0);
    }
    for (guint i = 0; set_rules && i + 2 < set_rules->len; i += 3) {
        uint32_t *r = &g_array_index(set_rules, uint32_t, i);

        if (r[0] == dst) {
            wr_u32(payload + 4 * r[1], r[2]);
        }
    }
    for (guint i = 0; or_rules_g && i + 2 < or_rules_g->len; i += 3) {
        uint32_t w, *r = &g_array_index(or_rules_g, uint32_t, i);

        if (r[0] == dst && rd_u32(payload + 4 * r[1], &w)) {
            wr_u32(payload + 4 * r[1], w | r[2]);
        }
    }
    if (cpdmm.qid == dst && (w0 & 0xffff) == 0x20) {
        uint64_t pa = 0;
        uint32_t h = 0;

        g_mutex_lock(&lock);
        if ((cpdmm.n + 1) * cpdmm.blk <= cpdmm.len) {
            pa = cpdmm.pa + cpdmm.n * cpdmm.blk;
            h = 0x8000 | ++cpdmm.n;
        }
        if (logf) {
            fprintf(logf, "cpdmm alloc unit=%x -> pa=%" PRIx64 " handle=%x%s\n", w1, pa, h,
                    pa ? "" : " (window used up: failed)");
            fflush(logf);
        }
        g_mutex_unlock(&lock);
        if (pa) {
            wr_u32(payload + 0xc, h);
            wr_u32(payload + 0x18, (uint32_t)pa);
            wr_u32(payload + 0x1c, pa >> 32);
            wr_u32(payload + 0x20, cpdmm.blk);
        } else {
            wr_u32(payload, w0 | 0x80000000u);   /* s16 status at +2 negative */
        }
    } else if (cpdmm.qid == dst && (w0 & 0xffff) == 0x18) {
        wr_u32(payload + 0x10, cpdmm.blk);
    } else if (cpdmm.qid == dst && (w0 & 0xffff) == 0x2a) {
        /* icdt's "get dmm address" (icdt .text 0x2c8): reply as dmm.ko's 0x802a (dmm .text
         * 0x5270): id|0x8000, s16 status 0 at +2, count 1 at +8, handle at +0xc, extent
         * {u64 addr, u32 size} at +0x18. The handle is w2: status=1:2 already zeroed +8. */
        uint32_t k = w2 & 0x7fff, n;

        g_mutex_lock(&lock);
        n = cpdmm.n;
        g_mutex_unlock(&lock);
        if ((w2 & 0x8000) && k && k <= n) {
            uint64_t pa = cpdmm.pa + (uint64_t)(k - 1) * cpdmm.blk;

            wr_u32(payload, 0x802a);
            wr_u32(payload + 8, 1);
            wr_u32(payload + 0xc, w2);
            wr_u32(payload + 0x18, (uint32_t)pa);
            wr_u32(payload + 0x1c, pa >> 32);
            wr_u32(payload + 0x20, cpdmm.blk);
        } else {
            wr_u32(payload, 0x8000802au);       /* unknown handle: s16 status < 0 */
        }
        if (logf) {
            fprintf(logf, "cpdmm addr handle=%x -> %s\n", w2, (w2 & 0x8000) && k && k <= n ? "ok" : "unknown");
        }
    }
    /* a reply carries the answering service as its source (IWrapperImaging checks
     * osal_get_msg_src() == 0x90040193 / 0x90030001 before it accepts one) */
    if (in_list(also, dst)) {
        wr_u32(payload - 0xc, dst);
    }
    if (cpdmm.qid == dst && ((src & 0xffff) < 0x6000 || (src & 0xffff) >= 0x8000)) {
        /* a non-user requester (libInfraAvbbc, reply queue 0x80550123) reads the reply as raw
         * only with source 0x61003c (BizDataflowInfraReceiver::ReceiveASync, .so 0x140cc8);
         * appFw's user queues keep the old behaviour */
        wr_u32(payload - 0xc, dst & 0xffffff);
        /* and in dmm.ko's own reply format: cmd | 0x8000 (midConvTableFromMmgr 0x8020 -> 0x8401),
         * u16 count 1 at +8 (ExecCmd_DMM_Alloc_usePrmCtrl::ResCmd, .so 0x1287f4) */
        if (rd_u32(payload, &w0)) {
            wr_u32(payload, w0 | 0x8000);
        }
        if ((w0 & 0x7fff) == 0x20 && rd_u32(payload + 8, &w2)) {
            wr_u32(payload + 8, (w2 & 0xffff0000u) | 1);
        }
    }
    for (int i = 0; i < 64; i++) {        /* matched by queue id at osal_snd_msg +0x3c78 */
        if (!pending_src[i]) {
            pending_src[i] = src;
            break;
        }
    }
    wr_reg(0, src);                       /* osal_snd_msg(src, payload) */
    wr_reg(2, base + OFF_SND_MSG);        /* the blr x2 now calls it */
}

static uint64_t rd_handle(struct qemu_plugin_register *h)
{
    g_autoptr(GByteArray) b = g_byte_array_new();
    uint64_t v = 0;

    if (h && qemu_plugin_read_register(h, b) && b->len >= 8) {
        memcpy(&v, b->data, 8);
    }
    return v;
}

/*
 * The echoed message was allocated against the companion queue, but the requester frees
 * it against its reply queue: osal_free_msg decrements the s16 allocation count at
 * queue+2, which then reads -1 ("free_dynamic_msgq_id ... A=-1") and the kernel refuses
 * to release the dynamic queue id. ~70 answers later the id pool is empty and appFw's
 * scoped_qid asserts. Count the echo as an allocation on the reply queue.
 */
static void on_snd_have_queue(unsigned int vcpu, void *udata)
{
    /* The vcpu index of this callback is not always the one that armed the echo
     * (measured: armed on 0, delivered on 2), so match on the queue id in x19. */
    uint32_t qid = rd_handle(reg_x19), w;
    uint64_t obj;
    int slot = -1;

    for (int i = 0; i < 64 && slot < 0; i++) {
        if (pending_src[i] && pending_src[i] == qid) {
            slot = i;
        }
    }
    if (slot < 0) {
        return;
    }
    pending_src[slot] = 0;
    obj = rd_handle(reg_x20);
    if (obj && rd_u32(obj, &w)) {
        wr_u32(obj, (w & 0xffff) | ((uint32_t)(uint16_t)((w >> 16) + 1) << 16));
    }
}

static void on_sync_entry(unsigned int vcpu, void *udata)
{
    last_sync_qid[vcpu % 64] = rd_reg(0);
}

/* syncok=<qid>: a sync send to a queue with no registered callback returns 0 instead of
 * -1020; the caller reads its own request back as the reply. */
static void on_sync_nocb(unsigned int vcpu, void *udata)
{
    uint32_t q = last_sync_qid[vcpu % 64];
    g_autoptr(GByteArray) b = g_byte_array_new();
    uint64_t zero = 0;

    if (logf) {
        g_mutex_lock(&lock);
        if (in_list(who, q)) {
            log_sender(q);
        }
        fprintf(logf, "sync  qid=%08x has no callback -> %s\n", q,
                in_list(syncok, q) ? "0 (syncok)" : "-1020");
        fflush(logf);
        g_mutex_unlock(&lock);
    }
    if (in_list(syncok, q) && reg_x22) {
        g_byte_array_append(b, (const guint8 *)&zero, 8);
        qemu_plugin_write_register(reg_x22, b);
    }
}

static void dump_words(const char *tag, uint32_t qid, uint64_t payload, uint64_t x0)
{
    fprintf(logf, "%s qid=%08x x0=%" PRIx64 " src=", tag, qid, x0);
    for (int i = -3; i < 32; i++) {
        uint32_t w = 0;

        rd_u32(payload + 4 * i, &w);
        fprintf(logf, i == -1 ? "%08x |" : " %08x", w);
    }
    fprintf(logf, "\n");
    fflush(logf);
}

/* syncdump=<qid>: log the message (header words at -0xc..-4, then 32 payload words) at
 * __osal_snd_sync_msg entry (user-space ioctl sends and osal_snd_sync_msg both pass there) and again at its return (the reply is copied into the same buffer) */
static void on_sync_pub(unsigned int vcpu, void *udata)
{
    uint32_t q = rd_reg(0);
    uint64_t p = rd_reg(1), sp = rd_handle(reg_sp);

    if (!in_list(syncdump, q) || !logf) {
        return;
    }
    g_mutex_lock(&lock);
    for (int i = 0; i < 64; i++) {
        if (!sd_pend[i].sp) {
            sd_pend[i].sp = sp;
            sd_pend[i].payload = p;
            sd_pend[i].qid = q;
            break;
        }
    }
    dump_words("sreq ", q, p, 0);
    g_mutex_unlock(&lock);
}

static void on_sync_ret(unsigned int vcpu, void *udata)
{
    uint64_t sp = rd_handle(reg_sp);

    if (!logf) {
        return;
    }
    g_mutex_lock(&lock);
    for (int i = 0; i < 64; i++) {
        if (sd_pend[i].sp == sp) {
            dump_words("srep ", sd_pend[i].qid, sd_pend[i].payload, rd_reg(0));
            sd_pend[i].sp = 0;
            break;
        }
    }
    g_mutex_unlock(&lock);
}

/* trace=<off>: log x0..x2 and the first words at x1 whenever base+off executes */
static void on_trace(unsigned int vcpu, void *udata)
{
    uint64_t x0 = rd_reg(0), x1 = rd_reg(1), x2 = rd_reg(2), x3 = rd_reg(3);
    uint32_t w[4] = { 0 }, v[6] = { 0 };

    for (int i = 0; i < 4; i++) {
        rd_u32(x1 + 4 * i, &w[i]);
    }
    for (int i = 0; i < 6; i++) {
        rd_u32(x0 + 4 * i, &v[i]);
    }
    g_mutex_lock(&lock);
    if (logf) {
        fprintf(logf, "trace +%#x cpu%u x0=%" PRIx64 " x1=%" PRIx64 " x2=%" PRIx64 " x3=%" PRIx64
                " [x1]=%08x %08x %08x %08x [x0]=%08x %08x %08x %08x %08x %08x\n",
                GPOINTER_TO_UINT(udata), vcpu, x0, x1, x2, x3, w[0], w[1], w[2], w[3],
                v[0], v[1], v[2], v[3], v[4], v[5]);
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

static GHashTable *ltrace_off;  /* va -> library offset, for on_ltrace */
static GArray *ltrace_r;        /* per ltrace entry: 1 + dump register, 0 = none */
static GHashTable *ltrace_mem;  /* va -> 1 + register whose target is dumped (ltrace=..@<r>) */

/* lpatch=<off>/<opcode>/x<n>+<add>/<cond_off>=<u16>/<file>: at that user-library instruction,
 * if the u16 at x<n>+<add>+<cond_off> equals <u16>, write the file's bytes at x<n>+<add>.
 * Used to fill a receiver's own copy of a message (no pool block is grown, unlike inject=). */
static struct {
    uint32_t off, op, reg, add, cond_off, cond_val;
    GByteArray *bytes;
    struct qemu_plugin_register *h;
    uint64_t hits;
} lpatch;

static void on_lpatch(unsigned int vcpu, void *udata)
{
    g_autoptr(GByteArray) b = g_byte_array_new();
    uint64_t dst = 0;
    uint32_t w = 0;

    if (!lpatch.h || !qemu_plugin_read_register(lpatch.h, b) || b->len < 8) {
        return;
    }
    memcpy(&dst, b->data, 8);
    dst += lpatch.add;
    if (!rd_u32(dst + (lpatch.cond_off & ~3u), &w) ||
        ((w >> (8 * (lpatch.cond_off & 2))) & 0xffff) != lpatch.cond_val) {
        return;
    }
    qemu_plugin_write_memory_vaddr(dst, lpatch.bytes);
    g_mutex_lock(&lock);
    if (logf) {
        fprintf(logf, "lpatch +%x wrote %u bytes at %" PRIx64 " (hit %" PRIu64 ")\n", lpatch.off,
                lpatch.bytes->len, dst, ++lpatch.hits);
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

/* lset=<off>/<opcode>/x<n>=<hex>: set x<n> before that user-library instruction (any base, matched by
 * page offset and opcode like ltrace=). Used for libInfraMediaCommon 0x35f04 `str w1,[x20,#0x50]`
 * in the nvme open path, which stores the fixed media rate 240 Mbps; the emulated card has no VPG
 * (the camera asks for it with the vendor I/O command 0xce), so a VPG200 card's rate (1600, from
 * the vpgp4 code at 0x33a60) is set here instead.
 * shortcut: rate set by policy, not from a modelled VPG answer; upgrade: answer opcode 0xce in the
 * nvme model (data layout: mcmn_drv_nvme_vpgp4_setpgtype_impl 0x338f8). */
static struct {
    uint32_t off, op, reg;
    uint64_t val, hits;
} lset;

static void on_lset(unsigned int vcpu, void *udata)
{
    wr_reg(lset.reg, lset.val);
    g_mutex_lock(&lock);
    if (logf) {
        fprintf(logf, "lset +%x x%u=%" PRIx64 " (hit %" PRIu64 ")\n", lset.off, lset.reg, lset.val, ++lset.hits);
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

/* ltrace=: like trace= for a user library at an unknown base; logs the implied base */
/* rtc=: x19 = udate's sync payload {u16 cmd, s16 status, date @ +4 (u16 year, u8 month, day,
 * hour, minute, second, pad, u16 ms, u16 pad, u8 state @ +0x10), tz @ +0x14, ...}. Only cmd 2 with an all-zero date is changed. */
static void on_rtc(unsigned int vcpu, void *udata)
{
    uint64_t pl = rd_handle(reg_x19);
    uint32_t w0 = 0, d0 = 0, d1 = 0;
    static bool said;

    if (!rd_u32(pl, &w0) || (w0 & 0xffff) != 2 || !rd_u32(pl + 4, &d0) || !rd_u32(pl + 8, &d1) ||
        (d0 & 0xffff) != 0) {
        return;
    }
    wr_u32(pl, 2);
    wr_u32(pl + 4, rtc_w[0]);
    wr_u32(pl + 8, rtc_w[1]);
    wr_u32(pl + 12, rtc_w[2]);
    /* clock state byte (date + 0xc = payload + 0x10): 0 = LOCAL, what udate_get_localtime
     * returns for a valid clock. Left at 3 ("no data"), appFw derives date_time_set_status
     * (PRM 0x1bf) = UNKNOWN and ExcMgr rule r23 forces movie_recording_state INVALID, so REC
     * is ignored (STATUS.md Milestone 12) */
    wr_u32(pl + 16, 0);
    g_mutex_lock(&lock);
    if (logf && !said) {
        said = true;
        fprintf(logf, "rtc   udate cmd 2 at %" PRIx64 ": status %d -> 0, date set (first time only logged)\n",
                (uint64_t)GPOINTER_TO_SIZE(udata), (int16_t)(w0 >> 16));
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

static void on_ltrace(unsigned int vcpu, void *udata)
{
    uint64_t va = (uint64_t)GPOINTER_TO_SIZE(udata);
    uint32_t lo = GPOINTER_TO_UINT(g_hash_table_lookup(ltrace_off, udata));
    uint64_t base_va = va - lo;
    uint64_t x0 = rd_reg(0), x1 = rd_reg(1), x2 = rd_reg(2), x3 = rd_reg(3);
    uint64_t lr = reg_x30 ? rd_handle(reg_x30) : 0;

    g_mutex_lock(&lock);
    if (logf) {
        /* lr: x30 as it is at this instruction (the caller's return address at a function entry) */
        /* t = host milliseconds, to time guest waits against the host-paced mcsim= encoder */
        fprintf(logf, "ltrace +%x base=%" PRIx64 " cpu%u t=%" PRId64 " x0=%" PRIx64 " x1=%" PRIx64 " x2=%" PRIx64
                " x3=%" PRIx64 " lr=%" PRIx64 " x19=%" PRIx64 " x20=%" PRIx64, lo, base_va, vcpu,
                g_get_monotonic_time() / 1000, x0, x1, x2, x3, lr, rd_handle(reg_x19), rd_handle(reg_x20));
        if (g_hash_table_lookup(ltrace_mem, udata)) {
            /* ltrace=<off>/<op>@<r>: 40 words at x<r> (40 reaches RateCheck DriveInfo+0x68 from its x29+0x220 log struct) */
            int r = GPOINTER_TO_INT(g_hash_table_lookup(ltrace_mem, udata)) - 1;
            uint64_t p = r == 19 ? rd_handle(reg_x19) : rd_reg(r);
            uint32_t w;

            fprintf(logf, " mem");
            for (int i = 0; i < 40 && p && p < 0x8000000000ull && rd_u32(p + 4 * i, &w); i++) {
                fprintf(logf, " %08x", w);
            }
        }
        if (lwalk) {
            /* user frame chain from x29 ({fp, lr} records), return addresses as library offsets
             * are not known here: printed raw, subtract the right library base by hand */
            uint64_t fp = rd_handle(reg_x29);

            fprintf(logf, " frames");
            for (int i = 0; i < 10 && fp && fp < 0x8000000000ull; i++) {
                fprintf(logf, " %" PRIx64, rd_u64(fp + 8));
                fp = rd_u64(fp);
            }
        }
        fprintf(logf, "\n");
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

#define QID_INFRA_INPUT 0x807a0020u
#define KEYMAP_ALWAYS 0x80000000u   /* keymap <from>><to>@<value> */

/* keymap=<from>><to>: see the header comment */
static void on_snd_keymap(unsigned int vcpu, void *udata)
{
    uint64_t x1 = rd_reg(1);
    uint32_t code, value = 0;

    if ((uint32_t)rd_reg(0) != QID_INFRA_INPUT || !rd_u32(x1, &code)) {
        return;
    }
    for (guint i = 0; i + 2 < keymap->len; i += 3) {
        if (g_array_index(keymap, uint32_t, i) == code) {
            uint32_t to = g_array_index(keymap, uint32_t, i + 1);
            uint32_t setv = g_array_index(keymap, uint32_t, i + 2);

            rd_u32(x1 + 8, &value);
            if (setv != UINT32_MAX && (setv & KEYMAP_ALWAYS)) {
                setv &= ~KEYMAP_ALWAYS;
                wr_u32(x1 + 8, setv);
                value = setv;
            } else if (setv != UINT32_MAX) {
                if (value == 0) {
                    return; /* release and the boot-time state report stay the original key */
                }
                wr_u32(x1 + 8, setv);
                value = setv;
            }
            wr_u32(x1, to);
            g_mutex_lock(&lock);
            if (logf) {
                fprintf(logf, "key   0x%x -> 0x%x value %u\n", code, to, value);
                fflush(logf);
            }
            g_mutex_unlock(&lock);
            return;
        }
    }
}

/* uhook=<va>: log x0..x2 and the text at x1 when a user-space instruction at <va> runs (for
 * non-PIE code such as im.elf at 0x400000; every process mapping that address matches) */
static void on_uhook(unsigned int vcpu, void *udata)
{
    uint64_t x0 = rd_reg(0), x1 = rd_reg(1), x2 = rd_reg(2);
    char txt[49] = { 0 };

    for (int i = 0; i < 48; i += 4) {
        uint32_t w = 0;

        if (!rd_u32(x1 + i, &w)) {
            break;
        }
        memcpy(txt + i, &w, 4);
    }
    for (int i = 0; i < 48; i++) {
        if (txt[i] && (txt[i] < 0x20 || txt[i] > 0x7e)) {
            txt[i] = '.';
        }
    }
    g_mutex_lock(&lock);
    if (logf) {
        fprintf(logf, "uhook %" PRIx64 " cpu%u x0=%" PRIx64 " x1=%" PRIx64 " x2=%" PRIx64 " [x1]=\"%s\"\n",
                (uint64_t)GPOINTER_TO_SIZE(udata), vcpu, x0, x1, x2, txt);
        fflush(logf);
    }
    g_mutex_unlock(&lock);
}

/*
 * pcidone=: at pcidma_transfer_async entry (x0 = request), for icdt's requests only
 * ([req+0x18] == the icdt completion callback): do the eDMA linked-list transfer here
 * (24-byte elements at req+0x70 {u32 ctrl, u32 size, u64 SAR, u64 DAR}, built by icdt .text
 * 0x5d0; ctrl bit 2 = the link element) and call the callback as the DMA-done path would:
 * cb(status, [req+0x20]), returning to icdt's caller. No PCIe endpoint exists here, so
 * pci_ep_cp never calls pcidma_connect and a queued request would never complete.
 */
static void on_pcidone(unsigned int vcpu, void *udata)
{
    uint64_t req = rd_reg(0), list = req + 0x70;
    uint32_t status = 0, i;

    if (rd_u64(req + 0x18) != pcidone.cb) {
        static int skips;

        if (logf && skips++ < 8) {
            fprintf(logf, "pcidone skip req=%" PRIx64 " cb=%" PRIx64 " lr=%" PRIx64 "\n", req,
                    rd_u64(req + 0x18), rd_handle(reg_x30));
        }
        return;
    }
    for (i = 0; i < 0xf90 / 0x18; i++) {
        uint64_t e = list + 0x18 * i, sar = rd_u64(e + 8), dar = rd_u64(e + 0x10);
        uint32_t ctrl = 0, size = 0;
        g_autoptr(GByteArray) b = g_byte_array_new();

        rd_u32(e, &ctrl);
        rd_u32(e + 4, &size);
        if (ctrl & 4) {
            break;
        }
        if (qemu_plugin_read_memory_hwaddr(sar, b, size) != QEMU_PLUGIN_HWADDR_OPERATION_OK ||
            qemu_plugin_write_memory_hwaddr(dar, b) != QEMU_PLUGIN_HWADDR_OPERATION_OK) {
            status = 1;
        }
        if (logf) {
            fprintf(logf, "pcidone req=%" PRIx64 " ch=%u dir=%u el%u ctrl=%x %x bytes %" PRIx64 " -> %" PRIx64 "%s\n",
                    req, (unsigned)(rd_u64(req) >> 8 & 0xff), (unsigned)(rd_u64(req) >> 16 & 0xff), i, ctrl,
                    size, sar, dar, status ? " (copy failed)" : "");
        }
    }
    if (logf) {
        fprintf(logf, "pcidone #%" PRIu64 " -> cb(%u)\n", ++pcidone.hits, status);
        fflush(logf);
    }
    wr_reg(1, rd_u64(req + 0x20));
    wr_reg(0, status);
    qemu_plugin_set_pc(pcidone.cb);       /* lr still returns to pcidma_transfer_async's caller */
}

static void tb_trans(struct qemu_plugin_tb *tb, void *udata)
{
    size_t n = qemu_plugin_tb_n_insns(tb);

    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);

        uint64_t off = qemu_plugin_insn_vaddr(insn) - base;

        if (uhook && qemu_plugin_insn_vaddr(insn) < 0x100000000ull &&
            in_list(uhook, (uint32_t)qemu_plugin_insn_vaddr(insn))) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_uhook, QEMU_PLUGIN_CB_R_REGS,
                                                   GSIZE_TO_POINTER(qemu_plugin_insn_vaddr(insn)));
        }

        if (rtc_w[0] && i >= 2 && (qemu_plugin_insn_vaddr(insn) & 0xfff) == 0x698 &&
            qemu_plugin_insn_vaddr(insn) >= 0xffffff8000000000ull) {
            uint32_t a = 0, b = 0, c = 0;

            qemu_plugin_insn_data(qemu_plugin_tb_get_insn(tb, i - 2), &a, 4);
            qemu_plugin_insn_data(qemu_plugin_tb_get_insn(tb, i - 1), &b, 4);
            qemu_plugin_insn_data(insn, &c, 4);
            if (a == 0x13003c00 && b == 0x79000660 && c == 0xa94153f3) {
                qemu_plugin_register_vcpu_insn_exec_cb(insn, on_rtc, QEMU_PLUGIN_CB_RW_REGS,
                                                       GSIZE_TO_POINTER(qemu_plugin_insn_vaddr(insn)));
            }
        }
        for (guint k = 0; ktrace && k < ktrace->len; k++) {
            uint32_t want = g_array_index(ktrace_op, uint32_t, k), got = 0;

            if (want && qemu_plugin_insn_size(insn) == 4) {
                qemu_plugin_insn_data(insn, &got, 4);
            }
            if (g_array_index(ktrace, uint64_t, k) == qemu_plugin_insn_vaddr(insn) &&
                (!want || got == want)) {
                /* logged as +<va - base> (wraps for addresses below base) */
                qemu_plugin_register_vcpu_insn_exec_cb(insn, on_trace, QEMU_PLUGIN_CB_R_REGS,
                                                       GUINT_TO_POINTER((guint)off));
            }
        }
        if (mccomp_mid && qemu_plugin_insn_size(insn) == 4) {
            uint64_t va = qemu_plugin_insn_vaddr(insn);
            uint32_t got = 0;

            if (va < 0x8000000000ull && ((va - AVBBC_RCV_OFF) & 0xfff) == 0) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == AVBBC_RCV_OP) {
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_snd_mccomp, QEMU_PLUGIN_CB_R_REGS, NULL);
                }
            }
        }
        if (mccomp_full && qemu_plugin_insn_size(insn) == 4) {
            uint64_t va = qemu_plugin_insn_vaddr(insn);
            uint32_t got = 0;

            if (va < 0x8000000000ull && ((va - AVBBC_SND_OFF) & 0xfff) == 0) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == AVBBC_SND_OP) {
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_avbbc_snd, QEMU_PLUGIN_CB_R_REGS, NULL);
                }
            }
            if (va < 0x8000000000ull && ((va - MPR_ENCOPEN_OFF) & 0xfff) == 0) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == MPR_ENCOPEN_OP) {
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_mpr_encopen, QEMU_PLUGIN_CB_R_REGS, NULL);
                }
            }
            if (mcsim_nal && va < 0x8000000000ull && ((va - MPR_DATACOPY_OFF) & 0xfff) == 0) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == MPR_DATACOPY_OP) {
                    /* writes guest memory, so the callback needs the registers only */
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_mpr_datacopy, QEMU_PLUGIN_CB_R_REGS, NULL);
                }
            }
        }
        if (mcthm_main && qemu_plugin_insn_size(insn) == 4) {
            uint64_t va = qemu_plugin_insn_vaddr(insn);
            uint32_t got = 0;

            if (va < 0x8000000000ull && ((va - MPR_THMWRITE_OFF) & 0xfff) == 0) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == MPR_THMWRITE_OP) {
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_mpr_thmwrite, QEMU_PLUGIN_CB_R_REGS, NULL);
                }
            }
        }
        if (lpatch.bytes && qemu_plugin_insn_size(insn) == 4) {
            uint64_t va = qemu_plugin_insn_vaddr(insn);
            uint32_t got = 0;

            if (va < 0x8000000000ull && ((va - lpatch.off) & 0xfff) == 0) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == lpatch.op) {
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_lpatch, QEMU_PLUGIN_CB_R_REGS,
                                                           NULL);
                }
            }
        }
        if (lset.op && qemu_plugin_insn_size(insn) == 4) {
            uint64_t va = qemu_plugin_insn_vaddr(insn);
            uint32_t got = 0;

            if (va < 0x8000000000ull && ((va - lset.off) & 0xfff) == 0) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == lset.op) {
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_lset, QEMU_PLUGIN_CB_RW_REGS, NULL);
                }
            }
        }
        for (guint k = 0; ltrace && k + 1 < ltrace->len; k += 2) {
            uint64_t va = qemu_plugin_insn_vaddr(insn);
            uint32_t lo = g_array_index(ltrace, uint32_t, k), want = g_array_index(ltrace, uint32_t, k + 1), got = 0;

            if (va < 0x8000000000ull && ((va - lo) & 0xfff) == 0 && qemu_plugin_insn_size(insn) == 4) {
                qemu_plugin_insn_data(insn, &got, 4);
                if (got == want) {
                    /* logged as +<library offset>; the base is va - offset (in the [x0] dump, no) */
                    qemu_plugin_register_vcpu_insn_exec_cb(insn, on_ltrace, QEMU_PLUGIN_CB_R_REGS,
                                                           GSIZE_TO_POINTER(va));
                    g_hash_table_insert(ltrace_off, GSIZE_TO_POINTER(va), GUINT_TO_POINTER(lo));
                    if (g_array_index(ltrace_r, int, k / 2)) {
                        g_hash_table_insert(ltrace_mem, GSIZE_TO_POINTER(va),
                                            GINT_TO_POINTER(g_array_index(ltrace_r, int, k / 2)));
                    }
                }
            }
        }
        if (off < 0x100000 && in_list(trace, off)) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_trace, QEMU_PLUGIN_CB_R_REGS,
                                                   GUINT_TO_POINTER((guint)off));
        }
        if (off == OFF_SND_MSG && keymap) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_snd_keymap, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        if (off == OFF_SND_HAVE_Q) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_snd_have_queue, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        if (off == OFF_SYNC_ENTRY) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_sync_entry, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        if (syncdump && off == OFF_SYNC_ENTRY) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_sync_pub, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        if (syncdump && (off == OFF_SYNC_RET1 || off == OFF_SYNC_RET2)) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_sync_ret, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        if (off == OFF_SYNC_NOCB) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_sync_nocb, QEMU_PLUGIN_CB_RW_REGS, NULL);
        }
        if (pcidone.fn && qemu_plugin_insn_vaddr(insn) == pcidone.fn) {
            uint32_t got = 0;

            qemu_plugin_insn_data(insn, &got, 4);
            if (got == 0xb4000b00) {          /* cbz x0: pcidma_transfer_async's first insn */
                qemu_plugin_register_vcpu_insn_exec_cb(insn, on_pcidone, QEMU_PLUGIN_CB_RW_REGS_PC, NULL);
            }
        }
        if (qemu_plugin_insn_vaddr(insn) == base + OFF_PUBLIC_BLR) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_public_blr,
                                                   QEMU_PLUGIN_CB_RW_REGS, NULL);
        }
    }
}

static void vcpu_init(unsigned int vcpu, void *udata)
{
    g_autoptr(GArray) regs = qemu_plugin_get_registers();

    for (guint i = 0; i < regs->len; i++) {
        qemu_plugin_reg_descriptor *d = &g_array_index(regs, qemu_plugin_reg_descriptor, i);

        if (!strcmp(d->name, "x22")) {
            reg_x22 = d->handle;
        } else if (!strcmp(d->name, "x19")) {
            reg_x19 = d->handle;
        } else if (!strcmp(d->name, "x20")) {
            reg_x20 = d->handle;
        } else if (!strcmp(d->name, "x21")) {
            reg_x21 = d->handle;
        } else if (!strcmp(d->name, "x23")) {
            reg_x23 = d->handle;
        } else if (!strcmp(d->name, "x25")) {
            reg_x25 = d->handle;
        } else if (!strcmp(d->name, "x29")) {
            reg_x29 = d->handle;
        } else if (!strcmp(d->name, "x30")) {
            reg_x30 = d->handle;
        } else if (!strcmp(d->name, "sp")) {
            reg_sp = d->handle;
        }
        if (lpatch.bytes) {
            char name[8];

            snprintf(name, sizeof(name), "x%u", lpatch.reg);
            if (!strcmp(d->name, name)) {
                lpatch.h = d->handle;
            }
        }
        for (int r = 0; r < 4; r++) {
            char name[4];

            snprintf(name, sizeof(name), "x%d", r);
            if (!strcmp(d->name, name)) {
                reg_x[r] = d->handle;
            }
        }
    }
}

static void at_exit(void *udata)
{
    GHashTableIter it;
    gpointer k, v;

    if (!logf) {
        return;
    }
    fprintf(logf, "summary: acknowledged %" PRIu64 ", sunk %" PRIu64 ", passed to transport %" PRIu64 "\n",
            n_ack, n_sink, n_pass);
    g_hash_table_iter_init(&it, pass_by_qid);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        fprintf(logf, "  passed dst=%08" PRIx64 " x%u\n", *(uint64_t *)k, GPOINTER_TO_UINT(v));
    }
    fclose(logf);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    for (int i = 0; i < argc; i++) {
        g_auto(GStrv) kv = g_strsplit(argv[i], "=", 2);

        if (!kv[0] || !kv[1]) {
            continue;
        }
        if (!strcmp(kv[0], "base")) {
            base = g_ascii_strtoull(kv[1], NULL, 16);
        } else if (!strcmp(kv[0], "log")) {
            logf = fopen(kv[1], "w");
        } else if (!strcmp(kv[0], "status")) {
            g_auto(GStrv) w = g_strsplit(kv[1], ":", -1);

            status_words = g_array_new(FALSE, FALSE, sizeof(uint32_t));
            for (int j = 0; w[j]; j++) {
                uint32_t x = atoi(w[j]);
                g_array_append_val(status_words, x);
            }
        } else if (!strcmp(kv[0], "user")) {
            qemu_plugin_bool_parse(kv[0], kv[1], &user_only);
        } else if (!strcmp(kv[0], "only")) {
            only = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "or") || !strcmp(kv[0], "cp") || !strcmp(kv[0], "set")) {
            g_auto(GStrv) e = g_strsplit(kv[1], "+", -1);
            GArray *or_rules = g_array_new(FALSE, FALSE, sizeof(uint32_t));

            *(kv[0][0] == 'o' ? &or_rules_g : kv[0][0] == 's' ? &set_rules : &cp_rules) = or_rules;
            for (int j = 0; e[j]; j++) {
                g_auto(GStrv) f = g_strsplit(e[j], "@", 3);

                for (int k = 0; k < 3 && f[k]; k++) {
                    uint32_t x = g_ascii_strtoull(f[k], NULL, 16);
                    g_array_append_val(or_rules, x);
                }
            }
        } else if (!strcmp(kv[0], "raw")) {
            raw = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "also")) {
            also = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "noreplyw")) {
            /* noreplyw=<qid>@<word>@<v>[:<v>...] */
            g_auto(GStrv) f = g_strsplit(kv[1], "@", 3);

            if (f[0] && f[1] && f[2]) {
                g_autoptr(GArray) vals = parse_qids(f[2]);
                uint32_t q = g_ascii_strtoull(f[0], NULL, 16), wi = g_ascii_strtoull(f[1], NULL, 10);

                noreplyw = g_array_new(FALSE, FALSE, sizeof(uint32_t));
                g_array_append_val(noreplyw, q);
                g_array_append_val(noreplyw, wi);
                g_array_append_vals(noreplyw, vals->data, vals->len);
            }
        } else if (!strcmp(kv[0], "noreply")) {
            noreply = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "sinkpass")) {
            if (sinkpass) {
                g_array_unref(sinkpass);   /* a repeated option replaces the earlier value */
            }
            sinkpass = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "cpwidget")) {
            g_free(cpw_path);
            cpw_path = g_strdup(kv[1]);
        } else if (!strcmp(kv[0], "keymap")) {
            g_auto(GStrv) e = g_strsplit(kv[1], ":", -1);

            keymap = g_array_new(FALSE, FALSE, sizeof(uint32_t));
            for (int j = 0; e[j]; j++) {
                g_auto(GStrv) f = g_strsplit(e[j], ">", 2);

                if (f[0] && f[1]) {
                    bool always = strchr(f[1], '@') != NULL;
                    g_auto(GStrv) t = g_strsplit(f[1], always ? "@" : "=", 2);
                    uint32_t a = g_ascii_strtoull(f[0], NULL, 16), b = g_ascii_strtoull(t[0], NULL, 16);
                    uint32_t v = t[1] ? g_ascii_strtoull(t[1], NULL, 16) : UINT32_MAX; /* MAX = keep value */

                    if (always) {
                        v |= KEYMAP_ALWAYS; /* '@': every message, boot state report included */
                    }

                    g_array_append_val(keymap, a);
                    g_array_append_val(keymap, b);
                    g_array_append_val(keymap, v);
                }
            }
        } else if (!strcmp(kv[0], "uhook")) {
            uhook = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "who")) {
            who = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "ktrace")) {
            g_auto(GStrv) e = g_strsplit(kv[1], ":", -1);

            ktrace = g_array_new(FALSE, FALSE, sizeof(uint64_t));
            ktrace_op = g_array_new(FALSE, FALSE, sizeof(uint32_t));
            for (int j = 0; e[j]; j++) {
                g_auto(GStrv) vo = g_strsplit(e[j], "/", 2);
                uint64_t x = g_ascii_strtoull(vo[0], NULL, 16);
                uint32_t op = vo[1] ? g_ascii_strtoull(vo[1], NULL, 16) : 0;

                g_array_append_val(ktrace, x);
                g_array_append_val(ktrace_op, op);
            }
        } else if (!strcmp(kv[0], "pcidone")) {
            g_auto(GStrv) f = g_strsplit(kv[1], "@", 2);

            if (!f[0] || !f[1]) {
                fprintf(stderr, "cp_responder: pcidone=<pcidma_transfer_async va>@<callback va>\n");
                return -1;
            }
            pcidone.fn = g_ascii_strtoull(f[0], NULL, 16);
            pcidone.cb = g_ascii_strtoull(f[1], NULL, 16);
        } else if (!strcmp(kv[0], "cpdmm")) {
            g_auto(GStrv) f = g_strsplit(kv[1], "@", 5);

            if (g_strv_length(f) < 4) {
                fprintf(stderr, "cp_responder: cpdmm=<qid>@<pa>@<len>@<blk>[@<allocs so far>]\n");
                return -1;
            }
            cpdmm.qid = g_ascii_strtoull(f[0], NULL, 16);
            cpdmm.pa = g_ascii_strtoull(f[1], NULL, 16);
            cpdmm.len = g_ascii_strtoull(f[2], NULL, 16);
            cpdmm.blk = g_ascii_strtoull(f[3], NULL, 16);
            /* resuming a snapshot (-loadvm): the guest still holds the blocks handed out before
             * savevm, but plugin state starts empty; continue numbering after them */
            cpdmm.n = f[4] ? g_ascii_strtoull(f[4], NULL, 16) : 0;
            if (!cpdmm.blk) {
                fprintf(stderr, "cp_responder: cpdmm= block size 0\n");
                return -1;
            }
        } else if (!strcmp(kv[0], "mccomp")) {
            g_auto(GStrv) f = g_strsplit(kv[1], "@", 3);

            if (!f[0] || !f[1]) {
                fprintf(stderr, "cp_responder: mccomp=<carrier>[:...]@<mid>[:...][@<cmd>[:...]]\n");
                return -1;
            }
            mccomp_carrier = parse_qids(f[0]);
            mccomp_mid = parse_qids(f[1]);
            if (f[2]) {
                mccomp_full = parse_qids(f[2]);
            }
        } else if (!strcmp(kv[0], "mcsim")) {
            g_autofree gchar *data = NULL;
            gsize len = 0, o = 0;

            g_auto(GStrv) mf = g_strsplit(kv[1], "@", 2);

            if (mf[1]) {
                mcsim_pad = strtoul(mf[1], NULL, 10);   /* decimal, unlike the other numeric options */
            }
            if (!g_file_get_contents(mf[0], &data, &len, NULL)) {
                fprintf(stderr, "cp_responder: mcsim=<file from tools/mcsim_es.py>[@<filler bytes per frame>]\n");
                return -1;
            }
            mcsim_nal = g_ptr_array_new();
            while (o + 4 <= len) {      /* keep each NAL with its 4-byte length */
                uint32_t n = (uint8_t)data[o] << 24 | (uint8_t)data[o + 1] << 16 | (uint8_t)data[o + 2] << 8 |
                             (uint8_t)data[o + 3];
                GByteArray *b = g_byte_array_new();

                if (o + 4 + n > len) {
                    break;
                }
                g_byte_array_append(b, (guint8 *)data + o, 4 + n);
                g_ptr_array_add(mcsim_nal, b);
                o += 4 + n;
            }
            mcsim_hevc = mcsim_nal->len == 19 && ((GByteArray *)g_ptr_array_index(mcsim_nal, 0))->len > 4 &&
                         ((((GByteArray *)g_ptr_array_index(mcsim_nal, 0))->data[4] >> 1) & 0x3f) == 32;
            if (mcsim_nal->len != 18 + mcsim_hevc) {
                fprintf(stderr, "cp_responder: mcsim file must hold 18 NALs (SPS, PPS, IDR, P1..P15) or, "
                        "for HEVC, 19 (VPS first)\n");
                return -1;
            }
        } else if (!strcmp(kv[0], "mcapi")) {
            /* -loadvm runs: EncOpen happened before the snapshot, so the plugin never saw the
             * AvbbcApi_EncOpen struct; take its 12 u64 words from the "mcsim EncOpen api" line of
             * the boot that made the snapshot [assumes the DMM layout is the same: it was in
             * boots ms1..ms4]. A later real EncOpen overwrites them. */
            g_auto(GStrv) f = g_strsplit(kv[1], ":", 13);

            for (int i = 0; i < 12; i++) {
                if (!f[i]) {
                    fprintf(stderr, "cp_responder: mcapi= wants 12 hex words\n");
                    return -1;
                }
                enc_api[i] = g_ascii_strtoull(f[i], NULL, 16);
            }
        } else if (!strcmp(kv[0], "lwalk")) {
            lwalk = !strcmp(kv[1], "on");
        } else if (!strcmp(kv[0], "rtc")) {
            unsigned y, mo, d, h, mi, se;

            if (sscanf(kv[1], "%4u%2u%2u%2u%2u%2u", &y, &mo, &d, &h, &mi, &se) != 6 || y < 1980 ||
                !mo || mo > 12 || !d || d > 31 || h > 23 || mi > 59 || se > 59) {
                fprintf(stderr, "cp_responder: rtc= wants YYYYMMDDhhmmss\n");
                return -1;
            }
            rtc_w[0] = y | mo << 16 | d << 24;
            rtc_w[1] = h | mi << 8 | se << 16;
            rtc_w[2] = 0;
        } else if (!strcmp(kv[0], "fwd")) {
            g_auto(GStrv) e = g_strsplit(kv[1], ":", -1);

            fwd = g_array_new(FALSE, FALSE, sizeof(uint32_t));
            for (int j = 0; e[j]; j++) {
                g_auto(GStrv) ft = g_strsplit(e[j], ">", 2);
                uint32_t a, b;

                if (!ft[0] || !ft[1]) {
                    fprintf(stderr, "cp_responder: fwd=<from>><to>[:...]\n");
                    return -1;
                }
                a = g_ascii_strtoull(ft[0], NULL, 16);
                b = g_ascii_strtoull(ft[1], NULL, 16);
                g_array_append_val(fwd, a);
                g_array_append_val(fwd, b);
            }
        } else if (!strcmp(kv[0], "lpatch")) {
            g_auto(GStrv) f = g_strsplit(kv[1], "/", 5);
            g_autofree gchar *data = NULL;
            gsize len = 0;

            if (g_strv_length(f) != 5 || f[2][0] != 'x' || !strchr(f[2], '+') || !strchr(f[3], '=') ||
                !g_file_get_contents(f[4], &data, &len, NULL) || !len) {
                fprintf(stderr, "cp_responder: lpatch=<off>/<opcode>/x<n>+<add>/<cond_off>=<u16>/<file>\n");
                return -1;
            }
            lpatch.off = g_ascii_strtoull(f[0], NULL, 16);
            lpatch.op = g_ascii_strtoull(f[1], NULL, 16);
            lpatch.reg = g_ascii_strtoull(f[2] + 1, NULL, 10);
            lpatch.add = g_ascii_strtoull(strchr(f[2], '+') + 1, NULL, 16);
            lpatch.cond_off = g_ascii_strtoull(f[3], NULL, 16);
            lpatch.cond_val = g_ascii_strtoull(strchr(f[3], '=') + 1, NULL, 16);
            lpatch.bytes = g_byte_array_new();
            g_byte_array_append(lpatch.bytes, (const guint8 *)data, len);
        } else if (!strcmp(kv[0], "mcthm")) {
            g_auto(GStrv) mf = g_strsplit(kv[1], "@", 2);
            g_autofree gchar *data = NULL, *data2 = NULL;
            gsize len = 0, len2 = 0;

            if (!g_file_get_contents(mf[0], &data, &len, NULL) ||
                !(mcthm_main = mcthm_strip((guint8 *)data, len)) ||
                (mf[1] && (!g_file_get_contents(mf[1], &data2, &len2, NULL) ||
                           !(mcthm_small = mcthm_strip((guint8 *)data2, len2))))) {
                fprintf(stderr, "cp_responder: mcthm=<1280x720 JPEG>[@<160x120 JPEG>]\n");
                return -1;
            }
            if (mcthm_small) {                  /* the IFD1 thumbnail keeps its SOI */
                g_byte_array_prepend(mcthm_small, (const guint8 *)"\xff\xd8", 2);
            }
        } else if (!strcmp(kv[0], "mcaudfree")) {
            mcsim_audfree = !strcmp(kv[1], "1");
        } else if (!strcmp(kv[0], "mcalign")) {
            mcsim_align = !strcmp(kv[1], "on");
        } else if (!strcmp(kv[0], "mcfps")) {
            char *slash = NULL;
            guint64 fps = g_ascii_strtoull(kv[1], &slash, 10);
            char *end = slash;
            guint64 den = *slash == '/' ? g_ascii_strtoull(slash + 1, &end, 10) : 1;
            /* 192000 * den % fps no longer required: enc_ainfo alternates entry sizes (30000/1001, 60000/1001,
             * 120000/1001) */
            if (*end || fps < 1 || den < 1 || den > 1001 || fps > 120 * den) {
                fprintf(stderr, "cp_responder: mcfps=<n>[/<den>], at most 120 fps "
                        "(24/25/30/50/60/100/120, 24000/1001, 30000/1001, 60000/1001, 120000/1001)\n");
                return -1;
            }
            mcsim_fps_den = den;
            mcsim_fps = fps;
        } else if (!strcmp(kv[0], "mcahead")) {
            mcsim_ahead = g_ascii_strtoull(kv[1], NULL, 10);
            if (mcsim_ahead < 1) {
                fprintf(stderr, "cp_responder: mcahead=<n>, n >= 1\n");
                return -1;
            }
        } else if (!strcmp(kv[0], "lset")) {
            g_auto(GStrv) f = g_strsplit(kv[1], "/", 3);

            if (g_strv_length(f) != 3 || f[2][0] != 'x' || f[2][1] < '0' || f[2][1] > '3' || f[2][2] != '=') {
                fprintf(stderr, "cp_responder: lset=<off>/<opcode>/x<0-3>=<hex>\n");
                return -1;
            }
            lset.off = g_ascii_strtoull(f[0], NULL, 16);
            lset.op = g_ascii_strtoull(f[1], NULL, 16);
            lset.reg = f[2][1] - '0';
            lset.val = g_ascii_strtoull(f[2] + 3, NULL, 16);
        } else if (!strcmp(kv[0], "ltrace")) {
            g_auto(GStrv) e = g_strsplit(kv[1], ":", -1);

            ltrace = g_array_new(FALSE, FALSE, sizeof(uint32_t));
            ltrace_off = g_hash_table_new(g_direct_hash, g_direct_equal);
            ltrace_mem = g_hash_table_new(g_direct_hash, g_direct_equal);
            ltrace_r = g_array_new(FALSE, FALSE, sizeof(int));
            for (int j = 0; e[j]; j++) {
                g_auto(GStrv) vo = g_strsplit(e[j], "/", 2);
                uint32_t o = g_ascii_strtoull(vo[0], NULL, 16), op = vo[1] ? g_ascii_strtoull(vo[1], NULL, 16) : 0;
                char *at = vo[1] ? strchr(vo[1], '@') : NULL;
                /* x0..x3, or x19 (@19) */
                int r = (at && !strcmp(at + 1, "19")) ? 20 : (at && at[1] >= '0' && at[1] <= '3') ? at[1] - '0' + 1 : 0;

                g_array_append_val(ltrace_r, r);

                g_array_append_val(ltrace, o);
                g_array_append_val(ltrace, op);
            }
        } else if (!strcmp(kv[0], "syncdump")) {
            syncdump = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "syncok")) {
            syncok = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "trace")) {
            trace = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "sink")) {
            sink = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "deny")) {
            deny = parse_qids(kv[1]);
        } else if (!strcmp(kv[0], "inject")) {
            /* inject=<trigger>[:<trigger>...]><target>[/<src>]@<hex bytes>[+<rule>...] */
            g_auto(GStrv) rules = g_strsplit(kv[1], "+", -1);

            for (int r = 0; rules[r]; r++) {
                g_auto(GStrv) f = g_strsplit_set(rules[r], ">@", 3);
                struct inject_rule *ij = &inject[n_inject];

                if (n_inject == MAX_INJECT || !f[0] || !f[1] || !f[2] || strlen(f[2]) % 2) {
                    fprintf(stderr, "cp_responder: inject=<trigger>[:<trigger>]><target>[/<src>]"
                            "@<hex bytes>[+...] (max %d rules)\n", MAX_INJECT);
                    return -1;
                }
                ij->trigger = parse_qids(f[0]);
                ij->target = g_ascii_strtoull(f[1], NULL, 16);
                ij->src = strchr(f[1], '/') ? g_ascii_strtoull(strchr(f[1], '/') + 1, NULL, 16) : 0;
                if (strchr(f[1], '!')) {
                    char *e = NULL;

                    ij->arm_dst = g_ascii_strtoull(strchr(f[1], '!') + 1, &e, 16);
                    ij->arm_api = (e && *e == '.') ? g_ascii_strtoull(e + 1, NULL, 16) : 0;
                }
                ij->bytes = g_byte_array_new();
                for (const char *p = f[2]; *p; p += 2) {
                    char h[3] = { p[0], p[1], 0 };
                    guint8 x = g_ascii_strtoull(h, NULL, 16);

                    g_byte_array_append(ij->bytes, &x, 1);
                }
                n_inject++;
            }
        }
    }
    if (!status_words) {
        uint32_t one = 1;

        status_words = g_array_new(FALSE, FALSE, sizeof(uint32_t));
        g_array_append_val(status_words, one);
    }
    pass_by_qid = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
