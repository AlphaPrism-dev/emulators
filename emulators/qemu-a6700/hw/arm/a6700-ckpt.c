/*
 * ILCE-6700 boot checkpoint: save the state of one paused machine to a file, load it into a fresh process.
 *
 * It is an image of a boot this simulator made itself (ROM power-on), used by the launcher to continue at the
 * shooting screen instead of running the same boot again.  The launcher owns the key (binary, options, inputs,
 * storage) and the three machines' common boundary; this file owns one process.
 *
 * What is stored
 *   - guest RAM: every RAMBlock, its non-zero pages, in PATH.ram (sparse; the load maps the file copy-on-write);
 *   - QEMU's own devices, the CPUs and the clocks: their migration state (qemu_save_device_state());
 *   - the registers of every CPU as they are in memory.  The migration state is not complete for them: a 32-bit CPU with
 *     EL3 (Adam's Cortex-A7) loses its SCR and one bank of every banked cp15 register;
 *   - the machine's models: two address ranges, the sections __a67data/__a67bss of the machine sources and the arena
 *     with their allocations and device objects (a6700-ckpt.h).  Stored twice: as machine init left them ("base",
 *     before the first `cont`) and now.  A load writes only the words that differ between the two, so everything the new
 *     process has set up itself (irq lines, chardevs, callbacks) stays;
 *   - the attributes of all memory regions (address, size, enabled, order), set through the memory API;
 *   - the armed virtual-clock timers in their order.
 *
 * Fail-closed
 *   - save: a changed word that points into the C library's heap, a memory region or a timer made after base, a RAM block
 *     outside the fixed window: refused, with the address;
 *   - load: before anything is written, the new process is compared with "base": any word that differs and is not a host
 *     pointer in both refuses, and the machine can still boot normally.  At the end the migration state is saved again and
 *     must equal the stored one, and the timer order must be the stored one; a failure there ends the process.
 *
 * Fixed addresses: a changed word may point to the machine's own data (a table, a function, the arena, guest RAM).  It is
 * copied as it is, so these must be at the same address in every process: the process starts itself again without address
 * randomisation, the arena and the guest RAM have fixed addresses.  Host support: macOS (elsewhere the property refuses).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "block/block-global-state.h"
#include "io/channel-buffer.h"
#include "migration/qemu-file.h"
#include "migration/savevm.h"
#include "system/memory.h"
#include "system/ramblock.h"
#include "system/ramlist.h"
#include "system/runstate.h"
#include "qom/object.h"
#include "hw/core/qdev.h"
#include "target/arm/cpu.h"
#include "qemu/a6700-ckpt-hooks.h"
#define A6700_CKPT_IMPL
#include "a6700-ckpt.h"

#include <sys/mman.h>
#ifdef __APPLE__
#include <crt_externs.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/getsect.h>
#include <malloc/malloc.h>
#include <spawn.h>
extern const struct mach_header_64 _mh_execute_header;
#endif

#define ARENA_BASE   0x500000000000ULL
#define ARENA_SIZE   (64ULL * GiB)
#define RAM_BASE     0x510000000000ULL
#define RAM_END      0x520000000000ULL
#define CK_PAGE      16384
#define CK_MAGIC     0x3130544b43373641ULL      /* "A67CKT01" */

/* ------------------------------------------------------------------ arena */

typedef struct ArenaBlock {
    uint64_t size;                  /* bytes asked for; 0 = free */
    uint32_t cls;
    uint32_t core;                  /* a device object of QEMU itself: has its vmstate too */
    struct ArenaBlock *next;        /* free list */
    void *caller;                   /* names the block in a refusal */
    uint8_t fill[32];
} ArenaBlock;                       /* the payload follows; every payload is 64-byte aligned */
QEMU_BUILD_BUG_ON(sizeof(ArenaBlock) != 64);

typedef struct Arena {
    uint64_t used;                  /* bytes from ARENA_BASE, this header included */
    ArenaBlock *freelist[256];
} Arena;

#define ARENA ((Arena *)ARENA_BASE)

static QemuMutex arena_lock;
static bool arena_ready;

