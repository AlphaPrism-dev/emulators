/*
 * ILCE-6700 co-sim: opt-in direct AP<->CP epoch barrier (P-003b), on top of the M1 time base.
 *
 * Default OFF: nothing here runs, no handler, socket or file exists, until the harness sets
 * both string properties below at run time over QMP (qom-set on /machine, both machines paused).
 * They are run-time switches, not command-line options, so the pair identity of a rung is
 * unchanged and a run that never sets them is the plain M1 lockstep path.
 *
 * Why.  In M1 lockstep every boundary costs a QMP STOP event, a Python harness wake-up, a
 * three-command sample round trip and a `cont` per machine (about 2.3 ms of 5.3 ms per epoch,
 * notes/perf/runtime_analysis.md).  Link frames occur in a small share of epochs; at all other
 * boundaries the harness has nothing to deliver and only samples the clocks.
 *
 * What changes with the barrier on.  At every boundary the machine performs the same quiescing
 * sequence as do_vm_stop() (runstate PAUSED, ticks off, pause_all_vcpus, vm_state_notify, block
 * drain and flush) but WITHOUT the QMP STOP event, writes the boundary row
 * "<epoch> <vclock_ns> <icount>" to its barrier log, and sends one 24-byte message to the peer
 * machine over a private unix socket: epoch, link frames this machine sent since it last resumed,
 * flags.  When both messages of an epoch are in:
 *   - no frames on either side, no hold flag -> both resume silently with the same sequence as
 *     vm_prepare_start() + resume_all_vcpus() minus the QMP RESUME event (no harness involved);
 *   - otherwise ("hold") -> each machine emits the QMP STOP event it skipped, so the harness sees
 *     an ordinary lockstep boundary (drain, flush, sample, cont) exactly as without the barrier.
 * Hold flags: the hold epoch (timebase-barrier-hold-epoch, e.g. the harness's --stop-at-epoch),
 * a stop that was not a boundary on either side (runctl; sent as an EXT message, sticky: from
 * then on every boundary holds), a peer protocol error or EOF (sticky, fail closed).
 *
 * Frames are still delivered only at boundaries (the harness holds them); a frame sent in an
 * epoch makes that boundary a hold, so delivery instants are unchanged.  The row the machine
 * writes at a boundary is read after the same quiescing as the QMP sample would see (vCPUs
 * paused, ticks off): QEMU_CLOCK_VIRTUAL and replay_get_current_icount(), which is what the
 * harness's qom-get vclock-ns and query-replay return.  Equality with the M1 path is a claim
 * that needs the A/B receipt (byte-identical timebase-samples.jsonl), not this comment.
 * P-003b A/B (rung e9590 to epoch 46000, 13100 epochs, binary built from the e9607eq tree plus this
 * change): ungated 3 of 3 barrier runs byte-identical to the M1 path (sha256 c1428204...),
 * 124 held and 12976 machine-only boundaries, 68.5 s -> 40.4 s harness wall; gated runs with
 * identical gate tables where the M1 baseline itself repeats (gated runs under host load are not
 * repeatable on the M1 path either: 2 of 4 unmodified-binary runs diverged on the CP).
 * A pair save needs every boundary it saves at to hold; the harness must not combine them yet.
 *
 * Properties (string, write once per run, read back as set):
 *   timebase-barrier-log   path of the boundary row log (opened "w", flushed at every hold)
 *   timebase-barrier       "listen:<path>" (set on one machine first) or "connect:<path>"
 *   timebase-barrier-hold-epoch  uint64, 0 = none: the boundary at this epoch always holds
 */
#ifndef A6700_TBBARRIER_H
#define A6700_TBBARRIER_H

#include <sys/socket.h>
#include <sys/un.h>
#include "system/cpu-timers.h"
#include "system/replay.h"
#include "block/block-global-state.h"
#include "qapi/qapi-events-run-state.h"

#define A6700_BAR_MAGIC     0x52423741u   /* "A7BR" */
#define A6700_BAR_F_HOLD    1u            /* this side asks for a hold at this epoch */
#define A6700_BAR_F_EXT     2u            /* this side stopped off-boundary (sticky hold) */

typedef struct A6700BarMsg {
    uint32_t magic;
    uint32_t flags;
    uint64_t epoch;
    uint64_t frames;
} A6700BarMsg;

