/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Read-only QEMU 10.1 plugin for ILCE-7RM2 4.01 av-cam. See RE_FRONTEND.md. */
#include <glib.h>
#include <qemu-plugin.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

static const char *const names[] = { "r0", "r1", "r2", "lr", "r4", "r3", "r5", "sp" };
static struct qemu_plugin_register *regs[4][G_N_ELEMENTS(names)];
static bool watch;
static bool thermal;
static bool camera;
static bool movie;
/* ELF virtual addresses in the executable segment (file offset == VA).
 * Match the first instructions at runtime because libObj has ASLR. */
static const unsigned caution[] = {
    0x11b358, 0x11b3b8, 0x13fe28, /* SetTrigger, SetFactor, GetResource */
    0xfbc04,   /* SelfDiag::getPriority */
    0x9de2b8,  /* CamMgr, NID_BUILT_IN_STEADYSHOT_ERR */
    0xecc7c,   /* ARM PLT entry of InhMgr::ChangeInhFactorStatus */
    0x4724a0,  /* External factor getter, clears bit 15 */
};
static char *libobj;
static char *libmpr;

static bool read_args(unsigned cpu, GByteArray *buf, uint32_t *r)
{
    if (cpu >= G_N_ELEMENTS(regs)) {
        return false;
    }
    for (unsigned i = 0; i < G_N_ELEMENTS(names); i++) {
        g_byte_array_set_size(buf, 0);
        if (!regs[cpu][i] || qemu_plugin_read_register(regs[cpu][i], buf) != 4) {
            return false;
        }
        memcpy(&r[i], buf->data, 4);
        r[i] = GUINT32_FROM_LE(r[i]);
    }
    return true;
}

static void log_caution(unsigned cpu, void *ptr)
{
    unsigned pc = GPOINTER_TO_UINT(ptr);
    GByteArray *buf = g_byte_array_new();
    uint32_t r[G_N_ELEMENTS(names)];
    for (size_t j = 0; j < G_N_ELEMENTS(caution); j++) {
        unsigned entry = caution[j];
        if ((entry & 4095) != (pc & 4095) ||
            !qemu_plugin_read_memory_vaddr(pc, buf, 16) ||
            memcmp(buf->data, libobj + entry, 16)) {
            continue;
        }
        if (!read_args(cpu, buf, r)) {
            break;
        }
        if ((entry == 0xecc7c && r[1] != 0xd66) ||
            (entry == 0x4724a0 && r[1] != 0x8d66)) {
            break;
        }
        if (entry == 0x9de2b8) {
            g_byte_array_set_size(buf, 0);
            if (qemu_plugin_read_memory_vaddr(r[4], buf, 9)) {
                fprintf(stderr, "CamMgr id=%04x value=%u\n",
                        buf->data[2] | (buf->data[3] << 8), buf->data[8]);
            }
        }
        fprintf(stderr, "caution pc=%x base=%x args=%x,%x,%x lr=%x\n",
                entry, pc - entry, r[0], r[1], r[2], r[3]);
        break;
    }
    g_byte_array_unref(buf);
}

static void init_cpu(qemu_plugin_id_t id, unsigned cpu)
{
    if (cpu >= G_N_ELEMENTS(regs)) {
        return;
    }
    GArray *all = qemu_plugin_get_registers();
    for (unsigned i = 0; i < all->len; i++) {
        qemu_plugin_reg_descriptor *d = &g_array_index(all, qemu_plugin_reg_descriptor, i);
        for (unsigned j = 0; j < G_N_ELEMENTS(names); j++) {
            if (!strcmp(d->name, names[j])) {
                regs[cpu][j] = d->handle;
            }
        }
    }
    g_array_free(all, TRUE);
}

static bool camera_probe(unsigned pc)
{
    switch (pc) {
    case 0x4372eba8: /* SteadyShot diagnostic code */
    case 0x4372ef18: /* SteadyShot error status */
    case 0x43870938: /* CaifCom::SndEvent */
    case 0x43870a58: /* CaifCom::RcvEvent, before blocking */
    case 0x43870ade: /* expected category and command received */
    case 0x4370ce84: /* DFE path mask, callback */
    case 0x4370ce38: /* DFE source 9 */
    case 0x43bb928a: /* wait for event group 0x16 */
    case 0x4388119e: /* read-out wait returned */
    case 0x43bb94ba: /* IDT completion */
    case 0x43902e34: /* transform OPD statistics */
    case 0x43bc6fd0: /* statistics transform returned */
    case 0x43ac6c2c: /* fatal trap */
    case 0x43bb9156: /* shutter open completion */
    case 0x43bb92fa: /* DFE path 0x10 completion */
        return true;
    default:
        return false;
    }
}

