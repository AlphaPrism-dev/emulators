#!/usr/bin/env python3
"""Research aid: CP cores keep their stage-1 translations until a TLBI covers them (plan V), idempotent.

Why (plan V, evidence z-fail 2026-12-15): the CP MINI loader maps 0xB_FE0B0000 with the 64 GiB map and the
MMU on, then writes SCTLR/TTBR/TCR and runs no TLB maintenance; the 2nd loader's "PCIe 1st" step reads
0xB_FE0B0400 with no current table entry. The Arm ARM makes the use of such stale translations
CONSTRAINED UNPREDICTABLE, and the Cortex-A53 does not invalidate its TLBs on these register writes, so the
real CP serves the retained entry. QEMU's softmmu TLB is flushed on every such write and the walk then
faults (ESR 0x96000004 at ELR 0xFE04BFA4).

What (11.1 trees only; the option cp-tlb-retention of sony-a6700-cp, default on, =off restores QEMU):
- Per CPU (enabled by the CP machine only), a retained-translation table, separate from QEMU's softmmu TLB.
  Allocation: a successful AArch64 VMSAv8 stage-1 walk with the MMU on, single stage, no PIE/DS/GCS. The
  entry keeps the descriptor-level values (output address with the leaf offset bits, leaf size, attribute bits
  AP/XN/PXN/nG/AF/SH, the resolved MAIR byte, the walk's output and in security spaces), the regime
  (EL1&0, EL2&0, EL2, EL3), the security space of the regime and, for nG entries of the EL1&0 / EL2&0
  regimes, the ASID (TTBR from TCR.A1, 16 or 8 bits from TCR.AS).
- Lookup: before any table walk, for an access with the MMU on. Permissions (PAN, EL, access type) are
  computed at each use from the stored fields by get_S1prot, so PAN and non-PAN MMU indexes share one entry.
- Invalidation: by TLBI only (tlb-insns.c hooks, with the regimes of the MMU-index mask QEMU itself uses).
  IS and OS variants (and force-broadcast) reach every enabled CPU; other variants only the issuing one.
  ASID scope removes nG entries with the ASID; VA scope removes the covered entries of the ASID (nG) or of
  any ASID (VAA); range scope covers RVAE/RVAAE. QEMU's softmmu flushes never remove retained entries.
  vCPU reset (arm_cpu_reset_hold, the CP_RESET hold/release path) clears the table.
- Never evicted (unbounded) [A]; the peak count is reported by a6700_tlbret_peak.
- Divergence diagnostic (first use of each entry): a side-effect-free walk (in_debug, in_at, no permission
  check: no AF/dirty update, no fault raised, no softmmu change, no allocation) of the current tables. A
  fault, or a different PA, attribute set or permission set, logs one line; the retained entry still wins.
- vmstate: subsection "cpu/a6700-tlbret" in vmstate_arm_cpu, needed only while the table is non-empty.

Not modelled (the walk does not allocate): stage 2 (two-stage walks), PIE indirect permissions, FEAT_LPA2
(DS), the nested-virtualisation descriptor rules, GCS, AArch32 walks (short descriptor and AArch32 LPAE),
AT and debug accesses, the RME granule protection check (the CP has no RME), VMID matching (single stage
only), TLB eviction and micro-TLBs [A].

usage: patch_cp_tlb_retention.py <qemu-source-root>
The patched files stay under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import os
import sys

from qemu_tree import anchor_set

MARK_PTW = "a6700_tlbret_fill"
MARK_INTERNALS = "a6700_tlbret_enable"
MARK_TLBINSNS = "a6700_tlbret_tlbi(env,"
MARK_CPU = "a6700_tlbret_reset(cpu);"
MARK_MACHINE = "vmstate_a6700_tlbret"

# ptw.c: the leaf record of the walk (defined before S1Translate, which carries it).
LEAF_TYPE_ANCHOR = "typedef struct S1Translate {\n"
LEAF_TYPE = r'''/*
 * a6700 cp-tlb-retention (plan V): the leaf fields of the last successful AArch64 VMSAv8 stage-1 walk, for
 * a6700_tlbret_alloc. ok is false for walks the retained entry does not model (PIE, DS, nested descriptor
 * rules, GCS, not AArch64).
 */
typedef struct A6700Leaf {
    bool ok;
    uint64_t attrs;
    int in_pa;
    int out_space;
    int level;
} A6700Leaf;

'''

S1_FIELD_ANCHOR = "    void *out_host;\n} S1Translate;\n"
S1_FIELD = "    void *out_host;\n    A6700Leaf a6700_leaf;   /* a6700 cp-tlb-retention (plan V) */\n} S1Translate;\n"

LPAE_ANCHOR = ("    result->f.phys_addr = descaddr;\n"
               "    result->f.lg_page_size = ctz64(page_size);\n"
               "    return true;\n")
LPAE_NEW = ("    /* a6700 cp-tlb-retention (plan V): leaf fields for a6700_tlbret_alloc */\n"
            "    ptw->a6700_leaf = (A6700Leaf){\n"
            "        .ok = aarch64 && !param.pie && !param.ds && !ptw->in_nv1 && !regime_is_gcs(mmu_idx),\n"
            "        .attrs = attrs,\n"
            "        .in_pa = ptw->in_space,\n"
            "        .out_space = out_space,\n"
            "        .level = level,\n"
            "    };\n"
            "    result->f.phys_addr = descaddr;\n"
            "    result->f.lg_page_size = ctz64(page_size);\n"
            "    return true;\n")

PTW_INCLUDE_ANCHOR = '#include "cpu-features.h"\n'
PTW_INCLUDE = ('#include "cpu-features.h"\n'
               '#include "migration/qemu-file-types.h"\n'
               '#include "migration/vmstate.h"\n'
               '#include "qapi/error.h"\n'
               '#include "qemu/error-report.h"\n')

# ptw.c: the retained-translation core, placed before get_phys_addr, which calls it.
CORE = r'''/*
 * a6700 cp-tlb-retention (plan V, patch_cp_tlb_retention.py): translations made with the MMU on stay valid
 * until a TLBI covers them, on the CP cores (Cortex-A53) only. The table is per CPU, keyed by regime,
 * security space, leaf size, VA and (nG entries) ASID; it is separate from QEMU's softmmu TLB, which the
 * register writes and resizes still flush. Not evicted [A]. See the header of patch_cp_tlb_retention.py.
 */
enum {
    A6700_TLBRET_R_EL10 = 1,    /* EL1&0 (ASID from TCR_EL1.A1) */
    A6700_TLBRET_R_EL2,         /* EL2 (no ASID) */
    A6700_TLBRET_R_E20,         /* EL2&0 (VHE, ASID from TCR_EL2.A1) */
    A6700_TLBRET_R_EL3,         /* EL3 (no ASID) */
};
enum {
    A6700_TLBRET_MISS,
    A6700_TLBRET_HIT,
    A6700_TLBRET_FAULT,
};
#define A6700_TCR_AS  (1ULL << 36)   /* TCR_ELx.AS: 16-bit ASID */

typedef struct A6700TlbRetEntry {
    uint64_t va;        /* leaf VA, aligned to the leaf size */
    uint64_t pa;        /* output address as the walk returned it (leaf offset bits included) */
    uint64_t attrs;     /* descriptor attribute bits, table attributes merged at walk time */
    uint16_t asid;      /* ASID of the walk (nG entries of ASID regimes only) */
    uint8_t regime;     /* A6700_TLBRET_R_* */
    uint8_t space;      /* security space of the regime */
    uint8_t in_pa;      /* security space the permission check uses (after NSTable) */
    uint8_t out_space;  /* output physical address space */
    uint8_t lg;         /* log2 of the leaf size */
    uint8_t level;      /* leaf level */
    uint8_t mair;       /* resolved cache attribute (MAIR byte) */
    bool ng;            /* nG bit: entry matches its ASID only */
    bool diag;          /* first-use divergence check done */
} A6700TlbRetEntry;

typedef struct A6700TlbRet {
    GHashTable *ents;   /* A6700TlbRetEntry * (key and value) */
    uint64_t lgmask;    /* leaf sizes present: bit lg */
} A6700TlbRet;

/* ARMCPU * -> A6700TlbRet *; NULL until a CP core is enabled, so every other CPU takes one test. */
static GHashTable *a6700_tlbret_cpus;
static unsigned a6700_tlbret_peak_count;

static const char *const a6700_tlbret_regime_name[] = {
    "-", "EL1&0", "EL2", "EL2&0", "EL3",
};

static guint a6700_tlbret_hash(gconstpointer p)
{
    const A6700TlbRetEntry *e = p;

    return (guint)(e->va >> e->lg) * 31u + (guint)e->lg * 7u + (guint)e->regime * 3u + e->space
           + (e->ng ? (guint)e->asid * 1000003u : 0u);
}

static gboolean a6700_tlbret_equal(gconstpointer a, gconstpointer b)
{
    const A6700TlbRetEntry *x = a;
    const A6700TlbRetEntry *y = b;

    return x->va == y->va && x->lg == y->lg && x->regime == y->regime && x->space == y->space
           && x->ng == y->ng && (!x->ng || x->asid == y->asid);
}

static A6700TlbRet *a6700_tlbret_get(ARMCPU *cpu)
{
    return a6700_tlbret_cpus ? g_hash_table_lookup(a6700_tlbret_cpus, cpu) : NULL;
}

void a6700_tlbret_enable(ARMCPU *cpu)
{
    A6700TlbRet *rt;

    if (!a6700_tlbret_cpus) {
        a6700_tlbret_cpus = g_hash_table_new(g_direct_hash, g_direct_equal);
    }
    if (g_hash_table_lookup(a6700_tlbret_cpus, cpu)) {
        return;
    }
    rt = g_new0(A6700TlbRet, 1);
    rt->ents = g_hash_table_new_full(a6700_tlbret_hash, a6700_tlbret_equal, g_free, NULL);
    g_hash_table_insert(a6700_tlbret_cpus, cpu, rt);
}

void a6700_tlbret_reset(ARMCPU *cpu)
{
    A6700TlbRet *rt = a6700_tlbret_get(cpu);

    if (rt) {
        g_hash_table_remove_all(rt->ents);
        rt->lgmask = 0;
    }
}

unsigned a6700_tlbret_peak(void)
{
    return a6700_tlbret_peak_count;
}

/* Regime of an MMU index: EL1&0, EL2&0 (E20 family), EL2 or EL3. */
static int a6700_tlbret_regime(ARMMMUIdx mmu_idx)
{
    switch (regime_el(mmu_idx)) {
    case 1:
        return A6700_TLBRET_R_EL10;
    case 2:
        if (mmu_idx == ARMMMUIdx_E2 || mmu_idx == ARMMMUIdx_E2_GCS) {
            return A6700_TLBRET_R_EL2;
        }
        return A6700_TLBRET_R_E20;
    default:
        return A6700_TLBRET_R_EL3;
    }
}

static bool a6700_tlbret_has_asid(int regime)
{
    return regime == A6700_TLBRET_R_EL10 || regime == A6700_TLBRET_R_E20;
}

/* The retained entries model the single-stage regimes: EL1&0 with stage 2 off, and EL2, EL2&0, EL3. */
static bool a6700_tlbret_single_stage(CPUARMState *env, ARMMMUIdx mmu_idx)
{
    return regime_el(mmu_idx) != 1 || !arm_feature(env, ARM_FEATURE_EL2)
           || !(arm_hcr_el2_eff(env) & HCR_VM);
}

/* ASID of the regime's current tables (the TTBR that TCR.A1 selects); 0 for regimes without ASIDs. */
static uint16_t a6700_tlbret_cur_asid(CPUARMState *env, ARMMMUIdx mmu_idx, int regime)
{
    uint64_t tcr;
    uint64_t ttbr;

    if (!a6700_tlbret_has_asid(regime)) {
        return 0;
    }
    tcr = regime_tcr(env, mmu_idx);
    ttbr = regime_ttbr(env, mmu_idx, (tcr & TTBCR_A1) ? 1 : 0);
    return (tcr & A6700_TCR_AS) ? ttbr >> 48 : (ttbr >> 48) & 0xff;
}

static A6700TlbRetEntry *a6700_tlbret_find(A6700TlbRet *rt, int regime, int space, vaddr addr,
                                           uint16_t asid)
{
    A6700TlbRetEntry key = { .regime = regime, .space = space };
    A6700TlbRetEntry *e = NULL;
    uint64_t lgs = rt->lgmask;

    /* Ascending leaf size: the same order for every table, so a lookup does not depend on hashing. */
    while (lgs && !e) {
        int lg = ctz64(lgs);

        lgs &= lgs - 1;
        key.lg = lg;
        key.va = addr & ~((1ULL << lg) - 1);
        key.ng = true;
        key.asid = asid;
        e = g_hash_table_lookup(rt->ents, &key);
        if (!e) {
            key.ng = false;
            key.asid = 0;
            e = g_hash_table_lookup(rt->ents, &key);
        }
    }
    return e;
}

/* Permissions of the access are computed here from the stored fields (PAN, EL and access type by mmu_idx). */
static int a6700_tlbret_prot(CPUARMState *env, ARMMMUIdx mmu_idx, const A6700TlbRetEntry *e)
{
    int ap = extract32(e->attrs, 6, 2);
    int xn = extract64(e->attrs, 54, 1);
    int pxn = extract64(e->attrs, 53, 1);
    int user_rw = simple_ap_to_rw_prot_is_user(ap, true);
    int prot_rw = simple_ap_to_rw_prot_is_user(ap, false);

    return get_S1prot(env, mmu_idx, true, user_rw, prot_rw, xn, pxn, e->in_pa, e->out_space);
}

/*
 * Divergence diagnostic (first use of an entry). The walk is side-effect free: in_debug and in_at (no
 * access-flag or dirty update, no softmmu use), in_prot_check 0, a local fault record that is dropped.
 */
static void a6700_tlbret_diag(CPUARMState *env, ARMMMUIdx mmu_idx, int space,
                              const A6700TlbRetEntry *e, vaddr address, int prot)
{
    S1Translate ptw = {
        .in_mmu_idx = mmu_idx,
        .in_space = space,
        .in_debug = true,
        .in_at = true,
        .in_prot_check = 0,
    };
    GetPhysAddrResult res = { };
    ARMMMUFaultInfo fi = { };
    uint64_t size_mask = (1ULL << e->lg) - 1;
    uint64_t pa = (e->pa & ~size_mask) | (address & size_mask);
    const char *regime = a6700_tlbret_regime_name[e->regime];

    if (!get_phys_addr_gpc(env, &ptw, address, MMU_DATA_LOAD, 0, &res, &fi)) {
        error_printf("cp-tlb-retention: VA 0x%" PRIx64 " served by a retained translation (%s, PA 0x%"
                     PRIx64 "): unmapped in the current tables (fault type %d, level %d)\n",
                     (uint64_t)address, regime, pa, fi.type, fi.level);
        return;
    }
    if (res.f.phys_addr == pa && res.cacheattrs.attrs == e->mair && res.f.prot == prot) {
        return;
    }
    error_printf("cp-tlb-retention: VA 0x%" PRIx64 " served by a retained translation (%s, PA 0x%" PRIx64
                 "): the current tables differ: PA 0x%" PRIx64 ", attrs 0x%02x (retained 0x%02x, %s), "
                 "prot 0x%x (retained 0x%x)\n",
                 (uint64_t)address, regime, pa, (uint64_t)res.f.phys_addr, res.cacheattrs.attrs, e->mair,
                 S1_attrs_are_device(res.cacheattrs.attrs) != S1_attrs_are_device(e->mair)
                 ? "Device/Normal change" : "same memory type",
                 res.f.prot, prot);
}

/* Retained translation for an access with the MMU on (fill path only: AT and debug never get here). */
static int a6700_tlbret_fill(CPUARMState *env, S1Translate *ptw, vaddr address,
                             MMUAccessType access_type, MemOp memop, ARMMMUIdx mmu_idx,
                             GetPhysAddrResult *result, ARMMMUFaultInfo *fi)
{
    ARMCPU *cpu = env_archcpu(env);
    A6700TlbRet *rt = a6700_tlbret_get(cpu);
    int regime;
    int space;
    uint16_t asid;
    A6700TlbRetEntry *e;
    uint64_t size_mask;
    int prot;
    bool device;

    if (!rt || regime_is_gcs(mmu_idx) || !a6700_tlbret_single_stage(env, mmu_idx)) {
        return A6700_TLBRET_MISS;
    }
    space = arm_mmu_idx_to_security_space(env, mmu_idx);
    if (regime_translation_disabled(env, mmu_idx, space)) {
        return A6700_TLBRET_MISS;
    }
    regime = a6700_tlbret_regime(mmu_idx);
    asid = a6700_tlbret_cur_asid(env, mmu_idx, regime);
    e = a6700_tlbret_find(rt, regime, space, address, asid);
    if (!e) {
        return A6700_TLBRET_MISS;
    }

    size_mask = (1ULL << e->lg) - 1;
    device = S1_attrs_are_device(e->mair);
    if (device && (address & ((1ULL << memop_tlb_alignment_bits(memop, true)) - 1))) {
        fi->type = ARMFault_Alignment;
        fi->level = e->level;
        fi->stage2 = false;
        fi->s1ns = fault_s1ns(space, mmu_idx);
        return A6700_TLBRET_FAULT;
    }
    prot = a6700_tlbret_prot(env, mmu_idx, e);
    if (ptw->in_prot_check & ~prot) {
        fi->type = ARMFault_Permission;
        fi->level = e->level;
        fi->stage2 = false;
        fi->s1ns = fault_s1ns(space, mmu_idx);
        return A6700_TLBRET_FAULT;
    }

    result->f.prot = prot;
    result->f.phys_addr = (e->pa & ~size_mask) | (address & size_mask);
    result->f.lg_page_size = e->lg;
    result->f.attrs.space = e->out_space;
    result->f.attrs.secure = arm_space_is_secure(e->out_space);
    result->f.tlb_fill_flags = device ? TLB_CHECK_ALIGNED : 0;
    result->cacheattrs.is_s2_format = false;
    result->cacheattrs.attrs = e->mair;
    result->cacheattrs.shareability = extract32(e->attrs, 8, 2);
    if (cpu_isar_feature(aa64_bti, cpu)) {
        result->f.extra.arm.guarded = extract64(e->attrs, 50, 1);
    }
    if (!e->diag) {
        e->diag = true;
        a6700_tlbret_diag(env, mmu_idx, space, e, address, prot);
    }
    return A6700_TLBRET_HIT;
}

/* Retain the walk that just succeeded (MMU on, single stage, AArch64 VMSAv8 leaf). */
static void a6700_tlbret_alloc(CPUARMState *env, S1Translate *ptw, vaddr address, ARMMMUIdx mmu_idx,
                               GetPhysAddrResult *result)
{
    A6700TlbRet *rt = a6700_tlbret_get(env_archcpu(env));
    A6700Leaf *lf = &ptw->a6700_leaf;
    A6700TlbRetEntry key = { };
    A6700TlbRetEntry *e;
    int space = arm_mmu_idx_to_security_space(env, mmu_idx);

    if (!rt || !lf->ok || !a6700_tlbret_single_stage(env, mmu_idx)
        || regime_translation_disabled(env, mmu_idx, space)) {
        return;
    }
    key.regime = a6700_tlbret_regime(mmu_idx);
    key.space = space;
    key.lg = result->f.lg_page_size;
    key.va = address & ~((1ULL << key.lg) - 1);
    key.ng = extract64(lf->attrs, 11, 1) && a6700_tlbret_has_asid(key.regime);
    key.asid = key.ng ? a6700_tlbret_cur_asid(env, mmu_idx, key.regime) : 0;

    e = g_hash_table_lookup(rt->ents, &key);
    if (!e) {
        e = g_new0(A6700TlbRetEntry, 1);
        *e = key;
        g_hash_table_insert(rt->ents, e, e);
        rt->lgmask |= 1ULL << key.lg;
        if (g_hash_table_size(rt->ents) > a6700_tlbret_peak_count) {
            a6700_tlbret_peak_count = g_hash_table_size(rt->ents);
        }
    }
    e->pa = result->f.phys_addr;
    e->attrs = lf->attrs;
    e->in_pa = lf->in_pa;
    e->out_space = lf->out_space;
    e->level = lf->level;
    e->mair = result->cacheattrs.attrs;
    e->diag = false;
}

/* Regimes (A6700_TLBRET_R_*) of a QEMU MMU-index mask, the mask the TLBI helpers pass. */
static unsigned a6700_tlbret_regimes(unsigned idxmap)
{
    unsigned regs = 0;

    if (idxmap & (ARMMMUIdxBit_E10_0 | ARMMMUIdxBit_E10_0_GCS | ARMMMUIdxBit_E10_1 |
                  ARMMMUIdxBit_E10_1_PAN | ARMMMUIdxBit_E10_1_GCS)) {
        regs |= 1u << A6700_TLBRET_R_EL10;
    }
    if (idxmap & (ARMMMUIdxBit_E20_0 | ARMMMUIdxBit_E20_0_GCS | ARMMMUIdxBit_E20_2 |
                  ARMMMUIdxBit_E20_2_PAN | ARMMMUIdxBit_E20_2_GCS)) {
        regs |= 1u << A6700_TLBRET_R_E20;
    }
    if (idxmap & (ARMMMUIdxBit_E2 | ARMMMUIdxBit_E2_GCS)) {
        regs |= 1u << A6700_TLBRET_R_EL2;
    }
    if (idxmap & (ARMMMUIdxBit_E3 | ARMMMUIdxBit_E3_GCS)) {
        regs |= 1u << A6700_TLBRET_R_EL3;
    }
    return regs;
}

typedef struct A6700TlbRetKill {
    unsigned regs;
    int scope;
    uint64_t va;
    uint64_t len;
    uint16_t asid;
} A6700TlbRetKill;

/* Does a TLBI of this scope cover the entry? nG entries carry an ASID; global entries do not. */
static gboolean a6700_tlbret_kill(gpointer key, gpointer value, gpointer data)
{
    const A6700TlbRetKill *k = data;
    const A6700TlbRetEntry *e = value;
    uint64_t base = e->va;
    uint64_t end = base + (1ULL << e->lg);

    if (!((k->regs >> e->regime) & 1)) {
        return false;
    }
    switch (k->scope) {
    case A6700_TLBRET_ALL:
        return true;
    case A6700_TLBRET_ASID:
        return e->ng && e->asid == k->asid;
    case A6700_TLBRET_VA_ASID:
    case A6700_TLBRET_VA_ANY:
        if (k->scope == A6700_TLBRET_VA_ASID && e->ng && e->asid != k->asid) {
            return false;
        }
        return k->va >= base && k->va < end;
    default:
        if (k->scope == A6700_TLBRET_RANGE_ASID && e->ng && e->asid != k->asid) {
            return false;
        }
        return k->len && base < k->va + k->len && k->va < end;
    }
}

static void a6700_tlbret_flush_table(A6700TlbRet *rt, const A6700TlbRetKill *k)
{
    g_hash_table_foreach_remove(rt->ents, a6700_tlbret_kill, (gpointer)k);
}

static void a6700_tlbret_flush_cpu(gpointer key, gpointer value, gpointer data)
{
    a6700_tlbret_flush_table(value, data);
}

/*
 * TLBI hook (tlb-insns.c calls it before QEMU's own flush; QEMU's flush never reaches here). idxmap is the
 * MMU-index mask of the TLBI, broadcast is the IS/OS or force-broadcast case (every enabled CPU).
 */
void a6700_tlbret_tlbi(CPUARMState *env, unsigned idxmap, int scope, uint64_t va, uint64_t len,
                       uint16_t asid, bool broadcast)
{
    A6700TlbRetKill k = {
        .regs = a6700_tlbret_regimes(idxmap),
        .scope = scope,
        .va = va,
        .len = len,
        .asid = asid,
    };
    A6700TlbRet *rt;

    if (!a6700_tlbret_cpus) {
        return;
    }
    if (broadcast) {
        g_hash_table_foreach(a6700_tlbret_cpus, a6700_tlbret_flush_cpu, &k);
        return;
    }
    rt = a6700_tlbret_get(env_archcpu(env));
    if (rt) {
        a6700_tlbret_flush_table(rt, &k);
    }
}

static bool a6700_tlbret_needed(void *opaque)
{
    A6700TlbRet *rt = a6700_tlbret_get(opaque);

    return rt && g_hash_table_size(rt->ents) > 0;
}

static void a6700_tlbret_collect(gpointer key, gpointer value, gpointer data)
{
    g_ptr_array_add(data, value);
}

/* Saved in a canonical order, so equal states give equal bytes. */
static gint a6700_tlbret_order(gconstpointer a, gconstpointer b)
{
    const A6700TlbRetEntry *x = *(A6700TlbRetEntry *const *)a;
    const A6700TlbRetEntry *y = *(A6700TlbRetEntry *const *)b;

    if (x->regime != y->regime) {
        return x->regime < y->regime ? -1 : 1;
    }
    if (x->space != y->space) {
        return x->space < y->space ? -1 : 1;
    }
    if (x->lg != y->lg) {
        return x->lg < y->lg ? -1 : 1;
    }
    if (x->ng != y->ng) {
        return x->ng < y->ng ? -1 : 1;
    }
    if (x->asid != y->asid) {
        return x->asid < y->asid ? -1 : 1;
    }
    return x->va < y->va ? -1 : (x->va > y->va);
}

static bool a6700_tlbret_save(QEMUFile *f, void *pv, size_t size, const VMStateField *field,
                              JSONWriter *vmdesc, Error **errp)
{
    ARMCPU *cpu = pv;
    A6700TlbRet *rt = a6700_tlbret_get(cpu);
    GPtrArray *list = g_ptr_array_new();
    unsigned i;

    if (rt) {
        g_hash_table_foreach(rt->ents, a6700_tlbret_collect, list);
    }
    g_ptr_array_sort(list, a6700_tlbret_order);
    qemu_put_be32(f, list->len);
    for (i = 0; i < list->len; i++) {
        const A6700TlbRetEntry *e = g_ptr_array_index(list, i);

        qemu_put_be64(f, e->va);
        qemu_put_be64(f, e->pa);
        qemu_put_be64(f, e->attrs);
        qemu_put_be16(f, e->asid);
        qemu_put_byte(f, e->regime);
        qemu_put_byte(f, e->space);
        qemu_put_byte(f, e->in_pa);
        qemu_put_byte(f, e->out_space);
        qemu_put_byte(f, e->lg);
        qemu_put_byte(f, e->level);
        qemu_put_byte(f, e->mair);
        qemu_put_byte(f, e->ng);
    }
    g_ptr_array_free(list, true);
    return true;
}

static bool a6700_tlbret_load(QEMUFile *f, void *pv, size_t size, const VMStateField *field,
                              Error **errp)
{
    ARMCPU *cpu = pv;
    A6700TlbRet *rt;
    uint32_t n;
    uint32_t i;

    a6700_tlbret_enable(cpu);
    rt = a6700_tlbret_get(cpu);
    g_hash_table_remove_all(rt->ents);
    rt->lgmask = 0;
    n = qemu_get_be32(f);
    for (i = 0; i < n && !qemu_file_get_error(f); i++) {
        A6700TlbRetEntry *e = g_new0(A6700TlbRetEntry, 1);

        e->va = qemu_get_be64(f);
        e->pa = qemu_get_be64(f);
        e->attrs = qemu_get_be64(f);
        e->asid = qemu_get_be16(f);
        e->regime = qemu_get_byte(f);
        e->space = qemu_get_byte(f);
        e->in_pa = qemu_get_byte(f);
        e->out_space = qemu_get_byte(f);
        e->lg = qemu_get_byte(f);
        e->level = qemu_get_byte(f);
        e->mair = qemu_get_byte(f);
        e->ng = qemu_get_byte(f);
        if (e->lg >= 64 || e->regime < A6700_TLBRET_R_EL10 || e->regime > A6700_TLBRET_R_EL3
            || g_hash_table_lookup(rt->ents, e)) {
            error_setg(errp, "a6700 cp-tlb-retention: bad or duplicate retained entry");
            g_free(e);
            return false;
        }
        g_hash_table_insert(rt->ents, e, e);
        rt->lgmask |= 1ULL << e->lg;
    }
    if (g_hash_table_size(rt->ents) > a6700_tlbret_peak_count) {
        a6700_tlbret_peak_count = g_hash_table_size(rt->ents);
    }
    return !qemu_file_get_error(f);
}

static const VMStateInfo vmstate_info_a6700_tlbret = {
    .name = "a6700-tlbret",
    .load = a6700_tlbret_load,
    .save = a6700_tlbret_save,
};

const VMStateDescription vmstate_a6700_tlbret = {
    .name = "cpu/a6700-tlbret",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = a6700_tlbret_needed,
    .fields = (const VMStateField[]) {
        {
            .name = "entries",
            .info = &vmstate_info_a6700_tlbret,
            .size = 1,
            .flags = VMS_SINGLE,
        },
        VMSTATE_END_OF_LIST()
    },
};

'''

GET_PHYS_OLD = '''bool get_phys_addr(CPUARMState *env, vaddr address,
                   MMUAccessType access_type, MemOp memop, ARMMMUIdx mmu_idx,
                   GetPhysAddrResult *result, ARMMMUFaultInfo *fi)
{
    S1Translate ptw = {
        .in_mmu_idx = mmu_idx,
        .in_space = arm_mmu_idx_to_security_space(env, mmu_idx),
        .in_prot_check = 1 << access_type,
    };

    return get_phys_addr_gpc(env, &ptw, address, access_type,
                             memop, result, fi);
}
'''

GET_PHYS_NEW = '''bool get_phys_addr(CPUARMState *env, vaddr address,
                   MMUAccessType access_type, MemOp memop, ARMMMUIdx mmu_idx,
                   GetPhysAddrResult *result, ARMMMUFaultInfo *fi)
{
    S1Translate ptw = {
        .in_mmu_idx = mmu_idx,
        .in_space = arm_mmu_idx_to_security_space(env, mmu_idx),
        .in_prot_check = 1 << access_type,
    };
    int hit = a6700_tlbret_fill(env, &ptw, address, access_type, memop, mmu_idx, result, fi);

    if (hit != A6700_TLBRET_MISS) {
        return hit == A6700_TLBRET_HIT;
    }
    if (!get_phys_addr_gpc(env, &ptw, address, access_type, memop, result, fi)) {
        return false;
    }
    a6700_tlbret_alloc(env, &ptw, address, mmu_idx, result);
    return true;
}
'''

INTERNALS_ANCHOR = "bool get_phys_addr(CPUARMState *env, vaddr address,\n"
INTERNALS = '''/* a6700 cp-tlb-retention (plan V, patch_cp_tlb_retention.py): retained stage-1 translations of the CP */
enum {
    A6700_TLBRET_ALL,
    A6700_TLBRET_ASID,
    A6700_TLBRET_VA_ASID,
    A6700_TLBRET_VA_ANY,
    A6700_TLBRET_RANGE_ASID,
    A6700_TLBRET_RANGE_ANY,
};
void a6700_tlbret_enable(ARMCPU *cpu);
void a6700_tlbret_reset(ARMCPU *cpu);
void a6700_tlbret_tlbi(CPUARMState *env, unsigned idxmap, int scope, uint64_t va, uint64_t len,
                       uint16_t asid, bool broadcast);
unsigned a6700_tlbret_peak(void);

'''

# cpu.c: the vCPU reset clears the retained table (the A53 invalidates its TLBs at reset).
CPU_ANCHOR = "    memset(env, 0, offsetof(CPUARMState, end_reset_fields));\n"
CPU_NEW = CPU_ANCHOR + "    a6700_tlbret_reset(cpu);   /* a6700 cp-tlb-retention (plan V) */\n"

# machine.c: the subsection of the CPU vmstate (needed only while the table is not empty).
MACHINE_EXTERN_ANCHOR = "const VMStateDescription vmstate_arm_cpu = {\n"
MACHINE_EXTERN = ("/* a6700 cp-tlb-retention (plan V): retained translations, ptw.c */\n"
                  "extern const VMStateDescription vmstate_a6700_tlbret;\n\n" + MACHINE_EXTERN_ANCHOR)
MACHINE_SUB_ANCHOR = "        &vmstate_thumb2ee,\n"
MACHINE_SUB = "        &vmstate_a6700_tlbret,\n" + MACHINE_SUB_ANCHOR

# tlb-insns.c: one hook per TLBI helper, placed after the helper's CPUState line (the QEMU flushes follow).
TLBI_HOOKS = {
    "tlbiall_is_write": "a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_ALL, 0, 0, 0, true);",
    "tlbiasid_is_write": ("a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_ASID, 0, 0, "
                          "(ri->state == ARM_CP_STATE_AA64 ? value >> 48 : value & 0xff), true);"),
    "tlbimva_is_write": ("a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_VA_ANY, value & TARGET_PAGE_MASK, "
                         "0, 0, true);"),
    "tlbimvaa_is_write": ("a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_VA_ANY, value & TARGET_PAGE_MASK, "
                          "0, 0, true);"),
    "tlbiall_write": ("a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_ALL, 0, 0, 0, "
                      "tlb_force_broadcast(env));"),
    "tlbimva_write": ("a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_VA_ANY, value & TARGET_PAGE_MASK, "
                      "0, 0, tlb_force_broadcast(env));"),
    "tlbiasid_write": ("a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_ASID, 0, 0, "
                       "(ri->state == ARM_CP_STATE_AA64 ? value >> 48 : value & 0xff), "
                       "tlb_force_broadcast(env));"),
    "tlbimvaa_write": ("a6700_tlbret_tlbi(env, 0xffff, A6700_TLBRET_VA_ANY, value & TARGET_PAGE_MASK, "
                       "0, 0, tlb_force_broadcast(env));"),
    "tlbimva_hyp_write": ("a6700_tlbret_tlbi(env, ARMMMUIdxBit_E2 | ARMMMUIdxBit_E2_GCS, "
                          "A6700_TLBRET_VA_ANY, value & ~MAKE_64BIT_MASK(0, 12), 0, 0, false);"),
    "tlbimva_hyp_is_write": ("a6700_tlbret_tlbi(env, ARMMMUIdxBit_E2 | ARMMMUIdxBit_E2_GCS, "
                             "A6700_TLBRET_VA_ANY, value & ~MAKE_64BIT_MASK(0, 12), 0, 0, true);"),
    "tlbiall_nsnh_write": ("a6700_tlbret_tlbi(env, alle1_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                           "false);"),
    "tlbiall_nsnh_is_write": ("a6700_tlbret_tlbi(env, alle1_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                              "true);"),
    "tlbiall_hyp_write": ("a6700_tlbret_tlbi(env, ARMMMUIdxBit_E2 | ARMMMUIdxBit_E2_GCS, "
                          "A6700_TLBRET_ALL, 0, 0, 0, false);"),
    "tlbiall_hyp_is_write": ("a6700_tlbret_tlbi(env, ARMMMUIdxBit_E2 | ARMMMUIdxBit_E2_GCS, "
                             "A6700_TLBRET_ALL, 0, 0, 0, true);"),
    "tlbi_aa64_vmalle1is_write": ("a6700_tlbret_tlbi(env, vae1_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                                  "true);"),
    "tlbi_aa64_vmalle1_write": ("a6700_tlbret_tlbi(env, vae1_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                                "tlb_force_broadcast(env));"),
    "tlbi_aa64_alle1_write": ("a6700_tlbret_tlbi(env, alle1_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                              "false);"),
    "tlbi_aa64_alle1is_write": ("a6700_tlbret_tlbi(env, alle1_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                                "true);"),
    "tlbi_aa64_alle2_write": ("a6700_tlbret_tlbi(env, e2_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                              "false);"),
    "tlbi_aa64_alle2is_write": ("a6700_tlbret_tlbi(env, e2_tlbmask(env), A6700_TLBRET_ALL, 0, 0, 0, "
                                "true);"),
    "tlbi_aa64_alle3_write": ("a6700_tlbret_tlbi(env, vae3_tlbmask(), A6700_TLBRET_ALL, 0, 0, 0, "
                              "false);"),
    "tlbi_aa64_alle3is_write": ("a6700_tlbret_tlbi(env, vae3_tlbmask(), A6700_TLBRET_ALL, 0, 0, 0, "
                                "true);"),
    "tlbi_aa64_vae2_write": ("a6700_tlbret_tlbi(env, vae2_tlbmask(env), A6700_TLBRET_VA_ANY, "
                             "sextract64(value << 12, 0, 56), 0, 0, false);"),
    "tlbi_aa64_vae2is_write": ("a6700_tlbret_tlbi(env, vae2_tlbmask(env), A6700_TLBRET_VA_ANY, "
                               "sextract64(value << 12, 0, 56), 0, 0, true);"),
    "tlbi_aa64_vae3_write": ("a6700_tlbret_tlbi(env, vae3_tlbmask(), A6700_TLBRET_VA_ANY, "
                             "sextract64(value << 12, 0, 56), 0, 0, false);"),
    "tlbi_aa64_vae3is_write": ("a6700_tlbret_tlbi(env, vae3_tlbmask(), A6700_TLBRET_VA_ANY, "
                               "sextract64(value << 12, 0, 56), 0, 0, true);"),
    "tlbi_aa64_vae1is_write": ("a6700_tlbret_tlbi(env, vae1_tlbmask(env), (strstr(ri->name, \"VAA\") ? "
                               "A6700_TLBRET_VA_ANY : A6700_TLBRET_VA_ASID), sextract64(value << 12, 0, 56), "
                               "value >> 48, 0, true);"),
    "tlbi_aa64_vae1_write": ("a6700_tlbret_tlbi(env, vae1_tlbmask(env), (strstr(ri->name, \"VAA\") ? "
                             "A6700_TLBRET_VA_ANY : A6700_TLBRET_VA_ASID), sextract64(value << 12, 0, 56), "
                             "value >> 48, 0, tlb_force_broadcast(env));"),
}
TLBI_RVAE_CALLERS = 8   # do_rvae_write(env, value, ...) call sites (RVAE/RVAAE 1, 2, 3 and RIPAS2E1 IS and non-IS)

TLBI_DO_RVAE_OLD = ("static void do_rvae_write(CPUARMState *env, uint64_t value,\n"
                    "                          int idxmap, bool synced)\n")
TLBI_DO_RVAE_NEW = ("static void do_rvae_write(CPUARMState *env, const ARMCPRegInfo *ri,\n"
                    "                          uint64_t value, int idxmap, bool synced)\n")
TLBI_RANGE_ANCHOR = "    range = tlbi_aa64_get_range(env, one_idx, value);\n"
TLBI_RANGE_NEW = TLBI_RANGE_ANCHOR + (
    "    /* a6700 cp-tlb-retention (plan V) */\n"
    "    a6700_tlbret_tlbi(env, idxmap, strstr(ri->name, \"RVAA\") ? A6700_TLBRET_RANGE_ANY : "
    "A6700_TLBRET_RANGE_ASID, range.base, range.length, value >> 48, synced);\n")


def read(path):
    with open(path, encoding="utf-8") as handle:
        return handle.read()


def write(path, text):
    with open(path, "w", encoding="utf-8") as handle:
        handle.write(text)


def replace_once(text, old, new, where):
    if text.count(old) != 1:
        sys.exit("anchor not found exactly once in %s: %r" % (where, old[:60]))
    return text.replace(old, new)


def wrap_hook(hook, width=100):
    """Wrap a hook call at ', ' so that every line fits QEMU's 100 columns (continuation: 8 spaces)."""
    words = hook.split(", ")
    lines = []
    line = "    "
    for i, word in enumerate(words):
        piece = word if i == len(words) - 1 else word + ", "
        if len(line) + len(piece.rstrip()) > width and line.strip():
            lines.append(line.rstrip())
            line = "        "
        line += piece
    lines.append(line.rstrip())
    return "\n".join(lines) + "\n"