typedef struct A6700Barrier {
    bool on;               /* connected and armed */
    bool sticky_hold;      /* EXT seen or protocol error: every boundary holds from now on */
    bool waiting;          /* quiesced at a boundary, own message sent, peer's not used yet */
    bool in_transition;    /* our own quiesce/resume is calling vm_state_notify */
    bool peer_have;        /* a boundary message of the peer is buffered */
    bool stop_sent;        /* this boundary already emitted its QMP STOP (generic vm_stop) */
    int lfd, fd;
    char *spec, *log_path;
    FILE *log;
    uint64_t hold_epoch;
    uint64_t frames;       /* link frames sent since the last resume */
    uint64_t my_epoch, my_flags, my_frames;
    A6700BarMsg peer;
    uint8_t rx[sizeof(A6700BarMsg)];
    size_t rx_len;
    uint64_t skips, holds;
    VMChangeStateEntry *vmse;
    void *tb;              /* A6700Timebase * */
} A6700Barrier;

static A6700Barrier a6700_bar = { .lfd = -1, .fd = -1 };

/* Set by the time base when it requests a boundary vmstop; consumed where the stop is honoured. */
static bool a6700_timebase_boundary_pending;

/* Called by each machine's link transmit path for every frame it queues (no-op when off). */
static inline void a6700_tbbarrier_note_tx(void)
{
    a6700_bar.frames++;
}

static void a6700_bar_fail(const char *why)
{
    if (!a6700_bar.sticky_hold) {
        error_report("a6700-timebase-barrier: %s; every further boundary holds for the harness",
                     why);
    }
    a6700_bar.sticky_hold = true;
}

static void a6700_bar_send(uint32_t flags, uint64_t epoch, uint64_t frames)
{
    A6700BarMsg m = { .magic = A6700_BAR_MAGIC, .flags = flags, .epoch = epoch,
                      .frames = frames };
    ssize_t n;

    if (a6700_bar.fd < 0) {
        return;
    }
    do {
        n = send(a6700_bar.fd, &m, sizeof(m), MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(m)) {
        a6700_bar_fail("peer socket send failed");
    }
}

static void a6700_bar_row(uint64_t epoch)
{
    if (a6700_bar.log) {
        fprintf(a6700_bar.log, "%" PRIu64 " %" PRId64 " %" PRIu64 "\n", epoch,
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), replay_get_current_icount());
    }
}

/* do_vm_stop(RUN_STATE_PAUSED, send_stop = false) from a running VM (system/cpus.c). */
static void a6700_bar_quiesce(void)
{
    a6700_bar.in_transition = true;
    runstate_set(RUN_STATE_PAUSED);
    cpu_disable_ticks();
    pause_all_vcpus();
    vm_state_notify(0, RUN_STATE_PAUSED);
    a6700_bar.in_transition = false;
    bdrv_drain_all();
    bdrv_flush_all();
}

/* vm_prepare_start(false) + resume_all_vcpus() (vm_start) without the QMP RESUME event. */
static void a6700_bar_resume(void)
{
    a6700_bar.in_transition = true;
    cpu_enable_ticks();
    runstate_set(RUN_STATE_RUNNING);
    vm_state_notify(1, RUN_STATE_RUNNING);
    a6700_bar.in_transition = false;
    resume_all_vcpus();
}

/* Both messages of the boundary are in (or a sticky hold): resume silently or hand over. */
static void a6700_bar_decide(void)
{
    bool hold;

    if (!a6700_bar.waiting) {
        return;
    }
    if (!a6700_bar.sticky_hold) {
        if (!a6700_bar.peer_have) {
            return;
        }
        if (a6700_bar.peer.epoch != a6700_bar.my_epoch) {
            a6700_bar.peer_have = false;
            a6700_bar_fail("peer boundary message for another epoch");
        }
    }
    hold = a6700_bar.sticky_hold || (a6700_bar.my_flags & A6700_BAR_F_HOLD) ||
           a6700_bar.my_frames || (a6700_bar.peer.flags & A6700_BAR_F_HOLD) ||
           a6700_bar.peer.frames;
    a6700_bar.peer_have = false;
    a6700_bar.waiting = false;
    if (hold) {
        a6700_bar.holds++;
        if (a6700_bar.log) {
            fflush(a6700_bar.log);
        }
        if (!a6700_bar.stop_sent) {
            qapi_event_send_stop();  /* the STOP the quiesce skipped: the harness's boundary */
        }
    } else {
        a6700_bar.skips++;
        a6700_bar_resume();
    }
    a6700_bar.stop_sent = false;
}

