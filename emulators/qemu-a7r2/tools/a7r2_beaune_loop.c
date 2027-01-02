// SPDX-License-Identifier: GPL-2.0-or-later
/* Execute the 4.01 MBP inner loop in batches. Fetch the original instructions
 * from the mapped worker image. Calls and cold paths stay in Unicorn. */
#include <stdint.h>
#include <stdlib.h>
#include <unicorn/unicorn.h>

enum { START = 0x80018f8c, END = 0x8001941c, WIDTH = 3840, BLOCKS = 32400 };

typedef struct {
    const uint8_t *y;
    uint32_t analyzed, consumed, status, cost, seen, local[4096], bits[BLOCKS];
    uint8_t *ram;
    uc_hook hook;
    uint32_t row_costs[BLOCKS / (WIDTH / 16)];
    const uint16_t *motion;
} Loop;

static uint32_t read_reg(uc_engine *uc, int reg)
{
    uint32_t value = 0;
    uc_reg_read(uc, reg, &value);
    return value;
}

static void write_reg(uc_engine *uc, int reg, uint32_t value)
{
    uc_reg_write(uc, reg, &value);
}

/* The same 4x4 transform as intra_satd in the Python prologue. The
 * pass order and signs do not affect the sum of absolute coefficients. */
static inline void hadamard(int a, int b, int c, int d, int out[4])
{
    out[0] = a + b + c + d;
    out[1] = a + b - c - d;
    out[2] = a - b + c - d;
    out[3] = a - b - c + d;
}

static unsigned intra_satd(const uint8_t *p, int dc)
{
    unsigned total = 0;
    for (int y = 0; y < 16; y += 4) {
        for (int x = 0; x < 16; x += 4) {
            int rows[4][4];
            for (int i = 0; i < 4; ++i) {
                const uint8_t *q = p + (y + i) * WIDTH + x;
                hadamard(q[0] - dc, q[1] - dc, q[2] - dc, q[3] - dc, rows[i]);
            }
            for (int i = 0; i < 4; ++i) {
                int v[4];
                hadamard(rows[0][i], rows[1][i], rows[2][i], rows[3][i], v);
                total += abs(v[0]) + abs(v[1]) + abs(v[2]) + abs(v[3]);
            }
        }
    }
    return total >> 1;
}

static void measure(Loop *s)
{
    int n = s->analyzed++, col = n % 240;
    const uint8_t *p = s->y + 16 * (n / 240 * WIDTH + col);
    int sum = 0, dc = 0, activity = 0, cost = 0;
    for (int i = 0; i < 16; i++) {
        if (col) {
            dc += (p - 1)[i * WIDTH];
        }
        for (int j = 0; j < 16; j++) {
            sum += p[i * WIDTH + j];
        }
    }
    dc = col ? (dc + 8) / 16 : 128;
    int mean = (sum + 128) / 256;
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 16; j++) {
            int value = p[i * WIDTH + j];
            activity += abs(value - mean);
            cost += abs(value - dc);
        }
    }
    s->local[0x410] = activity ? intra_satd(p, dc) : 128 * abs(mean - dc);
    s->row_costs[n / 240] += s->local[0x410] >> 2;
    activity = (activity + 128) / 256;
    s->local[0x902] = activity;
    s->local[0x903] = mean;
    s->local[0x905] = activity > 64 ? 64 : activity;
    s->cost = s->motion ? s->motion[n] : (unsigned)cost;
}

