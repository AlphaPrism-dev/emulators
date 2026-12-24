/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Broadcom BCM4339 Bluetooth H4 HCI controller on AP PL011 uart3 (0xF1003000).
 *
 * Why: the camera starts "bsa_server -d <ttyBT> -p /usr/bin/bt_firm.hcd" (startBTCore.sh; the .hcd
 * names a BCM4339). Without a controller its services never answer: libObj's GPS thread stays in a
 * synchronous message to the Bluetooth service from boot on, and the power-off sequence then waits
 * for that thread forever (im.elf inact -> gps_sus), so the supply is never cut.
 *
 * The HCI replies are those of the sony-a6400 model (qemu-a6400 cxd90045_bcm4339.c, part 2):
 * standard commands plus the Broadcom firmware-download vendor commands. No radio and no peers.
 * The UART index is inferred from the a6400 (/dev/ttyBT = uart3) and the script's ttyAMA3.
 *
 * Opt-in (bt-hci=on): the same chip's Wi-Fi half (SDIO) is not modelled. With Bluetooth answering,
 * a camera whose stored settings have a network function on loads the WLAN driver and asserts.
 */
#ifndef A6700_BCM_BT_H
#define A6700_BCM_BT_H

#include "qemu/fifo8.h"

#define TYPE_CHARDEV_A6700_BT "chardev-a6700-bt"
OBJECT_DECLARE_SIMPLE_TYPE(A6700BtChardev, CHARDEV_A6700_BT)

#define A6700_BT_RX_FIFO 4096

struct A6700BtChardev {
    Chardev parent;
    uint8_t cmd_buf[516];
    unsigned cmd_pos;
    unsigned cmd_need;
    Fifo8 rx_fifo;
    QEMUTimer *rx_timer;
    uint8_t bd_addr[6];
    char local_name[248];
};

static void a6700_bt_drain(void *opaque)
{
    A6700BtChardev *bt = opaque;
    Chardev *chr = CHARDEV(bt);

    while (!fifo8_is_empty(&bt->rx_fifo)) {
        int can = qemu_chr_be_can_write(chr);
        uint32_t n = 0;
        const uint8_t *ptr;

        if (can <= 0) {
            timer_mod(bt->rx_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_US);
            return;
        }
        ptr = fifo8_pop_bufptr(&bt->rx_fifo,
                               MIN((uint32_t)can, fifo8_num_used(&bt->rx_fifo)), &n);
        qemu_chr_be_write(chr, ptr, n);
    }
}

static void a6700_bt_event(A6700BtChardev *bt, uint8_t code,
                           const uint8_t *params, uint8_t plen)
{
    uint8_t head[3] = { 0x04, code, plen };

    if (fifo8_num_free(&bt->rx_fifo) < sizeof(head) + plen) {
        return;
    }
    fifo8_push_all(&bt->rx_fifo, head, sizeof(head));
    fifo8_push_all(&bt->rx_fifo, params, plen);
    timer_mod(bt->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10 * SCALE_US);
}

/* Command Complete, status 0, with len bytes of return parameters. */
static void a6700_bt_complete(A6700BtChardev *bt, uint16_t opcode,
                              const uint8_t *ret, uint8_t len)
{
    uint8_t p[255] = { 1, opcode & 0xFF, opcode >> 8, 0 };

    if (len) {
        memcpy(&p[4], ret, len);
    }
    a6700_bt_event(bt, 0x0E, p, 4 + len);
}

