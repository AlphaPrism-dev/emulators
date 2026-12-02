/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Passive, bounded QEMU v7 observer. See docs/DFEOUT_CALL_CONTEXT.md. */
#include <glib.h>
#include <qemu-plugin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
enum { MAX_RULES = 4096, MAX_FRAMES = 8192, MAX_CPUS = 4, STACK_BYTES = 6144 };
#define CODE_LO 0x635c6000u
#define CODE_HI 0x63dd0000u

typedef struct { uint32_t pc, addr, value, prefix; } Writer;
typedef struct { uint32_t pc, ret, operand, indirect, size, bytes; } Call;
typedef struct { uint32_t ret, sp, target; } Frame;
static Writer writers[MAX_RULES];
static Call calls[MAX_RULES];
static uint32_t nwriters, ncalls, max_samples, samples;
static uint32_t external_return;
static Call external_call;
static Frame pending[MAX_CPUS];
static struct qemu_plugin_register *regs[MAX_CPUS][16];
static GHashTable *writer_sites, *call_sites, *return_sites, *frames, *seen, *entry_sites, *awaiting;
static GMutex mutex;
static FILE *log_file;
static const char *marker;
static gint started, stopped;

static int writer_cmp(const void *a, const void *b)
{
    const Writer *x = a, *y = b;
    if (x->pc != y->pc) return x->pc < y->pc ? -1 : 1;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    return (x->value > y->value) - (x->value < y->value);
}

static gboolean read_words(FILE *file, uint32_t *words, size_t count)
{
    if (fread(words, 4, count, file) != count) return FALSE;
    for (size_t i = 0; i < count; i++) words[i] = GUINT32_FROM_LE(words[i]);
    return TRUE;
}

static gboolean code_pc(uint32_t pc) { return pc >= CODE_LO && pc < CODE_HI && !(pc & 1); }

static gboolean load_rules(FILE *file)
{
    char magic[8];
    uint32_t header[3];
    if (fread(magic, 1, 8, file) != 8 || memcmp(magic, "DFECALL1", 8) ||
        !read_words(file, header, 3)) return FALSE;
    nwriters = header[0]; ncalls = header[1]; max_samples = header[2];
    if (!nwriters || nwriters > MAX_RULES || ncalls > MAX_RULES ||
        !max_samples || max_samples > 65536) return FALSE;
    for (unsigned i = 0; i < nwriters; i++) {
        uint32_t w[4];
        if (!read_words(file, w, 4)) return FALSE;
        writers[i] = (Writer){ w[0], w[1], w[2], w[3] };
        if (!code_pc(w[0]) || w[1] < 0xf0000000u || w[3] > 65535 ||
            (i && writer_cmp(&writers[i-1], &writers[i]) >= 0)) return FALSE;
        g_hash_table_insert(writer_sites, GUINT_TO_POINTER(w[0]), &writers[i]);
    }
    for (unsigned i = 0; i < ncalls; i++) {
        uint32_t c[6];
        if (!read_words(file, c, 6)) return FALSE;
        calls[i] = (Call){ c[0], c[1], c[2], c[3], c[4], c[5] };
        if (!code_pc(c[0]) || !code_pc(c[1] & ~1u) || (c[4] != 2 && c[4] != 4) ||
            (c[1] & ~1u) != c[0] + c[4] || c[3] > 1 || (c[3] && c[2] > 14) ||
            !g_hash_table_insert(call_sites, GUINT_TO_POINTER(c[0]), &calls[i])) return FALSE;
        g_hash_table_add(return_sites, GUINT_TO_POINTER(c[1] & ~1u));
    }
    return fgetc(file) == EOF && !ferror(file);
}

static void init_cpu(unsigned cpu, void *unused)
{
    static const char *names[] = {"r0","r1","r2","r3","r4","r5","r6","r7",
                                  "r8","r9","r10","r11","r12","sp","lr","pc"};
    if (cpu >= MAX_CPUS) return;
    g_autoptr(GArray) list = qemu_plugin_get_registers();
    for (guint i = 0; i < list->len; i++) {
        qemu_plugin_reg_descriptor *d = &g_array_index(list, qemu_plugin_reg_descriptor, i);
        for (unsigned n = 0; n < G_N_ELEMENTS(names); n++)
            if (!strcmp(d->name, names[n])) regs[cpu][n] = d->handle;
    }
}

