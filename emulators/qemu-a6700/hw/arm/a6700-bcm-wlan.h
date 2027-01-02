/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Broadcom BCM4339 Wi-Fi as an SDIO card on the AP's MMC2 host (0xF10D8000, INTID 210).
 *
 * Why: with a network function on in the stored settings the camera loads bcmdhd.ko; without an
 * SDIO chip the insmod fails and libWlanResource asserts (reboot at boot).
 *
 * Evidence [O]: the camera's loader passes /usr/wlan/bcm/bcm4339.bin and a bcm4339 nvram file;
 * a live ILCE-6700 has the card on MMC2 (dmesg "[MMC2][SDIO]", /proc/interrupts 210 mmc2, no
 * out-of-band WLAN interrupt), firmware 6.37.39.137 and dongle RAM 0xC0000 at 0x180000.
 *
 * The card logic (CIS, backplane window, EROM, SDPCM/CDC) follows the sony-a6400 model
 * (qemu-a6400 cxd90045_bcm4339.c, part 1); the host is QEMU's SDHCI. Differences: RAM base and
 * CR4 bank sizes, F2 ready only with the ARM released, several queued frames, scan-complete
 * events. There is no radio and no network backend: scans find nothing and data frames are
 * dropped. [A] No UHS (no 1.8 V switch; the live card runs SDR50) and WL_REG_ON is not wired.
 *
 * The state is file scope and not in vmstate (one chip per machine).
 */
#ifndef A6700_BCM_WLAN_H
#define A6700_BCM_WLAN_H

#include "hw/sd/sd.h"

#define TYPE_A6700_WLAN_SDIO "a6700-wlan-sdio"

#define A6700_WL_RAM_BASE   0x180000u
#define A6700_WL_RAM_SIZE   0xC0000u
#define A6700_WL_EROM       0x1810A000u
#define A6700_WL_CR4        2          /* wrapper index of the ARM core */
#define A6700_WL_F2_MAX     0x4000

/* enumeration ROM: component (CIA, CIB), master port, slave registers, master wrapper */
#define A6700_WL_CORE(id, rev, n) \
    (0x4bf00001u | ((id) << 8)), (((uint32_t)(rev) << 24) | 0x4211u), 0x00000003u, \
    (0x18000005u + (n) * 0x1000u), (0x181000c5u + (n) * 0x1000u)

static const uint32_t a6700_wl_erom[] = {
    A6700_WL_CORE(0x800, 4, 0),     /* ChipCommon */
    A6700_WL_CORE(0x829, 0, 1),     /* SDIO device */
    A6700_WL_CORE(0x83e, 0, 2),     /* ARM CR4 */
    A6700_WL_CORE(0x812, 0, 3),     /* D11 MAC */
    0x0000000fu,
};

/* locally administered placeholder, no real unit's address */
static const uint8_t a6700_wl_mac[6] = { 0x02, 0x00, 0x67, 0x00, 0x43, 0x57 };

static struct {
    /* card level */
    uint8_t cccr[0x300];
    uint16_t rca;
    /* function 1 */
    uint8_t misc[0x20];             /* 0x10000..0x1001F */
    uint8_t *ram;
    uint32_t intstatus, hostintmask, tosbmbox, tosbmboxdata, pmu_ctl, bankidx;
    uint32_t ioctrl[4], resetctrl[4];
    /* function 2 */
    GQueue rx;                      /* GByteArray frames to the host */
    uint32_t rx_pos;
    uint8_t tx[A6700_WL_F2_MAX];
    uint32_t tx_len;
    uint8_t rx_seq, tx_credit;
    uint32_t chanspec;
    QEMUTimer *scan_timer;
    uint32_t scan_event;
    uint16_t scan_sync_id;
    /* CMD53 in progress */
    bool xfer_write, xfer_inc;
    uint8_t xfer_fn;
    uint32_t xfer_addr, xfer_left;
    /* host */
    void (*irq)(bool level);
} a6700_wl;