static int port(Loop *s, uint32_t op, uint32_t *rt)
{
    unsigned key = op & 4095;

    if ((op & 0xfffff000) == 0x68006000) {
        if (key == 0x3d0 && !s->seen && s->analyzed == s->consumed + 4 &&
            s->analyzed < BLOCKS) {
            s->local[0x3d1] = s->bits[s->consumed++];
            s->seen = 1;
        } else if (key == 0x901 && s->seen == 2 && s->analyzed < BLOCKS) {
            measure(s);
            s->seen = 4 | 8 | 16;
        } else if (key == 0x404 && s->seen == 32) {
            s->seen = 64;
        } else if (key == 0x407 && s->seen == 64) {
            s->local[0x413] = s->cost;
            s->seen = 128 | 256;
        } else {
            goto fail;
        }
    } else if ((op & 0xffe0f000) == 0x68e00000) {
        unsigned flag;
        switch (key) {
        case 0x3d1: flag = 1; break;
        case 0x902: flag = 4; break;
        case 0x903: flag = 8; break;
        case 0x905: flag = 16; break;
        case 0x410: flag = 128; break;
        case 0x413: flag = 256; break;
        default: goto fail;
        }
        if (!(s->seen & flag)) {
            goto fail;
        }
        s->seen ^= flag;
        if (!s->seen) {
            s->seen = flag == 1 ? 2 : flag <= 16 ? 32 : 0;
        }
        *rt = s->local[key];
    } else if ((op & 0xffe0f000) == 0xb0e00000) {
        s->local[key] = *rt;
    } else {
        goto fail;
    }
    return 1;
fail:
    return 0;
}

static uint32_t load32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static int in_loop(uint32_t pc)
{
    return (pc >= START && pc < END) ||
           (pc >= 0x800198f4 && pc < 0x800199ec) ||
           (pc >= 0x80019c28 && pc < 0x80019d08);
}

