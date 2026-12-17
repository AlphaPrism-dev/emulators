/*
 * Sony ILCE-7M4 (A7 IV, CXD90057 / BIONZ XR) CP machine and board peripherals.
 *
 * Included at the end of hw/arm/sony-a6700-cp.c (via patches/a6700-a7m4-hooks.patch)
 * so that ../qemu-a6700/ stays untouched while all A7 IV CP-side logic lives in
 * this file:
 *   - sony-a7m4-cp machine subtype (parent sony-a6700-cp)
 *   - CXD90057 live CP MMU windows (cp-live-windows, cp-memcfg4-device; emulators#9)
 *   - Generic DMAC cp-link copier (cp-link-generic) for A7 IV ring geometry
 *   - CP GPIO keys (cp-keys, Backup map B) + Front sub-MCU SIO5 peer
 *   - CP pbl_tpu front dial / control wheel (jog ch 4/5)
 *   - CP pbl_adc collar & mode dial (adc, one-shot mode)
 *   - FocalTech-compatible I2C touch panel at 0x20 on i2c0 (INTID 0x134) + VGA stand-in
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* ---- CP GPIO keys, TPU, ADC, and FocalTech I2C touch state ---- */
#define A7M4_CP_KEYS_RESET_HIGH "7.18,7.20,11.20,17.6,17.7,17.9,17.10,17.11,17.12,17.13,17.14,17.18"
static bool a7m4_cp_machine;
static bool a7m4_cp_live_windows;
static bool a7m4_cp_memcfg4_device;
static bool a7m4_cp_keys;

static bool a7m4_cp_memcfg4_device_enabled(void)
{
    return a7m4_cp_machine && a7m4_cp_memcfg4_device;
}

static void a7m4_cp_add_logonly_window(const char *name, hwaddr base, hwaddr size)
{
    DeviceState *dev = qdev_new(TYPE_UNIMPLEMENTED_DEVICE);

    qdev_prop_set_string(dev, "name", name);
    qdev_prop_set_uint64(dev, "size", size);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, base, -100);
}

static void a7m4_cp_init_windows(MemoryRegion *sysmem)
{
    if (!a7m4_cp_machine) {
        return;
    }
    if (a7m4_cp_memcfg4_device) {
        /* CP-03: 0xD4000000..0xDFFFFFFF is Device (XN) per live CP MMU, not RAM. */
        a7m4_cp_add_logonly_window("cp.memcfg4-dev", 0xD4000000ULL, 0x0C000000ULL);
    }
    if (a7m4_cp_live_windows) {
        /*
         * CP-02: live CP MMU windows at 0xC0000000..0xC7FFFFFF (128 MiB WB RAM),
         * 0xC8000000..0xCFFFFFFF (128 MiB Device), and 0xD0000000..0xD3FFFFFF
         * (64 MiB RO Device fail-closed trap).
         */
        MemoryRegion *wb = g_new0(MemoryRegion, 1);

        memory_region_init_ram(wb, NULL, "cp.win-c000-wb", 0x08000000ULL,
                               &error_fatal);
        memory_region_add_subregion(sysmem, 0xC0000000ULL, wb);
        a7m4_cp_add_logonly_window("cp.win-c800-dev", 0xC8000000ULL, 0x08000000ULL);
        a7m4_cp_add_logonly_window("cp.win-d000-ro", 0xD0000000ULL, 0x04000000ULL);
    }
}

static bool sony_a7m4_cp_get_live_windows(Object *obj, Error **errp)
{
    return a7m4_cp_live_windows;
}

static void sony_a7m4_cp_set_live_windows(Object *obj, bool value, Error **errp)
{
    a7m4_cp_live_windows = value;
}

static bool sony_a7m4_cp_get_memcfg4_device(Object *obj, Error **errp)
{
    return a7m4_cp_memcfg4_device;
}

static void sony_a7m4_cp_set_memcfg4_device(Object *obj, bool value, Error **errp)
{
    a7m4_cp_memcfg4_device = value;
}
static DeviceState *a7m4_cp_keys_gpio;
static CpRegs *a7m4_cp_tpu;
static GICState *a7m4_cp_keys_gic;
static qemu_irq a7m4_cp_touch_irq;
static uint16_t a7m4_cp_adc_val[2][12];
static bool a7m4_cp_adc_inited;

static bool a7m4_cp_adc_oneshot(void)
{
    return a7m4_cp_machine;
}

static uint64_t a7m4_cp_sio_clk_hz(void)
{
    /* A7 IV cpapp (0xAD8AB0) uses a 48 MHz SIO source clock (vs a6700 47 MHz). */
    return a7m4_cp_machine ? 48000000ULL : CP_SIO_CLK_HZ;
}

static uint16_t a7m4_cp_adc_level_get(unsigned u, unsigned p)
{
    if (!a7m4_cp_adc_inited) {
        return CP_ADC_RELEASED;
    }
    return (u < 2 && p < 12) ? a7m4_cp_adc_val[u][p] : CP_ADC_RELEASED;
}

/*
 * FocalTech-style touch controller at 0x20 on CP i2c0 (0xF1012000, INTID 0x1AD).
 * INT = INTID 0x134 (edge). 13-byte burst from reg 0x02 TD_STATUS; 0x91 heartbeat;
 * raw controller units 0..719 x 0..479.
 */
#define TYPE_A7M4_TOUCH "a7m4-touch"
OBJECT_DECLARE_SIMPLE_TYPE(A7m4Touch, A7M4_TOUCH)
struct A7m4Touch {
    I2CSlave parent_obj;
    uint8_t regs[256];
    uint8_t ptr;
    bool first;
    unsigned reads, writes;
    bool down_unread;
    bool burst;
    bool release_pending;
    unsigned rx, ry;
    bool down;
    QEMUTimer *rep;
};
static A7m4Touch *a7m4_cp_touch;

static void a7m4_touch_set_point(A7m4Touch *t, unsigned x, unsigned y, bool down);

static int a7m4_touch_event(I2CSlave *i2c, enum i2c_event ev)
{
    A7m4Touch *t = A7M4_TOUCH(i2c);

    if (ev == I2C_START_SEND) {
        t->first = true;
    } else if (ev == I2C_FINISH && t->burst) {
        t->burst = false;
        t->down_unread = false;
        if (t->release_pending) {
            t->release_pending = false;
            a7m4_touch_set_point(t, t->rx, t->ry, false);
            if (a7m4_cp_touch_irq) {
                qemu_irq_pulse(a7m4_cp_touch_irq);
            }
        }
    }
    return 0;
}

static int a7m4_touch_send(I2CSlave *i2c, uint8_t data)
{
    A7m4Touch *t = A7M4_TOUCH(i2c);

    if (t->writes++ < 64) {
        error_printf("a7m4-touch@%02x: write 0x%02x%s\n", i2c->address, data,
                     t->first ? " (reg)" : "");
    }
    if (t->first) {
        t->ptr = data;
        t->first = false;
    } else {
        t->regs[t->ptr++] = data;
    }
    return 0;
}

static uint8_t a7m4_touch_recv(I2CSlave *i2c)
{
    A7m4Touch *t = A7M4_TOUCH(i2c);
    uint8_t v;

    if (t->ptr == 0x91) {
        t->regs[0x91]++;
    }
    if (t->ptr == 0x02) {
        t->burst = true;
    }
    v = t->regs[t->ptr++];
    if (t->reads++ < 64) {
        error_printf("a7m4-touch@%02x: read reg 0x%02x -> 0x%02x\n", i2c->address,
                     (uint8_t)(t->ptr - 1), v);
    }
    return v;
}

static void a7m4_touch_set_point(A7m4Touch *t, unsigned x, unsigned y, bool down)
{
    t->regs[0x02] = down ? 1 : 0;
    t->regs[0x03] = (down ? 0 : 1) << 6 | ((x >> 8) & 0x0F);
    t->regs[0x04] = x & 0xFF;
    t->regs[0x05] = (y >> 8) & 0x0F;
    t->regs[0x06] = y & 0xFF;
    t->regs[0x07] = down ? 0x20 : 0;
    t->regs[0x08] = down ? 0x10 : 0;
}

#define A7M4_TOUCH_REPORT_NS (16 * SCALE_MS)

static void a7m4_touch_report(void *opaque)
{
    A7m4Touch *t = opaque;

    if (!t->down) {
        return;
    }
    if (!t->down_unread) {
        t->regs[0x03] = (2 << 6) | (t->regs[0x03] & 0x0F);
    }
    if (a7m4_cp_touch_irq) {
        qemu_irq_pulse(a7m4_cp_touch_irq);
    }
    timer_mod(t->rep, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A7M4_TOUCH_REPORT_NS);
}

