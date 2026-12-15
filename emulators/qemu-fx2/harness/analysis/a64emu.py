# Tiny AArch64 interpreter over objdump text, for probing converter helpers.
import re, struct, sys
M64 = (1 << 64) - 1
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
FW = REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
FILE = open(FW, 'rb').read()
INS = {}
for ln in open(sys.argv[1] if len(sys.argv) > 1 and sys.argv[1].endswith('.dis') else
              __import__("os").path.join(__import__("os").path.dirname(__import__("os").path.abspath(__file__)), "emu_range.dis")):
    m = re.match(r'\s*([0-9a-f]+):\s*\t(\S+)\s*(.*)', ln)
    if m:
        ops = m.group(3).split('//')[0].strip()
        INS[int(m.group(1), 16)] = (m.group(2), ops)

class Fatal(Exception): pass
class Unsup(Exception): pass

def split_ops(s):
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch == '[': depth += 1
        if ch == ']': depth -= 1
        if ch == ',' and depth == 0:
            out.append(cur.strip()); cur = ''
        else: cur += ch
    if cur.strip(): out.append(cur.strip())
    return out

def sx(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v

class CPU:
    def __init__(self, stubs=None, fatal=(0x39496fc,), log_calls=None):
        self.r = [0] * 31; self.sp = 0x7f000000; self.mem = {}
        self.n = self.z = self.c = self.v = 0
        self.stubs = stubs or {}; self.fatal = set(fatal); self.unknown = set()
        self.last_bl = []
    def rd8(self, a):
        if a in self.mem: return self.mem[a]
        if 0 <= a < len(FILE): return FILE[a]
        return 0
    def rd(self, a, n): return int.from_bytes(bytes(self.rd8(a + i) for i in range(n)), 'little')
    def wr(self, a, n, v):
        for i in range(n): self.mem[a + i] = (v >> (8 * i)) & 0xff
    def reg(self, s):
        if s in ('xzr', 'wzr'): return 0
        if s == 'sp': return self.sp
        if s == 'wsp': return self.sp & 0xffffffff
        v = self.r[int(s[1:])]
        return v & 0xffffffff if s[0] == 'w' else v
    def setr(self, s, v):
        if s in ('xzr', 'wzr'): return
        if s in ('sp', 'wsp'): self.sp = v & M64; return
        self.r[int(s[1:])] = v & (0xffffffff if s[0] == 'w' else M64)
    def imm(self, s): return int(s.lstrip('#'), 0)
    def width(self, s): return 32 if s[0] == 'w' else 64
    def operand2(self, ops, i):
        # ops[i] register/imm with optional extend/shift ops[i+1]
        a = ops[i]
        v = self.imm(a) if a.startswith('#') else self.reg(a)
        if len(ops) > i + 1:
            ex = ops[i + 1].split()
            kind = ex[0]; sh = self.imm(ex[1]) if len(ex) > 1 else 0
            if kind == 'lsl': v = v << sh
            elif kind == 'lsr': v = v >> sh
            elif kind == 'asr': v = sx(v, self.width(a)) >> sh
            elif kind == 'uxtb': v = (v & 0xff) << sh
            elif kind == 'uxth': v = (v & 0xffff) << sh
            elif kind == 'uxtw': v = (v & 0xffffffff) << sh
            elif kind == 'sxtb': v = sx(v, 8) << sh
            elif kind == 'sxth': v = sx(v, 16) << sh
            elif kind == 'sxtw': v = sx(v, 32) << sh
            elif kind == 'uxtx' or kind == 'sxtx': v = v << sh
            else: raise Unsup(kind)
        return v
    def addr(self, ops, k):
        # returns (address, writeback_reg, writeback_value)
        m = ops[k]
        pre = m.endswith('!')
        inner = m.strip('!').strip('[]')
        parts = [p.strip() for p in inner.split(',')]
        base = self.reg(parts[0])
        if len(parts) == 1: off = 0
        elif parts[1].startswith('#'): off = self.imm(parts[1])
        else:
            off = self.reg(parts[1])
            if len(parts) > 2:
                ex = parts[2].split(); sh = self.imm(ex[1]) if len(ex) > 1 else 0
                if ex[0] == 'uxtw': off = (off & 0xffffffff) << sh
                elif ex[0] == 'sxtw': off = sx(off, 32) << sh
                elif ex[0] == 'lsl': off = off << sh
                else: raise Unsup(ex[0])
        if len(ops) > k + 1:  # post-index
            return base, parts[0], base + self.imm(ops[k + 1])
        a = (base + off) & M64
        if pre: return a, parts[0], a
        return a, None, None
    def flags_sub(self, a, b, bits):
        m = (1 << bits) - 1; a &= m; b &= m
        r = (a - b) & m
        self.n = r >> (bits - 1); self.z = int(r == 0); self.c = int(a >= b)
        self.v = int(((a ^ b) & (a ^ r)) >> (bits - 1) & 1)
        return r
    def flags_add(self, a, b, bits):
        m = (1 << bits) - 1; a &= m; b &= m
        r = (a + b)
        self.c = int(r > m); r &= m
        self.n = r >> (bits - 1); self.z = int(r == 0)
        self.v = int((~(a ^ b) & (a ^ r)) >> (bits - 1) & 1)
        return r
    def cond(self, c):
        n, z, cc, v = self.n, self.z, self.c, self.v
        return {'eq': z, 'ne': not z, 'hs': cc, 'cs': cc, 'lo': not cc, 'cc': not cc, 'mi': n, 'pl': not n,
                'vs': v, 'vc': not v, 'hi': cc and not z, 'ls': not cc or z, 'ge': n == v, 'lt': n != v,
                'gt': not z and n == v, 'le': z or n != v, 'al': 1}[c]
    def run(self, pc, maxsteps=200000):
        RET = 0xdead0000
        self.r[30] = RET
        steps = 0
        while pc != RET:
            steps += 1
            if steps > maxsteps: raise Unsup('steps')
            if pc in self.fatal: raise Fatal([hex(a)+'->'+hex(b) for a,b in self.last_bl[-3:]])
            if pc in self.stubs:
                self.stubs[pc](self); pc = self.r[30]; continue
            if pc not in INS:
                self.unknown.add(pc); self.r[0] = 0; pc = self.r[30]; continue
            mn, opstr = INS[pc]
            ops = split_ops(opstr)
            npc = pc + 4
            try:
                npc = self.step(pc, mn, ops, npc)
            except (ValueError, IndexError, KeyError) as e:
                raise Unsup(f'{pc:x} {mn} {opstr} {e}')
            pc = npc
    def step(self, pc, mn, ops, npc):
        R = self.reg; S = self.setr
        tgt = lambda s: int(s, 16)
        if mn == 'nop': return npc
        if mn == 'b': return tgt(ops[0])
        if mn.startswith('b.'): return tgt(ops[0]) if self.cond(mn[2:]) else npc
        if mn == 'bl':
            t = tgt(ops[0])
            self.last_bl.append((pc, t)); self.last_bl = self.last_bl[-8:]
            if t in self.fatal: raise Fatal((pc, t))
            self.r[30] = npc; return t
        if mn == 'blr': self.r[30] = npc; return R(ops[0])
        if mn == 'br': return R(ops[0])
        if mn == 'ret': return self.r[30]
        if mn == 'cbz': return tgt(ops[1]) if R(ops[0]) == 0 else npc
        if mn == 'cbnz': return tgt(ops[1]) if R(ops[0]) != 0 else npc
        if mn == 'tbz': return tgt(ops[2]) if not (R(ops[0]) >> self.imm(ops[1]) & 1) else npc
        if mn == 'tbnz': return tgt(ops[2]) if (R(ops[0]) >> self.imm(ops[1]) & 1) else npc
        if mn == 'adrp' or mn == 'adr': S(ops[0], tgt(ops[1])); return npc
        if mn == 'mov':
            S(ops[0], self.imm(ops[1]) if ops[1].startswith('#') else R(ops[1])); return npc
        if mn == 'movk':
            sh = self.imm(ops[2].split()[1]) if len(ops) > 2 else 0
            v = R(ops[0]) & ~(0xffff << sh) | (self.imm(ops[1]) << sh); S(ops[0], v); return npc
        if mn == 'movn': S(ops[0], ~self.imm(ops[1])); return npc
        if mn in ('add', 'sub', 'adds', 'subs', 'cmp', 'cmn'):
            bits = self.width(ops[0])
            if mn in ('cmp', 'cmn'):
                a = R(ops[0]); b = self.operand2(ops, 1)
                (self.flags_sub if mn == 'cmp' else self.flags_add)(a, b, bits); return npc
            a = R(ops[1]); b = self.operand2(ops, 2)
            if mn == 'add': S(ops[0], a + b)
            elif mn == 'sub': S(ops[0], a - b)
            elif mn == 'adds': S(ops[0], self.flags_add(a, b, bits))
            else: S(ops[0], self.flags_sub(a, b, bits))
            return npc
        if mn == 'neg': S(ops[0], -self.operand2(ops, 1)); return npc
        if mn in ('and', 'orr', 'eor', 'ands', 'tst', 'bic', 'orn'):
            bits = self.width(ops[0]); m = (1 << bits) - 1
            if mn == 'tst': a, b = R(ops[0]), self.operand2(ops, 1)
            else: a, b = R(ops[1]), self.operand2(ops, 2)
            r = {'and': a & b, 'ands': a & b, 'tst': a & b, 'orr': a | b, 'eor': a ^ b, 'bic': a & ~b, 'orn': a | ~b}[mn] & m
            if mn in ('ands', 'tst'):
                self.n = r >> (bits - 1); self.z = int(r == 0); self.c = self.v = 0
            if mn != 'tst': S(ops[0], r)
            return npc
        if mn in ('lsl', 'lsr', 'asr'):
            bits = self.width(ops[0]); a = R(ops[1])
            sh = self.imm(ops[2]) if ops[2].startswith('#') else R(ops[2]) % bits
            r = a << sh if mn == 'lsl' else (a >> sh if mn == 'lsr' else sx(a, bits) >> sh)
            S(ops[0], r); return npc
        if mn in ('uxtb', 'uxth', 'sxtb', 'sxth', 'sxtw'):
            v = R(ops[1]); b = {'b': 8, 'h': 16, 'w': 32}[mn[-1]]
            S(ops[0], sx(v, b) if mn[0] == 's' else v & ((1 << b) - 1)); return npc
        if mn in ('ubfx', 'sbfx', 'ubfiz', 'sbfiz', 'bfi', 'bfxil'):
            v = R(ops[1]); lsb = self.imm(ops[2]); w = self.imm(ops[3]); m = (1 << w) - 1
            if mn == 'ubfx': S(ops[0], (v >> lsb) & m)
            elif mn == 'sbfx': S(ops[0], sx((v >> lsb) & m, w))
            elif mn == 'ubfiz': S(ops[0], (v & m) << lsb)
            elif mn == 'sbfiz': S(ops[0], sx(v & m, w) << lsb)
            elif mn == 'bfi': S(ops[0], R(ops[0]) & ~(m << lsb) | ((v & m) << lsb))
            else: S(ops[0], R(ops[0]) & ~m | ((v >> lsb) & m))
            return npc
        if mn in ('mul', 'madd', 'msub', 'udiv', 'sdiv', 'smull', 'umull'):
            bits = self.width(ops[0]); a = R(ops[1]); b = R(ops[2])
            if mn == 'mul': S(ops[0], a * b)
            elif mn == 'madd': S(ops[0], R(ops[3]) + a * b)
            elif mn == 'msub': S(ops[0], R(ops[3]) - a * b)
            elif mn == 'udiv': S(ops[0], a // b if b else 0)
            elif mn == 'sdiv':
                sa, sb = sx(a, bits), sx(b, bits); S(ops[0], int(sa / sb) if sb else 0)
            elif mn == 'smull': S(ops[0], sx(a, 32) * sx(b, 32))
            else: S(ops[0], a * b)
            return npc
        if mn in ('csel', 'csinc', 'csinv', 'csneg'):
            c = self.cond(ops[3]); a = R(ops[1]); b = R(ops[2])
            if not c:
                b = {'csel': b, 'csinc': b + 1, 'csinv': ~b, 'csneg': -b}[mn]
            S(ops[0], a if c else b); return npc
        if mn in ('cset', 'csetm'):
            c = self.cond(ops[1]); S(ops[0], (1 if mn == 'cset' else -1) if c else 0); return npc
        if mn in ('cinc',):
            S(ops[0], R(ops[1]) + (1 if self.cond(ops[2]) else 0)); return npc
        if mn in ('ccmp', 'ccmn'):
            if self.cond(ops[3]):
                bits = self.width(ops[0]); b = self.operand2(ops, 1)
                (self.flags_sub if mn == 'ccmp' else self.flags_add)(R(ops[0]), b, bits)
            else:
                nzcv = self.imm(ops[2]); self.n, self.z, self.c, self.v = nzcv >> 3 & 1, nzcv >> 2 & 1, nzcv >> 1 & 1, nzcv & 1
            return npc
        LD = {'ldrb': (1, 0), 'ldurb': (1, 0), 'ldrh': (2, 0), 'ldurh': (2, 0), 'ldrsb': (1, 1), 'ldursb': (1, 1),
              'ldrsh': (2, 1), 'ldursh': (2, 1), 'ldrsw': (4, 1), 'ldursw': (4, 1)}
        ST = {'strb': 1, 'sturb': 1, 'strh': 2, 'sturh': 2}
        if mn in LD or mn in ('ldr', 'ldur'):
            if mn in LD: n, sg = LD[mn]
            else: n, sg = (4 if ops[0][0] == 'w' else 8), 0
            if ops[1].startswith('0x') or not ops[1].startswith('['):  # literal
                a = int(ops[1], 16); wb = None
            else: a, wb, wv = self.addr(ops, 1)
            v = self.rd(a, n)
            if sg: v = sx(v, 8 * n)
            S(ops[0], v)
            if wb: S(wb, wv)
            return npc
        if mn in ST or mn in ('str', 'stur'):
            n = ST.get(mn) or (4 if ops[0][0] == 'w' else 8)
            a, wb, wv = self.addr(ops, 1); self.wr(a, n, R(ops[0]))
            if wb: S(wb, wv)
            return npc
        if mn in ('stp', 'ldp'):
            n = 4 if ops[0][0] == 'w' else 8
            a, wb, wv = self.addr(ops, 2)
            if mn == 'stp': self.wr(a, n, R(ops[0])); self.wr(a + n, n, R(ops[1]))
            else: S(ops[0], self.rd(a, n)); S(ops[1], self.rd(a + n, n))
            if wb: S(wb, wv)
            return npc
        raise Unsup(f'{pc:x} {mn} {ops}')

def nop(c): c.r[0] = 0
STUBS = {0x3a38600: nop, 0x3a2207c: nop, 0x1990c50: nop, 0x19914e0: nop}