static void service(uc_engine *uc, uint64_t address, uint32_t size, void *opaque)
{
    Loop *s = opaque;
    uint32_t pc = address, target = 0, r[32] = {0};
    unsigned budget = 14000000;
    uint64_t acc = ((uint64_t)read_reg(uc, UC_MIPS_REG_HI) << 32) |
                   read_reg(uc, UC_MIPS_REG_LO);
    for (int i = 1; i < 32; i++) {
        r[i] = read_reg(uc, UC_MIPS_REG_0 + i);
    }
    if (!s->y || !s->ram || pc % 4 || !in_loop(pc)) {
        goto fail;
    }
    while (in_loop(pc)) {
        if (!budget--) {
            goto fail;
        }
        uint32_t op = load32(s->ram + (pc & 0x1fffffff));
        unsigned kind = op >> 26, rt = (op >> 16) & 31;
        unsigned rd = (op >> 11) & 31, shift = (op >> 6) & 31;
        uint32_t a = r[(op >> 21) & 31], b = r[rt];
        uint32_t imm = (int16_t)op, next = target ? target : pc + 4;
        target = 0;
        switch (kind) {
        case 0:
            switch (op & 63) {
            case 0: r[rd] = b << shift; break;
            case 2: r[rd] = b >> shift; break;
            case 6: r[rd] = b >> (a & 31); break;
            case 7: r[rd] = (int32_t)b >> (a & 31); break;
            case 10: if (!b) r[rd] = a; break;
            case 11: if (b) r[rd] = a; break;
            case 18: r[rd] = acc; break;
            case 19: acc = (acc & 0xffffffff00000000ULL) | a; break;
            case 24: acc = (int64_t)(int32_t)a * (int32_t)b; break;
            case 26: {
                int64_t x = (int32_t)a, y = (int32_t)b;
                if (!y) goto fail;
                acc = (uint64_t)(x % y) << 32 | (uint32_t)(x / y);
                break;
            }
            case 28: acc += (int64_t)(int32_t)a * (int32_t)b; break;
            case 33: r[rd] = a + b; break;
            case 35: r[rd] = a - b; break;
            case 36: r[rd] = a & b; break;
            case 37: r[rd] = a | b; break;
            case 43: r[rd] = a < b; break;
            case 44: r[rd] = (int32_t)a > (int32_t)b ? a : b; break;
            case 45: r[rd] = (int32_t)a < (int32_t)b ? a : b; break;
            case 46: acc -= (int64_t)(int32_t)a * (int32_t)b; break;
            default: goto fail;
            }
            break;
        case 2:
            target = ((pc + 4) & 0xf0000000) | ((op & 0x3ffffff) << 2);
            break;
        case 4: case 5: case 20:
            if ((a == b) != (kind == 5)) {
                target = pc + 4 + imm * 4;
            } else if (kind == 20) {
                next += 4;  /* BEQL annuls the slot on fall-through. */
            }
            break;
        case 9: r[rt] = a + imm; break;
        case 11: r[rt] = a < imm; break;
        case 12: r[rt] = a & (op & 65535); break;
        case 13: r[rt] = a | (op & 65535); break;
        case 14: r[rt] = a ^ (op & 65535); break;
        case 15: r[rt] = op << 16; break;
        case 26: case 44:
            if (!port(s, op, &r[rt])) goto fail;
            break;
        case 31:
            if ((op & 63) || shift + rd >= 32) goto fail;
            r[rt] = (a >> shift) & (UINT32_MAX >> (31 - rd));
            break;
        case 32: case 35: case 36: case 37: case 41: case 43: {
            /* Only worker data, stack and job RAM. Never MMIO or text. */
            uint32_t addr = a + imm;
            if (addr < 0x8002f000 || addr > 0x803ffffc) goto fail;
            uint8_t *p = s->ram + (addr & 0x1fffffff);
            if (kind == 32 || kind == 36) {
                r[rt] = kind == 32 ? (int8_t)*p : *p;
            } else if (kind == 37 || kind == 41) {
                if (addr & 1) goto fail;
                if (kind == 37) {
                    r[rt] = p[0] << 8 | p[1];
                } else {
                    p[0] = b >> 8;
                    p[1] = b;
                }
            } else {
                if (addr & 3) goto fail;
                if (kind == 35) {
                    r[rt] = load32(p);
                } else {
                    p[0] = b >> 24;
                    p[1] = b >> 16;
                    p[2] = b >> 8;
                    p[3] = b;
                }
            }
            break;
        }
        default: goto fail;
        }
        r[0] = 0;
        pc = next;
    }
    if (target) goto fail;
    for (int i = 1; i < 32; i++) {
        write_reg(uc, UC_MIPS_REG_0 + i, r[i]);
    }
    write_reg(uc, UC_MIPS_REG_LO, acc);
    write_reg(uc, UC_MIPS_REG_HI, acc >> 32);
    write_reg(uc, UC_MIPS_REG_PC, pc);
    return;
fail:
    s->status = pc;
    uc_emu_stop(uc);
}

int install_loop(uc_engine *uc, Loop *s, size_t length)
{
    if (length != sizeof(*s)) {
        return -1;
    }
    return uc_hook_add(uc, &s->hook, UC_HOOK_CODE, service, s, START, END - 1);
}

/* Keep normal instructions in Unicorn. Only cross the Python FFI for
 * extension opcodes and their associated branch delay slots. */
typedef struct {
    uint64_t first;
    size_t words;
    const uint8_t *sites;
    void (*dispatch)(uint64_t);
    uc_hook hook;
} Filter;

static void filter_site(uc_engine *uc, uint64_t pc, uint32_t size, void *opaque)
{
    const Filter *f = opaque;
    size_t i = (pc - f->first) / 4;
    if (size != 4 || pc % 4 || i >= f->words) {
        uc_emu_stop(uc);
    } else if (f->sites[i]) {
        f->dispatch(pc);
    }
}

int install_filter(uc_engine *uc, Filter *f, size_t length)
{
    if (length != sizeof(*f) || !f->sites || !f->dispatch ||
        !f->words || f->words > 0x40000 || f->first % 4) {
        return -1;
    }
    return uc_hook_add(uc, &f->hook, UC_HOOK_CODE, filter_site, f,
                       f->first, f->first + 4 * (f->words - 1));
}