def hook_function(text, name, hook):
    """Insert hook after the CPUState line of the static TLBI helper `name`."""
    head = "static void %s(" % name
    if text.count(head) != 1:
        sys.exit("TLBI helper not found exactly once: %s" % name)
    start = text.index(head)
    end = text.index("\n}\n", start)
    cs = text.find("\n    CPUState *cs = ", start)
    if cs < 0 or cs > end:
        sys.exit("no CPUState line in TLBI helper: %s" % name)
    line_end = text.index("\n", cs + 1)
    return text[:line_end + 1] + wrap_hook(hook) + text[line_end + 1:]


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_cp_tlb_retention.py <qemu-source-root>")
    root = sys.argv[1]
    if anchor_set(root) != "11.1":
        sys.exit("patch_cp_tlb_retention.py: 11.1 trees only")

    path = os.path.join(root, "target", "arm", "ptw.c")
    text = read(path)
    if MARK_PTW not in text:
        text = replace_once(text, PTW_INCLUDE_ANCHOR, PTW_INCLUDE, "ptw.c")
        text = replace_once(text, LEAF_TYPE_ANCHOR, LEAF_TYPE + LEAF_TYPE_ANCHOR, "ptw.c")
        text = replace_once(text, S1_FIELD_ANCHOR, S1_FIELD, "ptw.c")
        text = replace_once(text, LPAE_ANCHOR, LPAE_NEW, "ptw.c")
        text = replace_once(text, GET_PHYS_OLD, CORE + GET_PHYS_NEW, "ptw.c")
        write(path, text)

    path = os.path.join(root, "target", "arm", "internals.h")
    text = read(path)
    if MARK_INTERNALS not in text:
        text = replace_once(text, INTERNALS_ANCHOR, INTERNALS + INTERNALS_ANCHOR, "internals.h")
        write(path, text)

    path = os.path.join(root, "target", "arm", "cpu.c")
    text = read(path)
    if MARK_CPU not in text:
        text = replace_once(text, CPU_ANCHOR, CPU_NEW, "cpu.c")
        write(path, text)

    path = os.path.join(root, "target", "arm", "machine.c")
    text = read(path)
    if MARK_MACHINE not in text:
        text = replace_once(text, MACHINE_EXTERN_ANCHOR, MACHINE_EXTERN, "machine.c")
        text = replace_once(text, MACHINE_SUB_ANCHOR, MACHINE_SUB, "machine.c")
        write(path, text)

    path = os.path.join(root, "target", "arm", "tcg", "tlb-insns.c")
    text = read(path)
    if MARK_TLBINSNS not in text:
        for name, hook in TLBI_HOOKS.items():
            text = hook_function(text, name, hook)
        text = replace_once(text, TLBI_DO_RVAE_OLD, TLBI_DO_RVAE_NEW, "tlb-insns.c")
        if text.count("do_rvae_write(env, value, ") != TLBI_RVAE_CALLERS:
            sys.exit("do_rvae_write call sites: expected %d" % TLBI_RVAE_CALLERS)
        text = text.replace("do_rvae_write(env, value, ", "do_rvae_write(env, ri, value, ")
        text = replace_once(text, TLBI_RANGE_ANCHOR, TLBI_RANGE_NEW, "tlb-insns.c")
        write(path, text)
    print("cp-tlb-retention: patched %s" % root)


if __name__ == "__main__":
    main()