static void a7m4_touch_realize(DeviceState *dev, Error **errp)
{
    A7m4Touch *t = A7M4_TOUCH(dev);

    t->rep = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7m4_touch_report, t);
    memset(t->regs, 0, sizeof(t->regs));
    t->regs[0x03] = 0xC0;
    t->regs[0x09] = 0xC0;
    t->regs[0xA6] = 0x01;
}

static void a7m4_touch_class_init(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *k = I2C_SLAVE_CLASS(oc);

    DEVICE_CLASS(oc)->realize = a7m4_touch_realize;
    k->event = a7m4_touch_event;
    k->send = a7m4_touch_send;
    k->recv = a7m4_touch_recv;
}

static const TypeInfo a7m4_touch_info = {
    .name = TYPE_A7M4_TOUCH,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(A7m4Touch),
    .class_init = a7m4_touch_class_init,
};

#define TYPE_A7M4_I2C_NACK "a7m4-cp-i2c-nack"
static int a7m4_nack_event(I2CSlave *i2c, enum i2c_event ev)
{
    static unsigned n;

    if ((ev == I2C_START_SEND || ev == I2C_START_RECV) && n++ < 64) {
        error_printf("a7m4-cp-i2c: ch0 addr 0x%02x %s -> NACK\n", i2c->address,
                     ev == I2C_START_SEND ? "write" : "read");
    }
    return -1;
}

static void a7m4_nack_class_init(ObjectClass *oc, const void *data)
{
    I2C_SLAVE_CLASS(oc)->event = a7m4_nack_event;
}

static const TypeInfo a7m4_nack_info = {
    .name = TYPE_A7M4_I2C_NACK,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(I2CSlave),
    .class_init = a7m4_nack_class_init,
};

/* ---- Generic DMAC cp-link copier (cp-link-generic=on, default off) ---- */
#define A7M4_CP_GEN_LIST_MAX  16
#define A7M4_CP_GEN_PULL_MAX  16
#define A7M4_CP_GEN_WCHUNK    0xF00U
#define A7M4_CP_GEN_RCHUNK    (CP_LINK_MAX_PAYLOAD - CP_LINK_READ_RESP_HDR)
#define A7M4_CP_GEN_AP_OFF    0x400000000ULL

typedef struct A7m4CpGenPull {
    bool used;
    unsigned q;
    uint32_t id, len, off;
    uint64_t src, dst;
} A7m4CpGenPull;

static bool a7m4_cp_link_generic;
static struct {
    A7m4CpGenPull pulls[A7M4_CP_GEN_PULL_MAX];
    uint32_t next_id;
    unsigned issues[2], writes, reads, aborts;
} a7m4_cp_gen;

static bool a7m4_cp_link_generic_enabled(void)
{
    return a7m4_cp_link_generic;
}

static bool a7m4_cp_link_generic_get(Object *obj, Error **errp)
{
    return a7m4_cp_link_generic;
}

static void a7m4_cp_link_generic_set(Object *obj, bool v, Error **errp)
{
    a7m4_cp_link_generic = v;
}

static void a7m4_cp_gen_finish(CpDmac *s, unsigned bank, unsigned q, bool ok,
                               const char *why)
{
    s->status[bank] |= 1u << (ok ? q : 16 + q);
    cp_dmac_update_irq(s);
    if (!ok) {
        a7m4_cp_gen.aborts++;
        error_printf("a7m4-cp-dmac: generic bank %c q %u ABORT: %s (abort %u)\n",
                     bank ? 'B' : 'A', q, why, a7m4_cp_gen.aborts);
    }
}

static bool a7m4_cp_gen_send_write(CpLinkChardev *l, uint64_t ap_pa,
                                   const uint8_t *data, uint32_t len)
{
    uint8_t body[CP_LINK_WRITE_HDR + CP_LINK_PART_SIZE + A7M4_CP_GEN_WCHUNK];

    memset(body, 0, CP_LINK_WRITE_HDR + CP_LINK_PART_SIZE);
    body[0] = CP_LINK_SPACE_AP;
    body[1] = 1;
    stq_le_p(body + CP_LINK_WRITE_HDR, ap_pa);
    stl_le_p(body + CP_LINK_WRITE_HDR + 8, len);
    memcpy(body + CP_LINK_WRITE_HDR + CP_LINK_PART_SIZE, data, len);
    return cp_link_send(l, CP_LINK_F_WRITE, body,
                        CP_LINK_WRITE_HDR + CP_LINK_PART_SIZE + len);
}

static bool a7m4_cp_gen_read_req(CpLinkChardev *l, A7m4CpGenPull *pull)
{
    uint8_t body[CP_LINK_READ_REQ_SIZE];

    pull->id = ++a7m4_cp_gen.next_id;
    stl_le_p(body + 0, pull->id);
    body[4] = CP_LINK_SPACE_AP_DRAM;
    body[5] = body[6] = body[7] = 0;
    stq_le_p(body + 8, pull->src + pull->off);
    stl_le_p(body + 16, MIN(pull->len - pull->off, A7M4_CP_GEN_RCHUNK));
    stl_le_p(body + 20, 0);
    a7m4_cp_gen.reads++;
    return cp_link_send(l, CP_LINK_F_READ_REQ, body, sizeof(body));
}

static bool a7m4_cp_gen_issue(CpDmac *s, unsigned bank, uint32_t q, uint64_t llp)
{
    CpLinkChardev *l = s->link;
    uint32_t ent[A7M4_CP_GEN_LIST_MAX][6];
    uint8_t buf[A7M4_CP_GEN_WCHUNK];
    unsigned n, i;

    a7m4_cp_gen.issues[bank]++;
    for (n = 0; n < A7M4_CP_GEN_LIST_MAX; n++) {
        if (!cp_dmac_local_ok(llp + n * 0x18ULL, 0x18)) {
            a7m4_cp_gen_finish(s, bank, q, false, "list outside CP DRAM");
            return false;
        }
        address_space_rw(&address_space_memory, llp + n * 0x18ULL,
                         MEMTXATTRS_UNSPECIFIED, ent[n], 0x18, false);
        if (ent[n][0] == 6) {
            break;
        }
    }
    if (n == 0 || n == A7M4_CP_GEN_LIST_MAX) {
        a7m4_cp_gen_finish(s, bank, q, false, "empty or unterminated list");
        return false;
    }
    if (a7m4_cp_gen.issues[bank] <= 24 || a7m4_cp_gen.issues[bank] % 500 == 0) {
        error_printf("a7m4-cp-dmac: generic issue #%u bank %c q %u:",
                     a7m4_cp_gen.issues[bank], bank ? 'B' : 'A', q);
        for (i = 0; i < n; i++) {
            error_printf(" [kind %u len 0x%x src 0x%" PRIx64 " dst 0x%" PRIx64 "]",
                         ent[i][0], ent[i][1],
                         (uint64_t)ent[i][2] | (uint64_t)ent[i][3] << 32,
                         (uint64_t)ent[i][4] | (uint64_t)ent[i][5] << 32);
        }
        error_printf("\n");
    }
    for (i = 0; i < n; i++) {
        uint32_t len = ent[i][1], off;
        uint64_t src = (uint64_t)ent[i][2] | (uint64_t)ent[i][3] << 32;
        uint64_t dst = (uint64_t)ent[i][4] | (uint64_t)ent[i][5] << 32;

        if (len == 0) {
            continue;
        }
        if (bank == 1) {
            A7m4CpGenPull *pull;

            if (i != n - 1 || q >= A7M4_CP_GEN_PULL_MAX || a7m4_cp_gen.pulls[q].used ||
                !cp_dmac_local_ok(dst, len) || !l || !l->ready || l->failed) {
                a7m4_cp_gen_finish(s, bank, q, false, "remote src: not the last entry, "
                                   "busy, bad dst or link down");
                return false;
            }
            pull = &a7m4_cp_gen.pulls[q];
            pull->used = true;
            pull->q = q;
            pull->src = A7M4_CP_GEN_AP_OFF + (src & 0xFFFFFFFFULL);
            pull->dst = dst;
            pull->len = len;
            pull->off = 0;
            if (!a7m4_cp_gen_read_req(l, pull)) {
                pull->used = false;
                a7m4_cp_gen_finish(s, bank, q, false, "READ_REQ not sent");
                return false;
            }
            return true;
        }
        if (!cp_dmac_local_ok(src, len)) {
            a7m4_cp_gen_finish(s, bank, q, false, "local src outside CP DRAM");
            return false;
        }
        for (off = 0; off < len; off += A7M4_CP_GEN_WCHUNK) {
            uint32_t c = MIN(A7M4_CP_GEN_WCHUNK, len - off);

            address_space_rw(&address_space_memory, src + off,
                             MEMTXATTRS_UNSPECIFIED, buf, c, false);
            if (bank == 0) {
                if (!l || !l->ready || l->failed ||
                    !a7m4_cp_gen_send_write(l, A7M4_CP_GEN_AP_OFF + (dst & 0xFFFFFFFFULL) + off,
                                            buf, c)) {
                    a7m4_cp_gen_finish(s, bank, q, false, "WRITE not sent");
                    return false;
                }
                a7m4_cp_gen.writes++;
            }
        }
    }
    a7m4_cp_gen_finish(s, bank, q, true, NULL);
    return true;
}