static void a6700_wl_update_irq(void)
{
    uint8_t pending = (a6700_wl.intstatus & a6700_wl.hostintmask) ? 0x02 : 0;

    a6700_wl.cccr[0x05] = pending;
    if (a6700_wl.irq) {
        a6700_wl.irq((a6700_wl.cccr[0x04] & 1) && (a6700_wl.cccr[0x04] & pending));
    }
}

static bool a6700_wl_arm_running(void)
{
    return !(a6700_wl.resetctrl[A6700_WL_CR4] & 1) &&
           !(a6700_wl.ioctrl[A6700_WL_CR4] & 0x20);     /* CPUHALT */
}

/* CCCR, FBRs and CIS; the backplane and the firmware state go with them */
static void a6700_wl_reset(void)
{
    uint8_t *c = a6700_wl.cccr;

    memset(c, 0, sizeof(a6700_wl.cccr));
    c[0x00] = 0x43;                 /* CCCR 3.00, SDIO 4.00 */
    c[0x01] = 0x02;
    c[0x08] = 0x37;                 /* capability: SDC SMB SRW SBS E4MI */
    c[0x0A] = 0x10;                 /* common CIS at 0x1000 */
    c[0x10] = 0x40;
    c[0x13] = 0x01;                 /* high speed supported */
    c[0x10A] = 0x10;                /* FBR1: CIS at 0x1040 */
    c[0x109] = 0x40;
    c[0x20A] = 0x10;                /* FBR2: CIS at 0x1080 */
    c[0x209] = 0x80;

    a6700_wl.rca = 0;
    memset(a6700_wl.misc, 0, sizeof(a6700_wl.misc));
    a6700_wl.misc[0x0C] = 0x18;     /* window at ChipCommon */
    a6700_wl.intstatus = a6700_wl.hostintmask = 0;
    a6700_wl.tosbmbox = a6700_wl.tosbmboxdata = 0;
    a6700_wl.pmu_ctl = a6700_wl.bankidx = 0;
    for (int i = 0; i < 4; i++) {
        a6700_wl.ioctrl[i] = 1;
        a6700_wl.resetctrl[i] = 0;
    }
    g_queue_clear_full(&a6700_wl.rx, (GDestroyNotify)g_byte_array_unref);
    a6700_wl.rx_pos = a6700_wl.tx_len = 0;
    a6700_wl.rx_seq = 0;
    a6700_wl.tx_credit = 8;
    a6700_wl.chanspec = 0;
    a6700_wl.xfer_left = 0;
    if (a6700_wl.scan_timer) {
        timer_del(a6700_wl.scan_timer);
    }
    a6700_wl_update_irq();
}

static uint8_t a6700_wl_cis(uint32_t off)
{
    static const uint8_t common[] = {
        0x20, 0x04, 0xD0, 0x02, 0x39, 0x43,     /* MANFID 02D0:4339 */
        0x22, 0x04, 0x00, 0x40, 0x00, 0x32,     /* FUNCE 0: 64 bytes, 25 MHz */
        0xFF,
    };

    if (off < 0x40) {
        return off < sizeof(common) ? common[off] : 0xFF;
    }
    if (off < 0xC0) {                           /* FUNCE of functions 1 and 2 */
        uint32_t o = (off - 0x40) % 0x40;
        uint16_t blk = off < 0x80 ? 64 : 512;

        switch (o) {
        case 0x00: return 0x22;
        case 0x01: return 0x2A;
        case 0x02: case 0x03: return 0x01;
        case 0x04: return 0x11;
        case 0x0E: return blk & 0xFF;
        case 0x0F: return blk >> 8;
        default:   return o < 0x2C ? 0 : 0xFF;
        }
    }
    return 0xFF;
}

/* backplane address of a function 1 access: the window registers plus the low 15 bits */
static uint32_t a6700_wl_window(uint32_t addr)
{
    return (ldl_le_p(&a6700_wl.misc[0x09]) & 0xFFFF8000u) | (addr & 0x7FFF);
}