static void message(unsigned cpu, void *data)
{
    GByteArray *buf = g_byte_array_new();
    uint32_t r[G_N_ELEMENTS(names)];
    if (!read_args(cpu, buf, r)) {
        goto out;
    }
    if (camera && camera_probe(GPOINTER_TO_UINT(data))) {
        fprintf(stderr, "camera pc=%08x args=%x,%x,%x lr=%08x\n",
                GPOINTER_TO_UINT(data), r[0], r[1], r[2], r[3]);
        goto out;
    }
    if (GPOINTER_TO_UINT(data) == 0x43893570) {
        /* The 0x2075 encoder reaches this block on a change or force-send.
         * r3 holds the encoder context. The status lives at *(ctx+44)+65. */
        g_byte_array_set_size(buf, 0);
        if (qemu_plugin_read_memory_vaddr(r[5] + 0x2c, buf, 4)) {
            uint32_t state;
            memcpy(&state, buf->data, sizeof(state));
            state = GUINT32_FROM_LE(state) + 0x41;
            g_byte_array_set_size(buf, 0);
            if (qemu_plugin_read_memory_vaddr(state, buf, 1)) {
                fprintf(stderr, "av-cam id=2075 addr=%08x value=%u forced=%x\n",
                        state, buf->data[0], r[2]);
            }
        }
        goto out;
    }
    if (GPOINTER_TO_UINT(data) == 0x40184c40) {
        if (r[0] <= 0x441274d7 && 0x441274d7 - r[0] < r[2]) {
            fprintf(stderr, "copy dst=%08x src=%08x bytes=%u lr=%08x\n",
                    r[0], r[1], r[2], r[3]);
        }
        goto out;
    }
    if (data) {
        fprintf(stderr, "IMX251 pc=%08x r0=%u r1=%u\n", GPOINTER_TO_UINT(data), r[0], r[1]);
        goto out;
    }
    /* Channel 3 duplicates some messages. Count only channel 1. */
    g_byte_array_set_size(buf, 0);
    if (r[0] == 1 && r[2] && qemu_plugin_read_memory_vaddr(r[1], buf, MIN(r[2], 192u))) {
        fprintf(stderr, "L%u %08x [1] %.*s\n", cpu, r[3], (int)buf->len, buf->data);
    }
out:
    g_byte_array_unref(buf);
}

static void store(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t addr, void *pc)
{
    /* The kernel and user services can have different aliases of the page. */
    unsigned delta = (0x4d7 - addr) & 0xfff;
    if (delta >= 16 || delta >= (1u << qemu_plugin_mem_size_shift(info))) {
        return;
    }
    struct qemu_plugin_hwaddr *hw = qemu_plugin_get_hwaddr(info, addr);
    if (!hw || qemu_plugin_hwaddr_phys_addr(hw) + delta != 0x841274d7) {
        return;
    }
    GByteArray *buf = g_byte_array_new();
    if (qemu_plugin_read_memory_vaddr(addr + delta, buf, 1)) {
        fprintf(stderr, "cpu=%u pc=%08x store=%08x obj[31]=%02x\n",
                cpu, GPOINTER_TO_UINT(pc), (unsigned)addr, buf->data[0]);
    }
    g_byte_array_unref(buf);
}

/* ILCE-7RM2 4.01. Application addresses are ELF offsets. The camera
 * process uses fixed addresses. Do not infer a library base from one hit. */
typedef struct MovieSite {
    uint32_t pc;
    const char *name;
} MovieSite;