static void arena_init(void)
{
    void *p = mmap((void *)ARENA_BASE, ARENA_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

    if (p != (void *)ARENA_BASE) {
        fprintf(stderr, "a6700-ckpt: no memory at 0x%llx for the arena\n", (unsigned long long)ARENA_BASE);
        exit(1);
    }
    qemu_mutex_init(&arena_lock);
    ARENA->used = ROUND_UP(sizeof(Arena), 64);
    arena_ready = true;
}

static bool in_arena(const void *p)
{
    return (uintptr_t)p >= ARENA_BASE && (uintptr_t)p < ARENA_BASE + ARENA_SIZE;
}

/* Offset of the block after the one at this offset (arena_class() backwards). */
static uint64_t arena_next(uint64_t at)
{
    uint32_t cls = ((ArenaBlock *)(ARENA_BASE + at))->cls;

    return at + sizeof(ArenaBlock) + (cls < 4 ? (cls + 1) * 64 : (size_t)((cls & 3) + 5) << (cls / 4 - 2));
}

/* Four classes per power of two, at least 64 bytes apart. */
static unsigned arena_class(size_t n, size_t *bytes)
{
    unsigned lg, q;

    if (n <= 256) {
        q = n ? (n - 1) / 64 : 0;
        *bytes = (q + 1) * 64;
        return q;
    }
    lg = 63 - clz64(n - 1);
    q = ((n - 1) >> (lg - 2)) & 3;
    *bytes = (size_t)(q + 5) << (lg - 2);
    return lg * 4 + q;
}

static void *arena_alloc(size_t size, void *caller)
{
    size_t bytes;
    unsigned cls = arena_class(size, &bytes);
    ArenaBlock *b;

    if (!arena_ready) {
        arena_init();
    }
    qemu_mutex_lock(&arena_lock);
    b = ARENA->freelist[cls];
    if (b) {
        ARENA->freelist[cls] = b->next;
        b->next = NULL;
    } else {
        if (ARENA->used + sizeof(*b) + bytes > ARENA_SIZE) {
            error_report("a6700-ckpt: the arena is full");
            abort();
        }
        b = (ArenaBlock *)(ARENA_BASE + ARENA->used);
        b->cls = cls;
        ARENA->used += sizeof(*b) + bytes;
    }
    b->size = MAX(size, 1);
    b->caller = caller;
    qemu_mutex_unlock(&arena_lock);
    return b + 1;
}

/* Free memory is always zero (a6700_arena_free() clears it), so every block starts cleared. */
void *a6700_arena_alloc(size_t size, bool zero)
{
    return size ? arena_alloc(size, __builtin_return_address(0)) : NULL;
}

void a6700_arena_free(void *p)
{
    ArenaBlock *b = (ArenaBlock *)p - 1;

    if (!in_arena(p)) {
        g_free(p);
        return;
    }
    if (!b->size) {
        error_report("a6700-ckpt: block %p freed twice", p);
        abort();
    }
    memset(p, 0, b->size);
    qemu_mutex_lock(&arena_lock);
    b->size = 0;
    b->caller = NULL;
    b->core = 0;
    b->next = ARENA->freelist[b->cls];
    ARENA->freelist[b->cls] = b;
    qemu_mutex_unlock(&arena_lock);
}

void *a6700_arena_realloc(void *p, size_t size)
{
    void *n;

    if (!p) {
        return size ? arena_alloc(size, __builtin_return_address(0)) : NULL;
    }
    if (!in_arena(p)) {
        return g_realloc(p, size);
    }
    n = size ? arena_alloc(size, __builtin_return_address(0)) : NULL;
    if (n) {
        memcpy(n, p, MIN(size, ((ArenaBlock *)p - 1)->size));
    }
    a6700_arena_free(p);
    return n;
}

char *a6700_ckpt_strdup(const char *s)
{
    return s ? memcpy(arena_alloc(strlen(s) + 1, __builtin_return_address(0)), s, strlen(s) + 1) : NULL;
}

void a6700_queue_push_tail(GQueue *q, void *data)
{
    GList *l = arena_alloc(sizeof(*l), __builtin_return_address(0));

    l->data = data;
    g_queue_push_tail_link(q, l);
}

void *a6700_queue_pop_head(GQueue *q)
{
    GList *l = g_queue_pop_head_link(q);
    void *data = l ? l->data : NULL;

    if (l) {
        a6700_arena_free(l);
    }
    return data;
}

void a6700_queue_clear_full(GQueue *q, GDestroyNotify destroy)
{
    while (q->length) {
        destroy(a6700_queue_pop_head(q));
    }
}

GByteArray *a6700_byte_array_new(guint reserve)
{
    GByteArray *a = arena_alloc(sizeof(*a), __builtin_return_address(0));

    a->data = arena_alloc(MAX(reserve, 1), __builtin_return_address(0));
    return a;
}

GByteArray *a6700_byte_array_append(GByteArray *a, const guint8 *data, guint len)
{
    if (len) {
        a->data = a6700_arena_realloc(a->data, a->len + len);
        memcpy(a->data + a->len, data, len);
        a->len += len;
    }
    return a;
}

void a6700_byte_array_drop(GByteArray *a, guint n)
{
    memmove(a->data, a->data + n, a->len - n);
    a->len -= n;
}

void a6700_byte_array_free(GByteArray *a)
{
    a6700_arena_free(a->data);
    a6700_arena_free(a);
}

/* ------------------------------------------------------------------ registries and the QEMU hooks */

typedef struct CkRange {
    uintptr_t lo, hi;
} CkRange;

static GArray *ck_host;             /* CkRange: variables announced with a6700_ckpt_host(), address spaces */
static GPtrArray *ck_mrs;           /* MemoryRegion, in creation order */
static GPtrArray *ck_timers;        /* QEMUTimer of the virtual clock, in creation order */
static GPtrArray *ck_rebuild;
static unsigned ck_late_mrs;        /* memory regions made after base */
static unsigned ck_base_timers;     /* the first of ck_timers: made by every process itself */
static bool ck_based, ck_loaded;

void a6700_ckpt_host(void *p, size_t len)
{
    CkRange r = { (uintptr_t)p, (uintptr_t)p + len };

    if (!ck_host) {
        ck_host = g_array_new(false, false, sizeof(CkRange));
    }
    g_array_append_val(ck_host, r);
}

void a6700_ckpt_rebuild(void (*fn)(void))
{
    if (!ck_rebuild) {
        ck_rebuild = g_ptr_array_new();
    }
    g_ptr_array_add(ck_rebuild, fn);
}

bool a6700_ckpt_resumed(void)
{
    return ck_loaded;
}

static void ck_mr_init(MemoryRegion *mr)
{
    if (ck_based) {
        ck_late_mrs++;
        return;
    }
    g_ptr_array_add(ck_mrs, mr);
}

static void ck_mr_fini(MemoryRegion *mr)
{
    unsigned i;

    if (g_ptr_array_find(ck_mrs, mr, &i)) {
        ck_mrs->pdata[i] = NULL;
    } else if (ck_late_mrs) {
        ck_late_mrs--;
    }
}

static void ck_as_init(AddressSpace *as)
{
    a6700_ckpt_host(as, sizeof(*as));
}

/* Every timer up to base, then those the machine sources make at run time (in the arena). */
static void ck_timer_init(QEMUTimer *ts)
{
    if ((!ck_based || in_arena(ts)) && ts->timer_list == main_loop_tlg.tl[QEMU_CLOCK_VIRTUAL] && bql_locked() &&
        !g_ptr_array_find(ck_timers, ts, NULL)) {
        g_ptr_array_add(ck_timers, ts);
    }
}

QEMUTimer *a6700_ckpt_timer_new(QEMUClockType type, QEMUTimerCB *cb, void *opaque)
{
    QEMUTimer *ts = arena_alloc(sizeof(*ts), __builtin_return_address(0));

    timer_init_full(ts, NULL, type, SCALE_NS, 0, cb, opaque);
    return ts;
}

/*
 * All device objects live in the arena.  Those of the machine sources (their type names carry one of the two words) are
 * covered by it alone.  QEMU's own devices also go through their vmstate, for what they hold elsewhere; their vmstate alone
 * is not enough (sdhci leaves out Host Control 2).  CPUs: envs_save().
 */
static void *ck_object_alloc(const char *type, size_t size)
{
    ObjectClass *oc = object_class_by_name(type);
    bool own = strstr(type, "a6700") || strstr(type, "cxd90045");
    ArenaBlock *b;

    if (!own && (!object_class_dynamic_cast(oc, TYPE_DEVICE) || object_class_dynamic_cast(oc, TYPE_CPU))) {
        return NULL;
    }
    b = (ArenaBlock *)arena_alloc(size, (void *)type) - 1;
    b->core = !own;
    return b + 1;
}

#ifdef __APPLE__
/*
 * Runs before main(): a sony-a6700 process starts itself once more without address randomisation (same pid, same
 * descriptors), then arms the hooks.  Any other machine is left alone.
 */
static void __attribute__((constructor)) ck_start(void)
{
    char **argv = *_NSGetArgv();
    int i, argc = *_NSGetArgc();
    bool ours = false;
    posix_spawnattr_t at;
    char path[PATH_MAX];
    uint32_t n = sizeof(path);

    for (i = 1; i < argc; i++) {
        ours |= g_str_has_prefix(argv[i], "sony-a6700");
    }
    if (!ours) {
        return;
    }
    if (!getenv("A6700_CKPT_NOASLR") && !_NSGetExecutablePath(path, &n)) {
        setenv("A6700_CKPT_NOASLR", "1", 1);
        posix_spawnattr_init(&at);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETEXEC | 0x0100 /* _POSIX_SPAWN_DISABLE_ASLR */);
        posix_spawn(NULL, path, NULL, &at, argv, *_NSGetEnviron());
        /* only reached when the restart failed: the machine runs, a checkpoint will refuse */
    }
    ck_mrs = g_ptr_array_new();
    ck_timers = g_ptr_array_new();
    a6700_ckpt_hooks.ram_hint = RAM_BASE;
    a6700_ckpt_hooks.object_alloc = ck_object_alloc;
    a6700_ckpt_hooks.mr_init = ck_mr_init;
    a6700_ckpt_hooks.mr_fini = ck_mr_fini;
    a6700_ckpt_hooks.as_init = ck_as_init;
    a6700_ckpt_hooks.timer_init = ck_timer_init;
}

