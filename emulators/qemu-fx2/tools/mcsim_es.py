#!/usr/bin/env python3
"""Write the fake H.264 elementary stream the cp_responder plugin's mcsim= encoder copies into
the firmware's ES ring: a list of NAL units, each with a 4-byte big-endian length (MP4 style).

Order in the file: SPS, PPS, IDR, then P slices with frame_num 1..15 (one GOP = 16 frames).
The IDR is a flat mid-gray picture (every macroblock I_16x16, DC prediction, no residual: one
byte 0x27 per macroblock); every P slice skips all macroblocks. Nothing is encoded from real
pictures. Assumptions [not checked against the camera's own streams]: High profile, level 5.1,
4:2:0 8-bit, CAVLC, pic_order_cnt_type 2, no VUI; the size defaults to 3840x2160 (XAVC S 4K).

With --intra the 15 frames after the IDR are non-IDR I slices (the same flat gray picture), for
XAVC S-I, whose writer and track are intra-only; shortcut: still one SPS for High 4:2:0 8-bit
while the camera writes High 4:2:2 Intra into the avcC, upgrade if a decoder rejects it.

With --si the stream matches the XAVC S-I mode the camera writes into the avcC: High 4:2:2 Intra
(profile 122, constraint_set3), 4:2:2 10-bit, and all 16 frames are IDR pictures (Intra profiles
allow only IDR), idr_pic_id alternating 0/1 so adjacent IDRs differ; DC prediction with no
neighbours gives the 10-bit mid-gray 512. [Real S-I AUs also carry AUD/SEI NALs; not modelled.]

With --hevc the stream is H.265 for XAVC HS (the cp_responder plugin sees 19 NALs starting with a
VPS and feeds group A = VPS of the type-4 VideoInfo): VPS, SPS, PPS, a flat mid-gray IDR_W_RADL
picture, then TRAIL_R P pictures 1..15 in which every CTU is skipped (merge, zero motion). Main 10
4:2:0 by default (profile 2, the mode libmpr writes into the hvcC for 4K 4:2:0 10-bit); --422 gives
Main 4:2:2 10 (profile 4, RExt flags max_12bit/max_10bit/max_422chroma/lower_bit_rate, as in the
camera's hvcC constraint bytes bd 08). High tier; --level <general_level_idc> (default 153 = 5.1,
which libmpr uses at 50p/59.94p; 150 at 24/25/30p, 156 at 100p/119.88p). Coded 3840x2176 with a
16-row conformance window (64x64 CTUs = minimum CU, so no CU split flags and no partial CTU),
max TU 32 (the 64x64 intra CU splits into four TUs by inference), SAO, deblocking, AMP, PCM, TMVP
and scaling lists off; slice data is CABAC (the arithmetic coder below, tables from H.264/H.265
clause 9.3). Every IDR CU is intra 2Nx2N, planar (MPM 0), chroma mode 4, no residual, which
predicts 512 everywhere. One short-term RPS {-1} per P slice, MaxNumMergeCand 1. [Real HS AUs
also carry AUD/SEI NALs and use smaller CTU splits; not modelled.]

With --422 (without --hevc) the long-GOP stream above (IDR + 15 skipped P slices) is High 4:2:2
(profile 122, constraint byte 0), chroma_format_idc 2, 10-bit luma and chroma: the profile, chroma
format and bit depths libmpr writes into the avcC header for the XAVC S 4:2:2 10bit settings (4K
140M/200M, FHD 50M 4:2:2). --level <level_idc> sets the H.264 level_idc (default 51); libmpr's
avcC level follows the mode (measured: 4K 25p 51, 4K 50p/59.94p 52, FHD 25p 41, FHD 50p/59.94p 42,
FHD 100p/119.88p 51), so pass the mode's level to make avcC and SPS equal. [The ES SPS is what a
decoder uses; the avcC SPS/PPS bytes are copied from the ES, its header bytes come from the mode.]

usage: mcsim_es.py <out> [width height] [--intra | --si | --422] [--level n]
       mcsim_es.py <out> [width height] --hevc [--422] [--level n]
"""
import sys