static uint32_t a6700_wl_bp_read(uint32_t a)
{
    if (a >= A6700_WL_RAM_BASE && a - A6700_WL_RAM_BASE <= A6700_WL_RAM_SIZE - 4) {
        return ldl_le_p(&a6700_wl.ram[a - A6700_WL_RAM_BASE]);
    }
    if (a >= A6700_WL_EROM && a - A6700_WL_EROM < sizeof(a6700_wl_erom)) {
        return a6700_wl_erom[(a - A6700_WL_EROM) / 4];
    }
    if (a >= 0x18100000u && a < 0x18104000u) {
        unsigned i = (a >> 12) & 3;

        return (a & 0xFFF) == 0x408 ? a6700_wl.ioctrl[i] :
               (a & 0xFFF) == 0x800 ? a6700_wl.resetctrl[i] : 0;
    }
    switch (a) {
    case 0x18000000: return 0x10044339;         /* chip id: AI, rev 4, 4339 */
    case 0x18000004: return 0x40040000;         /* capability: PMU */
    case 0x180000FC: return A6700_WL_EROM;
    case 0x180001E0: return 0x00030000;         /* ALP + HT available */
    case 0x18000600: return a6700_wl.pmu_ctl;
    case 0x18000604: return 0x12;               /* PMU revision */
    case 0x18000608: return 0x3;
    case 0x18001000: return 0x00010000;
    case 0x18001020: return a6700_wl.intstatus;
    case 0x18001024: return a6700_wl.hostintmask;
    case 0x18001040: return a6700_wl.tosbmbox;
    case 0x18001048: return a6700_wl.tosbmboxdata;
    case 0x18002004: return 0x11;               /* one A and one B TCM bank */
    case 0x18002040: return a6700_wl.bankidx;
    case 0x18002044: return a6700_wl.bankidx ? 31 : 63;    /* 256 + 512 KiB */
    case 0x180021E0: return 0x00030000;
    default:         return 0;
    }
}

static void a6700_wl_bp_write(uint32_t a, uint32_t v)
{
    if (a >= A6700_WL_RAM_BASE && a - A6700_WL_RAM_BASE <= A6700_WL_RAM_SIZE - 4) {
        stl_le_p(&a6700_wl.ram[a - A6700_WL_RAM_BASE], v);
    } else if (a >= 0x18100000u && a < 0x18104000u) {
        unsigned i = (a >> 12) & 3;

        if ((a & 0xFFF) == 0x408) {
            a6700_wl.ioctrl[i] = v;
        } else if ((a & 0xFFF) == 0x800) {
            a6700_wl.resetctrl[i] = v & 1;
        }
    } else if (a == 0x18000600) {
        a6700_wl.pmu_ctl = v;
    } else if (a == 0x18001020) {
        a6700_wl.intstatus &= ~v;
        a6700_wl_update_irq();
    } else if (a == 0x18001024) {
        a6700_wl.hostintmask = v;
        a6700_wl_update_irq();
    } else if (a == 0x18001040) {
        a6700_wl.tosbmbox = v;
    } else if (a == 0x18001048) {
        a6700_wl.tosbmboxdata = v;
    } else if (a == 0x18002040) {
        a6700_wl.bankidx = v;
    }
}

/* SDPCM frame to the host: channel 0 control, 1 event */
static void a6700_wl_queue(uint8_t chan, const uint8_t *body, uint32_t len)
{
    GByteArray *f = g_byte_array_sized_new(12 + len);
    uint8_t head[12] = { 0 };

    stw_le_p(&head[0], 12 + len);
    stw_le_p(&head[2], ~(12 + len));
    head[4] = a6700_wl.rx_seq++;
    head[5] = chan;
    head[7] = 12;                   /* data offset */
    head[9] = a6700_wl.tx_credit;
    g_byte_array_append(f, head, sizeof(head));
    g_byte_array_append(f, body, len);
    g_queue_push_tail(&a6700_wl.rx, f);
    a6700_wl.intstatus |= 0x40;     /* I_HMB_FRAME_IND */
    a6700_wl_update_irq();
}