/* ------------------------------------------------------------------ the state ranges */

typedef struct Region {
    const char *name;
    uint64_t *live;                 /* the running process */
    size_t words;                   /* now */
    size_t base_words;              /* at base (the arena grows) */
    uint64_t *base;                 /* copy taken at base; NULL past base_words means zero */
} Region;

static Region ck_reg[3];
static GArray *ck_skip;             /* CkRange, sorted: not part of the state ranges */
static char *ck_err_who = (char *)"a6700-ckpt";

static size_t sect(Region *r, const char *name)
{
    unsigned long n = 0;

    r->name = name;
    r->live = (uint64_t *)getsectiondata(&_mh_execute_header, "__DATA", name, &n);
    /* The linker aligns a section to its strictest member; the words before the first full one belong to the section before. */
    if ((uintptr_t)r->live & 7) {
        n += (uintptr_t)r->live & 7;
        r->live = (uint64_t *)((uintptr_t)r->live & ~7ULL);
    }
    return DIV_ROUND_UP(n, 8);
}

static void regions_now(void)
{
    ck_reg[0].words = sect(&ck_reg[0], "__a67data");
    ck_reg[1].words = sect(&ck_reg[1], "__a67bss");
    ck_reg[2].name = "arena";
    ck_reg[2].live = (uint64_t *)ARENA_BASE;
    ck_reg[2].words = ARENA->used / 8;
}