class Bits:
    def __init__(self):
        self.b = []

    def u(self, n, v):
        self.b += [(v >> (n - 1 - i)) & 1 for i in range(n)]

    def ue(self, v):
        v += 1
        n = v.bit_length()
        self.u(n - 1, 0)
        self.u(n, v)

    def se(self, v):
        self.ue(2 * v - 1 if v > 0 else -2 * v)

    def rbsp(self, stop=True):
        if stop:                           # CABAC slices end with the coder's flush bits instead
            self.u(1, 1)
        while len(self.b) % 8:
            self.b.append(0)
        raw = bytes(int("".join(map(str, self.b[i:i + 8])), 2) for i in range(0, len(self.b), 8))
        out, zeros = bytearray(), 0
        for c in raw:                      # emulation prevention
            if zeros >= 2 and c <= 3:
                out.append(3)
                zeros = 0
            out.append(c)
            zeros = zeros + 1 if c == 0 else 0
        return bytes(out)


def nal(ref, typ, bits):
    return bytes([ref << 5 | typ]) + bits.rbsp()


RANGE_LPS = [
    (128, 176, 208, 240), (128, 167, 197, 227), (128, 158, 187, 216), (123, 150, 178, 205),
    (116, 142, 169, 195), (111, 135, 160, 185), (105, 128, 152, 175), (100, 122, 144, 166),
    (95, 116, 137, 158), (90, 110, 130, 150), (85, 104, 123, 142), (81, 99, 117, 135),
    (77, 94, 111, 128), (73, 89, 105, 122), (69, 85, 100, 116), (66, 80, 95, 110),
    (62, 76, 90, 104), (59, 72, 86, 99), (56, 69, 81, 94), (53, 65, 77, 89),
    (51, 62, 73, 85), (48, 59, 69, 80), (46, 56, 66, 76), (43, 53, 63, 72),
    (41, 50, 59, 69), (39, 48, 56, 65), (37, 45, 54, 62), (35, 43, 51, 59),
    (33, 41, 48, 56), (32, 39, 46, 53), (30, 37, 43, 50), (29, 35, 41, 48),
    (27, 33, 39, 45), (26, 31, 37, 43), (24, 30, 35, 41), (23, 28, 33, 39),
    (22, 27, 32, 37), (21, 26, 30, 35), (20, 24, 29, 33), (19, 23, 27, 31),
    (18, 22, 26, 30), (17, 21, 25, 28), (16, 20, 23, 27), (15, 19, 22, 25),
    (14, 18, 21, 24), (14, 17, 20, 23), (13, 16, 19, 22), (12, 15, 18, 21),
    (12, 14, 17, 20), (11, 14, 16, 19), (11, 13, 15, 18), (10, 12, 15, 17),
    (10, 12, 14, 16), (9, 11, 13, 15), (9, 11, 12, 14), (8, 10, 12, 14),
    (8, 9, 11, 13), (7, 9, 11, 12), (7, 9, 10, 12), (7, 8, 10, 11),
    (6, 8, 9, 11), (6, 7, 9, 10), (6, 7, 8, 9), (2, 2, 2, 2)]
TRANS_LPS = [0, 0, 1, 2, 2, 4, 4, 5, 6, 7, 8, 9, 9, 11, 11, 12, 13, 13, 15, 15, 16, 16, 18, 18,
             19, 19, 21, 21, 22, 22, 23, 24, 24, 25, 26, 26, 27, 27, 28, 29, 29, 30, 30, 30, 31,
             32, 32, 33, 33, 33, 34, 34, 35, 35, 35, 36, 36, 36, 37, 37, 37, 38, 38, 63]