static void a6700_bt_command(A6700BtChardev *bt, uint16_t opcode,
                             const uint8_t *param, uint8_t plen)
{
    uint8_t r[248] = { 0 };
    uint8_t len = 0;

    switch (opcode) {
    case 0x1001: /* Read Local Version: BT 4.1, Broadcom, BCM4339 */
        r[0] = 0x07;
        stw_le_p(&r[1], 0x210B);
        r[3] = 0x07;
        stw_le_p(&r[4], 0x000F);
        stw_le_p(&r[6], 0x4103);
        len = 8;
        break;
    case 0x1002: /* Read Local Supported Commands */
        memset(r, 0xFF, 28);
        len = 64;
        break;
    case 0x1003: /* Read Local Supported Features (BR/EDR + LE) */
        memcpy(r, "\xff\xfe\x8f\xfe\xd8\x3d\x5b\x87", 8);
        len = 8;
        break;
    case 0x1004: /* Read Local Extended Features */
        r[0] = plen >= 1 ? param[0] : 0;
        r[1] = 1;
        r[2] = 0x02;
        len = 10;
        break;
    case 0x1005: /* Read Buffer Size */
        stw_le_p(&r[0], 1021);
        r[2] = 64;
        stw_le_p(&r[3], 8);
        stw_le_p(&r[5], 1);
        len = 7;
        break;
    case 0x1009: /* Read BD_ADDR */
        memcpy(r, bt->bd_addr, 6);
        len = 6;
        break;
    case 0x0C13: /* Write Local Name */
        memset(bt->local_name, 0, sizeof(bt->local_name));
        memcpy(bt->local_name, param, MIN((size_t)plen, sizeof(bt->local_name) - 1));
        break;
    case 0x0C14: /* Read Local Name */
        memcpy(r, bt->local_name, 248);
        len = 248;
        break;
    case 0x2002: /* LE Read Buffer Size */
        stw_le_p(&r[0], 251);
        r[2] = 8;
        len = 3;
        break;
    case 0x2003: /* LE Read Local Supported Features */
        r[0] = 0x1F;
        len = 8;
        break;
    case 0x2007: /* LE Read Advertising Channel Tx Power */
        r[0] = 0x04;
        len = 1;
        break;
    case 0x200F: /* LE Read Filter Accept List Size */
        r[0] = 16;
        len = 1;
        break;
    case 0x201C: /* LE Read Supported States */
        memset(r, 0xFF, 5);
        r[5] = 0x03;
        len = 8;
        break;
    case 0xFC01: /* Broadcom Write BD_ADDR */
        if (plen >= 6) {
            memcpy(bt->bd_addr, param, 6);
        }
        break;
    case 0xFC4D: /* Broadcom Read RAM */
        len = plen >= 5 ? MIN(param[4], sizeof(r)) : 4;
        break;
    case 0xFC79: /* Broadcom Read Verbose Config Version */
        r[0] = 0x01;
        r[1] = 0x04;
        stw_le_p(&r[2], 0x4103);
        len = 6;
        break;
    default:     /* reset, masks, scan/advertising, baud rate, minidriver, Write/Launch RAM */
        break;
    }
    a6700_bt_complete(bt, opcode, r, len);
}

static int a6700_bt_write(Chardev *chr, const uint8_t *buf, int len)
{
    A6700BtChardev *bt = CHARDEV_A6700_BT(chr);

    for (int i = 0; i < len; i++) {
        if (bt->cmd_pos == 0) {
            /* H4 indicator: 1 = command, 2 = ACL data; anything else is skipped */
            if (buf[i] == 0x01 || buf[i] == 0x02) {
                bt->cmd_buf[bt->cmd_pos++] = buf[i];
                bt->cmd_need = buf[i] == 0x01 ? 4 : 5;
            }
            continue;
        }
        if (bt->cmd_pos < sizeof(bt->cmd_buf)) {
            bt->cmd_buf[bt->cmd_pos++] = buf[i];
        }
        if (bt->cmd_buf[0] == 0x01 && bt->cmd_pos == 4) {
            bt->cmd_need = 4u + bt->cmd_buf[3];
        } else if (bt->cmd_buf[0] == 0x02 && bt->cmd_pos == 5) {
            bt->cmd_need = MIN(sizeof(bt->cmd_buf), 5u + lduw_le_p(&bt->cmd_buf[3]));
        }
        if (bt->cmd_pos >= bt->cmd_need) {
            if (bt->cmd_buf[0] == 0x01) {
                a6700_bt_command(bt, lduw_le_p(&bt->cmd_buf[1]), &bt->cmd_buf[4],
                                 bt->cmd_buf[3]);
            } else {
                /* Number Of Completed Packets for the ACL handle */
                uint16_t h = lduw_le_p(&bt->cmd_buf[1]) & 0x0FFF;
                uint8_t ncp[5] = { 1, h & 0xFF, h >> 8, 1, 0 };

                a6700_bt_event(bt, 0x13, ncp, sizeof(ncp));
            }
            bt->cmd_pos = 0;
        }
    }
    return len;
}

static bool a6700_bt_open(Chardev *chr, ChardevBackend *backend, Error **errp)
{
    A6700BtChardev *bt = CHARDEV_A6700_BT(chr);
    /* locally administered placeholder, no real unit's address */
    static const uint8_t bd[6] = { 0x02, 0x00, 0x67, 0x00, 0x43, 0x54 };

    fifo8_create(&bt->rx_fifo, A6700_BT_RX_FIFO);
    bt->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_bt_drain, bt);
    memcpy(bt->bd_addr, bd, sizeof(bd));
    pstrcpy(bt->local_name, sizeof(bt->local_name), "ILCE-6700");
    qemu_chr_be_event(chr, CHR_EVENT_OPENED);
    return true;
}

static void a6700_bt_class_init(ObjectClass *oc, const void *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

    cc->internal = true;
    cc->chr_open = a6700_bt_open;
    cc->chr_write = a6700_bt_write;
}

static const TypeInfo a6700_bt_type = {
    .name          = TYPE_CHARDEV_A6700_BT,
    .parent        = TYPE_CHARDEV,
    .instance_size = sizeof(A6700BtChardev),
    .class_init    = a6700_bt_class_init,
};

static void a6700_bt_register(void)
{
    type_register_static(&a6700_bt_type);
}
type_init(a6700_bt_register)

static Chardev *a6700_bt_chardev(void)
{
    return qemu_chardev_new("a6700-bt", TYPE_CHARDEV_A6700_BT, NULL, NULL, &error_fatal);
}

#endif /* A6700_BCM_BT_H */