static gint range_cmp(gconstpointer a, gconstpointer b)
{
    const CkRange *x = a, *y = b;

    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/* core: also leave out the device objects of QEMU itself (their vmstate wants to be loaded into a fresh object). */
static void skip_build(bool core)
{
    uint64_t at;
    unsigned i;
    CkRange r;

    if (ck_skip) {
        g_array_free(ck_skip, true);
    }
    ck_skip = g_array_new(false, false, sizeof(CkRange));
    if (ck_host) {
        g_array_append_vals(ck_skip, ck_host->data, ck_host->len);
    }
    for (i = 0; i < ck_mrs->len; i++) {
        r.lo = (uintptr_t)ck_mrs->pdata[i];
        r.hi = r.lo + sizeof(MemoryRegion);
        if (r.lo) {
            g_array_append_val(ck_skip, r);
        }
    }
    for (i = 0; i < ck_timers->len; i++) {
        r.lo = (uintptr_t)ck_timers->pdata[i];
        r.hi = r.lo + sizeof(QEMUTimer);
        g_array_append_val(ck_skip, r);
    }
    for (at = ROUND_UP(sizeof(Arena), 64); core && at < ARENA->used; at = arena_next(at)) {
        ArenaBlock *b = (ArenaBlock *)(ARENA_BASE + at);

        if (b->core) {
            r.lo = (uintptr_t)(b + 1);
            r.hi = r.lo + b->size;
            g_array_append_val(ck_skip, r);
        }
    }
    g_array_sort(ck_skip, range_cmp);
}

/* Calls fn(region, first word, end word) for the parts of a region that are state. */
static bool region_walk(Region *r, bool (*fn)(Region *, size_t, size_t, void *), void *opaque)
{
    uintptr_t base = (uintptr_t)r->live, end = base + r->words * 8, at = base;
    unsigned i;

    for (i = 0; i < ck_skip->len && at < end; i++) {
        CkRange *s = &g_array_index(ck_skip, CkRange, i);

        if (s->hi <= at || s->lo >= end) {
            continue;
        }
        if (s->lo > at && !fn(r, (at - base) / 8, (s->lo - base) / 8, opaque)) {
            return false;
        }
        at = MAX(at, ROUND_UP(s->hi, 8));
    }
    return at >= end || fn(r, (at - base) / 8, r->words, opaque);
}

/* Is v the start of a block of the C library's heap? */
static bool heap_ptr(uint64_t v)
{
    return v > 0x100000000ULL && !(v & 7) && v < 0x800000000000ULL && !(v >= ARENA_BASE && v < RAM_END) &&
           malloc_size((void *)v) > 0;
}

/* Is v an address of this process outside the ranges that are the same in every process? */
static bool host_ptr(uint64_t v)
{
    mach_vm_address_t at = v;
    mach_vm_size_t size;
    natural_t depth = 9;
    vm_region_submap_info_data_64_t info;
    mach_msg_type_number_t n = VM_REGION_SUBMAP_INFO_COUNT_64;

    if (v <= 0x100000000ULL || v >= 0x800000000000ULL || (v >= ARENA_BASE && v < RAM_END)) {
        return false;
    }
    return !mach_vm_region_recurse(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &n) &&
           at <= v && (info.protection & VM_PROT_READ);
}

/* The arena block (header included) that holds this address, or NULL. */
static ArenaBlock *arena_block(uintptr_t p)
{
    uint64_t at = ROUND_UP(sizeof(Arena), 64);

    while (at < ARENA->used) {
        ArenaBlock *b = (ArenaBlock *)(ARENA_BASE + at);

        at = arena_next(at);
        if (p < ARENA_BASE + at) {
            return p >= (uintptr_t)b ? b : NULL;
        }
    }
    return NULL;
}

static void word_name(Region *r, size_t w, char *buf, size_t len)
{
    uintptr_t p = (uintptr_t)(r->live + w);
    ArenaBlock *b;

    if (r->live != (uint64_t *)ARENA_BASE) {
        snprintf(buf, len, "%s 0x%" PRIx64, r->name, (uint64_t)p);
        return;
    }
    b = arena_block(p);
    if (b) {
        snprintf(buf, len, "arena block of %" PRIu64 " bytes from %p, offset %" PRId64, b->size, b->caller,
                 (int64_t)(p - (uintptr_t)(b + 1)));
    } else {
        snprintf(buf, len, "arena header +0x%zx", w * 8);
    }
}

static uint64_t base_word(const Region *r, size_t w)
{
    return w < r->base_words ? r->base[w] : 0;
}

/* ------------------------------------------------------------------ memory regions and timers */

typedef struct MrState {
    uint64_t addr, size_lo, size_hi, alias_offset, ops;
    int32_t container, priority;    /* container: index, -1 none */
    uint8_t enabled, romd, readonly, live;
    uint32_t order;                 /* place in the container's list */
} MrState;

typedef struct TimerState {
    uint64_t at, cb, opaque;        /* at: 0 for the core's kick timer (always last, only when armed) */
    int64_t expire;                 /* -1 = not armed */
    uint32_t order, pad;            /* place among the armed timers */
} TimerState;

static MrState *mr_states(Error **errp)
{
    MrState *m = g_new0(MrState, ck_mrs->len + 1);
    g_autoptr(GHashTable) idx = g_hash_table_new(NULL, NULL);
    unsigned i;

    for (i = 0; i < ck_mrs->len; i++) {
        g_hash_table_insert(idx, ck_mrs->pdata[i], GUINT_TO_POINTER(i + 1));
    }
    for (i = 0; i < ck_mrs->len; i++) {
        MemoryRegion *mr = ck_mrs->pdata[i], *sub;
        unsigned n = 0, c;

        if (!mr) {
            continue;
        }
        c = mr->container ? GPOINTER_TO_UINT(g_hash_table_lookup(idx, mr->container)) : 0;
        if (mr->container && !c) {
            error_setg(errp, "memory region %s is in an unknown container", memory_region_name(mr));
            g_free(m);
            return NULL;
        }
        m[i].addr = mr->addr;
        m[i].size_lo = int128_getlo(mr->size);
        m[i].size_hi = int128_gethi(mr->size);
        m[i].alias_offset = mr->alias_offset;
        m[i].ops = (uintptr_t)mr->ops;
        m[i].container = (int)c - 1;
        m[i].priority = mr->priority;
        m[i].enabled = mr->enabled;
        m[i].romd = mr->romd_mode;
        m[i].readonly = mr->readonly;
        m[i].live = 1;
        QTAILQ_FOREACH(sub, &mr->subregions, subregions_link) {
            unsigned s = GPOINTER_TO_UINT(g_hash_table_lookup(idx, sub));

            if (!s) {
                error_setg(errp, "memory region %s holds an unknown region", memory_region_name(mr));
                g_free(m);
                return NULL;
            }
            m[s - 1].order = n++;
        }
    }
    return m;
}

typedef struct Child {
    unsigned i;
    uint32_t order;
} Child;

static gint child_last_first(gconstpointer a, gconstpointer b)
{
    return (int)((const Child *)b)->order - (int)((const Child *)a)->order;
}

/* Brings the memory regions to the stored attributes through the memory API. */
static bool mr_apply(const MrState *want, Error **errp)
{
    MrState *now = mr_states(errp);
    unsigned i, j, n = ck_mrs->len;
    g_autofree bool *redo = g_new0(bool, n + 1);

    if (!now) {
        return false;
    }
    memory_region_transaction_begin();
    for (i = 0; i < n; i++) {
        MemoryRegion *mr = ck_mrs->pdata[i];
        const MrState *a = &now[i], *b = &want[i];

        if (!mr) {
            continue;
        }
        if (a->size_lo != b->size_lo || a->size_hi != b->size_hi) {
            memory_region_set_size(mr, b->size_hi ? UINT64_MAX : b->size_lo);
        }
        if (a->alias_offset != b->alias_offset) {
            memory_region_set_alias_offset(mr, b->alias_offset);
        }
        if (a->romd != b->romd) {
            memory_region_rom_device_set_romd(mr, b->romd);
        }
        if (a->readonly != b->readonly) {
            memory_region_set_readonly(mr, b->readonly);
        }
        if (a->container != b->container || a->addr != b->addr || a->priority != b->priority || a->order != b->order) {
            if (a->container >= 0) {
                redo[a->container] = true;
            }
            if (b->container >= 0) {
                redo[b->container] = true;
            }
        }
    }
    /* A list that differs is emptied and filled from its end: the newest of equal priority goes to the front. */
    for (i = 0; i < n; i++) {
        MemoryRegion *sub, *next;

        if (redo[i]) {
            QTAILQ_FOREACH_SAFE(sub, &((MemoryRegion *)ck_mrs->pdata[i])->subregions, subregions_link, next) {
                memory_region_del_subregion(ck_mrs->pdata[i], sub);
            }
        }
    }
    for (i = 0; i < n; i++) {
        g_autoptr(GArray) kids = NULL;

        if (!redo[i]) {
            continue;
        }
        kids = g_array_new(false, false, sizeof(Child));
        for (j = 0; j < n; j++) {
            Child c = { j, want[j].order };

            if (want[j].live && want[j].container == (int)i) {
                g_array_append_val(kids, c);
            }
        }
        g_array_sort(kids, child_last_first);
        for (j = 0; j < kids->len; j++) {
            unsigned k = g_array_index(kids, Child, j).i;

            memory_region_add_subregion_overlap(ck_mrs->pdata[i], want[k].addr, ck_mrs->pdata[k], want[k].priority);
        }
    }
    for (i = 0; i < n; i++) {
        if (ck_mrs->pdata[i] && now[i].enabled != want[i].enabled) {
            memory_region_set_enabled(ck_mrs->pdata[i], want[i].enabled);
        }
    }
    memory_region_transaction_commit();
    g_free(now);
    now = mr_states(errp);
    if (now && memcmp(now, want, n * sizeof(*now))) {
        error_setg(errp, "the memory regions are not as stored after the load");
        g_free(now);
        return false;
    }
    g_free(now);
    return now != NULL;
}

static GPtrArray *timers_now(void)
{
    GPtrArray *a = g_ptr_array_new();
    QEMUTimer *kick = a6700_ckpt_kick_timer();
    unsigned i;

    for (i = 0; i < ck_timers->len; i++) {
        g_ptr_array_add(a, ck_timers->pdata[i]);
    }
    if (kick && timer_pending(kick)) {
        g_ptr_array_add(a, kick);
    }
    return a;
}

static TimerState *timer_states(uint64_t *count, Error **errp)
{
    g_autoptr(GPtrArray) all = timers_now();
    TimerState *t = g_new0(TimerState, all->len + 1);
    QEMUTimer *ts;
    unsigned i, n = 0;

    *count = all->len;
    for (i = 0; i < all->len; i++) {
        ts = all->pdata[i];
        t[i].at = i < ck_timers->len ? (uintptr_t)ts : 0;
        t[i].cb = (uintptr_t)ts->cb;
        t[i].opaque = (uintptr_t)ts->opaque;
        t[i].expire = -1;
        if (i >= ck_base_timers && heap_ptr((uintptr_t)ts->opaque)) {
            error_setg(errp, "a timer made at run time has an argument in the host's heap (callback %p)", ts->cb);
            g_free(t);
            return NULL;
        }
        if (i < ck_base_timers) {
            t[i].at = t[i].opaque = 0;      /* made by every process itself */
        }
    }
    for (ts = a6700_ckpt_timer_head(); ts; ts = ts->next) {
        if (!g_ptr_array_find(all, ts, &i)) {
            error_setg(errp, "a virtual-clock timer made after machine init is armed (callback %p)", ts->cb);
            g_free(t);
            return NULL;
        }
        t[i].expire = ts->expire_time;
        t[i].order = n++;
    }
    return t;
}

/* Load: makes the timers the stored boot had made at run time, at their addresses in the arena. */
static void timers_make(const TimerState *want, uint64_t count)
{
    uint64_t i;

    for (i = ck_base_timers; i < count; i++) {
        if (want[i].at) {
            timer_init_full((QEMUTimer *)want[i].at, NULL, QEMU_CLOCK_VIRTUAL, SCALE_NS, 0, (QEMUTimerCB *)want[i].cb,
                            (void *)want[i].opaque);
        }
    }
}

static bool timer_apply(const TimerState *want, uint64_t count, Error **errp)
{
    g_autoptr(GPtrArray) all = timers_now();
    uint64_t i, k, n;
    TimerState *now;

    if (all->len != count) {
        error_setg(errp, "%u timers after the load, stored %" PRIu64, all->len, count);
        return false;
    }
    for (i = 0; i < count; i++) {
        timer_del(all->pdata[i]);
    }
    for (k = 0;; k++) {             /* equal deadlines keep the order they are armed in */
        for (i = 0; i < count && !(want[i].expire >= 0 && want[i].order == k); i++) {
        }
        if (i == count) {
            break;
        }
        timer_mod_ns(all->pdata[i], want[i].expire);
    }
    now = timer_states(&n, errp);
    if (now && (n != count || memcmp(now, want, n * sizeof(*now)))) {
        error_setg(errp, "the timers are not as stored after the load");
        g_free(now);
        return false;
    }
    g_free(now);
    return now != NULL;
}

/* ------------------------------------------------------------------ migration state of QEMU's own devices */

static GString *ck_skipped, *ck_kept;      /* section names, while a save runs */

/* The state of our own objects is in the ranges; everything else goes through its vmstate. */
static bool ck_skip_section(const char *idstr, void *opaque)
{
    uintptr_t v = (uintptr_t)opaque;
    bool ours = !strcmp(idstr, "globalstate");      /* the run state of a migration; here it is always "paused" */
    unsigned i;

    if (in_arena(opaque)) {
        ArenaBlock *b = arena_block(v);

        /* a QEMU device embedded in one of our objects keeps its own section as well */
        ours |= b && ((opaque == b + 1 && !b->core) || strstr(idstr, "a6700"));
    }
    for (i = 0; i < 2; i++) {
        ours |= v >= (uintptr_t)ck_reg[i].live && v < (uintptr_t)(ck_reg[i].live + ck_reg[i].words);
    }
    if (ck_skipped) {
        g_string_append_printf(ours ? ck_skipped : ck_kept, " %s", idstr);
    }
    return ours;
}

static GByteArray *vmstate_save_buf(Error **errp)
{
    GByteArray *out = NULL;
    QIOChannelBuffer *bioc = qio_channel_buffer_new(1 * MiB);
    QEMUFile *f = qemu_file_new_output(QIO_CHANNEL(bioc));
    int ret;

    a6700_ckpt_hooks.skip_section = ck_skip_section;
    ret = qemu_save_device_state(f, errp);
    a6700_ckpt_hooks.skip_section = NULL;
    if (!ret) {
        ret = qemu_fflush(f);
        if (ret) {
            error_setg_errno(errp, -ret, "device state");
        }
    }
    if (!ret) {
        out = g_byte_array_new();
        g_byte_array_append(out, bioc->data, bioc->usage);
    }
    qemu_fclose(f);
    return out;
}

/* ------------------------------------------------------------------ CPU registers */

#define CK_ENV_WORDS (offsetof(CPUARMState, end_reset_fields) / 8)

static uint64_t *env_words(CPUState *cs)
{
    return (uint64_t *)&ARM_CPU(cs)->env;
}

static GArray *envs_save(void)
{
    GArray *a = g_array_new(false, false, 8);
    CPUState *cs;

    CPU_FOREACH(cs) {
        g_array_append_vals(a, env_words(cs), CK_ENV_WORDS);
    }
    return a;
}

/* After the migration state: every word as stored; what was a pointer in the fresh process stays the process's own. */
static void envs_load(const uint64_t *want, const uint64_t *fresh)
{
    CPUState *cs;
    unsigned i;

    CPU_FOREACH(cs) {
        uint64_t *live = env_words(cs);

        for (i = 0; i < CK_ENV_WORDS; i++, want++, fresh++) {
            if (live[i] != *want && !host_ptr(*fresh)) {
                live[i] = *want;
            }
        }
    }
}

/* ------------------------------------------------------------------ files */

enum { S_HEAD, S_BASE0, S_NOW0 = S_BASE0 + 3, S_MR = S_NOW0 + 3, S_TIMER, S_VM, S_CPU, S_RAM, S_COUNT };

typedef struct Head {
    uint64_t magic, words[3], base_words[3], live[3];
    uint64_t mrs, timers, base_timers, rams;
    int64_t clock_ns;
    uint64_t off[S_COUNT], len[S_COUNT];
} Head;

typedef struct RamState {
    char idstr[256];
    uint64_t host, len, off;
} RamState;

/* Writes a section at the next page; zero pages stay holes. */
static bool put_section(int fd, Head *h, int s, const void *data, size_t len, uint64_t *end, Error **errp)
{
    size_t i;

    h->off[s] = *end;
    h->len[s] = len;
    for (i = 0; i < len; i += CK_PAGE) {
        size_t n = MIN(CK_PAGE, len - i);
        const char *p = (const char *)data + i;

        if (!buffer_is_zero(p, n) && pwrite(fd, p, n, *end + i) != (ssize_t)n) {
            error_setg_errno(errp, errno, "write");
            return false;
        }
    }
    *end += ROUND_UP(len, CK_PAGE);
    return true;
}

static bool save_ram(const char *path, GArray *rams, uint64_t *bytes, Error **errp)
{
    g_autofree char *vec = g_malloc(4096);
    uint64_t end = 0;
    RAMBlock *block;
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);

    *bytes = 0;
    if (fd < 0) {
        error_setg_errno(errp, errno, "%s", path);
        return false;
    }
    RAMBLOCK_FOREACH(block) {
        RamState r = { .host = (uintptr_t)block->host, .len = block->used_length, .off = end };
        uint64_t at, i, n;

        pstrcpy(r.idstr, sizeof(r.idstr), block->idstr);
        if (in_arena(block->host)) {        /* memory of a model behind a RAM region: saved with the arena */
            g_array_append_val(rams, r);
            continue;
        }
        if (r.host < RAM_BASE || r.host + r.len > RAM_END || (r.host & (CK_PAGE - 1))) {
            error_setg(errp, "RAM block %s is at %p, not in the fixed window", block->idstr, block->host);
            goto fail;
        }
        for (at = 0; at < r.len; at += n * CK_PAGE) {
            n = MIN(4096, DIV_ROUND_UP(r.len - at, CK_PAGE));
            if (mincore(block->host + at, n * CK_PAGE, vec)) {
                error_setg_errno(errp, errno, "mincore of RAM block %s", block->idstr);
                goto fail;
            }
            for (i = 0; i < n; i++) {
                uint64_t o = at + i * CK_PAGE, len = MIN(CK_PAGE, r.len - o);

                /* never touched: no page in memory, in the compressor or on disk */
                if (!(vec[i] & (MINCORE_INCORE | MINCORE_REFERENCED | MINCORE_MODIFIED | MINCORE_PAGED_OUT)) ||
                    buffer_is_zero(block->host + o, len)) {
                    continue;
                }
                if (pwrite(fd, block->host + o, len, end + o) != (ssize_t)len) {
                    error_setg_errno(errp, errno, "write %s", path);
                    goto fail;
                }
                *bytes += len;
            }
        }
        end += ROUND_UP(r.len, CK_PAGE);
        g_array_append_val(rams, r);
    }
    if (ftruncate(fd, end) || close(fd)) {
        error_setg_errno(errp, errno, "%s", path);
        return false;
    }
    return true;
fail:
    close(fd);
    return false;
}

