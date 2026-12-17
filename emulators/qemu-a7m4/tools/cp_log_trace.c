/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * E9372 log-only QEMU plugin (API v4, QEMU 10.0) for the standalone sony-a6700-cp machine.
 *
 * It observes guest execution and never changes guest state: at chosen instruction addresses it
 * prints the AArch32 registers and, for a send probe, the first bytes of the message that r1 points to.
 * It exists to read the CP boot milestones that cpapp-b.bin enqueues to the OSAL log channel
 * 0x008F013A (not to the UART). The addresses are guest virtual addresses of the loaded image.
 *
 *   out=<path>        output file (default stderr)
 *   send=<va>         entry of an OSAL send function (r0 = queue id, r1 = message pointer);
 *                     one line per call whose (r0 & 0xFFFF) equals qid=
 *   qid=<hex>         queue id low half-word filter for send= (default 0x13A)
 *   msglen=<n>        bytes of the message to dump (default 64, max 256)
 *   at=<va>           plain probe: r0..r3, lr (repeatable, max 16)
 *   nullrange=<lo>-<hi>  (hex, repeatable, max 8) for instructions in [lo,hi): a data access whose
 *                     address is below 0x1000 prints cpu, pc, r0..r12, sp, lr and the access address
 *                     (log-only; locates a NULL dereference before the guest takes the abort)
 *   max=<n>           hard event bound (default 100000)
 */
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <qemu-plugin.h>

#include "a6700-plugin-compat.h"

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAX_AT 128
#define MAX_CPUS 16

static FILE *out;
static uint64_t send_va;
static uint32_t qid = 0x13A;
static unsigned msglen = 64;
static uint64_t at_va[MAX_AT];
static int n_at;
#define MAX_NR 8
static uint64_t nr_lo[MAX_NR], nr_hi[MAX_NR];
static int n_nr;
static uint64_t max_events = 100000;
static uint64_t events;
static uint64_t seq;

static struct qemu_plugin_register *reg_h[MAX_CPUS][16];
static struct qemu_plugin_register *reg_x30[MAX_CPUS];
static bool reg_ok[MAX_CPUS];

static const char *const REGN[16] = {
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
    "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc",
};

static void vcpu_init A6700_VCPU_CB_PARAMS(vcpu_index)
{
    GArray *regs = qemu_plugin_get_registers();
    if (vcpu_index >= MAX_CPUS) {
        g_array_free(regs, TRUE);
        return;
    }
    for (guint i = 0; i < regs->len; i++) {
        qemu_plugin_reg_descriptor *d =
            &g_array_index(regs, qemu_plugin_reg_descriptor, i);
        if (!strcmp(d->name, "x30") && !reg_x30[vcpu_index]) {
            reg_x30[vcpu_index] = d->handle;
        }
        for (int k = 0; k < 16; k++) {
            char xn[8];

            /* a7m4: an AArch64-capable CPU in AArch32 offers x0..x14 (= r0..r14) */
            snprintf(xn, sizeof(xn), "x%d", k);
            if (!reg_h[vcpu_index][k] &&
                (!strcmp(d->name, REGN[k]) || (k < 15 && !strcmp(d->name, xn)))) {
                reg_h[vcpu_index][k] = d->handle;
            }
        }
    }
    reg_ok[vcpu_index] = reg_h[vcpu_index][0] && reg_h[vcpu_index][1] && reg_h[vcpu_index][14];
    if (!reg_ok[vcpu_index]) {
        /* Diagnostic: the guest register view has no r0/r1/lr (AArch64 gdb view of an AArch32 CPU?). */
        fprintf(stderr, "cp_log_trace: vcpu %u has no r0/r1/lr; registers offered:", vcpu_index);
        for (guint i = 0; i < regs->len && i < 12; i++) {
            fprintf(stderr, " %s", g_array_index(regs, qemu_plugin_reg_descriptor, i).name);
        }
        fprintf(stderr, " (%u total)\n", regs->len);
    }
    g_array_free(regs, TRUE);
}

