/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 CP DMA: two ARM PL080 at 0xF1058000 / 0xF1059000 (hw/misc/a6700-pl080.c).  A channel is numbered
 * 0..15 (0..7 on the first controller).  Peripherals are clients: each owns request lines, is told when a channel
 * of one of them is switched, and moves the bytes through the channel when it asks for them.
 */
#ifndef A6700_PL080_H
#define A6700_PL080_H

#define A6700_PL080_BASE    0xF1058000ULL

void a6700_pl080_create(MemoryRegion *sysmem, DeviceState *gic);

/* fn(opaque) runs after the CP has written the configuration of a channel whose request line is `line`. */
void a6700_pl080_client(unsigned line, void (*fn)(void *opaque), void *opaque);

/*
 * The channel that is enabled for request line `line`: to_mem false = memory to peripheral (flow 1, destination
 * peripheral), true = peripheral to memory (flow 2, source peripheral).  -1 when there is none.
 */
int a6700_pl080_channel(unsigned line, bool to_mem);
bool a6700_pl080_enabled(int ch);

/* Bytes the current transfer item of the channel still has to move; 0 when the channel is off. */
uint32_t a6700_pl080_left(int ch);

/*
 * The peripheral's request for len bytes (at most a6700_pl080_left): from memory into b, or from b into memory, as
 * the channel's direction says.  Returns false on a bus error, which ends the channel with its error interrupt.
 * A finished item raises the terminal count and loads the next linked-list item or switches the channel off.
 */
bool a6700_pl080_move(int ch, uint8_t *b, uint32_t len);

#endif