/* ------------------------------------------------------------------ base, save, load */

static bool ck_base(Error **errp)
{
    unsigned i;

    if ((uintptr_t)&_mh_execute_header != 0x100000000ULL) {
        error_setg(errp, "the program is not at its fixed address");
        return false;
    }
    regions_now();
    skip_build(false);
    for (i = 0; i < 3; i++) {
        Region *r = &ck_reg[i];

        r->base_words = r->words;
        r->base = g_memdup2(r->live, r->words * 8);
    }
    ck_base_timers = ck_timers->len;
    ck_based = true;
    return true;
}

typedef struct Scan {
    unsigned bad;
    size_t changed;
    const uint64_t *base, *now;     /* the stored pair (load) */
    size_t base_words;
} Scan;

static bool save_scan(Region *r, size_t w, size_t end, void *opaque)
{
    Scan *s = opaque;
    char name[160];

    for (; w < end; w++) {
        uint64_t v = r->live[w];

        if (v == base_word(r, w)) {
            continue;
        }
        s->changed++;
        if (heap_ptr(v) && s->bad++ < 16) {
            word_name(r, w, name, sizeof(name));
            error_report("%s: %s holds the host pointer 0x%" PRIx64 " (a6700_ckpt_host() or arena memory needed)",
                         ck_err_who, name, v);
        }
    }
    return true;
}