/* The end of a scan that found nothing (E_SCAN_COMPLETE or an empty E_ESCAN_RESULT). */
static void a6700_wl_scan_done(void *opaque)
{
    uint8_t b[4 + 14 + 10 + 48 + 12] = { 0 };
    uint32_t datalen = a6700_wl.scan_event == 69 ? 12 : 0;
    uint8_t *eth = b + 4, *bcm = eth + 14, *msg = bcm + 10, *data = msg + 48;

    b[0] = 0x20;                    /* BCDC version 2 */
    memcpy(eth, a6700_wl_mac, 6);
    memcpy(eth + 6, a6700_wl_mac, 6);
    stw_be_p(eth + 12, 0x886C);
    stw_be_p(bcm, 0x8001);
    stw_be_p(bcm + 2, 6 + 48 + datalen);
    memcpy(bcm + 5, "\x00\x10\x18", 3);
    stw_be_p(bcm + 8, 1);
    stw_be_p(msg, 2);
    stl_be_p(msg + 4, a6700_wl.scan_event);
    stl_be_p(msg + 20, datalen);
    memcpy(msg + 24, a6700_wl_mac, 6);
    memcpy(msg + 30, "wl0", 4);
    if (datalen) {                  /* wl_escan_result_t with bss_count 0 */
        stl_le_p(data, 12);
        stl_le_p(data + 4, 109);
        stw_le_p(data + 8, a6700_wl.scan_sync_id);
    }
    a6700_wl_queue(1, b, 4 + 14 + 10 + 48 + datalen);
}

static void a6700_wl_scan(uint32_t event, uint16_t sync_id)
{
    a6700_wl.scan_event = event;
    a6700_wl.scan_sync_id = sync_id;
    timer_mod(a6700_wl.scan_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200 * SCALE_MS);
}

/*
 * CDC ioctl: requests succeed, and only what the driver needs back is filled in.  One exception:
 * [A] "bus:rxglom" is refused (the live chip takes it), so the host keeps the plain SDPCM header
 * instead of the longer glom one, which this model does not parse.
 */