static void a7m4_cp_gen_resp(CpLinkChardev *l, const uint8_t *p, uint32_t plen)
{
    CpDmac *s = l->dmac;
    A7m4CpGenPull *pull = NULL;
    uint32_t id, status, len;
    unsigned i, q;

    if (plen < CP_LINK_READ_RESP_HDR) {
        cp_link_fail(l, "READ_RESP is shorter than 8 bytes");
        return;
    }
    id = ldl_le_p(p);
    status = lduw_le_p(p + 4);
    len = lduw_le_p(p + 6);
    if (len != plen - CP_LINK_READ_RESP_HDR || !s) {
        cp_link_fail(l, "READ_RESP length does not match its body");
        return;
    }
    for (i = 0; i < A7M4_CP_GEN_PULL_MAX; i++) {
        if (a7m4_cp_gen.pulls[i].used && a7m4_cp_gen.pulls[i].id == id) {
            pull = &a7m4_cp_gen.pulls[i];
            break;
        }
    }
    if (!pull) {
        error_printf("a7m4-cp-dmac: READ_RESP id %u matches no pull; ignored\n", id);
        return;
    }
    q = pull->q;
    if (status != 0 || len != MIN(pull->len - pull->off, A7M4_CP_GEN_RCHUNK)) {
        pull->used = false;
        a7m4_cp_gen_finish(s, 1, q, false, "READ_RESP refused or short");
        return;
    }
    address_space_rw(&address_space_memory, pull->dst + pull->off,
                     MEMTXATTRS_UNSPECIFIED, (void *)(p + 8), len, true);
    pull->off += len;
    if (pull->off < pull->len) {
        if (!a7m4_cp_gen_read_req(l, pull)) {
            pull->used = false;
            a7m4_cp_gen_finish(s, 1, q, false, "next READ_REQ not sent");
        }
        return;
    }
    smp_wmb();
    pull->used = false;
    a7m4_cp_gen_finish(s, 1, q, true, NULL);
}

static void a7m4_cp_link_serve_read(CpLinkChardev *l, uint32_t id,
                                    uint64_t pa, uint32_t len)
{
    uint8_t body[CP_LINK_MAX_PAYLOAD];
    uint8_t *data = body + CP_LINK_READ_RESP_HDR;

    stl_le_p(body + 0, id);
    if (len == 0 || len > CP_LINK_MAX_PAYLOAD - CP_LINK_READ_RESP_HDR ||
        pa >= CP_LINK_DRAM_HIGH || len > CP_LINK_DRAM_HIGH - pa ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           data, len) != MEMTX_OK) {
        stw_le_p(body + 4, 1);
        stw_le_p(body + 6, 0);
        error_printf("a7m4-cp-link: READ_REQ id %u CP_DRAM PA 0x%" PRIx64
                     " len 0x%x refused\n", id, pa, len);
        cp_link_send(l, CP_LINK_F_READ_RESP, body, CP_LINK_READ_RESP_HDR);
        return;
    }
    stw_le_p(body + 4, 0);
    stw_le_p(body + 6, len);
    l->reads_served++;
    if (!cp_link_send(l, CP_LINK_F_READ_RESP, body,
                      CP_LINK_READ_RESP_HDR + len)) {
        error_printf("a7m4-cp-link: READ_RESP id %u could not be sent\n", id);
    }
}

static bool a7m4_cp_link_apply_write(CpLinkChardev *l, unsigned n,
                                     const uint64_t *pa, const uint32_t *len,
                                     const uint8_t *data)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if (pa[i] >= CP_LINK_DRAM_HIGH || len[i] > CP_LINK_DRAM_HIGH - pa[i]) {
            cp_link_failf(l, "generic WRITE CP_DRAM PA 0x%" PRIx64 " len %u "
                          "is outside CP DRAM", pa[i], len[i]);
            return false;
        }
    }
    for (i = 0; i < n; i++) {
        if (address_space_write(&address_space_memory, pa[i],
                                MEMTXATTRS_UNSPECIFIED, data,
                                len[i]) != MEMTX_OK) {
            cp_link_failf(l, "generic WRITE CP_DRAM PA 0x%" PRIx64 " len %u "
                          "failed (not RAM? cp-dram-window off?)", pa[i], len[i]);
            return false;
        }
        data += len[i];
    }
    smp_wmb();
    cp_link_dram.frames++;
    if (cp_link_dram.frames <= 32 || cp_link_dram.frames % 256 == 0) {
        error_printf("a7m4-cp-link: generic WRITE #%u CP_DRAM PA 0x%" PRIx64
                     " len %u (parts %u)\n", cp_link_dram.frames, pa[0],
                     len[0], n);
    }
    return true;
}

/* ---- CP GPIO keys, Front SIO5 switches, TPU jog, ADC, Touch ---- */
static const struct {
    const char *name;
    unsigned port, pin;
} a7m4_cp_key_names[] = {
    { "af-on", 17, 6 }, { "ael", 17, 7 }, { "rec", 17, 9 }, { "c2", 17, 10 },
    { "c3", 17, 11 }, { "fn", 17, 12 }, { "shutter1", 17, 13 }, { "shutter2", 17, 14 },
    { "c4", 17, 18 },
    { "sw7.18", 7, 18 }, { "lcd-hflip", 7, 18 },
    { "sw7.19", 7, 19 }, { "lcd-vflip", 7, 19 },
    { "sw7.20", 7, 20 }, { "lcd-side", 7, 20 },
    { "sw11.20", 11, 20 }, { "lcd-closed", 11, 20 },
};

#define A7M4_CP_FRONT_RELEASED   0x601U
static uint32_t a7m4_cp_front_word = A7M4_CP_FRONT_RELEASED;
static const struct {
    const char *name;
    unsigned bit, pressed;
} a7m4_cp_front_names[] = {
    { "power", 0, 0 }, { "play", 1, 1 }, { "menu", 2, 1 }, { "front5", 5, 1 },
    { "front9", 9, 0 }, { "front10", 10, 0 }, { "front11", 11, 1 },
};

static char *sony_a7m4_cp_get_jog(Object *obj, Error **errp)
{
    return g_strdup("");
}

static void sony_a7m4_cp_set_jog(Object *obj, const char *value, Error **errp)
{
    unsigned ch;
    int delta;
    uint32_t *w;

    if (!a7m4_cp_tpu) {
        error_setg(errp, "jog needs cp-keys=on and a realized machine");
        return;
    }
    if (sscanf(value, "%u %d", &ch, &delta) != 2 || ch >= 6) {
        error_setg(errp, "jog: expected '<ch 0..5> <delta>'");
        return;
    }
    w = &a7m4_cp_tpu->r[(ch * 0x1000 + 0x14) / 4];
    *w = (*w & ~0xFFFFu) | ((*w + (uint32_t)delta) & 0xFFFFu);
    error_printf("sony-a7m4-cp: jog ch %u %+d -> counter 0x%04x\n", ch, delta, *w & 0xFFFF);
}

static char *sony_a7m4_cp_get_gic_enabled(Object *obj, Error **errp)
{
    GString *g = g_string_new("");
    unsigned i;

    if (a7m4_cp_keys_gic) {
        for (i = 0; i < a7m4_cp_keys_gic->num_irq; i++) {
            if (a7m4_cp_keys_gic->irq_state[i].enabled) {
                g_string_append_printf(g, "%u ", i);
            }
            if (i == 0x134) {
                g_string_append_printf(g, "[308: en %x pend %x act %x lvl %x edge %x] ",
                                       a7m4_cp_keys_gic->irq_state[i].enabled,
                                       a7m4_cp_keys_gic->irq_state[i].pending,
                                       a7m4_cp_keys_gic->irq_state[i].active,
                                       a7m4_cp_keys_gic->irq_state[i].level,
                                       a7m4_cp_keys_gic->irq_state[i].edge_trigger);
            }
        }
    }
    return g_string_free(g, false);
}

/*
 * LOOKAHEAD stand-in [A]: Backup touch calibration multipliers (0x7B0018/19 = 640/480)
 * are missing from the CP fixture so 0x1484D3E/0x1484D46 stay 0. Inject 639/479 once
 * at first touch so VGA coordinates map across 0..719 x 0..479.
 */