static bool ck_save(const char *path, Error **errp)
{
    g_autofree char *ram_path = g_strdup_printf("%s.ram", path);
    g_autoptr(GArray) rams = g_array_new(false, true, sizeof(RamState));
    g_autofree MrState *mrs = NULL;
    g_autofree TimerState *timers = NULL;
    g_autoptr(GArray) envs = NULL;
    GByteArray *vm = NULL;
    int64_t t0 = g_get_monotonic_time();
    uint64_t end = ROUND_UP(sizeof(Head), CK_PAGE), ram_bytes;
    Head h = { .magic = CK_MAGIC };
    Scan scan = { 0 };
    bool ok = false;
    int fd, i;

    if (!ck_based) {
        error_setg(errp, "no base: it has to be taken before the machine runs");
        return false;
    }
    bdrv_drain_all();
    if (bdrv_flush_all()) {
        error_setg(errp, "the storage could not be flushed");
        return false;
    }
    regions_now();
    skip_build(false);
    for (i = 0; i < 3; i++) {
        region_walk(&ck_reg[i], save_scan, &scan);
    }
    if (scan.bad) {
        error_setg(errp, "%u changed words hold host pointers (listed in the log)", scan.bad);
        return false;
    }
    if (ck_late_mrs) {
        error_setg(errp, "%u memory regions were made after machine init", ck_late_mrs);
        return false;
    }
    mrs = mr_states(errp);
    timers = mrs ? timer_states(&h.timers, errp) : NULL;
    if (!timers) {
        return false;
    }
    envs = envs_save();
    ck_skipped = g_string_new(NULL);
    ck_kept = g_string_new(NULL);
    vm = vmstate_save_buf(errp);
    if (!vm) {
        goto out;
    }
    fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        error_setg_errno(errp, errno, "%s", path);
        goto out;
    }
    h.mrs = ck_mrs->len;
    h.base_timers = ck_base_timers;
    h.clock_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    ok = save_ram(ram_path, rams, &ram_bytes, errp);
    h.rams = rams->len;
    for (i = 0; ok && i < 3; i++) {
        Region *r = &ck_reg[i];

        h.words[i] = r->words;
        h.base_words[i] = r->base_words;
        h.live[i] = (uintptr_t)r->live;
        ok = put_section(fd, &h, S_BASE0 + i, r->base, r->base_words * 8, &end, errp) &&
             put_section(fd, &h, S_NOW0 + i, r->live, r->words * 8, &end, errp);
    }
    ok = ok && put_section(fd, &h, S_MR, mrs, h.mrs * sizeof(*mrs), &end, errp) &&
         put_section(fd, &h, S_TIMER, timers, h.timers * sizeof(*timers), &end, errp) &&
         put_section(fd, &h, S_VM, vm->data, vm->len, &end, errp) &&
         put_section(fd, &h, S_CPU, envs->data, envs->len * 8, &end, errp) &&
         put_section(fd, &h, S_RAM, rams->data, h.rams * sizeof(RamState), &end, errp);
    if (ok && (ftruncate(fd, end) || pwrite(fd, &h, sizeof(h), 0) != sizeof(h))) {
        error_setg_errno(errp, errno, "write %s", path);
        ok = false;
    }
    close(fd);
    if (ok) {
        error_printf("a6700-ckpt: saved at %" PRId64 " ns in %.2f s: %zu changed words, arena %" PRIu64 " KiB, %" PRIu64
                     " MiB of RAM in %u blocks, %" PRIu64 " memory regions, %" PRIu64 " timers, %zu bytes of device state; "
                     "QEMU devices:%s; in the state ranges:%s\n", h.clock_ns, (g_get_monotonic_time() - t0) / 1e6,
                     scan.changed, (uint64_t)ARENA->used / 1024, ram_bytes / MiB, rams->len, h.mrs, h.timers,
                     (size_t)vm->len, ck_kept->str, ck_skipped->str);
    }
