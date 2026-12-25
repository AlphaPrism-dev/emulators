/*
 * Sony ILCE-6700 machines: rate-limited diagnostic log lines.
 *
 * log-level=summary (default): a high-frequency diagnostic line is written for the first
 * A6700_LOGRL_FIRST occurrences per key, later occurrences are only counted, and a summary
 * line per key (total / shown) is written once at exit (atexit, or a6700_logrl_flush()
 * before a fail-closed _exit).  log-level=full: every line is written, byte-for-byte as
 * before this header existed; nothing is counted.
 *
 * Only DIAGNOSTIC lines go through this header.  Lines that tools parse for a verdict or
 * gate (UNMAPPED, refusals, UART markers, runctl events, PC-SAMPLE, OSPI-*) never do.
 *
 * Header-only with per-translation-unit state: sony-a6700.c and sony-a6700-cp.c each own
 * their level and registry (only one machine runs per process).
 */
#ifndef A6700_LOGRL_H
#define A6700_LOGRL_H

#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <string.h>

#define A6700_LOGRL_FIRST   64          /* lines shown per key before only counting */
#define A6700_LOGRL_SLOTS   8192        /* distinct keys per site; a full table shows the line */
#define A6700_LOGRL_TOPN    20          /* summary lines per site */

typedef struct A6700LogKey {
    uint64_t k0, k1, k2;
    uint64_t count;
    bool used;
} A6700LogKey;

typedef struct A6700LogRL {
    const char *name;
    bool to_stderr;                     /* summary sink: stderr, else qemu_log */
    uint64_t total, shown;
    A6700LogKey *tab;                   /* lazily allocated, keyed sites only */
    struct A6700LogRL *next;
} A6700LogRL;

static bool a6700_logrl_full;           /* log-level=full */

/*
 * The DMA330 exec-line limit of hw/dma/pl330.c (patch_pl330_exec_limit.py) is per process: each machine's
 * log-level setter copies its level there, so log-level=full also writes every `pl330-reg: exec` line.
 */
extern bool a6700_pl330_log_full;
static A6700LogRL *a6700_logrl_head;
A6700_STATE_END
static bool a6700_logrl_registered;     /* of this process: a loaded boot checkpoint leaves it */
A6700_STATE_BEGIN

static inline bool a6700_logrl_parse(const char *v, bool *full)
{
    if (!strcmp(v, "full")) {
        *full = true;
        return true;
    }
    if (!strcmp(v, "summary")) {
        *full = false;
        return true;
    }
    return false;
}

static inline int a6700_logrl_cmp(const void *a, const void *b)
{
    const A6700LogKey *x = a, *y = b;
    return (x->count < y->count) - (x->count > y->count);
}

/* Write the per-site summaries; idempotent per call (counts are not reset). */
static inline void a6700_logrl_flush(void)
{
    if (a6700_logrl_full) {
        return;
    }
    for (A6700LogRL *rl = a6700_logrl_head; rl; rl = rl->next) {
        if (rl->total <= rl->shown) {
            continue;                   /* nothing was suppressed */
        }
        fprintf(stderr, "a6700-log: summary site=%s total=%" PRIu64 " shown=%" PRIu64
                " suppressed=%" PRIu64 "\n", rl->name, rl->total, rl->shown,
                rl->total - rl->shown);
        if (rl->tab) {
            A6700LogKey *copy = calloc(A6700_LOGRL_SLOTS, sizeof(*copy));
            unsigned n = 0;

            if (!copy) {
                continue;
            }
            for (unsigned i = 0; i < A6700_LOGRL_SLOTS; i++) {
                if (rl->tab[i].used && rl->tab[i].count > A6700_LOGRL_FIRST) {
                    copy[n++] = rl->tab[i];
                }
            }
            qsort(copy, n, sizeof(*copy), a6700_logrl_cmp);
            for (unsigned i = 0; i < n && i < A6700_LOGRL_TOPN; i++) {
                fprintf(stderr, "a6700-log: summary site=%s key=0x%" PRIx64 ",0x%" PRIx64
                        ",0x%" PRIx64 " count=%" PRIu64 "\n", rl->name, copy[i].k0,
                        copy[i].k1, copy[i].k2, copy[i].count);
            }
            free(copy);
        }
    }
    fflush(stderr);
}

static inline void a6700_logrl_register(A6700LogRL *rl)
{
    rl->next = a6700_logrl_head;
    a6700_logrl_head = rl;
}

/*
 * True if the line should be written.  key0..key2 select a counter (for example op, addr, pc);
 * sites that pass keyed=false count the whole site as one key.  Never drops a line when the
 * key table is full (fails open).
 */
static inline bool a6700_logrl_allow(A6700LogRL *rl, bool keyed, uint64_t k0, uint64_t k1,
                                     uint64_t k2)
{
    A6700LogKey *e;

    if (a6700_logrl_full) {
        return true;
    }
    if (!rl->name) {
        return true;
    }
    if (!rl->total && !rl->shown) {
        a6700_logrl_register(rl);
    }
    if (!a6700_logrl_registered) {
        a6700_logrl_registered = true;
        atexit(a6700_logrl_flush);
    }
    rl->total++;
    if (!keyed) {
        if (rl->shown < A6700_LOGRL_FIRST) {
            rl->shown++;
            return true;
        }
        return false;
    }
    if (!rl->tab) {
        rl->tab = calloc(A6700_LOGRL_SLOTS, sizeof(*rl->tab));
        if (!rl->tab) {
            rl->shown++;
            return true;
        }
    }
    {
        uint64_t h = (k0 * 0x9E3779B97F4A7C15ULL) ^ (k1 * 0xC2B2AE3D27D4EB4FULL) ^
                     (k2 * 0x165667B19E3779F9ULL);
        unsigned i = (unsigned)(h >> 20) % A6700_LOGRL_SLOTS;

        for (unsigned probe = 0; probe < 32; probe++, i = (i + 1) % A6700_LOGRL_SLOTS) {
            e = &rl->tab[i];
            if (!e->used) {
                e->used = true;
                e->k0 = k0;
                e->k1 = k1;
                e->k2 = k2;
                e->count = 1;
                rl->shown++;
                return true;
            }
            if (e->k0 == k0 && e->k1 == k1 && e->k2 == k2) {
                if (++e->count <= A6700_LOGRL_FIRST) {
                    rl->shown++;
                    return true;
                }
                return false;
            }
        }
    }
    rl->shown++;                        /* table region full: fail open */
    return true;
}

/*
 * qemu_log_mask() behind a per-site limiter (unkeyed: first A6700_LOGRL_FIRST lines of the
 * site).  Same text; only the number of lines changes in summary mode.
 */
#define A6700_LOG_RL(site_name, mask, ...)                                         \
    do {                                                                           \
        static A6700LogRL a6700_rl_site = { .name = site_name };                   \
        if (qemu_loglevel_mask(mask) &&                                            \
            a6700_logrl_allow(&a6700_rl_site, false, 0, 0, 0)) {                   \
            qemu_log_mask(mask, __VA_ARGS__);                                      \
        }                                                                          \
    } while (0)

#endif /* A6700_LOGRL_H */