static uint32_t rd(unsigned cpu, int k)
{
    GByteArray *b = g_byte_array_new();
    uint32_t v = 0;
    if (cpu < MAX_CPUS && reg_h[cpu][k] && A6700_READ_REG_OK(reg_h[cpu][k], b) && b->len >= 4) {
        memcpy(&v, b->data, 4);   /* a7m4: AArch64 x-registers are 8 bytes; low word */
    }
    g_byte_array_free(b, TRUE);
    return v;
}

static void cb_send(unsigned int cpu, void *udata)
{
    if (!reg_ok[cpu] || events >= max_events) {
        return;
    }
    uint32_t r0 = rd(cpu, 0);
    uint32_t r1 = rd(cpu, 1);
    uint32_t lr = rd(cpu, 14);
    if ((r0 & 0xFFFF) != qid) {
        return;
    }
    events++;
    fprintf(out, "SEND seq=%" PRIu64 " cpu=%u qid=0x%08x msg=0x%08x lr=0x%08x\n",
            seq++, cpu, r0, r1, lr);
    GByteArray *m = g_byte_array_new();
    g_byte_array_set_size(m, msglen);
    if (qemu_plugin_read_memory_vaddr(r1, m, msglen)) {
        fprintf(out, "  hex:");
        for (unsigned i = 0; i < msglen; i++) {
            fprintf(out, " %02x", m->data[i]);
        }
        fprintf(out, "\n  txt: ");
        for (unsigned i = 2; i < msglen; i++) {
            uint8_t c = m->data[i];
            if (c == 0) {
                break;
            }
            fputc((c >= 32 && c < 127) ? c : '.', out);
        }
        fputc('\n', out);
    } else {
        fprintf(out, "  (message memory unreadable)\n");
    }
    g_byte_array_free(m, TRUE);
    fflush(out);
}

static void cb_at(unsigned int cpu, void *udata)
{
    if (events >= max_events) {
        return;
    }
    events++;
    if (!reg_ok[cpu]) {
        /* The plugin API offers only the AArch64 view here: report the hit, no register values. */
        fprintf(out, "AT 0x%08" PRIx64 " seq=%" PRIu64 " cpu=%u regs=unavailable\n",
                (uint64_t)(uintptr_t)udata, seq++, cpu);
        fflush(out);
        return;
    }
    uint64_t x30 = 0;
    if (reg_x30[cpu]) {
        GByteArray *b = g_byte_array_new();
        if (A6700_READ_REG_OK(reg_x30[cpu], b) && b->len >= 8) {
            memcpy(&x30, b->data, 8);
        }
        g_byte_array_free(b, TRUE);
    }
    fprintf(out, "AT 0x%08" PRIx64 " seq=%" PRIu64 " cpu=%u r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x lr=0x%08x x30=0x%" PRIx64 "\n",
            (uint64_t)(uintptr_t)udata, seq++, cpu, rd(cpu, 0), rd(cpu, 1), rd(cpu, 2),
            rd(cpu, 3), rd(cpu, 14), x30);
    {
        /* a7m4: also dump 32 bytes at r3 (va_list / argument block of a log call) */
        GByteArray *m = g_byte_array_new();

        g_byte_array_set_size(m, 32);
        if (qemu_plugin_read_memory_vaddr(rd(cpu, 3), m, 32)) {
            fprintf(out, "  r3mem:");
            for (unsigned i = 0; i < 32; i += 4) {
                fprintf(out, " %08x", m->data[i] | m->data[i + 1] << 8 |
                        m->data[i + 2] << 16 | (uint32_t)m->data[i + 3] << 24);
            }
            fputc('\n', out);
        }
        g_byte_array_free(m, TRUE);
    }
    fflush(out);
}

static void cb_mem(unsigned int cpu, qemu_plugin_meminfo_t info, uint64_t vaddr, void *udata)
{
    if (vaddr >= 0x1000 || !reg_ok[cpu] || events >= max_events) {
        return;
    }
    events++;
    fprintf(out, "NULLACC seq=%" PRIu64 " cpu=%u pc=0x%08" PRIx64 " %s vaddr=0x%08" PRIx64 "\n",
            seq++, cpu, (uint64_t)(uintptr_t)udata,
            qemu_plugin_mem_is_store(info) ? "store" : "load", vaddr);
    fprintf(out, "  ");
    for (int k = 0; k < 15; k++) {
        fprintf(out, "%s=%08x ", REGN[k], rd(cpu, k));
    }
    fputc('\n', out);
    fflush(out);
}