out:
    g_string_free(ck_skipped, true);
    g_string_free(ck_kept, true);
    ck_skipped = ck_kept = NULL;
    if (vm) {
        g_byte_array_unref(vm);
    }
    return ok;
}

/* The new process must be what the stored boot was at base. */
static bool load_scan(Region *r, size_t w, size_t end, void *opaque)
{
    Scan *s = opaque;
    char name[160];

    for (; w < end; w++) {
        uint64_t c = r->live[w], a = w < s->base_words ? s->base[w] : 0;

        if (c == a || (host_ptr(c) && a > 0x100000000ULL)) {
            continue;
        }
        if (s->bad++ < 16) {
            word_name(r, w, name, sizeof(name));
            error_report("%s: %s is 0x%" PRIx64 ", 0x%" PRIx64 " in the stored boot", ck_err_who, name, c, a);
        }
    }
    return true;
}

static bool load_write(Region *r, size_t w, size_t end, void *opaque)
{
    Scan *s = opaque;

    for (; w < end; w++) {
        uint64_t a = w < s->base_words ? s->base[w] : 0;

        r->live[w] = a == s->now[w] ? base_word(r, w) : s->now[w];
    }
    return true;
}

static void load_ranges(const Head *h, const char *map)
{
    int i;

    for (i = 0; i < 3; i++) {
        Scan s = { .base = (const uint64_t *)(map + h->off[S_BASE0 + i]), .base_words = h->base_words[i],
                   .now = (const uint64_t *)(map + h->off[S_NOW0 + i]) };

        ck_reg[i].words = h->words[i];
        region_walk(&ck_reg[i], load_write, &s);
    }
}

static bool load_check(const Head *h, const char *map, size_t size, Error **errp)
{
    const RamState *rams = (const RamState *)(map + h->off[S_RAM]);
    const MrState *mrs = (const MrState *)(map + h->off[S_MR]);
    const TimerState *timers = (const TimerState *)(map + h->off[S_TIMER]);
    g_autofree MrState *mnow = NULL;
    RAMBlock *block;
    unsigned bad = 0, i, n = 0;

    if (size < sizeof(*h) || h->magic != CK_MAGIC || h->off[S_RAM] + h->len[S_RAM] > size) {
        error_setg(errp, "not a complete checkpoint of this format");
        return false;
    }
    if (h->mrs != ck_mrs->len || h->base_timers != ck_timers->len) {
        error_setg(errp, "%u memory regions and %u timers, the stored boot has %" PRIu64 " and %" PRIu64, ck_mrs->len,
                   ck_timers->len, h->mrs, h->base_timers);
        return false;
    }
    for (i = 0; i < 3; i++) {
        Scan s = { .base = (const uint64_t *)(map + h->off[S_BASE0 + i]), .base_words = h->base_words[i] };

        if (h->base_words[i] != ck_reg[i].words || h->live[i] != (uintptr_t)ck_reg[i].live) {
            error_setg(errp, "range %s has %zu words at %p, the stored boot %" PRIu64 " at 0x%" PRIx64, ck_reg[i].name,
                       ck_reg[i].words, ck_reg[i].live, h->base_words[i], h->live[i]);
            return false;
        }
        region_walk(&ck_reg[i], load_scan, &s);
        bad += s.bad;
    }
    if (bad) {
        error_setg(errp, "%u words differ from the stored boot after machine init (listed in the log)", bad);
        return false;
    }
    mnow = mr_states(errp);
    if (!mnow) {
        return false;
    }
    for (i = 0; i < h->mrs; i++) {
        if (mrs[i].live != mnow[i].live || mrs[i].ops != mnow[i].ops) {
            error_setg(errp, "memory region %u is another one in the stored boot", i);
            return false;
        }
    }
    for (i = 0; i < h->base_timers; i++) {
        if (timers[i].cb != (uintptr_t)((QEMUTimer *)ck_timers->pdata[i])->cb) {
            error_setg(errp, "timer %u is another one in the stored boot", i);
            return false;
        }
    }
    RAMBLOCK_FOREACH(block) {
        if (n >= h->rams || strcmp(rams[n].idstr, block->idstr) || rams[n].host != (uintptr_t)block->host ||
            rams[n].len != block->used_length) {
            error_setg(errp, "RAM block %s is another one in the stored boot", block->idstr);
            return false;
        }
        n++;
    }
    if (n != h->rams) {
        error_setg(errp, "%u RAM blocks, the stored boot has %" PRIu64, n, h->rams);
        return false;
    }
    return true;
}