static void a7m4_cp_touch_standin(void)
{
    static bool done;
    uint16_t cur_x = 0, cur_y = 0;
    uint16_t sx = cpu_to_le16(639), sy = cpu_to_le16(479);

    if (done) {
        return;
    }
    done = true;
    address_space_read(&address_space_memory, 0x1484D3E, MEMTXATTRS_UNSPECIFIED, &cur_x, 2);
    address_space_read(&address_space_memory, 0x1484D46, MEMTXATTRS_UNSPECIFIED, &cur_y, 2);
    if (le16_to_cpu(cur_x) != 0 && le16_to_cpu(cur_y) != 0) {
        return;
    }
    address_space_write(&address_space_memory, 0x1484D3E, MEMTXATTRS_UNSPECIFIED, &sx, 2);
    address_space_write(&address_space_memory, 0x1484D46, MEMTXATTRS_UNSPECIFIED, &sy, 2);
    error_printf("sony-a7m4-cp: touch LOOKAHEAD: VGA calibration 639/479 written\n");
}

static char *sony_a7m4_cp_get_adc(Object *obj, Error **errp)
{
    return g_strdup("");
}

static void sony_a7m4_cp_set_adc(Object *obj, const char *value, Error **errp)
{
    unsigned unit, port, v;
    uint32_t le;

    if (!a7m4_cp_keys || sscanf(value, "%u %u %i", &unit, &port, &v) != 3 ||
        unit > 1 || port > 11 || v > 0x3FF) {
        error_setg(errp, "adc: expected '<unit 0..1> <port 0..11> <0..0x3ff>' (cp-keys=on)");
        return;
    }
    if (!a7m4_cp_adc_inited) {
        for (unsigned uu = 0; uu < 2; uu++) {
            for (unsigned pp = 0; pp < 12; pp++) {
                a7m4_cp_adc_val[uu][pp] = CP_ADC_RELEASED;
            }
        }
        a7m4_cp_adc_inited = true;
    }
    a7m4_cp_adc_val[unit][port] = (uint16_t)v;
    if (cp_adc) {
        cp_adc->result[unit][port] = (uint16_t)v;
    }
    le = cpu_to_le32(v);
    address_space_write(&address_space_memory, 0xF1040000ULL + unit * 0x1000 + 0x14 + 4 * port,
                        MEMTXATTRS_UNSPECIFIED, &le, 4);
    error_printf("sony-a7m4-cp: adc %u.%u = 0x%03x\n", unit, port, v);
}

static char *sony_a7m4_cp_get_touch(Object *obj, Error **errp)
{
    return g_strdup("");
}

static void sony_a7m4_cp_set_touch(Object *obj, const char *value, Error **errp)
{
    unsigned x, y;
    char act[16];

    if (!a7m4_cp_touch) {
        error_setg(errp, "touch needs cp-keys=on and a realized machine");
        return;
    }
    if (sscanf(value, "%u %u %15s", &x, &y, act) != 3 ||
        (strcmp(act, "press") && strcmp(act, "release"))) {
        error_setg(errp, "touch: expected '<x> <y> press|release'");
        return;
    }
    if (strcmp(act, "press") && a7m4_cp_touch->down_unread) {
        a7m4_cp_touch->release_pending = true;
        a7m4_cp_touch->down = false;
        a7m4_cp_touch->rx = x;
        a7m4_cp_touch->ry = y;
        error_printf("sony-a7m4-cp: touch %u,%u release deferred\n", x, y);
        return;
    }
    a7m4_cp_touch_standin();
    a7m4_touch_set_point(a7m4_cp_touch, x, y, !strcmp(act, "press"));
    a7m4_cp_touch->down_unread = !strcmp(act, "press");
    a7m4_cp_touch->down = a7m4_cp_touch->down_unread;
    if (a7m4_cp_touch->down) {
        timer_mod(a7m4_cp_touch->rep, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A7M4_TOUCH_REPORT_NS);
    }
    a7m4_cp_touch->reads = 0;
    a7m4_cp_touch->writes = 0;
    if (a7m4_cp_touch_irq) {
        qemu_irq_pulse(a7m4_cp_touch_irq);
    }
    error_printf("sony-a7m4-cp: touch %u,%u %s\n", x, y, act);
}

static bool sony_a7m4_cp_get_keys(Object *obj, Error **errp)
{
    return a7m4_cp_keys;
}

static void sony_a7m4_cp_set_keys(Object *obj, bool value, Error **errp)
{
    a7m4_cp_keys = value;
}

static char *sony_a7m4_cp_get_key(Object *obj, Error **errp)
{
    return g_strdup("");
}

static void sony_a7m4_cp_set_key(Object *obj, const char *value, Error **errp)
{
    g_auto(GStrv) f = g_strsplit_set(value, " ,", -1);
    bool press;
    size_t i;

    if (!a7m4_cp_keys || !a7m4_cp_keys_gpio) {
        error_setg(errp, "key needs cp-keys=on and a realized machine");
        return;
    }
    if (g_strv_length(f) != 2 ||
        (strcmp(f[1], "press") && strcmp(f[1], "release"))) {
        error_setg(errp, "key: expected '<name> press|release'");
        return;
    }
    press = !strcmp(f[1], "press");
    for (i = 0; i < ARRAY_SIZE(a7m4_cp_key_names); i++) {
        if (!strcmp(f[0], a7m4_cp_key_names[i].name)) {
            qemu_set_irq(qdev_get_gpio_in(a7m4_cp_keys_gpio,
                                          a7m4_cp_key_names[i].port * 32 + a7m4_cp_key_names[i].pin),
                         press ? 0 : 1);
            error_printf("sony-a7m4-cp: key %s %s -> GPIO %u.%u level %d\n", f[0], f[1],
                         a7m4_cp_key_names[i].port, a7m4_cp_key_names[i].pin, press ? 0 : 1);
            return;
        }
    }
    for (i = 0; i < ARRAY_SIZE(a7m4_cp_front_names); i++) {
        if (!strcmp(f[0], a7m4_cp_front_names[i].name)) {
            unsigned lv = press ? a7m4_cp_front_names[i].pressed : !a7m4_cp_front_names[i].pressed;

            a7m4_cp_front_word = (a7m4_cp_front_word & ~(1U << a7m4_cp_front_names[i].bit)) |
                                 (lv << a7m4_cp_front_names[i].bit);
            error_printf("sony-a7m4-cp: key %s %s -> front SIO5 word 0x%03x\n",
                         f[0], f[1], a7m4_cp_front_word);
            return;
        }
    }
    error_setg(errp, "key: unknown CP key '%s'", f[0]);
}

static const char *a7m4_cp_keys_reset_high(void)
{
    return a7m4_cp_keys ? A7M4_CP_KEYS_RESET_HIGH : "";
}

/*
 * ---- Stateful Front sub-MCU SIO ch 5 full-duplex peer (zero CP RAM pokes) ----
 * Driven by real CP hardware paths (cp-camv-sync=on + cp-sio-window=on + cp-sio-xfer=on):
 *   MTG CAM0_1 -> FRC0 INTID 0x25 -> SyncTask (FUN_0044ae9c) -> ev=4 -> FUN_00698270 ->
 *   SIO5 (0xF100A000, INTID 0x1C1) 2x128B full-duplex (TX 0x21/0x61 <-> RX 0x20/0x60) ->
 *   FUN_00698486 -> 0x902804b6 -> FUN_0050321c (Mode 1 CRC16-CCITT) ->
 *     - keys pkt[0x1C..0x1D] -> 0xF537BD/0xF537C0 -> 0x90280132 / cp_key_scan_eval
 *     - media pkt[0x02] (port_state + SetRMDATAHold latch) -> AP 0x8028017C
 *     - live binary RTC pkt[0x06..0x0C] -> AP udate 0x809005C5
 */
typedef struct A7m4FrontPeer {
    uint32_t media_mask;      /* bit 0 = RM1 CFX, bit 1 = RM2 SD2, bit 2 = RM3 SD1 */
    uint8_t rm_hold;          /* bits 0..2: SetRMDATAHold latches (auto-cleared on eject) */
    uint8_t last_tx2;         /* last observed tx[0x02] for change logging */
    uint8_t ctrl_echo;        /* tx[0x03] & 0x81 echoed in rx[0x03] */
    uint8_t hs_echo[7];       /* tx[0x14..0x1A] echoed in rx[0x15..0x1B] (slot 0x2B ACK) */
    bool hs_valid;
    bool shutdown_ack;        /* tx[0x1B] & 0x80 -> rx[0x1E] |= 0x80 */
    bool service_ack;         /* non-zero tx[0x25..0x33] -> rx[0x28..0x29] = 0x0001 */
    bool rtc_inited;
    int64_t rtc_base_sec;     /* Unix epoch seconds at virtual t=0 (+ RTC-set adjustments) */
    uint8_t rx_buf[256];      /* latched paired 256B Mode-1 reply for 0x21 + 0x61 */
    uint32_t exchanges;
} A7m4FrontPeer;