static void a6700_bar_take(const A6700BarMsg *m)
{
    if (m->magic != A6700_BAR_MAGIC) {
        a6700_bar_fail("bad peer message");
    } else if (m->flags & A6700_BAR_F_EXT) {
        a6700_bar_fail("peer stopped off a boundary");
    } else if (a6700_bar.peer_have) {
        a6700_bar_fail("two peer boundary messages without a decision");
    } else {
        a6700_bar.peer = *m;
        a6700_bar.peer_have = true;
    }
    a6700_bar_decide();
}

static void a6700_bar_closed(void)
{
    qemu_set_fd_handler(a6700_bar.fd, NULL, NULL, NULL);
    close(a6700_bar.fd);
    a6700_bar.fd = -1;
    a6700_bar_fail("peer socket closed");
    a6700_bar_decide();
}

/* Read what the socket has (block = wait for one whole message); hand over each message. */
static void a6700_bar_pump(bool block)
{
    ssize_t n;

    while (a6700_bar.fd >= 0) {
        n = recv(a6700_bar.fd, a6700_bar.rx + a6700_bar.rx_len,
                 sizeof(a6700_bar.rx) - a6700_bar.rx_len, block ? 0 : MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        if (n <= 0) {
            a6700_bar_closed();
            return;
        }
        a6700_bar.rx_len += n;
        if (a6700_bar.rx_len < sizeof(a6700_bar.rx)) {
            continue;
        }
        a6700_bar.rx_len = 0;
        {
            A6700BarMsg m;
            memcpy(&m, a6700_bar.rx, sizeof(m));
            a6700_bar_take(&m);
        }
        if (block) {
            return;
        }
    }
}

static void a6700_bar_read(void *opaque)
{
    a6700_bar_pump(false);
}

static uint64_t a6700_bar_epoch(void);
static bool a6700_tbctl_armed(void);   /* a6700-tbctl.h: the boundary control channel refuses the barrier */

/*
 * Every run-state change.  Our own quiesce/resume: a resume starts the next epoch's frame count.
 * A stop that is the boundary but went through the generic path (main_loop_should_exit() honoured
 * the time base's vmstop request before the poll notifier saw it; STOP already sent): log the
 * row and send a hold.  Any other stop (runctl, quit): tell the peer, hold from now on.
 * A harness `cont` while the peer's message of the held boundary is still unread: read it now
 * (the peer sent it before its own STOP, so it is in the socket or on the way).
 */
static void a6700_bar_vmstate(void *opaque, bool running, RunState state)
{
    if (a6700_bar.in_transition) {
        if (running) {
            a6700_bar.frames = 0;
        }
        return;
    }
    if (running) {
        while (a6700_bar.waiting && a6700_bar.fd >= 0) {
            a6700_bar_pump(true);
        }
        a6700_bar.waiting = false;
        a6700_bar.frames = 0;       /* harness `cont` after a hold */
        return;
    }
    if (a6700_bar.waiting) {
        return;
    }
    if (a6700_timebase_boundary_pending) {
        a6700_timebase_boundary_pending = false;
        a6700_bar_row(a6700_bar_epoch());
        a6700_bar.my_epoch = a6700_bar_epoch();
        a6700_bar.my_flags = A6700_BAR_F_HOLD;
        a6700_bar.my_frames = a6700_bar.frames;
        a6700_bar.waiting = true;
        a6700_bar.stop_sent = true;
        a6700_bar_send(A6700_BAR_F_HOLD, a6700_bar.my_epoch, a6700_bar.my_frames);
        a6700_bar_decide();
        return;
    }
    a6700_bar_send(A6700_BAR_F_EXT, 0, 0);   /* runctl or any other non-boundary stop */
    a6700_bar.sticky_hold = true;
}

static void a6700_bar_arm(int fd, const char *how)
{
    a6700_bar.fd = fd;
    qemu_set_fd_handler(fd, a6700_bar_read, NULL, NULL);
    a6700_bar.vmse = qemu_add_vm_change_state_handler(a6700_bar_vmstate, NULL);
    a6700_bar.on = true;
    error_printf("a6700-timebase-barrier: %s peer %s; boundaries without link frames resume "
                 "without the harness (log %s)\n", how, a6700_bar.spec + (how[0] == 'a' ? 7 : 8),
                 a6700_bar.log_path ? a6700_bar.log_path : "none");
}

static void a6700_bar_accept(void *opaque)
{
    int fd = accept(a6700_bar.lfd, NULL, NULL);

    if (fd < 0) {
        return;
    }
    qemu_set_fd_handler(a6700_bar.lfd, NULL, NULL, NULL);
    close(a6700_bar.lfd);
    a6700_bar.lfd = -1;
    a6700_bar_arm(fd, "accepted");
}

static bool a6700_bar_open(const char *spec, Error **errp)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    bool listen_side = g_str_has_prefix(spec, "listen:");
    const char *path = listen_side ? spec + 7 :
                       g_str_has_prefix(spec, "connect:") ? spec + 8 : NULL;
    int fd;

    if (!path || !*path || strlen(path) >= sizeof(sa.sun_path)) {
        error_setg(errp, "timebase-barrier: expected listen:<path> or connect:<path>");
        return false;
    }
    if (!a6700_bar.tb || !((A6700Timebase *)a6700_bar.tb)->quantum_ns) {
        error_setg(errp, "timebase-barrier needs timebase-quantum-ns > 0");
        return false;
    }
    if (a6700_bar.spec) {
        error_setg(errp, "timebase-barrier is already set (%s)", a6700_bar.spec);
        return false;
    }
    if (a6700_tbctl_armed()) {
        error_setg(errp, "timebase-barrier: refused with timebase-ctl set (the channel needs a STOP per stop)");
        return false;
    }
    if (runstate_is_running()) {
        error_setg(errp, "timebase-barrier: set it while the machine is paused");
        return false;
    }
    strcpy(sa.sun_path, path);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        error_setg_errno(errp, errno, "timebase-barrier: socket");
        return false;
    }
    a6700_bar.spec = g_strdup(spec);
    if (listen_side) {
        unlink(path);
        if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 1) < 0) {
            error_setg_errno(errp, errno, "timebase-barrier: listen %s", path);
            close(fd);
            g_free(a6700_bar.spec);
            a6700_bar.spec = NULL;
            return false;
        }
        a6700_bar.lfd = fd;
        qemu_set_fd_handler(fd, a6700_bar_accept, NULL, NULL);
        return true;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        error_setg_errno(errp, errno, "timebase-barrier: connect %s", path);
        close(fd);
        g_free(a6700_bar.spec);
        a6700_bar.spec = NULL;
        return false;
    }
    a6700_bar_arm(fd, "connected");
    return true;
}