static gboolean reg32(unsigned cpu, unsigned reg, uint32_t *value)
{
    g_autoptr(GByteArray) buf = g_byte_array_new();
    if (cpu >= MAX_CPUS || !regs[cpu][reg] ||
        !qemu_plugin_read_register(regs[cpu][reg], buf) || buf->len != 4) return FALSE;
    memcpy(value, buf->data, 4);
    *value = GUINT32_FROM_LE(*value);
    return TRUE;
}

static uint64_t frame_key(uint32_t ret, uint32_t sp) { return ((uint64_t)ret << 32) | sp; }

static void limit_reached(const char *reason)
{
    /* Called with mutex held. Never change guest execution or registers. */
    if (g_atomic_int_compare_and_exchange(&stopped, 0, 1)) {
        fprintf(log_file, "limit reason=%s samples=%u\n", reason, samples);
        fflush(log_file);
    }
}

static void call_hit(unsigned cpu, void *data)
{
    const Call *call = data;
    if (cpu >= MAX_CPUS || g_atomic_int_get(&stopped)) return;
    pending[cpu].ret = 0;
    uint32_t sp, target = call->operand;
    if (!reg32(cpu, 13, &sp) || sp < 0x60000000u || sp >= 0x80000000u || sp % 4) return;
    uint64_t key = frame_key(call->ret, sp);
    gboolean have_target = !call->indirect || reg32(cpu, call->operand, &target);
    gboolean checked = have_target && g_hash_table_contains(entry_sites, GUINT_TO_POINTER(target & ~1u));
    g_mutex_lock(&mutex);
    g_hash_table_remove(frames, &key);
    g_hash_table_remove(awaiting, &key);
    if (checked) {
        if (g_hash_table_size(awaiting) >= MAX_FRAMES) limit_reached("awaiting-entry");
        else g_hash_table_replace(awaiting, g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(target));
    }
    g_mutex_unlock(&mutex);
    if (have_target && !checked) pending[cpu] = (Frame){call->ret, sp, target};
}

static void checked_entry(unsigned cpu, void *pc)
{
    uint32_t lr, sp;
    if (g_atomic_int_get(&stopped) || !reg32(cpu, 13, &sp) || !reg32(cpu, 14, &lr)) return;
    uint64_t key = frame_key(lr, sp);
    g_mutex_lock(&mutex);
    gpointer target;
    if (g_hash_table_lookup_extended(awaiting, &key, NULL, &target) &&
        (GPOINTER_TO_UINT(target) & ~1u) == GPOINTER_TO_UINT(pc)) {
        if (g_hash_table_size(frames) >= MAX_FRAMES) limit_reached("active-frames");
        else g_hash_table_replace(frames, g_memdup2(&key, sizeof(key)), target);
        g_hash_table_remove(awaiting, &key);
    }
    g_mutex_unlock(&mutex);
}

static void verify_entry(unsigned cpu, void *pc)
{
    if (cpu >= MAX_CPUS || g_atomic_int_get(&stopped)) return;
    Frame f = pending[cpu];
    if (!f.ret) return;
    pending[cpu].ret = 0;
    if ((f.target & ~1u) != GPOINTER_TO_UINT(pc)) return;
    uint64_t key = frame_key(f.ret, f.sp);
    g_mutex_lock(&mutex);
    if (g_hash_table_size(frames) >= MAX_FRAMES) limit_reached("active-frames");
    else g_hash_table_replace(frames, g_memdup2(&key, sizeof(key)), GUINT_TO_POINTER(f.target));
    g_mutex_unlock(&mutex);
}

static void return_hit(unsigned cpu, void *pc)
{
    uint32_t sp;
    if (g_atomic_int_get(&stopped) || !reg32(cpu, 13, &sp)) return;
    uint64_t arm = frame_key(GPOINTER_TO_UINT(pc), sp), thumb = arm | ((uint64_t)1 << 32);
    g_mutex_lock(&mutex);
    g_hash_table_remove(frames, &arm);
    g_hash_table_remove(frames, &thumb);
    g_hash_table_remove(awaiting, &arm);
    g_hash_table_remove(awaiting, &thumb);
    g_mutex_unlock(&mutex);
}