static A7m4FrontPeer a7m4_front_peer = {
    .media_mask = 0x02,
};

static uint16_t a7m4_crc16_ccitt(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xFFFF;

    for (size_t i = 0; i < len; i++) {
        uint8_t b = buf[i];
        for (int bit = 0; bit < 8; bit++) {
            bool xor_poly = ((crc >> 15) != (b >> 7));
            crc = (uint16_t)(crc << 1);
            if (xor_poly) {
                crc ^= 0x1021;
            }
            b <<= 1;
        }
    }
    return crc;
}

static int64_t a7m4_days_from_civil(int y, unsigned m, unsigned d)
{
    int64_t yr = y - (m <= 2);
    int64_t era = (yr >= 0 ? yr : yr - 399) / 400;
    unsigned yoe = (unsigned)(yr - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

    return era * 146097 + (int64_t)doe - 719468;
}

static void a7m4_front_rtc_ensure_init(A7m4FrontPeer *p)
{
    if (!p->rtc_inited) {
        int64_t virt_sec = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND;
        p->rtc_base_sec = (int64_t)time(NULL) - virt_sec;
        p->rtc_inited = true;
    }
}

static void a7m4_front_rtc_read(A7m4FrontPeer *p, uint8_t out[6])
{
    a7m4_front_rtc_ensure_init(p);
    int64_t virt_sec = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND;
    time_t now = (time_t)(p->rtc_base_sec + virt_sec);
    struct tm tm;

    gmtime_r(&now, &tm);
    int yr = tm.tm_year + 1900;
    out[0] = (uint8_t)((yr >= 2000 && yr <= 2255) ? (yr - 2000) : 26);
    out[1] = (uint8_t)(tm.tm_mon + 1);
    out[2] = (uint8_t)tm.tm_mday;
    out[3] = (uint8_t)tm.tm_hour;
    out[4] = (uint8_t)tm.tm_min;
    out[5] = (uint8_t)tm.tm_sec;
}

static void a7m4_front_rtc_set(A7m4FrontPeer *p, const uint8_t in[6])
{
    int yr = 2000 + in[0];
    unsigned mon = in[1], day = in[2], hr = in[3], mn = in[4], sc = in[5];

    if (mon < 1 || mon > 12 || day < 1 || day > 31 || hr > 23 || mn > 59 || sc > 59) {
        return;
    }
    int64_t target = a7m4_days_from_civil(yr, mon, day) * 86400LL +
                     (int64_t)hr * 3600LL + (int64_t)mn * 60LL + (int64_t)sc;
    int64_t virt_sec = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / NANOSECONDS_PER_SECOND;
    p->rtc_base_sec = target - virt_sec;
    p->rtc_inited = true;
}

static void a7m4_cp_front_build_pkt(A7m4FrontPeer *p, uint8_t pkt[256])
{
    uint32_t m = p->media_mask & 0x7U;
    uint8_t hold = p->rm_hold & (uint8_t)m;

    memset(pkt, 0, 256);

    /* Half 0 (0x00..0x7F): magic 0x20 + RM + power/battery + live RTC + CAkey + CRC16 */
    pkt[0x00] = 0x20;
    pkt[0x02] = (uint8_t)((m << 4) | hold);           /* bits 4..6 port_state, bits 0..2 hold */
    pkt[0x03] = p->ctrl_echo;                         /* control/LED ACK echo */
    pkt[0x04] = 0xFF;                                 /* supply ADC > 0x51 (FUN_00af22c2) */
    pkt[0x05] = 0x40;                                 /* safe < 0xC4 (avoids 12-tick batt fault) */
    pkt[0x06] = 0x02;                                 /* RTC valid (FUN_00af543e -> flag 1) */
    a7m4_front_rtc_read(p, pkt + 0x07);               /* binary Y-2000, M, D, h, m, s */
    if (p->hs_valid) {
        memcpy(pkt + 0x15, p->hs_echo, 7);            /* boot/power-off handshake slot 0x2B ACK */
    }
    stw_le_p(pkt + 0x1C, (uint16_t)a7m4_cp_front_word); /* 0x0601 idle: 7 Front switches */
    if (p->shutdown_ack) {
        pkt[0x1E] |= 0x80;                            /* shutdown ACK (tx[0x1B] bit 7) */
    }
    if (p->service_ack) {
        stw_le_p(pkt + 0x28, 0x0001);                 /* service/EEPROM slot 0x13 ACK */
    }
    pkt[0x3B] = 0x53;                                 /* normal (0x10) | single-body (0x40) | auth (0x03) */
    stw_le_p(pkt + 0x3D, 940);                        /* main batt ADC > max bar 906 (0x280028) */
    pkt[0x3F] = 0x44;                                 /* InfoLithium Batt 1 valid + % mode */
    pkt[0x40] = 0x00;                                 /* Batt 1 status normal */
    pkt[0x41] = 100;                                  /* Batt 1 100% (0x280029 [30,40,60,86]) */
    pkt[0x62] = 0x01;                                 /* AC/external power bit 0 */
    stw_le_p(pkt + 0x7E, a7m4_crc16_ccitt(pkt, 0x7E));

    /* Half 1 (0x80..0xFF): magic 0x60 + CRC16 */
    pkt[0x80] = 0x60;
    stw_le_p(pkt + 0xFE, a7m4_crc16_ccitt(pkt + 0x80, 0x7E));
}

static void a7m4_cp_front_parse_tx0(A7m4FrontPeer *p, const uint8_t tx[128])
{
    uint16_t got = lduw_le_p(tx + 0x7E);
    uint16_t exp = a7m4_crc16_ccitt(tx, 0x7E);
    uint32_t m = p->media_mask & 0x7U;

    if (got != exp) {
        return;
    }
    /* SetRMDATAHold (slots 8,9,10): latch hold bits 0..2 while slot is present */
    p->rm_hold = (uint8_t)((p->rm_hold | (tx[0x02] & 0x7U)) & m);
    if (tx[0x02] != p->last_tx2) {
        p->last_tx2 = tx[0x02];
        error_printf("sony-a7m4-cp: SIO5 tx[2]=0x%02x -> hold=0x%x\n",
                     tx[0x02], p->rm_hold);
    }
    /* Control/LED flags echo (slots 2,3) */
    p->ctrl_echo = tx[0x03] & 0x81U;
    /* RTC Set command (slot 4) */
    if (tx[0x04] == 0x02) {
        a7m4_front_rtc_set(p, tx + 0x05);
    }
    /* Boot/power-off handshake (slot 0x2B) */
    if (tx[0x13] & 0x01) {
        memcpy(p->hs_echo, tx + 0x14, 7);
        p->hs_valid = true;
    }
    /* Power-off / sleep ACK (tx[0x1B] bit 7) */
    if (tx[0x1B] & 0x80) {
        p->shutdown_ack = true;
    }
    /* Optional service/EEPROM command (slot 0x13) */
    bool svc_nz = false;
    for (unsigned i = 0x25; i <= 0x33; i++) {
        if (tx[i] != 0) {
            svc_nz = true;
            break;
        }
    }
    p->service_ack = svc_nz;
}

/* Hook for upstream cp_siox_fire (cp-sio-window=on + cp-sio-xfer=on) on SIO ch 5 */
static bool a7m4_cp_sio_peer_exchange(unsigned ch, uint8_t *w, unsigned len)
{
    A7m4FrontPeer *p = &a7m4_front_peer;
    uint8_t tx[128];

    if (!a7m4_cp_machine || ch != 5 || len != 0x80) {
        return false;
    }
    memcpy(tx, w, 0x80);
    if (tx[0] == 0x21) {
        /* Full-duplex: shift out current state while receiving TX; parse TX for next frame */
        a7m4_cp_front_build_pkt(p, p->rx_buf);
        memcpy(w, p->rx_buf, 0x80);
        a7m4_cp_front_parse_tx0(p, tx);
        p->exchanges++;
        if (p->exchanges <= 4 || p->exchanges % 500 == 0) {
            error_printf("sony-a7m4-cp: SIO5 front exchange #%u (mask=0x%x hold=0x%x "
                         "front=0x%03x hs=%d)\n",
                         p->exchanges, p->media_mask, p->rm_hold,
                         a7m4_cp_front_word, p->hs_valid);
        }
        return true;
    }
    if (tx[0] == 0x61) {
        memcpy(w, p->rx_buf + 0x80, 0x80);
        return true;
    }
    if (tx[0] == 0x31) {
        /* 1-block async TLV exchange (FUN_006984b2): empty valid 0x30 reply */
        memset(w, 0, 0x80);
        w[0] = 0x30;
        stw_le_p(w + 0x7E, a7m4_crc16_ccitt(w, 0x7E));
        return true;
    }
    if (tx[0] == 0x41) {
        /* Bulk memory read/write block (FUN_00af93da): valid 0x40 reply */
        memset(w, 0, 0x80);
        w[0] = 0x40;
        w[5] = 0x01;
        stw_le_p(w + 0x7E, a7m4_crc16_ccitt(w, 0x7E));
        return true;
    }
    return false;
}

static void sony_a7m4_cp_get_front_media_mask(Object *obj, Visitor *v, const char *name,
                                              void *opaque, Error **errp)
{
    uint32_t m = a7m4_front_peer.media_mask;

    visit_type_uint32(v, name, &m, errp);
}

static void sony_a7m4_cp_set_front_media_mask(Object *obj, Visitor *v, const char *name,
                                              void *opaque, Error **errp)
{
    uint32_t m;

    if (!visit_type_uint32(v, name, &m, errp)) {
        return;
    }
    if ((m & 1U) && (m & 4U)) {
        error_setg(errp, "cp-front-media-mask: RM1 (CFX) and RM3 (SD1) are mutually exclusive");
        return;
    }
    a7m4_front_peer.media_mask = m & 0x7U;
    /* Hardware auto-clears hold latch on any removed slot */
    a7m4_front_peer.rm_hold &= (uint8_t)a7m4_front_peer.media_mask;
}

#define A7M4_VFXMIX_NUM        3
#define A7M4_VFXMIX_BASE0      0xF5540000ULL
#define A7M4_VFXMIX_STRIDE     0x10000ULL
#define A7M4_VFXMIX_SIZE       0x2000ULL
#define A7M4_VFXMIX_DONE_INT0  0x76
#define A7M4_VFXMIX_SYNC_INT0  0xEF
#define A7M4_VFXMIX_MTG_OFF0   0x940
#define A7M4_VFXMIX_XFER_NS    10000LL

typedef struct A7m4VfxmixUnit {
    unsigned ch;
    hwaddr mtg_off;
    MemoryRegion mr;
    uint32_t regs[A7M4_VFXMIX_SIZE >> 2];
    uint32_t intst;
    bool r0_active;
    bool r1_active;
    bool w0_active;
    uint32_t *pipe_r;
    qemu_irq done_irq;
    qemu_irq sync_irq;
    QEMUTimer *done_timer;
    QEMUTimer *sync_timer;
    QEMUTimer *lower_timer;
    int64_t next_ns;
    uint32_t last_period_ns;
    uint32_t sync_ticks;
    uint32_t xfers;
} A7m4VfxmixUnit;

static A7m4VfxmixUnit a7m4_vfxmix[A7M4_VFXMIX_NUM];
static bool a7m4_vfxmix_inited;

static uint32_t a7m4_vfxmix_period_ns(uint32_t reg)
{
    uint64_t clocks = (uint64_t)(reg & 0x3FFFFFu) + 1;
    uint32_t ns = muldiv64(clocks, NANOSECONDS_PER_SECOND, CP_MTG_CLK_HZ);

    return ns < 1000 ? 1000 : ns;
}

static void a7m4_vfxmix_update_irq(A7m4VfxmixUnit *u)
{
    qemu_set_irq(u->done_irq, (u->intst & u->regs[0x08 >> 2]) != 0);
}

static void a7m4_vfxmix_done_fire(void *opaque)
{
    A7m4VfxmixUnit *u = opaque;

    if (u->r0_active) {
        u->regs[0x200 >> 2] &= ~1u;
        u->regs[0x204 >> 2] &= ~BIT(31);
        u->r0_active = false;
        u->intst |= BIT(0);
    }
    if (u->r1_active) {
        u->regs[0x280 >> 2] &= ~1u;
        u->regs[0x284 >> 2] &= ~BIT(31);
        u->r1_active = false;
        u->intst |= BIT(4);
    }
    if (u->w0_active) {
        u->regs[0x380 >> 2] &= ~1u;
        u->regs[0x384 >> 2] &= ~BIT(31);
        u->w0_active = false;
        u->intst |= BIT(12);
    }
    u->xfers++;
    if (u->xfers <= 8 || u->xfers % 100 == 0) {
        error_printf("a7m4-vfxmix%u: xfer %u done intst=0x%08x inten=0x%08x -> INTID 0x%x\n",
                     u->ch, u->xfers, u->intst, u->regs[0x08 >> 2],
                     A7M4_VFXMIX_DONE_INT0 + u->ch);
    }
    a7m4_vfxmix_update_irq(u);
}

static uint64_t a7m4_vfxmix_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4VfxmixUnit *u = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v;

    if (word >= A7M4_VFXMIX_SIZE) {
        return 0;
    }
    v = (word == 0) ? u->intst : u->regs[word >> 2];
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a7m4_vfxmix_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A7m4VfxmixUnit *u = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = (uint32_t)val;

    if (word >= A7M4_VFXMIX_SIZE) {
        return;
    }
    if (word == 0) {
        uint32_t clr = (size == 4) ? v : ((v & MAKE_64BIT_MASK(0, size * 8)) << ((off & 3) * 8));
        u->intst &= ~clr;
        a7m4_vfxmix_update_irq(u);
        return;
    }
    if (size != 4) {
        unsigned shift = (off & 3) * 8;
        uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;
        v = (u->regs[word >> 2] & ~mask) | ((v << shift) & mask);
    }
    u->regs[word >> 2] = v;
    if (word == 0x08) {
        a7m4_vfxmix_update_irq(u);
    } else if (word == 0x200 && (v & 1)) {
        u->r0_active = true;
        u->regs[0x204 >> 2] |= BIT(31);
    } else if (word == 0x280 && (v & 1)) {
        u->r1_active = true;
        u->regs[0x284 >> 2] |= BIT(31);
    } else if (word == 0x380 && (v & 1)) {
        u->w0_active = true;
        u->regs[0x384 >> 2] |= BIT(31);
        timer_mod(u->done_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A7M4_VFXMIX_XFER_NS);
    }
}