static const MovieSite movie_sites[] = {
    { 0x592d78, "rec_id" },          /* r0 = normalized model event */
    { 0x592d80, "rec_state" },
    { 0x59e778, "rec_action" },      /* r1 indexes the TBH at 0x59e784 */
    { 0x59e1a8, "rec_single" },
    { 0x59e3be, "rec_single_result" },
    { 0x58aba6, "rec_conclusive_result" },
    { 0x58ac70, "rec_stop" },
    { 0xea948, "mpr_pre_start" },
    { 0xf0324, "mpr_start" },
    { 0x863fea, "mpr_start_result" },
    { 0x852c16, "mpr_callback" },
    { 0x85306a, "mpr_callback_alt" },
    { 0x850c5e, "mpr_cancel_path" },
    { 0xea0ac, "mpr_cancel" },
    { 0xef6ec, "mpr_stop" },
    { 0xea684, "mpr_post_stop" },
    { 0x435be888, "syshs" },         /* matched notification 0xc20219 */
    { 0x435bca84, "av_pre" },
    { 0x435bae14, "av_pre_reply" },
    { 0x435ba5bc, "av_response" },
    { 0x43adbe18, "av_format" },
    { 0x435b7670, "ex_handle" },
    { 0x435b7540, "ex_receive" },     /* return from 0x43adb0fc */
    { 0x435b75ac, "ex_dispatch" },    /* r3 = resolved handler */
    { 0x435b7110, "ex_started" },     /* ExCodec::FirmStarted */
    { 0x435b7150, "ex_check" },
    { 0x435b7180, "ex_notify" },      /* r1 = 9 */
    { 0x435b7080, "ex_info" },        /* ExCodec::FirmInfo */
    { 0x4362f8a2, "ex_rec_log" },     /* ExCodecEnc::Rec */
    { 0x4362f9d8, "ex_activate_log" },
    { 0x58c182, "ee_submit" },
    { 0x58c270, "audio_submit" },
    { 0x9900fa, "movie_send" },       /* 0x3000 */
    { 0x990138, "still_send" },       /* 0x3003 */
    { 0x991996, "parallel_send" },    /* 0x4081 */
    { 0x99033a, "ee_reply" },         /* r1 = event ID */
    { 0x58c3bc, "video_handler" },
    { 0x58c45c, "ee_type" },
    { 0x58a810, "video_store_4" },
    { 0x58a834, "video_store_6" },
    { 0x58a854, "audio_store" },
    { 0x435802a2, "adf_zoom_state" }, /* old and new state */
    { 0x4357adf0, "adf_release" },    /* Ioy011 vsync state */
    { 0x439b2fd8, "zoom_callback" },  /* 0x14 config, 0x15 open */
    { 0x439b2c0e, "zoom_driver" },    /* store to driver +0x28 */
    { 0x59ac0a, "ready" },
    { 0x59ac10, "video_check" },
    { 0x59ac1a, "audio_check" },
    { 0x59ac2e, "exclusion_check" },
    { 0x59ac98, "ready_post" },       /* r1 = 0x108 */
    { 0x59ac9c, "ready_return" },
    { 0x43b0d56c, "ex_queue" },       /* lower receive return */
    { 0x43ad86bc, "ex_signal" },      /* r1 = event slot */
    { 0x58ad64, "rec_enter" },
    { 0x58add2, "rec_submit" },       /* command 0x2001 returned */
    { 0x58acb6, "stop_submit" },
    { 0x43802f30, "pin_offer" },      /* r0 = output */
    { 0x4380418a, "pin_result" },     /* r5 = output, r0 = status */
    { 0x43bbbc46, "camera_command" },
    { 0x4388f936, "camera_wait" },
    { 0x437f0366, "camera_reply" },
    { 0x43bbc4be, "movie_reply" },
    { 0x43ac066c, "opd_kind" },
    { 0x43902870, "ec_status" },
    { 0x439029ae, "cc_status" },
};

/* Optional libmpr.so probes. As for libObj, match the relocated code. */
static const MovieSite mpr_sites[] = {
    { 0x3693ec, "rec_line_set" },
    { 0x36923c, "rec_line_status" },
    { 0x37a500, "stop_all_lines" },
    { 0x37a51c, "stop_mux" },
    { 0x37a538, "stop_encoder" },
    { 0x37a556, "stop_requested" },
    { 0x37a5f6, "stop_complete" },
    { 0x7942b8, "api_start" },
    { 0x49d6b4, "fea_start" },
    { 0x488214, "core_pre" },
    { 0x48825c, "core_start" },
    { 0x488698, "core_stop" },
    { 0x360c04, "core_record" },
    { 0x4b21ba, "encoder_run" },
    { 0x36605c, "encoder_return" },
    { 0x2e7bf8, "codec_send" },
    { 0x2ef9a0, "codec_response" },
    { 0x6e85ec, "core_text" },
};