/* a7m4: sig=OFF:W0:W1 probes any address whose page offset is OFF and whose instruction
 * word (and the next one) are W0 (W1): position-independent probes for ASLR'd libraries. */
#define MAX_SIG 32
static uint32_t sig_off[MAX_SIG], sig_w0[MAX_SIG], sig_w1[MAX_SIG];
static int n_sig;

static uint32_t insn_word(struct qemu_plugin_insn *insn)
{
    uint32_t w = 0;
    if (qemu_plugin_insn_size(insn) >= 4) {
        qemu_plugin_insn_data(insn, &w, 4);
    }
    return w;
}

static void tb_trans A6700_TB_CB_PARAMS(tb)
{
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t va = qemu_plugin_insn_vaddr(insn) & ~1ULL;
        if (send_va && va == send_va) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, cb_send, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        for (int k = 0; k < n_nr; k++) {
            if (va >= nr_lo[k] && va < nr_hi[k]) {
                qemu_plugin_register_vcpu_mem_cb(insn, cb_mem, QEMU_PLUGIN_CB_R_REGS,
                                                 QEMU_PLUGIN_MEM_RW, (void *)(uintptr_t)va);
            }
        }
        for (int k = 0; k < n_sig; k++) {
            if ((va & 0xfff) == sig_off[k] && insn_word(insn) == sig_w0[k] &&
                (i + 1 >= n || insn_word(qemu_plugin_tb_get_insn(tb, i + 1)) == sig_w1[k])) {
                qemu_plugin_register_vcpu_insn_exec_cb(insn, cb_at, QEMU_PLUGIN_CB_R_REGS,
                                                       (void *)(uintptr_t)va);
            }
        }
        for (int k = 0; k < n_at; k++) {
            if (va == at_va[k]) {
                qemu_plugin_register_vcpu_insn_exec_cb(insn, cb_at, QEMU_PLUGIN_CB_R_REGS,
                                                       (void *)(uintptr_t)va);
            }
        }
    }
}

static void plugin_exit A6700_EXIT_CB_PARAMS(p)
{
    fprintf(out, "EXIT events=%" PRIu64 "\n", events);
    fflush(out);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    out = stderr;
    for (int i = 0; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) {
            fprintf(stderr, "cp_log_trace: bad arg %s\n", argv[i]);
            return -1;
        }
        *eq = 0;
        const char *k = argv[i], *v = eq + 1;
        if (!strcmp(k, "out")) {
            out = fopen(v, "w");
            if (!out) {
                return -1;
            }
        } else if (!strcmp(k, "send")) {
            send_va = strtoull(v, NULL, 16);
        } else if (!strcmp(k, "qid")) {
            qid = strtoul(v, NULL, 16);
        } else if (!strcmp(k, "msglen")) {
            msglen = strtoul(v, NULL, 0);
            if (msglen < 4 || msglen > 256) {
                return -1;
            }
        } else if (!strcmp(k, "at")) {
            if (n_at >= MAX_AT) {
                return -1;
            }
            at_va[n_at++] = strtoull(v, NULL, 16);
        } else if (!strcmp(k, "sig") && n_sig < MAX_SIG) {
            char *e;
            sig_off[n_sig] = strtoul(v, &e, 16);
            sig_w0[n_sig] = strtoul(e + 1, &e, 16);
            sig_w1[n_sig] = strtoul(e + 1, NULL, 16);
            n_sig++;
        } else if (!strcmp(k, "nullrange")) {
            char *dash = strchr(v, '-');
            if (!dash || n_nr >= MAX_NR) {
                return -1;
            }
            nr_lo[n_nr] = strtoull(v, NULL, 16);
            nr_hi[n_nr++] = strtoull(dash + 1, NULL, 16);
        } else if (!strcmp(k, "max")) {
            max_events = strtoull(v, NULL, 0);
        } else {
            fprintf(stderr, "cp_log_trace: unknown arg %s\n", k);
            return -1;
        }
    }
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init A6700_REG_UDATA);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans A6700_REG_UDATA);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
    return 0;
}