static const MemoryRegionOps a7m4_vfxmix_ops = {
    .read = a7m4_vfxmix_read,
    .write = a7m4_vfxmix_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void a7m4_vfxmix_sync_lower(void *opaque)
{
    A7m4VfxmixUnit *u = opaque;

    qemu_set_irq(u->sync_irq, 0);
}

static void a7m4_vfxmix_sync_tick(void *opaque)
{
    A7m4VfxmixUnit *u = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t reg;
    uint32_t period_ns;
    int64_t hold;

    if (!u->pipe_r) {
        return;
    }
    reg = u->pipe_r[u->mtg_off >> 2];
    if (!(reg & BIT(31))) {
        return;
    }
    period_ns = a7m4_vfxmix_period_ns(reg);
    hold = MIN(CP_MTG_HOLD_NS, (int64_t)period_ns / 2);
    u->sync_ticks++;
    qemu_set_irq(u->sync_irq, 1);
    timer_mod(u->lower_timer, now + hold);
    if (u->sync_ticks <= 8 || u->sync_ticks % 500 == 0) {
        error_printf("a7m4-vfxmix%u: sync tick %u at %" PRId64 " ns (reg 0x%08x, %u ns) -> INTID 0x%x\n",
                     u->ch, u->sync_ticks, now, reg, period_ns,
                     A7M4_VFXMIX_SYNC_INT0 + u->ch);
    }
    u->last_period_ns = period_ns;
    u->next_ns += period_ns;
    if (u->next_ns <= now) {
        u->next_ns = now + period_ns;
    }
    timer_mod(u->sync_timer, u->next_ns);
}

static void a7m4_cp_regs_written(const CpRegs *r, hwaddr word)
{
    A7m4VfxmixUnit *u;
    uint32_t reg;
    unsigned ch;

    if (!a7m4_vfxmix_inited || r->base != CP_MTG_PIPE_BASE) {
        return;
    }
    if (word < A7M4_VFXMIX_MTG_OFF0 ||
        word >= A7M4_VFXMIX_MTG_OFF0 + A7M4_VFXMIX_NUM * 0x10 ||
        ((word - A7M4_VFXMIX_MTG_OFF0) & 0xF) != 0) {
        return;
    }
    ch = (word - A7M4_VFXMIX_MTG_OFF0) / 0x10;
    u = &a7m4_vfxmix[ch];
    u->pipe_r = r->r;
    reg = r->r[word >> 2];
    if (reg & BIT(31)) {
        uint32_t period_ns = a7m4_vfxmix_period_ns(reg);
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        u->last_period_ns = period_ns;
        if (!timer_pending(u->sync_timer)) {
            u->next_ns = now + period_ns;
            timer_mod(u->sync_timer, u->next_ns);
            error_printf("a7m4-vfxmix%u: MTG sync enabled 0x%" HWADDR_PRIx "=0x%08x (%u ns) -> INTID 0x%x\n",
                         ch, CP_MTG_PIPE_BASE + word, reg, period_ns,
                         A7M4_VFXMIX_SYNC_INT0 + ch);
        }
    } else if (timer_pending(u->sync_timer)) {
        timer_del(u->sync_timer);
        timer_del(u->lower_timer);
        qemu_set_irq(u->sync_irq, 0);
    }
}

static void a7m4_cp_init_vfxmix(MemoryRegion *sysmem, DeviceState *gic)
{
    for (unsigned ch = 0; ch < A7M4_VFXMIX_NUM; ch++) {
        A7m4VfxmixUnit *u = &a7m4_vfxmix[ch];
        char name[24];

        memset(u, 0, sizeof(*u));
        u->ch = ch;
        u->mtg_off = A7M4_VFXMIX_MTG_OFF0 + ch * 0x10;
        u->done_irq = qdev_get_gpio_in(gic, A7M4_VFXMIX_DONE_INT0 + ch - 32);
        u->sync_irq = qdev_get_gpio_in(gic, A7M4_VFXMIX_SYNC_INT0 + ch - 32);
        u->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7m4_vfxmix_done_fire, u);
        u->sync_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7m4_vfxmix_sync_tick, u);
        u->lower_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7m4_vfxmix_sync_lower, u);
        snprintf(name, sizeof(name), "a7m4-vfxmix%u", ch);
        memory_region_init_io(&u->mr, NULL, &a7m4_vfxmix_ops, u, name, A7M4_VFXMIX_SIZE);
        memory_region_add_subregion_overlap(sysmem,
                                            A7M4_VFXMIX_BASE0 + ch * A7M4_VFXMIX_STRIDE,
                                            &u->mr, 2);
    }
    a7m4_vfxmix_inited = true;
    error_printf("sony-a7m4-cp: VFXMIX0..2 at 0x%" HWADDR_PRIx "+0x10000 "
                 "done INTID 0x%x..0x%x sync INTID 0x%x..0x%x\n",
                 A7M4_VFXMIX_BASE0, A7M4_VFXMIX_DONE_INT0,
                 A7M4_VFXMIX_DONE_INT0 + A7M4_VFXMIX_NUM - 1,
                 A7M4_VFXMIX_SYNC_INT0,
                 A7M4_VFXMIX_SYNC_INT0 + A7M4_VFXMIX_NUM - 1);
}