static const MovieSite *movie_index[4096];
static const char *movie_image[4096];

static bool load_movie_image(const char *path, char **image, const char *digest,
                             const char *name)
{
    gsize size;
    if (!g_file_get_contents(path, image, &size, NULL)) {
        return false;
    }
    gchar *sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256,
                                             (const guchar *)*image, size);
    bool valid = !strcmp(sum, digest);
    g_free(sum);
    if (!valid) {
        fprintf(stderr, "Expected the ILCE-7RM2 4.01 %s\n", name);
        g_clear_pointer(image, g_free);
    }
    return valid;
}

static bool index_movie_sites(const MovieSite *sites, size_t count,
                              const char *image)
{
    for (size_t i = 0; i < count; i++) {
        unsigned offset = sites[i].pc & 4095;
        if (movie_index[offset]) {
            fprintf(stderr, "Duplicate movie probe page offset %03x\n", offset);
            return false;
        }
        movie_index[offset] = &sites[i];
        movie_image[offset] = image;
    }
    return true;
}

static void movie_event(unsigned cpu, void *data)
{
    uint32_t pc = GPOINTER_TO_UINT(data);
    const MovieSite *site = movie_index[pc & 4095];
    GByteArray *buf = g_byte_array_new();
    uint32_t r[G_N_ELEMENTS(names)];
    if (site->pc < 0x1000000 &&
        (!qemu_plugin_read_memory_vaddr(pc, buf, 16) ||
         memcmp(buf->data, movie_image[pc & 4095] + site->pc, 16))) {
        goto out;
    }
    if (!read_args(cpu, buf, r)) {
        fprintf(stderr, "movie read_error site=%s\n", site->name);
        goto out;
    }
    if (site->pc == 0x43adbe18) {
        /* Capture only the four known log call sites. Never print guest text. */
        const char *name;
        uint32_t args[4];
        switch (r[3]) {
        case 0x435d5d9f: name = "codec_route"; break;
        case 0x4363d9df: name = "stream_buffers"; break;
        case 0x4363da0d: name = "info_tables"; break;
        case 0x435ba215: name = "input_size"; break;
        default: goto out;
        }
        g_byte_array_set_size(buf, 0);
        if (r[7] > UINT32_MAX - sizeof(args) ||
            !qemu_plugin_read_memory_vaddr(r[7], buf, sizeof(args))) {
            fprintf(stderr, "movie read_error site=%s\n", name);
            goto out;
        }
        memcpy(args, buf->data, sizeof(args));
        fprintf(stderr, "movie %s a=%08x b=%08x c=%08x d=%08x\n", name,
                GUINT32_FROM_LE(args[0]), GUINT32_FROM_LE(args[1]),
                GUINT32_FROM_LE(args[2]), GUINT32_FROM_LE(args[3]));
    } else if (site->pc == 0x435ba5bc || site->pc == 0x2ef9a0 ||
               site->pc == 0x2e7bf8) {
        uint32_t msg[8];
        uint32_t addr = site->pc == 0x435ba5bc ? r[1] : r[0];
        g_byte_array_set_size(buf, 0);
        if (addr > UINT32_MAX - sizeof(msg) ||
            !qemu_plugin_read_memory_vaddr(addr, buf, sizeof(msg))) {
            fprintf(stderr, "movie read_error site=%s\n", site->name);
            goto out;
        }
        memcpy(msg, buf->data, sizeof(msg));
        /* The low half of the first word may contain uninitialized data. */
        fprintf(stderr, "movie %s source=%08x id=%04x word3=%08x\n",
                site->name, GUINT32_FROM_LE(msg[7]),
                GUINT32_FROM_LE(msg[0]) >> 16, GUINT32_FROM_LE(msg[3]));
    } else if (site->pc >= 0x37a500 && site->pc <= 0x37a556) {
        /* Boolean arguments passed to the 4.01 recorder status logger. */
        fprintf(stderr, "movie %s value=%u\n", site->name, r[1]);
    } else if (site->pc == 0x6e85ec) {
        switch (r[1] - (pc - site->pc)) {
        case 0x9014a3: fprintf(stderr, "movie mux_check_audio\n"); break;
        case 0x90157b: fprintf(stderr, "movie mux_wait_audio\n"); break;
        case 0x901d09: fprintf(stderr, "movie mux_executable\n"); break;
        case 0x901061: fprintf(stderr, "movie mux_transfer\n"); break;
        case 0x9013f2: fprintf(stderr, "movie mux_termination\n"); break;
        case 0x901067: fprintf(stderr, "movie mux_end\n"); break;
        case 0x89be35: fprintf(stderr, "movie wait_run_cb\n"); break;
        case 0x8a5621: fprintf(stderr, "movie mux_run\n"); break;
        case 0x8a5650: fprintf(stderr, "movie encoder_cmd_run\n"); break;
        case 0x9013d4: fprintf(stderr, "movie mux_check_video\n"); break;
        case 0x901d18: fprintf(stderr, "movie mux_wait\n"); break;
        }
    } else if (site->pc == 0x435802a2) {
        fprintf(stderr, "movie adf_zoom_state old=%u new=%u\n", r[6], r[1]);
    } else if (site->pc == 0x4357adf0) {
        fprintf(stderr, "movie adf_release state=%u\n", r[0]);
    } else if (site->pc == 0x439b2fd8) {
        fprintf(stderr, "movie zoom_callback id=%02x\n", r[5]);
    } else if (site->pc == 0x439b2c0e) {
        fprintf(stderr, "movie zoom_driver state=%u\n", r[6]);
    } else if (site->pc == 0x43ac066c) {
        fprintf(stderr, "movie opd_kind value=%04x\n", r[0]);
    } else if (site->pc == 0x43902870 || site->pc == 0x439029ae) {
        fprintf(stderr, "movie %s value=%08x\n", site->name, r[5]);
    } else if (site->pc == 0x59ac0a) {
        /* Request, prerequisite, video and audio, in address order. */
        g_byte_array_set_size(buf, 0);
        if (r[4] > UINT32_MAX - 0x2fd ||
            !qemu_plugin_read_memory_vaddr(r[4] + 0x2fa, buf, 4)) {
            fprintf(stderr, "movie read_error site=ready\n");
            goto out;
        }
        fprintf(stderr, "movie ready bytes=%02x%02x%02x%02x\n",
                buf->data[0], buf->data[1], buf->data[2], buf->data[3]);
    } else if (site->pc == 0x4388f936) {
        /* This return path follows the first mismatch in the active mask. */
        fprintf(stderr, "movie camera_wait mask=%04x slot=%u want=%04x have=%04x\n",
                r[2], r[5], r[6], r[4]);
    } else if (site->pc == 0x43802f30) {
        /* Zero skips the offer. State 2 is consumed by the sender. */
        g_byte_array_set_size(buf, 0);
        if (r[0] > 3 ||
            !qemu_plugin_read_memory_vaddr(0x440407bc + 4 * r[0], buf, 4)) {
            fprintf(stderr, "movie read_error site=pin_offer\n");
            goto out;
        }
        uint32_t state;
        memcpy(&state, buf->data, sizeof(state));
        fprintf(stderr, "movie pin_offer output=%u state=%u\n",
                r[0], GUINT32_FROM_LE(state));
    } else if (site->pc == 0x4380418a) {
        fprintf(stderr, "movie %s output=%u status=%d\n",
                site->name, r[6], (int32_t)r[0]);
    } else {
        fprintf(stderr, "movie %s r0=%08x r1=%08x r3=%08x r2=%08x lr=%08x\n",
                site->name, r[0], r[1], r[5], r[2], r[3]);
    }
out:
    g_byte_array_unref(buf);
}

