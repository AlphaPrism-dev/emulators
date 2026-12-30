/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_DISPLAY_CXD90014_MOVIE_H
#define HW_DISPLAY_CXD90014_MOVIE_H

/* External codec experiment. No interaction with the guest's codec IRQs. */
bool cxd90014_movie_key(DeviceState *dev, char key);

#endif