/*
 * ---- CetusSlvsec (0xF3490000), CetusSlvsecMphy (0xF1248000/8100), VPH INTID 0xA0 ----
 * Contracts:
 *   - f3490000-cetus-slvsec.md: 4 KiB storage; +0x6D0/+0x6D4 lane 0/1 stop requests
 *     clear +0x6E0 busy bits 8 and 10 (read 0 -> stop poll exits on read 1).
 *   - p1-res-scu-peri.md (CetusSlvsecMphy): 4 KiB page covering ch 0 (+0x000) and
 *     ch 1 (+0x100); +0x008 / +0x108 bit 25 = analog M-PHY ready (exits the 10001-read
 *     poll in CetusSlvsecMphy::initialize 0x38E6CE on read 1).
 *   - f42a0000-vph-unit.md & CXD90057 VPH/GPE/VFXMIX notes: VPH IRQ core
 *     +0xA0 (status RO), +0xA4 (clear W1C), +0xA8 (enable RW, init 0xF0) -> level
 *     GIC INTID 0xA0 (SPI 128).
 */
#define A7M4_SLVSEC_BASE      0xF3490000ULL
#define A7M4_SLVSEC_SIZE      0x1000U
#define A7M4_SLVSEC_MPHY_BASE 0xF1248000ULL
#define A7M4_SLVSEC_MPHY_SIZE 0x1000U
#define A7M4_VPH_IRQ_BASE     0xF42A00A0ULL
#define A7M4_VPH_IRQ_SIZE     0x0CU
#define A7M4_VPH_IRQ_INTID    0xA0U

typedef struct A7m4SlvsecState {
    MemoryRegion mr;
    uint32_t r[A7M4_SLVSEC_SIZE >> 2];
} A7m4SlvsecState;

static A7m4SlvsecState a7m4_slvsec;