static void store_hit(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t addr, void *pc)
{
    if (cpu >= MAX_CPUS || g_atomic_int_get(&stopped) || addr > UINT32_MAX) return;
    qemu_plugin_mem_value value = qemu_plugin_mem_get_value(info);
    uint32_t val;
    switch (value.type) {
    case QEMU_PLUGIN_MEM_VALUE_U8: val = value.data.u8; break;
    case QEMU_PLUGIN_MEM_VALUE_U16: val = value.data.u16; break;
    case QEMU_PLUGIN_MEM_VALUE_U32: val = value.data.u32; break;
    default: return;
    }
    Writer query = { GPOINTER_TO_UINT(pc), addr, val, 0 };
    if (!bsearch(&query, writers, nwriters, sizeof(Writer), writer_cmp)) return;
    if (!g_atomic_int_get(&started)) {
        if (marker && !g_file_test(marker, G_FILE_TEST_EXISTS)) return;
        g_atomic_int_set(&started, 1);
    }
    uint32_t sp, lr;
    if (!reg32(cpu, 13, &sp) || !reg32(cpu, 14, &lr)) return;
    char key[96];
    g_snprintf(key, sizeof(key), "%x:%x:%x:%x:%x:%u", query.pc, query.addr, val, lr, sp >> 12, value.type);
    g_mutex_lock(&mutex);
    if (g_atomic_int_get(&stopped) || g_hash_table_contains(seen, key)) {
        g_mutex_unlock(&mutex);
        return;
    }
    if (samples >= max_samples) { limit_reached("samples"); g_mutex_unlock(&mutex); return; }
    g_hash_table_add(seen, g_strdup(key));
    samples++;
    size_t n = 0;
    if (sp >= 0x60000000u && sp < 0x80000000u && sp % 4 == 0)
        n = MIN(8192u - (sp & 8191u), STACK_BYTES);
    g_autoptr(GByteArray) stack = g_byte_array_sized_new(n);
    gboolean ok = n && qemu_plugin_read_memory_vaddr(sp, stack, n) && stack->len == n;
    fprintf(log_file, "snapshot t=%.6f cpu=%u pc=%08x addr=%08x val=%08x lr=%08x sp=%08x width=%u stack=%zu",
            g_get_monotonic_time()/1e6, cpu, query.pc, query.addr, val, lr, sp,
            1u << qemu_plugin_mem_size_shift(info), ok ? n : (size_t)0);
    for (size_t off = 0; ok && off <= n; off += 4) {
        uint32_t ret = 0;
        if (off < n) {
            memcpy(&ret, stack->data + off, 4);
            ret = GUINT32_FROM_LE(ret);
            if (external_return && ret == external_return)
                fprintf(log_file, " X%zx:%08x", off, ret);
        }
        if (!ncalls) {
            if (code_pc(ret & ~1u)) fprintf(log_file, " R%zx:%08x", off, ret);
            continue;
        }
        gpointer target;
        uint64_t live = frame_key(lr, sp + off);
        if (g_hash_table_lookup_extended(frames, &live, NULL, &target))
            fprintf(log_file, " L%zx:%08x:%08x", off, lr, GPOINTER_TO_UINT(target));
        if (off == n) break;
        uint64_t saved = frame_key(ret, sp + off + 4);
        if (g_hash_table_lookup_extended(frames, &saved, NULL, &target))
            fprintf(log_file, " A%zx:%08x:%08x", off, ret, GPOINTER_TO_UINT(target));
    }
    fputc('\n', log_file);
    fflush(log_file);
    g_mutex_unlock(&mutex);
}