static void a6700_wl_ioctl(const uint8_t *cdc, uint32_t n)
{
    static const char ver[] = "wl0: QEMU BCM4339 model version 6.37.39.137\n";
    static const char cap[] = "sta ap p2p mchan ";     /* features in the image's name */
    static const uint8_t chans[] = { 1, 6, 11, 36, 40, 44, 48 };
    uint8_t r[16 + 1024] = { 0 };
    uint32_t cmd = ldl_le_p(cdc), len = lduw_le_p(cdc + 4);
    uint32_t flags = ldl_le_p(cdc + 8), in = n - 16;
    const uint8_t *p = cdc + 16;
    uint8_t *out = r + 16;
    uint32_t olen = MIN(len, sizeof(r) - 16);
    int status = 0;

#define A6700_WL_VAR(s) (in >= sizeof(s) && !memcmp(p, s, sizeof(s)))
    switch (cmd) {
    case 0:                         /* WLC_GET_MAGIC */
        if (olen >= 4) {
            stl_le_p(out, 0x14e46c77);
        }
        break;
    case 1:                         /* WLC_GET_VERSION */
        if (olen >= 4) {
            stl_le_p(out, 2);
        }
        break;
    case 23:                        /* WLC_GET_BSSID: not associated */
        status = -17;
        break;
    case 50:                        /* WLC_SCAN */
        a6700_wl_scan(26, 0);
        break;
    case 140:                       /* WLC_GET_BANDLIST: a (1) and b (2) */
        if (olen >= 12) {
            stl_le_p(out, 2);
            stl_le_p(out + 4, 1);
            stl_le_p(out + 8, 2);
        }
        break;
    case 262:                       /* WLC_GET_VAR */
        if (A6700_WL_VAR("cur_etheraddr") && olen >= 6) {
            memcpy(out, a6700_wl_mac, 6);
        } else if (A6700_WL_VAR("cap") && olen >= sizeof(cap)) {
            memcpy(out, cap, sizeof(cap));
        } else if (A6700_WL_VAR("ver") && olen >= sizeof(ver)) {
            memcpy(out, ver, sizeof(ver));
        } else if (A6700_WL_VAR("chanspec") && olen >= 4) {
            stl_le_p(out, a6700_wl.chanspec);
        } else if (A6700_WL_VAR("chanspecs") && olen >= 4 + 4 * sizeof(chans)) {
            stl_le_p(out, sizeof(chans));
            for (int i = 0; i < sizeof(chans); i++) {
                /* 20 MHz chanspec; band bits for 5 GHz */
                stl_le_p(out + 4 + 4 * i,
                         0x1000 | (chans[i] > 14 ? 0xC000 : 0) | chans[i]);
            }
        }
        break;
    case 263:                       /* WLC_SET_VAR */
        if (A6700_WL_VAR("bus:rxglom")) {
            status = -23;                               /* BCME_UNSUPPORTED */
        } else if (A6700_WL_VAR("chanspec") && in >= sizeof("chanspec") + 4) {
            a6700_wl.chanspec = ldl_le_p(p + sizeof("chanspec"));
        } else if (A6700_WL_VAR("escan") && in >= sizeof("escan") + 8) {
            a6700_wl_scan(69, lduw_le_p(p + sizeof("escan") + 6));
        }
        break;
    default:
        break;
    }
#undef A6700_WL_VAR

    stl_le_p(r, cmd);
    stl_le_p(r + 4, olen);
    stl_le_p(r + 8, (flags & ~1u) | (status ? 1 : 0));
    stl_le_p(r + 12, status);
    a6700_wl_queue(0, r, 16 + olen);
}

/* A whole function 2 write from the host; data frames (channel 2) have nowhere to go. */
static void a6700_wl_f2_frame(const uint8_t *b, uint32_t len)
{
    uint32_t flen, off;

    if (len < 12) {
        return;
    }
    flen = lduw_le_p(b);
    off = b[7];
    if ((flen ^ lduw_le_p(b + 2)) != 0xFFFF || flen > len || off < 12 || off > flen) {
        return;
    }
    a6700_wl.tx_credit = b[4] + 8;
    if ((b[5] & 0x0F) == 0 && flen - off >= 16) {
        a6700_wl_ioctl(b + off, flen - off);
    }
}

static uint8_t a6700_wl_read8(unsigned fn, uint32_t addr)
{
    if (fn == 0) {
        if (addr >= 0x1000 && addr < 0x1100) {
            return a6700_wl_cis(addr - 0x1000);
        }
        if (addr == 0x03) {         /* IORx: F2 needs the firmware's CPU */
            return a6700_wl.cccr[0x02] & (a6700_wl_arm_running() ? 0x06 : 0x02);
        }
        return addr < sizeof(a6700_wl.cccr) ? a6700_wl.cccr[addr] : 0;
    }
    if (fn == 1) {
        if (addr >= 0x10000) {
            if (addr >= 0x10020) {
                return 0;
            }
            if (addr == 0x1000E) {  /* clock CSR: ALP and HT available */
                return (a6700_wl.misc[0x0E] & 0x3F) | 0xC0;
            }
            if (addr == 0x1001F) {  /* sleep CSR: KSO brings the device on */
                return a6700_wl.misc[0x1F] | ((a6700_wl.misc[0x1F] & 1) << 1);
            }
            return a6700_wl.misc[addr - 0x10000];
        }
        uint32_t a = a6700_wl_window(addr);

        return a6700_wl_bp_read(a & ~3u) >> ((a & 3) * 8);
    }
    return 0;
}