class Cabac:
    """H.265 9.3.4.3 arithmetic encoder (same engine as H.264), appending to a Bits object."""

    def __init__(self, bits, qp=26):
        self.w, self.qp = bits, qp
        self.low, self.rng, self.first, self.outstanding = 0, 510, True, 0

    def ctx(self, init):                   # 9.3.2.2 context initialisation from initValue
        m, n = (init >> 4) * 5 - 45, ((init & 15) << 3) - 16
        pre = min(max(((m * self.qp) >> 4) + n, 1), 126)
        return [pre - 64, 1] if pre > 63 else [63 - pre, 0]

    def put(self, b):
        if self.first:
            self.first = False
        else:
            self.w.u(1, b)
        while self.outstanding:
            self.w.u(1, 1 - b)
            self.outstanding -= 1

    def renorm(self):
        while self.rng < 256:
            if self.low < 256:
                self.put(0)
            elif self.low >= 512:
                self.low -= 512
                self.put(1)
            else:
                self.low -= 256
                self.outstanding += 1
            self.rng <<= 1
            self.low <<= 1

    def bin(self, c, b):
        lps = RANGE_LPS[c[0]][(self.rng >> 6) & 3]
        self.rng -= lps
        if b != c[1]:
            self.low += self.rng
            self.rng = lps
            if c[0] == 0:
                c[1] = 1 - c[1]
            c[0] = TRANS_LPS[c[0]]
        else:
            c[0] = min(c[0] + 1, 62)
        self.renorm()

    def bypass(self, b):
        self.low = (self.low << 1) + (self.rng if b else 0)
        if self.low >= 1024:
            self.put(1)
            self.low -= 1024
        elif self.low < 512:
            self.put(0)
        else:
            self.low -= 512
            self.outstanding += 1

    def term(self, b):                     # end_of_slice_segment_flag; 1 also flushes
        self.rng -= 2
        if not b:
            self.renorm()
            return
        self.low += self.rng
        self.rng = 2
        self.renorm()
        self.put((self.low >> 9) & 1)
        self.w.u(2, ((self.low >> 7) & 3) | 1)   # the | 1 is rbsp_stop_one_bit