static void movie_translate(struct qemu_plugin_tb *tb)
{
    for (size_t i = 0; i < qemu_plugin_tb_n_insns(tb); i++) {
        struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(tb, i);
        uint32_t pc = qemu_plugin_insn_vaddr(in);
        const MovieSite *site = movie_index[pc & 4095];
        uint8_t op[2];
        if (!site) {
            continue;
        }
        if (site->pc < 0x1000000) {
            if (pc >= 0x3f000000 || pc < site->pc ||
                qemu_plugin_insn_data(in, op, sizeof(op)) != sizeof(op) ||
                memcmp(op, movie_image[pc & 4095] + site->pc, sizeof(op))) {
                continue;
            }
        } else if (pc != site->pc) {
            continue;
        }
        qemu_plugin_register_vcpu_insn_exec_cb(in, movie_event,
                                              QEMU_PLUGIN_CB_R_REGS,
                                              GUINT_TO_POINTER(pc));
    }
}

static void translate(qemu_plugin_id_t id, struct qemu_plugin_tb *tb)
{
    uint64_t start = qemu_plugin_tb_vaddr(tb);
    if (movie && (start < 0x3f000000 ||
                  (start >= 0x43541000 && start < 0x43c00000))) {
        movie_translate(tb);
    }
    if (libobj && start < 0x3f000000) {
        for (size_t i = 0; i < G_N_ELEMENTS(caution); i++) {
            if ((start & 4095) == (caution[i] & 4095)) {
                qemu_plugin_register_vcpu_tb_exec_cb(tb, log_caution, QEMU_PLUGIN_CB_R_REGS,
                                                     GUINT_TO_POINTER(start));
                break;
            }
        }
    }
    if ((libobj && start == 0x43893570) || (camera && camera_probe(start))) {
        qemu_plugin_register_vcpu_tb_exec_cb(tb, message, QEMU_PLUGIN_CB_R_REGS,
                                             GUINT_TO_POINTER(start));
    }
    if (!watch && (start < 0x43986000 || start > 0x43986aa8) &&
        !(thermal && start >= 0x43545000 && start <= 0x43545372)) {
        return;
    }
    for (size_t i = 0; i < qemu_plugin_tb_n_insns(tb); i++) {
        struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(tb, i);
        uint32_t pc = qemu_plugin_insn_vaddr(in);
        if (pc == 0x43986aa8) {
            qemu_plugin_register_vcpu_insn_exec_cb(in, message, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        if ((thermal && (pc == 0x4354536e || pc == 0x43545372)) ||
            (watch && pc == 0x40184c40)) {
            qemu_plugin_register_vcpu_insn_exec_cb(in, message, QEMU_PLUGIN_CB_R_REGS,
                                                  GUINT_TO_POINTER(pc));
        }
        if (watch) {
            qemu_plugin_register_vcpu_mem_cb(in, store, QEMU_PLUGIN_CB_R_REGS,
                                            QEMU_PLUGIN_MEM_W, GUINT_TO_POINTER(pc));
        }
    }
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                          int argc, char **argv)
{
    if (!info->system_emulation || strcmp(info->target_name, "arm")) {
        return -1;
    }
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "watch=on")) {
            watch = true;
        } else if (!strcmp(argv[i], "thermal=on")) {
            thermal = true;
        } else if (!strcmp(argv[i], "camera=on")) {
            camera = true;
        } else if (!strcmp(argv[i], "movie=on")) {
            movie = true;
        } else if (g_str_has_prefix(argv[i], "libmpr=") && !libmpr) {
            if (!load_movie_image(argv[i] + 7, &libmpr,
                    "f051eed3175e0eb6df7aeba1928ba0936f36f812379ac338d10a19f9be1f2b6b",
                    "libmpr.so")) {
                return -1;
            }
        } else if (g_str_has_prefix(argv[i], "libobj=") && !libobj) {
            if (!load_movie_image(argv[i] + 7, &libobj,
                    "3a2e917d7e95b8ef59140e195be3e797dd9d6356eaf677e6744caab12554b817",
                    "libObj.so")) {
                return -1;
            }
        } else {
            return -1;
        }
    }
    if (movie) {
        if (!libobj) {
            fprintf(stderr, "movie=on requires libobj=/path/to/libObj.so\n");
            return -1;
        }
        if (!index_movie_sites(movie_sites, G_N_ELEMENTS(movie_sites), libobj) ||
            (libmpr && !index_movie_sites(mpr_sites, G_N_ELEMENTS(mpr_sites), libmpr))) {
            return -1;
        }
    }
    qemu_plugin_register_vcpu_init_cb(id, init_cpu);
    qemu_plugin_register_vcpu_tb_trans_cb(id, translate);
    return 0;
}