static uint64_t a7m4_slvsec_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4SlvsecState *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = (word < A7M4_SLVSEC_SIZE) ? s->r[word >> 2] : 0;

    if (word == 0x6E0) {
        /* Lane 0 (bit 8) and lane 1 (bit 10) busy bits stay clear after stop */
        v &= ~(BIT(8) | BIT(10));
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a7m4_slvsec_write(void *opaque, hwaddr off, uint64_t val,
                              unsigned size)
{
    A7m4SlvsecState *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v;

    if (word >= A7M4_SLVSEC_SIZE) {
        return;
    }
    if (size == 4) {
        v = (uint32_t)val;
    } else {
        uint32_t shift = (off & 3) * 8;
        uint32_t mask = (uint32_t)MAKE_64BIT_MASK(0, size * 8) << shift;

        v = (s->r[word >> 2] & ~mask) | (((uint32_t)val << shift) & mask);
    }
    s->r[word >> 2] = v;
    if (word == 0x6D0 && (v & 1u)) {
        s->r[0x6E0 >> 2] &= ~BIT(8);
    } else if (word == 0x6D4 && (v & 1u)) {
        s->r[0x6E0 >> 2] &= ~BIT(10);
    }
}

static const MemoryRegionOps a7m4_slvsec_ops = {
    .read = a7m4_slvsec_read,
    .write = a7m4_slvsec_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

typedef struct A7m4SlvsecMphyState {
    MemoryRegion mr;
    uint32_t r[A7M4_SLVSEC_MPHY_SIZE >> 2];
} A7m4SlvsecMphyState;

static A7m4SlvsecMphyState a7m4_slvsec_mphy;

static uint64_t a7m4_slvsec_mphy_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4SlvsecMphyState *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = (word < A7M4_SLVSEC_MPHY_SIZE) ? s->r[word >> 2] : 0;

    /* Ch 0 (+0x008) and Ch 1 (+0x108) bit 25: analog M-PHY ready status */
    if (word == 0x008 || word == 0x108) {
        v |= BIT(25);
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a7m4_slvsec_mphy_write(void *opaque, hwaddr off, uint64_t val,
                                   unsigned size)
{
    A7m4SlvsecMphyState *s = opaque;
    hwaddr word = off & ~3ULL;

    if (word >= A7M4_SLVSEC_MPHY_SIZE) {
        return;
    }
    if (size == 4) {
        s->r[word >> 2] = (uint32_t)val;
    } else {
        uint32_t shift = (off & 3) * 8;
        uint32_t mask = (uint32_t)MAKE_64BIT_MASK(0, size * 8) << shift;

        s->r[word >> 2] = (s->r[word >> 2] & ~mask) |
                          (((uint32_t)val << shift) & mask);
    }
}

static const MemoryRegionOps a7m4_slvsec_mphy_ops = {
    .read = a7m4_slvsec_mphy_read,
    .write = a7m4_slvsec_mphy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

typedef struct A7m4VphIrqState {
    MemoryRegion mr;
    qemu_irq irq;
    uint32_t status;
    uint32_t enable;
} A7m4VphIrqState;

static A7m4VphIrqState a7m4_vph_irq;

static void a7m4_vph_irq_update(A7m4VphIrqState *s)
{
    qemu_set_irq(s->irq, (s->status & s->enable) != 0);
}

static void G_GNUC_UNUSED a7m4_vph_raise_status(uint32_t bits)
{
    a7m4_vph_irq.status |= bits;
    a7m4_vph_irq_update(&a7m4_vph_irq);
}

static uint64_t a7m4_vph_irq_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4VphIrqState *s = opaque;
    uint32_t v = 0;

    switch (off & ~3ULL) {
    case 0x00:
        v = s->status;
        break;
    case 0x04:
        v = 0;
        break;
    case 0x08:
        v = s->enable;
        break;
    default:
        break;
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a7m4_vph_irq_write(void *opaque, hwaddr off, uint64_t val,
                               unsigned size)
{
    A7m4VphIrqState *s = opaque;
    uint32_t v = (uint32_t)val;

    switch (off & ~3ULL) {
    case 0x04:
        s->status &= ~v;
        a7m4_vph_irq_update(s);
        break;
    case 0x08:
        s->enable = v;
        a7m4_vph_irq_update(s);
        break;
    default:
        break;
    }
}

static const MemoryRegionOps a7m4_vph_irq_ops = {
    .read = a7m4_vph_irq_read,
    .write = a7m4_vph_irq_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void a7m4_cp_init_slvsec_vph(MemoryRegion *sysmem, DeviceState *gic)
{
    memset(&a7m4_slvsec, 0, sizeof(a7m4_slvsec));
    memory_region_init_io(&a7m4_slvsec.mr, NULL, &a7m4_slvsec_ops, &a7m4_slvsec,
                          "a7m4-slvsec", A7M4_SLVSEC_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7M4_SLVSEC_BASE,
                                        &a7m4_slvsec.mr, 2);

    memset(&a7m4_slvsec_mphy, 0, sizeof(a7m4_slvsec_mphy));
    a7m4_slvsec_mphy.r[0x008 >> 2] = BIT(25);
    a7m4_slvsec_mphy.r[0x108 >> 2] = BIT(25);
    memory_region_init_io(&a7m4_slvsec_mphy.mr, NULL, &a7m4_slvsec_mphy_ops,
                          &a7m4_slvsec_mphy, "a7m4-slvsec-mphy",
                          A7M4_SLVSEC_MPHY_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7M4_SLVSEC_MPHY_BASE,
                                        &a7m4_slvsec_mphy.mr, 2);

    memset(&a7m4_vph_irq, 0, sizeof(a7m4_vph_irq));
    a7m4_vph_irq.irq = qdev_get_gpio_in(gic, A7M4_VPH_IRQ_INTID - 32);
    memory_region_init_io(&a7m4_vph_irq.mr, NULL, &a7m4_vph_irq_ops,
                          &a7m4_vph_irq, "a7m4-vph-irq", A7M4_VPH_IRQ_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7M4_VPH_IRQ_BASE,
                                        &a7m4_vph_irq.mr, 2);

    error_printf("sony-a7m4-cp: CetusSlvsec 0x%" HWADDR_PRIx ", "
                 "CetusSlvsecMphy 0x%" HWADDR_PRIx "/+0x100, "
                 "VPH IRQ 0x%" HWADDR_PRIx " INTID 0x%x\n",
                 A7M4_SLVSEC_BASE, A7M4_SLVSEC_MPHY_BASE,
                 A7M4_VPH_IRQ_BASE, A7M4_VPH_IRQ_INTID);
}

static void a7m4_cp_init_peripherals(MemoryRegion *sysmem, DeviceState *gpio,
                                     DeviceState *gic)
{
    a7m4_cp_keys_gpio = gpio;
    if (a7m4_cp_machine) {
        a7m4_cp_init_vfxmix(sysmem, gic);
        a7m4_cp_init_slvsec_vph(sysmem, gic);
    }
    if (!a7m4_cp_keys) {
        return;
    }
    {
        MemoryRegion *tpu = cp_create_regs(sysmem, "a7m4-cp-tpu", 0xF100B000, 6 * 0x1000, false);
        DeviceState *i2c = qdev_new("designware-i2c");
        I2CSlave *ts;
        I2CBus *bus;
        unsigned a;

        memory_region_del_subregion(sysmem, tpu);
        memory_region_add_subregion_overlap(sysmem, 0xF100B000, tpu, 2);
        a7m4_cp_tpu = container_of(tpu, CpRegs, mr);
        a7m4_cp_keys_gic = ARM_GIC_COMMON(gic);
        a7m4_cp_touch_irq = qdev_get_gpio_in(gic, 0x134 - 32);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(i2c), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(i2c), 0, 0xF1012000ULL, 2);
        sysbus_connect_irq(SYS_BUS_DEVICE(i2c), 0, qdev_get_gpio_in(gic, 0x1AD - 32));
        bus = I2C_BUS(qdev_get_child_bus(i2c, "i2c-bus"));
        ts = i2c_slave_new(TYPE_A7M4_TOUCH, 0x20);
        i2c_slave_realize_and_unref(ts, bus, &error_fatal);
        a7m4_cp_touch = A7M4_TOUCH(ts);
        for (a = 0x08; a < 0x78; a++) {
            if (a != 0x20) {
                i2c_slave_realize_and_unref(i2c_slave_new(TYPE_A7M4_I2C_NACK, a), bus,
                                            &error_fatal);
            }
        }
        error_printf("sony-a7m4-cp: cp-keys: pbl_tpu 0xF100B000, i2c0 designware-i2c "
                     "INTID 0x1AD with touch 0x20\n");
    }
}

/* ---- sony-a7m4-cp machine subtype registration ---- */
static void sony_a7m4_cp_instance_init(Object *obj)
{
    a7m4_cp_machine = true;
    a7m4_cp_live_windows = true;
    a7m4_cp_memcfg4_device = true;
}

static void sony_a7m4_cp_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Sony ILCE-7M4 / A7 IV (CXD90057) CP machine (sony-a6700-cp subtype)";

    object_class_property_add_bool(oc, "cp-live-windows", sony_a7m4_cp_get_live_windows,
                                   sony_a7m4_cp_set_live_windows);
    object_class_property_set_description(oc, "cp-live-windows",
                                          "[model] CP-02: live CP MMU windows 0xC0000000..0xC7FFFFFF "
                                          "(WB RAM), 0xC8000000..0xCFFFFFFF (Device), "
                                          "0xD0000000..0xD3FFFFFF (RO Device trap; default: on)");
    object_class_property_add_bool(oc, "cp-memcfg4-device", sony_a7m4_cp_get_memcfg4_device,
                                   sony_a7m4_cp_set_memcfg4_device);
    object_class_property_set_description(oc, "cp-memcfg4-device",
                                          "[model] CP-03: map 0xD4000000..0xDFFFFFFF as Device "
                                          "log-only instead of RAM per live CP MMU (default: on)");

    object_class_property_add_bool(oc, "cp-keys", sony_a7m4_cp_get_keys,
                                   sony_a7m4_cp_set_keys);
    object_class_property_set_description(oc, "cp-keys",
                                          "[model] a7m4 M4: Backup map B GPIO key pins "
                                          "(" A7M4_CP_KEYS_RESET_HIGH "), TPU jog, ADC, and "
                                          "i2c0 touch 0x20 (default: off)");
    object_class_property_add_str(oc, "adc", sony_a7m4_cp_get_adc, sony_a7m4_cp_set_adc);
    object_class_property_set_description(oc, "adc",
                                          "runtime (qom-set): '<unit> <port> <value>' sets a CP "
                                          "pbl_adc result (mode dial, still/movie/S&Q collar)");
    object_class_property_add_str(oc, "gic-enabled", sony_a7m4_cp_get_gic_enabled, NULL);
    object_class_property_add_str(oc, "touch", sony_a7m4_cp_get_touch,
                                  sony_a7m4_cp_set_touch);
    object_class_property_set_description(oc, "touch",
                                          "runtime (qom-set): '<x> <y> press|release' sets touch "
                                          "point 0 of the i2c0 0x20 controller (needs cp-keys=on)");
    object_class_property_add_str(oc, "jog", sony_a7m4_cp_get_jog, sony_a7m4_cp_set_jog);
    object_class_property_set_description(oc, "jog",
                                          "runtime (qom-set): '<ch> <delta>' adds delta to the "
                                          "pbl_tpu channel counter 0xF100B014 + ch * 0x1000 "
                                          "(needs cp-keys=on)");
    object_class_property_add_str(oc, "key", sony_a7m4_cp_get_key, sony_a7m4_cp_set_key);
    object_class_property_set_description(oc, "key",
                                          "runtime (qom-set): '<name> press|release' for CP GPIO "
                                          "keys and front-word CAkey stand-in (needs cp-keys=on)");
    object_class_property_add_bool(oc, "cp-link-generic",
                                   a7m4_cp_link_generic_get, a7m4_cp_link_generic_set);
    object_class_property_set_description(oc, "cp-link-generic",
                                          "[a7m4] address-translating DMAC list copier over cp-link "
                                          "for the ILCE-7M4 ring geometry (default off)");
    object_class_property_add(oc, "cp-front-media-mask", "uint32",
                              sony_a7m4_cp_get_front_media_mask,
                              sony_a7m4_cp_set_front_media_mask, NULL, NULL);
    object_class_property_set_description(oc, "cp-front-media-mask",
                                          "[a7m4] Front sub-MCU RM present bitmask: bit 0 = RM1 "
                                          "(Slot 1 CFexpress), bit 1 = RM2 (Slot 2 SD), bit 2 = "
                                          "RM3 (Slot 1 SD); default 2");
}

static const TypeInfo sony_a7m4_cp_machine_type = {
    .name          = MACHINE_TYPE_NAME("sony-a7m4-cp"),
    .parent        = TYPE_SONY_A6700_CP_MACHINE,
    .instance_init = sony_a7m4_cp_instance_init,
    .class_init    = sony_a7m4_cp_class_init,
};

static void sony_a7m4_cp_machine_register(void)
{
    type_register_static(&a7m4_touch_info);
    type_register_static(&a7m4_nack_info);
    type_register_static(&sony_a7m4_cp_machine_type);
}

type_init(sony_a7m4_cp_machine_register)