/* Guest RAM is the file, mapped copy-on-write at the block's address. */
static bool load_ram(const char *path, const Head *h, const RamState *rams, Error **errp)
{
    int fd = open(path, O_RDONLY);
    unsigned i;

    if (fd < 0) {
        error_setg_errno(errp, errno, "%s", path);
        return false;
    }
    for (i = 0; i < h->rams; i++) {
        size_t len = ROUND_UP(rams[i].len, CK_PAGE);

        if (in_arena((void *)rams[i].host)) {
            continue;
        }
        if (mmap((void *)rams[i].host, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, rams[i].off) ==
            MAP_FAILED) {
            error_setg_errno(errp, errno, "map %s", path);
            close(fd);
            return false;
        }
    }
    close(fd);
    return true;
}

static bool ck_load(const char *path, Error **errp)
{
    g_autofree char *ram_path = g_strdup_printf("%s.ram", path);
    int64_t t0 = g_get_monotonic_time();
    QIOChannelBuffer *in;
    GByteArray *again;
    g_autoptr(GArray) envs = NULL;
    const Head *h;
    Error *err = NULL;
    struct stat st;
    QEMUFile *f;
    char *map;
    int fd;
    guint i;

    if (ck_based) {
        error_setg(errp, "a load needs a fresh process");
        return false;
    }
    fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st)) {
        error_setg_errno(errp, errno, "%s", path);
        return false;
    }
    map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        error_setg_errno(errp, errno, "map %s", path);
        return false;
    }
    h = (const Head *)map;
    if (access(ram_path, R_OK)) {
        error_setg_errno(errp, errno, "%s", ram_path);
        return false;
    }
    envs = envs_save();
    if (!ck_base(errp) || !load_check(h, map, st.st_size, errp)) {
        ck_based = false;           /* nothing was changed: this process can still boot (and take a base) */
        return false;
    }
    if (h->len[S_CPU] != envs->len * 8) {
        error_setg(errp, "the stored boot has other CPUs");
        ck_based = false;
        return false;
    }

    /* From here on a failure leaves a half-loaded machine: end the process. */
    load_ram(ram_path, h, (const RamState *)(map + h->off[S_RAM]), &err);
    if (!err) {
        timers_make((const TimerState *)(map + h->off[S_TIMER]), h->timers);
        skip_build(true);
        load_ranges(h, map);        /* before the devices: their post_load may drive our models */
        in = qio_channel_buffer_new(h->len[S_VM]);
        memcpy(in->data, map + h->off[S_VM], h->len[S_VM]);
        in->usage = h->len[S_VM];
        f = qemu_file_new_input(QIO_CHANNEL(in));
        if (qemu_load_device_state(f, &err) < 0 && !err) {
            error_setg(&err, "the device state was not accepted");
        }
        qemu_fclose(f);
    }
    if (!err) {
        envs_load((const uint64_t *)(map + h->off[S_CPU]), (const uint64_t *)envs->data);
        skip_build(false);
        load_ranges(h, map);        /* and after them: what they changed in our models is undone */
        if (mr_apply((const MrState *)(map + h->off[S_MR]), &err)) {
            timer_apply((const TimerState *)(map + h->off[S_TIMER]), h->timers, &err);
        }
    }
    if (!err && qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) != h->clock_ns) {
        error_setg(&err, "the virtual clock is %" PRId64 " ns, stored %" PRId64 " ns",
                   qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), h->clock_ns);
    }
    if (!err) {
        again = vmstate_save_buf(&err);
        if (again) {
            size_t k = 0, n = MIN(again->len, h->len[S_VM]);

            while (k < n && again->data[k] == ((uint8_t *)map)[h->off[S_VM] + k]) {
                k++;
            }
            if (k < n || again->len != h->len[S_VM]) {
                error_setg(&err, "the device state is not the stored one after the load (byte %zu of %zu, stored %" PRIu64
                           ")", k, (size_t)again->len, h->len[S_VM]);
            }
            g_byte_array_unref(again);
        }
    }
    if (err) {
        error_reportf_err(err, "a6700-ckpt: load failed half-way, the process ends: ");
        exit(1);
    }
    ck_loaded = true;
    for (i = 0; ck_rebuild && i < ck_rebuild->len; i++) {
        ((void (*)(void))ck_rebuild->pdata[i])();
    }
    error_printf("a6700-ckpt: loaded a boot stopped at %" PRId64 " ns in %.2f s\n", h->clock_ns,
                 (g_get_monotonic_time() - t0) / 1e6);
    munmap(map, st.st_size);
    return true;
}

void a6700_ckpt_command(Object *machine, const char *value, Error **errp)
{
    if (runstate_is_running()) {
        error_setg(errp, "checkpoint: refused while the machine runs");
    } else if (!strcmp(value, "base")) {
        if (ck_based) {
            error_setg(errp, "checkpoint: base is already taken");
        } else {
            ck_base(errp);
        }
    } else if (g_str_has_prefix(value, "save:")) {
        ck_save(value + 5, errp);
    } else if (g_str_has_prefix(value, "load:")) {
        ck_load(value + 5, errp);
    } else {
        error_setg(errp, "checkpoint: expected base, save:PATH or load:PATH");
    }
}

#else /* !__APPLE__ */

void a6700_ckpt_command(Object *machine, const char *value, Error **errp)
{
    error_setg(errp, "checkpoint: only on a macOS host");
}

#endif
