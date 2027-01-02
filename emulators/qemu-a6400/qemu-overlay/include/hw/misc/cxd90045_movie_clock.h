/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Periodic virtual deadlines for the opt-in ILCE-6400 movie model. */
#ifndef HW_MISC_CXD90045_MOVIE_CLOCK_H
#define HW_MISC_CXD90045_MOVIE_CLOCK_H

#include <stdint.h>

/*
 * A late callback must not shift every subsequent period. Keep the
 * previous deadline only while the next event is still in the future
 * and there is room to lower an outstanding pulse. After a missed
 * period, start one fresh period without synthesizing catch-up events.
 * A zero deadline selects the original relative schedule.
 */
static inline int64_t cxd90045_movie_deadline(int64_t now, int64_t due,
                                             int64_t period, int64_t pulse)
{
    if (due > 0 && due <= now && now - due < period - pulse) {
        return due + period;
    }
    return now + period;
}

#endif
