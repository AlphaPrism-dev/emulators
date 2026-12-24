/*
 * ILCE-6700 boot checkpoint: where the machine sources keep their state (a6700-ckpt.c has the save and the load).
 *
 * Include this after the last QEMU header and before the machine's own headers.  From here on
 *   - file-scope and function-local variables of the source go into the sections __a67data and __a67bss,
 *   - g_new(), g_malloc(), calloc() and their relatives take memory from the arena, a fixed address range.
 * The device objects of these sources are placed in the arena too (qom/object.c hook, patch 0030).  So the state of
 * all models is two address ranges, and a new model or variable is covered without a list.
 *
 * A checkpoint stores what changed in these ranges since machine init.  A changed word must not point into the
 * process's own heap (a FILE, a GString, a string from g_strdup()): the save refuses and names the word.  Such a
 * variable is announced with a6700_ckpt_host() at init, and the model makes its host object again on demand or in a
 * function given to a6700_ckpt_rebuild().  Strings stored at run time use a6700_ckpt_strdup().
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef A6700_CKPT_H
#define A6700_CKPT_H

#include "qapi/error.h"
#include "qemu/timer.h"          /* inline allocators in these must keep the C library's heap */
#include "qemu/aio.h"
#include "qemu/main-loop.h"
#include "qemu/cutils.h"
#include "qapi/qapi-commands-misc.h"
#include "qapi/qapi-commands-run-state.h"

void *a6700_arena_alloc(size_t size, bool zero);
void *a6700_arena_realloc(void *p, size_t size);
void a6700_arena_free(void *p);          /* also takes a pointer of the C library's heap */
char *a6700_ckpt_strdup(const char *s);

/* The queue and byte array functions the machines use, with their memory from the arena (GLib's own would take the heap). */
void a6700_queue_push_tail(GQueue *q, void *data);
void *a6700_queue_pop_head(GQueue *q);
void a6700_queue_clear_full(GQueue *q, GDestroyNotify destroy);
GByteArray *a6700_byte_array_new(guint reserve);
GByteArray *a6700_byte_array_append(GByteArray *a, const guint8 *data, guint len);
void a6700_byte_array_drop(GByteArray *a, guint n);      /* the first n bytes */
void a6700_byte_array_free(GByteArray *a);

/* timer_new_ns() with its memory from the arena, so a timer may be made at run time. */
QEMUTimer *a6700_ckpt_timer_new(QEMUClockType type, QEMUTimerCB *cb, void *opaque);

/* The variable at p keeps what the running process has put there: it is neither saved nor loaded. */
void a6700_ckpt_host(void *p, size_t len);
/* fn runs at the end of a load, after all state is in place. */
void a6700_ckpt_rebuild(void (*fn)(void));
/* True after a load: a log or picture index file of the boot already exists and is continued. */
bool a6700_ckpt_resumed(void);
/* The "checkpoint" machine property: "base", "save:PATH" or "load:PATH" (paused machine only). */
void a6700_ckpt_command(Object *machine, const char *value, Error **errp);

#ifndef A6700_CKPT_IMPL     /* a6700-ckpt.c itself */

static inline void a6700_arena_autofree(void *pp)
{
    a6700_arena_free(*(void **)pp);
}

#undef g_malloc
#undef g_malloc0
#undef g_try_malloc
#undef g_realloc
#undef g_new
#undef g_new0
#undef g_renew
#undef g_free
#undef g_autofree
#define g_malloc(n)         a6700_arena_alloc((n), false)
#define g_malloc0(n)        a6700_arena_alloc((n), true)
#define g_try_malloc(n)     a6700_arena_alloc((n), false)
#define g_realloc(p, n)     a6700_arena_realloc((p), (n))
#define g_new(t, n)         ((t *)a6700_arena_alloc(sizeof(t) * (size_t)(n), false))
#define g_new0(t, n)        ((t *)a6700_arena_alloc(sizeof(t) * (size_t)(n), true))
#define g_renew(t, p, n)    ((t *)a6700_arena_realloc((p), sizeof(t) * (size_t)(n)))
#define g_free              a6700_arena_free
#define g_autofree          __attribute__((cleanup(a6700_arena_autofree)))
#define malloc(n)           a6700_arena_alloc((n), false)
#define calloc(n, s)        a6700_arena_alloc((size_t)(n) * (s), true)
#define free(p)             a6700_arena_free(p)

#define timer_new_ns            a6700_ckpt_timer_new
#define g_queue_push_tail       a6700_queue_push_tail
#define g_queue_pop_head        a6700_queue_pop_head
#define g_queue_clear_full      a6700_queue_clear_full
#define g_byte_array_new()      a6700_byte_array_new(1)
#define g_byte_array_sized_new  a6700_byte_array_new
#define g_byte_array_set_size(a, n)         a6700_byte_array_drop((a), (a)->len - (n))    /* only ever to 0 */
#define g_byte_array_remove_range(a, i, n)  a6700_byte_array_drop((a), (n))               /* only ever from 0 */
#define g_byte_array_append     a6700_byte_array_append
#define g_byte_array_unref      a6700_byte_array_free

#if defined(__APPLE__) && defined(__clang__)
#define A6700_STATE_BEGIN _Pragma("clang section bss=\"__DATA,__a67bss,zerofill\" data=\"__DATA,__a67data\"")
#define A6700_STATE_END   _Pragma("clang section bss=\"\" data=\"\"")
#else
#define A6700_STATE_BEGIN
#define A6700_STATE_END
#endif

A6700_STATE_BEGIN

#endif /* A6700_CKPT_IMPL */
#endif /* A6700_CKPT_H */