static void a6700_wl_write8(unsigned fn, uint32_t addr, uint8_t v)
{
    if (fn == 0) {
        if (addr == 0x06 && (v & 0x08)) {   /* RES */
            a6700_wl_reset();
        } else if (addr < sizeof(a6700_wl.cccr)) {
            if (addr == 0x13) {
                v = (v & 0x02) | 0x01;
            }
            a6700_wl.cccr[addr] = v;
            if (addr == 0x04) {
                a6700_wl_update_irq();
            }
        }
    } else if (fn == 1) {
        if (addr >= 0x10000) {
            if (addr < 0x10020) {
                a6700_wl.misc[addr - 0x10000] = v;
            }
        } else {                            /* unaligned tail of a RAM download */
            uint32_t a = a6700_wl_window(addr) - A6700_WL_RAM_BASE;

            if (a < A6700_WL_RAM_SIZE) {
                a6700_wl.ram[a] = v;
            }
        }
    }
}

/* one CMD53 chunk; backplane accesses are 32-bit, as the driver aligns them */
static void a6700_wl_data(uint8_t *buf, uint32_t len)
{
    unsigned fn = a6700_wl.xfer_fn;
    uint32_t addr = a6700_wl.xfer_addr;

    if (fn == 1 && addr < 0x10000 && a6700_wl.xfer_inc && !((addr | len) & 3)) {
        uint32_t a = a6700_wl_window(addr);

        for (uint32_t i = 0; i < len; i += 4) {
            if (a6700_wl.xfer_write) {
                a6700_wl_bp_write(a + i, ldl_le_p(buf + i));
            } else {
                stl_le_p(buf + i, a6700_wl_bp_read(a + i));
            }
        }
    } else {
        for (uint32_t i = 0; i < len; i++) {
            uint32_t a = addr + (a6700_wl.xfer_inc ? i : 0);

            if (a6700_wl.xfer_write) {
                a6700_wl_write8(fn, a, buf[i]);
            } else {
                buf[i] = a6700_wl_read8(fn, a);
            }
        }
    }
    if (a6700_wl.xfer_inc) {
        a6700_wl.xfer_addr += len;
    }
}

static size_t a6700_wl_read_data(SDState *sd, void *buf, size_t length)
{
    uint32_t n = MIN(length, a6700_wl.xfer_left);

    memset(buf, 0, length);
    if (!n || a6700_wl.xfer_write) {
        return length;
    }
    if (a6700_wl.xfer_fn == 2) {
        GByteArray *f = g_queue_peek_head(&a6700_wl.rx);

        if (f) {
            uint32_t have = MIN(n, f->len - a6700_wl.rx_pos);

            memcpy(buf, f->data + a6700_wl.rx_pos, have);
            a6700_wl.rx_pos += have;
        }
    } else {
        a6700_wl_data(buf, n);
    }
    a6700_wl.xfer_left -= n;
    /* a frame is gone once a read reached its end; block padding never spills into the next */
    if (!a6700_wl.xfer_left && a6700_wl.xfer_fn == 2) {
        GByteArray *f = g_queue_peek_head(&a6700_wl.rx);

        if (f && a6700_wl.rx_pos >= f->len) {
            g_byte_array_unref(g_queue_pop_head(&a6700_wl.rx));
            a6700_wl.rx_pos = 0;
        }
    }
    return length;
}

static size_t a6700_wl_write_data(SDState *sd, const void *buf, size_t length)
{
    uint32_t n = MIN(length, a6700_wl.xfer_left);

    if (!n || !a6700_wl.xfer_write) {
        return length;
    }
    a6700_wl.xfer_left -= n;
    if (a6700_wl.xfer_fn == 2) {
        uint32_t k = MIN(n, A6700_WL_F2_MAX - a6700_wl.tx_len);

        memcpy(a6700_wl.tx + a6700_wl.tx_len, buf, k);
        a6700_wl.tx_len += k;
        if (!a6700_wl.xfer_left) {
            a6700_wl_f2_frame(a6700_wl.tx, a6700_wl.tx_len);
            a6700_wl.tx_len = 0;
        }
    } else {
        a6700_wl_data((uint8_t *)buf, n);
    }
    return length;
}