/*
 * Poll-notifier hook (a6700_timebase_poll_done), main loop, BQL held, a vmstop request pending
 * and `boundary` true when the time base fired it.  Returns true when the barrier took the stop.
 */
static bool a6700_tbbarrier_boundary(RunState r, bool boundary, uint64_t epoch)
{
    uint32_t flags = 0;

    if (!a6700_bar.on || !boundary || r != RUN_STATE_PAUSED || !runstate_is_running()) {
        if (a6700_bar.on && boundary) {
            /* An off-path stop at a boundary: plain vm_stop (STOP event), the peer holds too. */
            a6700_bar.in_transition = true;
            vm_stop(r);
            a6700_bar.in_transition = false;
            a6700_bar_row(epoch);
            a6700_bar.my_epoch = epoch;
            a6700_bar.my_flags = A6700_BAR_F_HOLD;
            a6700_bar.my_frames = a6700_bar.frames;
            a6700_bar.waiting = true;
            a6700_bar.stop_sent = true;
            a6700_bar_send(A6700_BAR_F_HOLD, epoch, a6700_bar.my_frames);
            a6700_bar_decide();
            return true;
        }
        return false;
    }
    a6700_bar_quiesce();
    a6700_bar_row(epoch);
    if (a6700_bar.hold_epoch && epoch == a6700_bar.hold_epoch) {
        flags |= A6700_BAR_F_HOLD;
    }
    a6700_bar.my_epoch = epoch;
    a6700_bar.my_flags = flags;
    a6700_bar.my_frames = a6700_bar.frames;
    a6700_bar.waiting = true;
    a6700_bar_send(flags, epoch, a6700_bar.my_frames);
    a6700_bar_decide();
    return true;
}

