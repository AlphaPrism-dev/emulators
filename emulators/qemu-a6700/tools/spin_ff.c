/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * spin_ff: opt-in QEMU plugin that fast-forwards verified guest busy-wait loops under -icount
 * (E9490).  Never loaded by default; a run without `-plugin libspin_ff.so,...` is unchanged.
 *
 * Problem.  83 % of the instructions of a cold ILCE-6700 AP boot are one loop of the camera's
 * eMMC driver that polls `jiffies` until a few SD-clock periods have passed.  `jiffies` changes
 * only in the timer interrupt, and under -icount with round-robin TCG no interrupt and no other
 * vCPU runs inside a slice.  Every iteration of a slice therefore computes the same result.
 *
 * What the plugin does.  For each loop of the spec file it hooks the loop-head instruction.  At a
 * hit it reads the loop "key" (the registers and guest memory the loop's exit test depends on).
 * When
 *   - this hit and the previous hit on the same vCPU were both the first instruction of their
 *     translation block (the back edge enters a new block, a fall-through entry does not),
 *   - exactly `insns` instructions were executed between the two hits (one whole, uninterrupted
 *     iteration that did not leave the loop), and
 *   - the key is byte-identical at both hits, and
 *   - the SHA-256 of every `sig` code region still matches,
 * then every further iteration with this key is the same computation with the same outcome.  The
 * plugin calls qemu_plugin_icount_ff(insns, ...) (patch_plugin_icount_ff.py), which removes whole
 * iterations from the vCPU's remaining slice budget.  The guest state is the state at a loop head,
 * which is what executing those iterations would have produced, and the virtual clock and the
 * instruction count advance by exactly the skipped instructions.  The rest of the slice (less
 * than one iteration) is executed normally, so the slice ends at the same instruction.
 *
 * It refuses (never skips) when a signature differs, a key item is unreadable, QEMU lacks the API
 * call, or -icount is off.  It never writes guest memory or registers.
 *
 * Limits.  The equality argument needs: (a) the loop reads nothing but the key items, registers
 * it sets itself, and constants; (b) nothing changes a key item inside a slice.  Both are claims
 * about the guest code named by the signatures and must be shown in the record that adds a loop
 * to a spec.  The instruction counts of other plugins do not include skipped iterations.
 *
 * Plugin arguments (key=value):
 *   spec=<file>   loop list (required), '#' starts a comment:
 *                   loop NAME HEAD_VA INSNS        loop head (hex VA) and instructions per iteration
 *                   sig VA LEN SHA256HEX           code region that must hash to this value (per loop)
 *                   keyreg REG                     register in the key (x19, x29, ...)
 *                   keymem abs VA LEN              LEN (1..64) bytes at an absolute guest VA
 *                   keymem REG OFFSET LEN          LEN bytes at <REG> + OFFSET (hex)
 *   out=<path>    report file (default stderr)
 *   dry=on        verify and count, but never skip (default off)
 *
 * Report lines:
 *   FIRST name=<n> vcpu=<c> units=<k>       first skip of a loop
 *   REFUSE name=<n> reason=<text>           first refusal of a loop (signature, key, API)
 *   LOOP name=<n> head=0x<va> insns=<n> head_hits=<k> candidates=<k> skips=<k> units=<k>
 *        skipped_insns=<k> refusals=<k>     one line per loop at exit
 */
#include <dlfcn.h>
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <qemu-plugin.h>

#include "a6700-plugin-compat.h"

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAX_LOOPS 8
#define MAX_SIGS 8
#define MAX_KEYS 8
#define MAX_KEY_LEN 64
#define MAX_SIG_LEN 4096
#define MAX_VCPUS 16
#define KEY_BYTES (MAX_KEYS * MAX_KEY_LEN)

typedef struct Sig {
    uint64_t va;
    unsigned len;
    uint8_t sha[32];
} Sig;

typedef struct KeyItem {
    bool is_mem;
    bool is_abs;
    char reg[16];
    struct qemu_plugin_register *handle;
    uint64_t off;
    unsigned len;
} KeyItem;

typedef struct VcpuState {
    bool valid;
    uint64_t count;
    unsigned key_len;
    uint8_t key[KEY_BYTES];
} VcpuState;

typedef struct Loop {
    char name[48];
    uint64_t head;
    uint64_t insns;
    Sig sig[MAX_SIGS];
    int n_sig;
    KeyItem key[MAX_KEYS];
    int n_key;
    bool refused_logged;
    bool first_logged;
    uint64_t head_hits, candidates, skips, units, refusals;
    VcpuState vs[MAX_VCPUS];
} Loop;

typedef struct Site {
    int loop;
    bool tb_first;
} Site;

typedef uint64_t (*icount_ff_fn)(uint64_t unit, uint64_t max_units);

static Loop loops[MAX_LOOPS];
static int n_loops;
static FILE *out;
static bool dry_run;
static bool regs_resolved;
static icount_ff_fn icount_ff;
static qemu_plugin_u64 insn_count;

static void refuse(Loop *l, const char *reason)
{
    l->refusals++;
    if (!l->refused_logged) {
        l->refused_logged = true;
        fprintf(out, "REFUSE name=%s reason=%s\n", l->name, reason);
        fflush(out);
    }
}

static bool read_reg_u64(struct qemu_plugin_register *h, uint64_t *v)
{
    GByteArray *b = g_byte_array_new();
    bool ok = h && A6700_READ_REG_OK(h, b) && b->len >= 8;

    *v = 0;
    if (ok) {
        memcpy(v, b->data, 8);   /* little-endian host and guest register image */
    }
    g_byte_array_free(b, TRUE);
    return ok;
}

static bool read_mem(uint64_t va, unsigned len, uint8_t *dst)
{
    GByteArray *m = g_byte_array_new();
    bool ok = qemu_plugin_read_memory_vaddr(va, m, len) && m->len >= len;

    if (ok) {
        memcpy(dst, m->data, len);
    }
    g_byte_array_free(m, TRUE);
    return ok;
}

/* Build the key at the current vCPU state. false: an item is unreadable. */
static bool build_key(Loop *l, uint8_t *key, unsigned *key_len)
{
    unsigned n = 0;

    for (int i = 0; i < l->n_key; i++) {
        KeyItem *k = &l->key[i];
        uint64_t v = 0;

        if (!k->is_abs && !read_reg_u64(k->handle, &v)) {
            return false;
        }
        if (!k->is_mem) {
            memcpy(key + n, &v, 8);
            n += 8;
        } else {
            if (!read_mem((k->is_abs ? 0 : v) + k->off, k->len, key + n)) {
                return false;
            }
            n += k->len;
        }
    }
    *key_len = n;
    return true;
}

static bool sigs_match(Loop *l)
{
    static uint8_t buf[MAX_SIG_LEN];

    for (int i = 0; i < l->n_sig; i++) {
        Sig *s = &l->sig[i];
        uint8_t digest[32];
        gsize dlen = sizeof digest;
        GChecksum *c;

        if (!read_mem(s->va, s->len, buf)) {
            return false;
        }
        c = g_checksum_new(G_CHECKSUM_SHA256);
        g_checksum_update(c, buf, s->len);
        g_checksum_get_digest(c, digest, &dlen);
        g_checksum_free(c);
        if (dlen != sizeof digest || memcmp(digest, s->sha, sizeof digest)) {
            return false;
        }
    }
    return true;
}

static void cb_head(unsigned int cpu, void *udata)
{
    Site *site = udata;
    Loop *l = &loops[site->loop];
    VcpuState *vs;
    uint64_t count;
    uint8_t key[KEY_BYTES];
    unsigned key_len = 0;
    bool same;

    l->head_hits++;
    if (cpu >= MAX_VCPUS) {
        return;
    }
    vs = &l->vs[cpu];
    if (!site->tb_first) {
        vs->valid = false;   /* fall-through entry into the loop: not a back edge */
        return;
    }
    count = qemu_plugin_u64_get(insn_count, cpu);
    if (!build_key(l, key, &key_len)) {
        vs->valid = false;
        refuse(l, "key-unreadable");
        return;
    }
    same = vs->valid && count - vs->count == l->insns && key_len == vs->key_len &&
           !memcmp(key, vs->key, key_len);
    vs->valid = true;
    vs->count = count;
    vs->key_len = key_len;
    memcpy(vs->key, key, key_len);
    if (!same) {
        return;
    }
    l->candidates++;
    if (!sigs_match(l)) {
        refuse(l, "signature-mismatch");
        return;
    }
    if (dry_run) {
        return;
    }
    if (!icount_ff) {
        refuse(l, "qemu-lacks-qemu_plugin_icount_ff");
        return;
    }
    uint64_t units = icount_ff(l->insns, UINT64_MAX);
    if (units) {
        l->skips++;
        l->units += units;
        if (!l->first_logged) {
            l->first_logged = true;
            fprintf(out, "FIRST name=%s vcpu=%u units=%" PRIu64 "\n", l->name, cpu, units);
            fflush(out);
        }
    }
}

static void tb_trans A6700_TB_CB_PARAMS(tb)
{
    size_t n = qemu_plugin_tb_n_insns(tb);

    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(
        tb, QEMU_PLUGIN_INLINE_ADD_U64, insn_count, n);
    for (size_t i = 0; i < n; i++) {
        uint64_t va = qemu_plugin_insn_vaddr(qemu_plugin_tb_get_insn(tb, i));

        for (int k = 0; k < n_loops; k++) {
            if (va == loops[k].head) {
                Site *s = g_new0(Site, 1);

                s->loop = k;
                s->tb_first = (i == 0);
                qemu_plugin_register_vcpu_insn_exec_cb(qemu_plugin_tb_get_insn(tb, i), cb_head,
                                                       QEMU_PLUGIN_CB_R_REGS, s);
            }
        }
    }
}

static void vcpu_init_cb A6700_VCPU_CB_PARAMS(vcpu_index)
{
    GArray *d;

    if (regs_resolved) {
        return;
    }
    d = qemu_plugin_get_registers();
    for (int k = 0; k < n_loops; k++) {
        for (int i = 0; i < loops[k].n_key; i++) {
            KeyItem *item = &loops[k].key[i];

            for (guint r = 0; !item->is_abs && r < d->len; r++) {
                qemu_plugin_reg_descriptor *rd = &g_array_index(d, qemu_plugin_reg_descriptor, r);

                if (rd->name && !strcmp(rd->name, item->reg)) {
                    item->handle = rd->handle;
                }
            }
        }
    }
    g_array_free(d, TRUE);
    regs_resolved = true;
}

static void plugin_exit A6700_EXIT_CB_PARAMS(p)
{
    for (int k = 0; k < n_loops; k++) {
        Loop *l = &loops[k];

        fprintf(out, "LOOP name=%s head=0x%" PRIx64 " insns=%" PRIu64 " head_hits=%" PRIu64
                " candidates=%" PRIu64 " skips=%" PRIu64 " units=%" PRIu64 " skipped_insns=%" PRIu64
                " refusals=%" PRIu64 "\n", l->name, l->head, l->insns, l->head_hits, l->candidates,
                l->skips, l->units, l->units * l->insns, l->refusals);
    }
    fflush(out);
}

static bool parse_hex_bytes(const char *hex, uint8_t *dst, size_t want)
{
    if (strlen(hex) != want * 2) {
        return false;
    }
    for (size_t i = 0; i < want; i++) {
        unsigned b;

        if (sscanf(hex + 2 * i, "%2x", &b) != 1) {
            return false;
        }
        dst[i] = (uint8_t)b;
    }
    return true;
}

static int load_spec(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];
    Loop *l = NULL;
    int lineno = 0;

    if (!f) {
        fprintf(stderr, "spin_ff: cannot open spec %s\n", path);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        char *tok[5];
        int nt = 0;

        lineno++;
        if (hash) {
            *hash = 0;
        }
        for (char *t = strtok(line, " \t\r\n"); t && nt < 5; t = strtok(NULL, " \t\r\n")) {
            tok[nt++] = t;
        }
        if (nt == 0) {
            continue;
        }
        if (!strcmp(tok[0], "loop") && nt == 4 && n_loops < MAX_LOOPS) {
            l = &loops[n_loops++];
            snprintf(l->name, sizeof l->name, "%s", tok[1]);
            l->head = g_ascii_strtoull(tok[2], NULL, 16);
            l->insns = g_ascii_strtoull(tok[3], NULL, 10);
            if (!l->insns) {
                goto bad;
            }
        } else if (!strcmp(tok[0], "sig") && nt == 4 && l && l->n_sig < MAX_SIGS) {
            Sig *s = &l->sig[l->n_sig++];

            s->va = g_ascii_strtoull(tok[1], NULL, 16);
            s->len = (unsigned)g_ascii_strtoull(tok[2], NULL, 10);
            if (!s->len || s->len > MAX_SIG_LEN || !parse_hex_bytes(tok[3], s->sha, 32)) {
                goto bad;
            }
        } else if (!strcmp(tok[0], "keyreg") && nt == 2 && l && l->n_key < MAX_KEYS) {
            KeyItem *k = &l->key[l->n_key++];

            snprintf(k->reg, sizeof k->reg, "%s", tok[1]);
        } else if (!strcmp(tok[0], "keymem") && nt == 4 && l && l->n_key < MAX_KEYS) {
            KeyItem *k = &l->key[l->n_key++];

            k->is_mem = true;
            k->is_abs = !strcmp(tok[1], "abs");
            snprintf(k->reg, sizeof k->reg, "%s", tok[1]);
            k->off = g_ascii_strtoull(tok[2], NULL, 16);
            k->len = (unsigned)g_ascii_strtoull(tok[3], NULL, 10);
            if (!k->len || k->len > MAX_KEY_LEN) {
                goto bad;
            }
        } else {
            goto bad;
        }
    }
    fclose(f);
    for (int k = 0; k < n_loops; k++) {
        if (!loops[k].n_sig || !loops[k].n_key) {
            fprintf(stderr, "spin_ff: loop %s needs at least one sig and one key item\n",
                    loops[k].name);
            return -1;
        }
    }
    return n_loops ? 0 : -1;
bad:
    fprintf(stderr, "spin_ff: bad spec line %d in %s\n", lineno, path);
    fclose(f);
    return -1;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    const char *spec = NULL;

    out = stderr;
    for (int i = 0; i < argc; i++) {
        char *eq = strchr(argv[i], '=');

        if (!eq) {
            fprintf(stderr, "spin_ff: bad arg %s\n", argv[i]);
            return -1;
        }
        *eq = 0;
        if (!strcmp(argv[i], "spec")) {
            spec = eq + 1;
        } else if (!strcmp(argv[i], "out")) {
            out = fopen(eq + 1, "w");
            if (!out) {
                return -1;
            }
        } else if (!strcmp(argv[i], "dry")) {
            dry_run = !strcmp(eq + 1, "on");
        } else {
            fprintf(stderr, "spin_ff: unknown arg %s\n", argv[i]);
            return -1;
        }
    }
    if (!spec || load_spec(spec)) {
        fprintf(stderr, "spin_ff: spec=<file> required and must hold at least one loop\n");
        return -1;
    }
    icount_ff = (icount_ff_fn)dlsym(RTLD_DEFAULT, "qemu_plugin_icount_ff");
    insn_count = qemu_plugin_scoreboard_u64(qemu_plugin_scoreboard_new(sizeof(uint64_t)));
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init_cb A6700_REG_UDATA);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans A6700_REG_UDATA);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
    return 0;
}