static void translate(struct qemu_plugin_tb *tb, void *unused)
{
    uint32_t entry = qemu_plugin_tb_vaddr(tb);
    if (code_pc(entry))
        qemu_plugin_register_vcpu_tb_exec_cb(tb, verify_entry, QEMU_PLUGIN_CB_NO_REGS, GUINT_TO_POINTER(entry));
    for (size_t i = 0; i < qemu_plugin_tb_n_insns(tb); i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint32_t pc = qemu_plugin_insn_vaddr(insn);
        if (!code_pc(pc) && (!external_return || (pc != external_return && pc != external_return - 4))) continue;
        gpointer key = GUINT_TO_POINTER(pc);
        Writer *writer = g_hash_table_lookup(writer_sites, key);
        Call *call = g_hash_table_lookup(call_sites, key);
        if (g_hash_table_contains(entry_sites, key))
            qemu_plugin_register_vcpu_insn_exec_cb(insn, checked_entry, QEMU_PLUGIN_CB_R_REGS, key);
        if (g_hash_table_contains(return_sites, key))
            qemu_plugin_register_vcpu_insn_exec_cb(insn, return_hit, QEMU_PLUGIN_CB_R_REGS, key);
        uint32_t bytes = 0;
        if (call && qemu_plugin_insn_size(insn) == call->size &&
            qemu_plugin_insn_data(insn, &bytes, call->size) == call->size && GUINT32_FROM_LE(bytes) == call->bytes)
            qemu_plugin_register_vcpu_insn_exec_cb(insn, call_hit, QEMU_PLUGIN_CB_R_REGS, call);
        uint16_t prefix = 0;
        if (writer && qemu_plugin_insn_data(insn, &prefix, 2) == 2 && GUINT16_FROM_LE(prefix) == writer->prefix)
            qemu_plugin_register_vcpu_mem_cb(insn, store_hit, QEMU_PLUGIN_CB_R_REGS, QEMU_PLUGIN_MEM_W, key);
    }
}

static void finish(void *unused)
{
    fprintf(log_file, "end samples=%u limited=%d\n", samples, g_atomic_int_get(&stopped));
    fclose(log_file);
    g_hash_table_destroy(frames); g_hash_table_destroy(seen); g_hash_table_destroy(writer_sites);
    g_hash_table_destroy(call_sites); g_hash_table_destroy(return_sites);
    g_hash_table_destroy(awaiting); g_hash_table_destroy(entry_sites);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv)
{
    if (!info->system_emulation || strcmp(info->target_name, "arm") || info->system.max_vcpus > MAX_CPUS) return -1;
    const char *rules = NULL, *out = NULL;
    entry_sites = g_hash_table_new(NULL, NULL);
    for (int i = 0; i < argc; i++) {
        if (g_str_has_prefix(argv[i], "rules=") && !rules) rules = argv[i] + 6;
        else if (g_str_has_prefix(argv[i], "log=") && !out) out = argv[i] + 4;
        else if (g_str_has_prefix(argv[i], "start=") && !marker) marker = argv[i] + 6;
        else if (g_str_has_prefix(argv[i], "entry=")) {
            gchar *end;
            guint64 value = g_ascii_strtoull(argv[i] + 6, &end, 0);
            if (*end || value > UINT32_MAX || !code_pc(value) || g_hash_table_size(entry_sites) >= 64) return -1;
            g_hash_table_add(entry_sites, GUINT_TO_POINTER((uint32_t)value));
        }
        else if (g_str_has_prefix(argv[i], "external=") && !external_return) {
            gchar *end;
            guint64 value = g_ascii_strtoull(argv[i] + 9, &end, 0);
            if (*end || value < 0x5f400004u || value >= 0x60000000u || value % 4) return -1;
            external_return = value;
        }
        else return -1;
    }
    if (!rules || !out) return -1;
    writer_sites = g_hash_table_new(NULL, NULL); call_sites = g_hash_table_new(NULL, NULL);
    return_sites = g_hash_table_new(NULL, NULL);
    FILE *f = fopen(rules, "rb");
    if (!f) { perror(rules); return -1; }
    gboolean valid = load_rules(f);
    fclose(f);
    if (!valid) { fprintf(stderr, "invalid dfeout call-context rules\n"); return -1; }
    if (external_return && ncalls) {
        /* The identity-matched LIRO ISR wrapper calls its handler through A32 BLX r5. */
        external_call = (Call){ external_return - 4, external_return, 5, 1, 4, 0xe12fff35u };
        g_hash_table_insert(call_sites, GUINT_TO_POINTER(external_call.pc), &external_call);
        g_hash_table_add(return_sites, GUINT_TO_POINTER(external_return));
    }
    log_file = fopen(out, "wx");
    if (!log_file) { perror(out); return -1; }
    frames = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    awaiting = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    fprintf(log_file, "begin writers=%u calls=%u max_samples=%u entries=%u external=%08x\n",
            nwriters, ncalls, max_samples, g_hash_table_size(entry_sites), external_return);
    fflush(log_file);
    qemu_plugin_register_vcpu_init_cb(id, init_cpu, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, translate, NULL);
    qemu_plugin_register_atexit_cb(id, finish, NULL);
    return 0;
}