def hevc(w, h, c422, level):
    """VPS, SPS, PPS, IDR, TRAIL_R P1..P15 (see the module docstring)."""
    ch = (h + 63) // 64 * 64                 # coded height, whole 64x64 CTUs
    ctus = (w // 64) * (ch // 64)
    assert w % 64 == 0 and (ch - h) % 2 == 0

    def hnal(typ, bits, stop=True):
        return bytes([typ << 1, 1]) + bits.rbsp(stop)

    def ptl(b):
        b.u(2, 0); b.u(1, 1); b.u(5, 4 if c422 else 2)         # profile space, High tier, profile
        b.u(32, 1 << (31 - (4 if c422 else 2)))                 # compatibility flag j = profile
        b.u(1, 1); b.u(1, 0); b.u(1, 1); b.u(1, 1)              # progressive, !interlaced, non-packed, frame-only
        if c422:   # max_12bit max_10bit !max_8bit max_422 !max_420 !mono !intra !one_pic lower_bit_rate
            b.u(9, 0b110100001); b.u(34, 0)
        else:
            b.u(43, 0)
        b.u(1, 0); b.u(8, level)                                # inbld/reserved, general_level_idc

    v = Bits()
    v.u(4, 0); v.u(1, 1); v.u(1, 1); v.u(6, 0); v.u(3, 0); v.u(1, 1); v.u(16, 0xffff)
    ptl(v)
    v.u(1, 1); v.ue(1); v.ue(0); v.ue(0)                         # DPB 2 (current + 1 ref), no reorder
    v.u(6, 0); v.ue(0); v.u(1, 0); v.u(1, 0)                     # max layer id, 1 layer set, no timing, no ext
    s = Bits()
    s.u(4, 0); s.u(3, 0); s.u(1, 1)
    ptl(s)
    s.ue(0); s.ue(2 if c422 else 1); s.ue(w); s.ue(ch)           # sps id, chroma_format_idc, coded size
    s.u(1, 1); s.ue(0); s.ue(0); s.ue(0); s.ue((ch - h) // (1 if c422 else 2))  # crop (SubHeightC units)
    s.ue(2); s.ue(2); s.ue(4)                                    # 10-bit luma/chroma, 8-bit POC lsb
    s.u(1, 1); s.ue(1); s.ue(0); s.ue(0)                         # DPB 2, no reorder
    s.ue(3); s.ue(0); s.ue(0); s.ue(3)                           # CB 64..64, TB 4..32
    s.ue(0); s.ue(0)                                             # transform hierarchy depth inter/intra
    for _ in range(4):
        s.u(1, 0)                                                # scaling list, AMP, SAO, PCM off
    s.ue(0); s.u(1, 0); s.u(1, 0); s.u(1, 0); s.u(1, 0); s.u(1, 0)  # no SPS RPS, no LT, no TMVP,
    #                                                            no strong smoothing, no VUI, no ext
    p = Bits()
    p.ue(0); p.ue(0); p.u(1, 0); p.u(1, 0); p.u(3, 0); p.u(1, 0); p.u(1, 0)
    p.ue(0); p.ue(0); p.se(0); p.u(1, 0); p.u(1, 0); p.u(1, 0)   # 1 ref, qp 26, no cip/tskip/cuqpd
    p.se(0); p.se(0); p.u(1, 0); p.u(1, 0); p.u(1, 0); p.u(1, 0)  # chroma qp, no weighted, no bypass
    p.u(1, 0); p.u(1, 0); p.u(1, 0)                              # no tiles, no wpp, no cross-slice LF
    p.u(1, 1); p.u(1, 0); p.u(1, 1)                              # deblocking control: disabled
    p.u(1, 0); p.u(1, 0); p.ue(0); p.u(1, 0); p.u(1, 0)          # no scaling list, no list mod, ...

    def slice_(fn):
        b = Bits()
        b.u(1, 1)                                                # first_slice_segment_in_pic
        if fn == 0:
            b.u(1, 0)                                            # no_output_of_prior_pics
        b.ue(0); b.ue(2 if fn == 0 else 1)                       # pps 0, slice_type I / P
        if fn:
            b.u(8, fn); b.u(1, 0); b.ue(1); b.ue(0); b.ue(0); b.u(1, 1)   # POC lsb, RPS {-1 used}
            b.u(1, 0); b.ue(4)                                   # no ref idx override, 1 merge cand
        b.se(0)                                                  # slice_qp_delta
        b.u(1, 1)                                                # byte_alignment()
        while len(b.b) % 8:
            b.u(1, 0)
        c = Cabac(b)
        if fn == 0:   # initType 0 values: part_mode 184, prev_intra_luma_pred 184, chroma 63,
            part, prev, chroma, cbfc, cbfl = (c.ctx(184), c.ctx(184), c.ctx(63), c.ctx(94),
                                              c.ctx(111))        # cbf_cb/cr[0] 94, cbf_luma[0] 111
        else:         # initType 1: cu_skip_flag 197, 185, 201
            skip = [c.ctx(197), c.ctx(185), c.ctx(201)]
        for i in range(ctus):
            x, y = i % (w // 64), i // (w // 64)
            if fn == 0:
                c.bin(part, 1)                                   # PART_2Nx2N
                c.bin(prev, 1); c.bypass(0)                      # MPM, mpm_idx 0 = planar
                c.bin(chroma, 0)                                 # intra_chroma_pred_mode 4
                c.bin(cbfc, 0); c.bin(cbfc, 0)                   # cbf_cb, cbf_cr at depth 0
                for _ in range(4):
                    c.bin(cbfl, 0)                               # cbf_luma of each 32x32 TU
            else:
                c.bin(skip[(x > 0) + (y > 0)], 1)                # cu_skip_flag (neighbours skipped)
            c.term(i == ctus - 1)
        return hnal(19 if fn == 0 else 1, b, stop=False)
    return [hnal(32, v), hnal(33, s), hnal(34, p)] + [slice_(fn) for fn in range(16)]


def main():
    si = "--si" in sys.argv
    intra = si or "--intra" in sys.argv
    argv = sys.argv[1:]
    usage = __doc__.split("usage: ")[1]
    level = None                           # default: 153 (HEVC) / 51 (H.264)
    args, i = [], 0
    while i < len(argv):                   # any unknown flag or incomplete argument: usage, no output file
        a = argv[i]
        if a == "--level":
            if i + 1 == len(argv) or not (argv[i + 1].isascii() and argv[i + 1].isdigit()):
                sys.exit(usage)
            level = int(argv[i + 1]); i += 2; continue
        if a.startswith("-") and a not in ("--intra", "--si", "--hevc", "--422"):
            sys.exit(usage)
        if not a.startswith("-"):
            args.append(a)
        i += 1
    if len(args) not in (1, 3) or not all(x.isascii() and x.isdigit() for x in args[1:]):
        sys.exit(usage)                    # an output name, then either no size or width and height
    out = args[0]
    w, h = (int(args[1]), int(args[2])) if len(args) > 2 else (3840, 2160)
    if "--hevc" in argv:
        nals = hevc(w, h, "--422" in argv, 153 if level is None else level)
        with open(out, "wb") as f:
            for n in nals:
                f.write(len(n).to_bytes(4, "big") + n)
        print(f"{out}: {len(nals)} NALs (HEVC), IDR {len(nals[3])} bytes, P {len(nals[4])} bytes, {w}x{h}")
        return
    level = 51 if level is None else level
    c422 = si or "--422" in argv
    mbw, mbh = (w + 15) // 16, (h + 15) // 16
    s = Bits()
    if c422:     # High 4:2:2 Intra (--si, constraint_set3) or High 4:2:2 (--422), sps 0
        s.u(8, 122); s.u(8, 0x10 if si else 0); s.u(8, level); s.ue(0)
        s.ue(2); s.ue(2); s.ue(2); s.u(1, 0); s.u(1, 0)     # 4:2:2, 10-bit, no scaling lists
    else:
        s.u(8, 100); s.u(8, 0); s.u(8, level); s.ue(0)     # High, sps 0
        s.ue(1); s.ue(0); s.ue(0); s.u(1, 0); s.u(1, 0)     # 4:2:0, 8-bit, no scaling lists
    s.ue(0); s.ue(2); s.ue(1); s.u(1, 0)                    # frame_num 4 bits, poc type 2, 1 ref
    s.ue(mbw - 1); s.ue(mbh - 1); s.u(1, 1); s.u(1, 1)      # size, frame_mbs_only, direct_8x8
    crop = mbh * 16 - h
    s.u(1, 1 if crop else 0)
    if crop:
        s.ue(0); s.ue(0); s.ue(0); s.ue(crop if c422 else crop // 2)   # crop unit: SubHeightC rows
    s.u(1, 0)                                               # no VUI
    p = Bits()
    p.ue(0); p.ue(0); p.u(1, 0); p.u(1, 0); p.ue(0); p.ue(0); p.ue(0)
    p.u(1, 0); p.u(2, 0); p.se(0); p.se(0); p.se(0); p.u(1, 1); p.u(1, 0); p.u(1, 0)
    def idr(idr_id):
        i = Bits()
        i.ue(0); i.ue(7); i.ue(0); i.u(4, 0); i.ue(idr_id)  # first_mb, I, pps, frame_num, idr_id
        i.u(1, 0); i.u(1, 0); i.se(0); i.ue(1)              # ref marking, qp delta, no deblocking
        for _ in range(mbw * mbh):
            i.ue(3); i.ue(0); i.se(0); i.u(1, 1)            # I_16x16 DC cbp 0, chroma DC, coeff_token 0
        return nal(3, 5, i)
    nals = [nal(3, 7, s), nal(3, 8, p), idr(0)]
    for fn in range(1, 16):
        if si:
            nals.append(idr(fn % 2))
            continue
        if intra:
            q = Bits()
            q.ue(0); q.ue(7); q.ue(0); q.u(4, fn)           # first_mb, I, pps, frame_num (non-IDR)
            q.u(1, 0); q.se(0); q.ue(1)                     # sliding window, qp delta, no deblocking
            for _ in range(mbw * mbh):
                q.ue(3); q.ue(0); q.se(0); q.u(1, 1)        # as in the IDR
            nals.append(nal(2, 1, q))
            continue
        q = Bits()
        q.ue(0); q.ue(5); q.ue(0); q.u(4, fn)               # first_mb, P, pps, frame_num
        q.u(1, 0); q.u(1, 0); q.u(1, 0); q.se(0); q.ue(1)   # no override, no reorder, sliding window
        q.ue(mbw * mbh)                                     # mb_skip_run = every macroblock
        nals.append(nal(2, 1, q))
    with open(out, "wb") as f:
        for n in nals:
            f.write(len(n).to_bytes(4, "big") + n)
    print(f"{out}: {len(nals)} NALs, IDR {len(nals[2])} bytes, {w}x{h}")


if __name__ == "__main__":
    main()