static size_t a6700_wl_do_command(SDState *sd, SDRequest *req, uint8_t *resp,
                                  size_t respsz)
{
    uint32_t arg = req->arg, r;

    switch (req->cmd) {
    case 3:                         /* SEND_RELATIVE_ADDR */
        a6700_wl.rca = 1;
        r = (uint32_t)a6700_wl.rca << 16;
        break;
    case 5:                         /* IO_SEND_OP_COND: ready, two functions, OCR */
        r = 0xA0FFFF00;
        break;
    case 7:                         /* SELECT_CARD */
        if ((arg >> 16) != a6700_wl.rca) {
            return 0;
        }
        r = 0x00001E00;
        break;
    case 52: {
        unsigned fn = (arg >> 28) & 7;
        uint32_t addr = (arg >> 9) & 0x1FFFF;
        uint8_t v = arg;

        if (arg >> 31) {
            a6700_wl_write8(fn, addr, v);
            if (arg & (1u << 27)) {                 /* read after write */
                v = a6700_wl_read8(fn, addr);
            }
        } else {
            v = a6700_wl_read8(fn, addr);
        }
        r = 0x1000 | v;
        break;
    }
    case 53: {
        unsigned fn = (arg >> 28) & 7;
        uint32_t count = arg & 0x1FF, unit = 1;

        if (arg & (1u << 27)) {                     /* block mode */
            unit = fn < 3 ? lduw_le_p(&a6700_wl.cccr[fn * 0x100 + 0x10]) : 0;
        } else if (!count) {
            count = 512;
        }
        a6700_wl.xfer_fn = fn;
        a6700_wl.xfer_write = arg >> 31;
        a6700_wl.xfer_inc = (arg >> 26) & 1;
        a6700_wl.xfer_addr = (arg >> 9) & 0x1FFFF;
        a6700_wl.xfer_left = count * unit;
        a6700_wl.tx_len = 0;
        r = 0x2000;
        break;
    }
    default:                        /* no memory part: CMD8, ACMD41 and CMD11 time out */
        return 0;
    }
    stl_be_p(resp, r);
    return 4;
}

static bool a6700_wl_true(SDState *sd)
{
    return true;
}

static bool a6700_wl_false(SDState *sd)
{
    return false;
}

static uint8_t a6700_wl_dat_lines(SDState *sd)
{
    return 0xF;
}

static void a6700_wl_realize(DeviceState *dev, Error **errp)
{
    a6700_wl.ram = g_malloc0(A6700_WL_RAM_SIZE);
    g_queue_init(&a6700_wl.rx);
    a6700_wl.scan_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_wl_scan_done, NULL);
}

static void a6700_wl_dev_reset(DeviceState *dev)
{
    a6700_wl_reset();
}

static void a6700_wl_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    SDCardClass *sc = SD_CARD_CLASS(oc);

    dc->realize = a6700_wl_realize;
    device_class_set_legacy_reset(dc, a6700_wl_dev_reset);
    dc->vmsd = NULL;
    dc->user_creatable = false;
    sc->do_command = a6700_wl_do_command;
    sc->read_data = a6700_wl_read_data;
    sc->write_data = a6700_wl_write_data;
    sc->data_ready = a6700_wl_true;
    sc->receive_ready = a6700_wl_true;
    sc->get_inserted = a6700_wl_true;
    sc->get_readonly = a6700_wl_false;
    sc->get_dat_lines = a6700_wl_dat_lines;
    sc->get_cmd_line = a6700_wl_true;
}

static const TypeInfo a6700_wl_type = {
    .name          = TYPE_A6700_WLAN_SDIO,
    .parent        = TYPE_SD_CARD,
    .class_init    = a6700_wl_class_init,
};

static void a6700_wl_register(void)
{
    type_register_static(&a6700_wl_type);
}
type_init(a6700_wl_register)

#endif /* A6700_BCM_WLAN_H */