static uint64_t a6700_bar_epoch(void)
{
    return a6700_bar.tb ? ((A6700Timebase *)a6700_bar.tb)->epoch : 0;
}

#define A6700_TBBARRIER_DEFINE_PROPS(pfx)                                                \
static char *pfx##_bar_get_spec(Object *obj, Error **errp)                               \
{                                                                                        \
    return g_strdup(a6700_bar.spec ? a6700_bar.spec : "");                               \
}                                                                                        \
static void pfx##_bar_set_spec(Object *obj, const char *value, Error **errp)             \
{                                                                                        \
    a6700_bar_open(value, errp);                                                         \
}                                                                                        \
static char *pfx##_bar_get_log(Object *obj, Error **errp)                                \
{                                                                                        \
    return g_strdup(a6700_bar.log_path ? a6700_bar.log_path : "");                       \
}                                                                                        \
static void pfx##_bar_set_log(Object *obj, const char *value, Error **errp)              \
{                                                                                        \
    if (a6700_bar.log) {                                                                 \
        error_setg(errp, "timebase-barrier-log is already set");                         \
        return;                                                                          \
    }                                                                                    \
    a6700_bar.log = fopen(value, "w");                                                   \
    if (!a6700_bar.log) {                                                                \
        error_setg_errno(errp, errno, "timebase-barrier-log: %s", value);                \
        return;                                                                          \
    }                                                                                    \
    a6700_bar.log_path = g_strdup(value);                                                \
}                                                                                        \
static void pfx##_bar_get_hold(Object *obj, Visitor *v, const char *name,               \
                               void *opaque, Error **errp)                               \
{                                                                                        \
    visit_type_uint64(v, name, &a6700_bar.hold_epoch, errp);                             \
}                                                                                        \
static void pfx##_bar_set_hold(Object *obj, Visitor *v, const char *name,               \
                               void *opaque, Error **errp)                               \
{                                                                                        \
    visit_type_uint64(v, name, &a6700_bar.hold_epoch, errp);                             \
}                                                                                        \
static char *pfx##_bar_get_stats(Object *obj, Error **errp)                              \
{                                                                                        \
    return g_strdup_printf("{\"on\": %s, \"sticky_hold\": %s, \"skips\": %" PRIu64       \
                           ", \"holds\": %" PRIu64 "}", a6700_bar.on ? "true" : "false", \
                           a6700_bar.sticky_hold ? "true" : "false", a6700_bar.skips,    \
                           a6700_bar.holds);                                             \
}                                                                                        \
static void pfx##_bar_class_props(ObjectClass *oc)                                       \
{                                                                                        \
    object_class_property_add_str(oc, "timebase-barrier", pfx##_bar_get_spec,           \
                                  pfx##_bar_set_spec);                                   \
    object_class_property_set_description(oc, "timebase-barrier",                        \
        "P-003b opt-in direct AP/CP epoch barrier, set at run time over QMP while "     \
        "paused: listen:<path> or connect:<path> (default empty: off)");                 \
    object_class_property_add_str(oc, "timebase-barrier-log", pfx##_bar_get_log,        \
                                  pfx##_bar_set_log);                                    \
    object_class_property_set_description(oc, "timebase-barrier-log",                    \
        "P-003b: file for one '<epoch> <vclock_ns> <icount>' row per boundary");         \
    object_class_property_add(oc, "timebase-barrier-hold-epoch", "uint64",              \
                              pfx##_bar_get_hold, pfx##_bar_set_hold, NULL, NULL);       \
    object_class_property_set_description(oc, "timebase-barrier-hold-epoch",             \
        "P-003b: the boundary at this epoch always holds for the harness (0: none)");    \
    object_class_property_add_str(oc, "timebase-barrier-stats", pfx##_bar_get_stats,    \
                                  NULL);                                                 \
    object_class_property_set_description(oc, "timebase-barrier-stats",                  \
        "Read-only: P-003b barrier counters (JSON)");                                    \
}

#endif /* A6700_TBBARRIER_H */
