#include "gicv3.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* Register layout follows the GICv3 architecture specification (IHI 0069);
   behaviour is checked against QEMU's hw/intc/arm_gicv3*. */

#define GICD_CTLR_EN_GRP0 1u
#define GICD_CTLR_EN_GRP1 2u
#define GICD_CTLR_ARE     (1u << 4)
#define GICD_CTLR_DS      (1u << 6)
#define SPURIOUS 1023
#define IDLE_PRIORITY 0x100

#define R(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

/* INTID i's state as CPU c sees it: banked below 32, shared above. */
void hv_gicv3_update(HvGic *g);

#define F(g, c, field, i) (*((i) < 32 ? &(g)->cpu[c].field[i] : &(g)->field[i]))

static int ncpus(HvGic *g) {
    return g->m->ncpus ? g->m->ncpus : 1;
}

static int pending(HvGic *g, int c, int i) {
    return F(g, c, latch, i) || (!F(g, c, edge, i) && F(g, c, level, i));
}

static int group_enabled(HvGic *g, int c, int grp) {
    return grp ? (g->ctlr & GICD_CTLR_EN_GRP1) && (g->cpu[c].igrpen1 & 1) : (g->ctlr & GICD_CTLR_EN_GRP0) && (g->cpu[c].igrpen0 & 1);
}

static int running_priority(HvGic *g, int c) {
    return g->cpu[c].depth ? g->cpu[c].stack[g->cpu[c].depth - 1].prio : IDLE_PRIORITY;
}

/* Which CPU an SPI goes to: IROUTER's Aff0 (one cluster), or CPU 0 for "any" (IRM). */
static int target_of(HvGic *g, int i) {
    uint64_t r = g->route[i];
    if ((r >> 31) & 1) return 0;
    int c = (int)(r & 0xff);
    return c < ncpus(g) ? c : 0;
}

/* CPU c's highest-priority pending interrupt; with `masked`, only one PMR and the running priority let through. */
static void sync_pend_bit(HvGic *g, int c, int i) {
    if (i < 32) {
        uint32_t bit = 1u << i;
        if (pending(g, c, i)) g->cpu_pend[c] |= bit;
        else g->cpu_pend[c] &= ~bit;
    } else {
        uint64_t bit = 1ull << (i & 63);
        if (pending(g, 0, i)) g->spi_pend[i >> 6] |= bit;
        else g->spi_pend[i >> 6] &= ~bit;
    }
}

static void sync_act_bit(HvGic *g, int c, int i) {
    if (i < 32) {
        uint32_t bit = 1u << i;
        if (g->cpu[c].active[i]) g->cpu_act[c] |= bit;
        else g->cpu_act[c] &= ~bit;
    } else {
        uint64_t bit = 1ull << (i & 63);
        if (g->active[i]) g->spi_act[i >> 6] |= bit;
        else g->spi_act[i >> 6] &= ~bit;
    }
}

static void sync_en_bit(HvGic *g, int c, int i) {
    if (i < 32) {
        uint32_t bit = 1u << i;
        if (g->cpu[c].enabled[i]) g->cpu_en[c] |= bit;
        else g->cpu_en[c] &= ~bit;
    } else {
        uint64_t bit = 1ull << (i & 63);
        if (g->enabled[i]) g->spi_on[i >> 6] |= bit;
        else g->spi_on[i >> 6] &= ~bit;
    }
}

static void rebuild_masks(HvGic *g) {
    memset(g->spi_on, 0, sizeof g->spi_on);
    memset(g->spi_pend, 0, sizeof g->spi_pend);
    memset(g->spi_act, 0, sizeof g->spi_act);
    for (int i = 32; i < HV_GIC_NUM_IRQS; i++) {
        sync_en_bit(g, 0, i);
        sync_pend_bit(g, 0, i);
        sync_act_bit(g, 0, i);
    }
    for (int c = 0; c < HV_MAX_CPUS; c++) {
        g->cpu_en[c] = 0;
        g->cpu_pend[c] = 0;
        g->cpu_act[c] = 0;
        for (int i = 0; i < 32; i++) {
            sync_en_bit(g, c, i);
            sync_pend_bit(g, c, i);
            sync_act_bit(g, c, i);
        }
    }
}

static int hppi(HvGic *g, int c, int masked) {
    int grp0_en = group_enabled(g, c, 0), grp1_en = group_enabled(g, c, 1);
    if (!grp0_en && !grp1_en) return SPURIOUS;
    int best = SPURIOUS, best_prio = 0x100;
    /* SGIs and PPIs, then only the enabled, pending, inactive SPIs: iterate set bitmask bits only. */
    for (uint32_t bits = g->cpu_en[c] & g->cpu_pend[c] & ~g->cpu_act[c]; bits; bits &= bits - 1) {
        int i = __builtin_ctz(bits);
        if (!(F(g, c, group, i) ? grp1_en : grp0_en)) continue;
        if (F(g, c, priority, i) < best_prio) {
            best = i;
            best_prio = F(g, c, priority, i);
        }
    }
    for (int w = 0; w < (HV_GIC_NUM_IRQS + 63) / 64; w++)
        for (uint64_t bits = g->spi_on[w] & g->spi_pend[w] & ~g->spi_act[w]; bits; bits &= bits - 1) {
            int i = w * 64 + __builtin_ctzll(bits);
            if (i < 32 || i >= HV_GIC_NUM_IRQS) continue;
            if (!g->enabled[i] || g->active[i] || !pending(g, c, i)) continue;
            if (target_of(g, i) != c) continue;
            if (!(g->group[i] ? grp1_en : grp0_en)) continue;
            if (g->priority[i] < best_prio) {
                best = i;
                best_prio = g->priority[i];
            }
        }
    if (best == SPURIOUS) return SPURIOUS;
    if (masked && (best_prio >= (int)(g->cpu[c].pmr & 0xff) || best_prio >= running_priority(g, c))) return SPURIOUS;
    return best;
}

static uint32_t update_cpu_locked(HvGic *g, int c) {
    if (c < 0 || c >= ncpus(g)) return 0;
    int i = hppi(g, c, 1);
    HvPerCpu *p = &g->m->percpu[c];
    int irq = i != SPURIOUS && F(g, c, group, i) == 1, fiq = i != SPURIOUS && F(g, c, group, i) == 0;
    int raised = (irq && !p->irq_line) || (fiq && !p->fiq_line);
    __atomic_store_n(&p->irq_line, irq, __ATOMIC_RELEASE);
    __atomic_store_n(&p->fiq_line, fiq, __ATOMIC_RELEASE);
    return (raised && g->m->cpus[c] && g->m->ncpus > 1) ? (1u << c) : 0;
}

static uint32_t update_all_locked(HvGic *g) {
    uint32_t wake = 0;
    for (int c = 0; c < ncpus(g); c++) wake |= update_cpu_locked(g, c);
    return wake;
}

static void wake_cpus(HvGic *g, uint32_t mask) {
    while (mask) {
        int c = __builtin_ctz(mask);
        mask &= mask - 1;
        if (g->m->cpus[c]) hv_cpu_wake(g->m->cpus[c]); /* it may be asleep in WFI, or running */
    }
}

static uint32_t hv_gicv3_set_irq_body(HvGic *g, int intid, int level) {
    if (intid < 32 || intid >= HV_GIC_NUM_IRQS) return 0;
    level = level != 0;
    if (g->level[intid] == level) return 0; /* nothing changed: skip the rescan */
    if (g->edge[intid] && level) g->latch[intid] = 1;
    g->level[intid] = (uint8_t)level;
    sync_pend_bit(g, 0, intid);
    return update_cpu_locked(g, target_of(g, intid));
}

static uint32_t hv_gicv3_set_ppi_body(HvGic *g, int c, int intid, int level) {
    if (intid < 16 || intid >= 32 || c < 0 || c >= HV_MAX_CPUS) return 0;
    HvGicCpu *k = &g->cpu[c];
    level = level != 0;
    if (k->level[intid] == level) return 0; /* the timer re-asserts every tick */
    if (k->edge[intid] && level) k->latch[intid] = 1;
    __atomic_store_n(&k->level[intid], (uint8_t)level, __ATOMIC_RELAXED);
    sync_pend_bit(g, c, intid);
    return update_cpu_locked(g, c);
}

static uint32_t hv_gicv3_pend_body(HvGic *g, int intid) {
    if (intid < 32 || intid >= HV_GIC_NUM_IRQS) return 0;
    g->latch[intid] = 1;
    sync_pend_bit(g, 0, intid);
    return update_cpu_locked(g, target_of(g, intid));
}

/* ---- the CPU interface ---- */

static uint64_t acknowledge(HvGic *g, int c, int grp, uint32_t *wake) {
    int i = hppi(g, c, 1);
    if (i == SPURIOUS || F(g, c, group, i) != grp) return SPURIOUS;
    F(g, c, active, i) = 1;
    F(g, c, latch, i) = 0;
    sync_act_bit(g, c, i);
    sync_pend_bit(g, c, i);
    HvGicCpu *k = &g->cpu[c];
    if (k->depth < 32) k->stack[k->depth++] = (HvGicActive){(uint16_t)i, F(g, c, priority, i), (uint8_t)grp};
    *wake |= update_cpu_locked(g, c);
    return (uint64_t)i;
}

static void end_of_interrupt(HvGic *g, int c, int intid) {
    if (intid < 0 || intid >= HV_GIC_NUM_IRQS) return;
    HvGicCpu *k = &g->cpu[c];
    if (k->depth) k->depth--; /* priority drop: the most recent acknowledge */
    if (!(k->icc_ctlr & 2)) {
        F(g, c, active, intid) = 0; /* EOImode 0 also deactivates */
        sync_act_bit(g, c, intid);
    }
}

static uint64_t icc_read_body(HvMachine *m, HvCpu *cpu, uint32_t reg, uint32_t *wake) {
    HvGic *g = m->gic;
    int c = (int)cpu->index;
    HvGicCpu *k = &g->cpu[c];
    int h;
    switch (reg) {
    case R(3, 0, 4, 6, 0): return k->pmr;
    case R(3, 0, 12, 12, 0): return acknowledge(g, c, 1, wake);        /* IAR1 */
    case R(3, 0, 12, 8, 0): return acknowledge(g, c, 0, wake);         /* IAR0 */
    case R(3, 0, 12, 12, 2):                                           /* HPPIR1 */
        h = hppi(g, c, 0);
        return h != SPURIOUS && F(g, c, group, h) == 1 ? (uint64_t)h : SPURIOUS;
    case R(3, 0, 12, 8, 2):                                            /* HPPIR0 */
        h = hppi(g, c, 0);
        return h != SPURIOUS && F(g, c, group, h) == 0 ? (uint64_t)h : SPURIOUS;
    case R(3, 0, 12, 11, 3): return running_priority(g, c) == IDLE_PRIORITY ? 0xff : (uint64_t)running_priority(g, c); /* RPR */
    case R(3, 0, 12, 8, 3): return k->bpr0;
    case R(3, 0, 12, 12, 3): return k->bpr1;
    case R(3, 0, 12, 12, 4): return k->icc_ctlr | 7u << 8 | 1u << 14;  /* CTLR: 8 priority bits, 16-bit IDs, SEIS 0, RSS */
    case R(3, 0, 12, 12, 5): return 7;                                 /* SRE: system registers only */
    case R(3, 0, 12, 12, 6): return k->igrpen0;
    case R(3, 0, 12, 12, 7): return k->igrpen1;
    case R(3, 0, 12, 8, 4): return (uint32_t)k->ap0r;
    case R(3, 0, 12, 9, 0): return (uint32_t)k->ap1r;
    default: return 0;                                                 /* AP*R1-3 and the rest */
    }
}

static uint32_t icc_write_body(HvMachine *m, HvCpu *cpu, uint32_t reg, uint64_t v) {
    HvGic *g = m->gic;
    int c = (int)cpu->index;
    HvGicCpu *k = &g->cpu[c];
    switch (reg) {
    case R(3, 0, 4, 6, 0): k->pmr = v & 0xff; return update_cpu_locked(g, c);
    case R(3, 0, 12, 12, 1): case R(3, 0, 12, 8, 1): { /* EOIR1/0 */
        int id = (int)(v & 0xffffff);
        end_of_interrupt(g, c, id);
        uint32_t wake = update_cpu_locked(g, c);
        if (id >= 32 && id < HV_GIC_NUM_IRQS) {
            int t = target_of(g, id);
            if (t != c) wake |= update_cpu_locked(g, t);
        }
        return wake;
    }
    case R(3, 0, 12, 11, 1): { /* DIR */
        int id = (int)(v & 0xffffff);
        if (id < HV_GIC_NUM_IRQS) {
            F(g, c, active, id) = 0;
            sync_act_bit(g, c, id);
            uint32_t wake = update_cpu_locked(g, c);
            if (id >= 32) {
                int t = target_of(g, id);
                if (t != c) wake |= update_cpu_locked(g, t);
            }
            return wake;
        }
        return 0;
    }
    case R(3, 0, 12, 8, 3): k->bpr0 = v & 7; return 0;
    case R(3, 0, 12, 12, 3): k->bpr1 = v & 7; return 0;
    case R(3, 0, 12, 12, 4): k->icc_ctlr = v & 3; return 0;            /* CBPR, EOImode */
    case R(3, 0, 12, 12, 6): k->igrpen0 = v & 1; return update_cpu_locked(g, c);
    case R(3, 0, 12, 12, 7): k->igrpen1 = v & 1; return update_cpu_locked(g, c);
    case R(3, 0, 12, 8, 4): k->ap0r = (uint32_t)v; return 0;
    case R(3, 0, 12, 9, 0): k->ap1r = (uint32_t)v; return 0;
    case R(3, 0, 12, 11, 5): case R(3, 0, 12, 11, 6): case R(3, 0, 12, 11, 7): { /* SGI1R, ASGI1R, SGI0R */
        int intid = (v >> 24) & 0xf;
        int irm = (v >> 40) & 1;
        uint64_t aff = (v >> 16 & 0xff) | (v >> 32 & 0xff) << 8 | (v >> 48 & 0xff) << 16; /* Aff1, Aff2, Aff3 */
        uint32_t rs = (v >> 44) & 0xf;
        uint32_t targets = 0;
        for (int t = 0; t < ncpus(g); t++) {
            uint64_t mp = m->cpus[t] ? m->cpus[t]->mpidr & 0xffffff : (uint64_t)t;
            int hit = irm ? t != c : aff == (mp >> 8) && rs == (mp & 0xff) >> 4 && ((v >> (mp & 0xf)) & 1);
            if (hit) {
                g->cpu[t].latch[intid] = 1;
                sync_pend_bit(g, t, intid);
                targets |= 1u << t;
            }
        }
        uint32_t wake = 0;
        while (targets) {
            int t = __builtin_ctz(targets);
            targets &= targets - 1;
            wake |= update_cpu_locked(g, t);
        }
        return wake;
    }
    default: return 0;
    }
}

/* ---- MMIO: bitmap, byte and route registers shared by GICD and GICR ---- */

/* Registers indexed by INTID, starting at `first` for this frame, as CPU c sees them. */
static uint32_t bank_read(HvGic *g, int c, uint32_t off, int first, int count) {
    uint32_t v = 0;
    int base;
    if (off >= 0x400 && off < 0x800) { /* IPRIORITYR: one byte each */
        base = first + (int)(off - 0x400);
        for (int b = 0; b < 4; b++)
            if (base + b - first < count) v |= (uint32_t)F(g, c, priority, base + b) << (b * 8);
        return v;
    }
    if (off >= 0xc00 && off < 0xd00) { /* ICFGR: two bits each */
        base = first + (int)(off - 0xc00) * 4;
        for (int b = 0; b < 16; b++)
            if (base + b - first < count && F(g, c, edge, base + b)) v |= 2u << (b * 2);
        return v;
    }
    uint32_t reg = off & ~0x7fu, idx = (off & 0x7f) / 4;
    base = first + (int)idx * 32;
    for (int b = 0; b < 32; b++) {
        int i = base + b;
        if (i - first >= count) break;
        int bit = 0;
        switch (reg) {
        case 0x080: bit = F(g, c, group, i); break;
        case 0x100: case 0x180: bit = F(g, c, enabled, i); break;
        case 0x200: case 0x280: bit = pending(g, c, i); break;
        case 0x300: case 0x380: bit = F(g, c, active, i); break;
        case 0xd00: bit = F(g, c, grpmod, i); break;
        default: break;
        }
        v |= (uint32_t)bit << b;
    }
    return v;
}

/* mask has ones in the bytes that were written. */
static void bank_write(HvGic *g, int c, uint32_t off, uint32_t v, uint32_t mask, int first, int count, int sgi_ppi) {
    int base;
    if (off >= 0x400 && off < 0x800) {
        base = first + (int)(off - 0x400);
        for (int b = 0; b < 4; b++)
            if ((mask >> (b * 8)) & 0xff && base + b - first < count) F(g, c, priority, base + b) = (uint8_t)(v >> (b * 8));
        return;
    }
    if (off >= 0xc00 && off < 0xd00) {
        base = first + (int)(off - 0xc00) * 4;
        for (int b = 0; b < 16; b++) {
            int i = base + b;
            if (i - first >= count || !((mask >> (b * 2)) & 3)) continue;
            if (sgi_ppi && i < 16) continue; /* SGIs are always edge */
            F(g, c, edge, i) = (v >> (b * 2 + 1)) & 1;
            sync_pend_bit(g, c, i);
        }
        return;
    }
    uint32_t reg = off & ~0x7fu, idx = (off & 0x7f) / 4;
    base = first + (int)idx * 32;
    for (int b = 0; b < 32; b++) {
        int i = base + b;
        if (i - first >= count) break;
        if (!((mask >> b) & 1)) continue;
        int bit = (v >> b) & 1;
        switch (reg) {
        case 0x080: F(g, c, group, i) = (uint8_t)bit; break;
        case 0x100:
            if (bit) {
                F(g, c, enabled, i) = 1;
                sync_en_bit(g, c, i);
            }
            break;
        case 0x180:
            if (bit) {
                F(g, c, enabled, i) = 0;
                sync_en_bit(g, c, i);
            }
            break;
        case 0x200:
            if (bit) {
                F(g, c, latch, i) = 1;
                sync_pend_bit(g, c, i);
            }
            break;
        case 0x280:
            if (bit) {
                F(g, c, latch, i) = 0;
                sync_pend_bit(g, c, i);
            }
            break;
        case 0x300:
            if (bit) {
                F(g, c, active, i) = 1;
                sync_act_bit(g, c, i);
            }
            break;
        case 0x380:
            if (bit) {
                F(g, c, active, i) = 0;
                sync_act_bit(g, c, i);
            }
            break;
        case 0xd00: F(g, c, grpmod, i) = (uint8_t)bit; break;
        default: break;
        }
    }
}

static uint32_t size_mask(uint64_t off, unsigned size) {
    uint32_t m = size >= 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
    return m << ((off & 3) * 8);
}

/* Registers for INTIDs 0-31. In the distributor they are reserved (ARE is set);
   the redistributor's SGI frame has only these. */
static int bank0(uint32_t a) {
    if (a >= 0x400 && a < 0x800) return a < 0x420;
    if (a >= 0xc00 && a < 0xd00) return a < 0xc08;
    return (a & 0x7f) < 4;
}

static uint64_t dist_read_body(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    if (off >= 0x6100 && off < 0x6100 + 8 * HV_GIC_NUM_IRQS) { /* IROUTER<n>, n >= 32 */
        uint64_t v = g->route[(off - 0x6000) / 8];
        return size == 8 ? v : (uint32_t)(v >> ((off & 4) * 8));
    }
    uint32_t word, a = (uint32_t)off & ~3u;
    switch (a) {
    case 0x0000: word = g->ctlr | GICD_CTLR_ARE | GICD_CTLR_DS; break;
    case 0x0004: word = (HV_GIC_NUM_IRQS / 32 - 1) | 15u << 19; break; /* ITLinesNumber, 16 ID bits */
    case 0x0008: word = 0x0300043b; break;                             /* IIDR: Arm, GICv3 */
    case 0xffe8: word = 0x3b; break;                                   /* PIDR2: ArchRev 3 */
    default:
        word = a >= 0x80 && a < 0x1000 && !bank0(a) ? bank_read(g, 0, a, 0, HV_GIC_NUM_IRQS) : 0;
        break;
    }
    return (word >> ((off & 3) * 8)) & (size >= 4 ? 0xffffffffu : (1u << (size * 8)) - 1);
}

static uint32_t dist_write_body(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    if (off >= 0x6100 && off < 0x6100 + 8 * HV_GIC_NUM_IRQS) {
        uint64_t *r = &g->route[(off - 0x6000) / 8];
        if (size == 8) *r = v;
        else if (off & 4) *r = (*r & 0xffffffffull) | v << 32;
        else *r = (*r & ~0xffffffffull) | (uint32_t)v;
        return 0;
    }
    uint32_t a = (uint32_t)off & ~3u, mask = size_mask(off, size);
    uint32_t word = (uint32_t)(v << ((off & 3) * 8));
    if (a == 0) {
        g->ctlr = (g->ctlr & ~mask) | (word & mask & (GICD_CTLR_EN_GRP0 | GICD_CTLR_EN_GRP1));
        return update_all_locked(g);
    }
    if (a >= 0x80 && a < 0x1000 && !bank0(a)) {
        bank_write(g, 0, a, word, mask, 0, HV_GIC_NUM_IRQS, 0);
        return update_all_locked(g);
    }
    return 0;
}

/* One redistributor per CPU, 128 KB apart: RD_base at 0, SGI_base at 0x10000. */
static uint64_t redist_read_body(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    uint64_t v = 0;
    int c = (int)(off >> 17);
    off &= 0x1ffff;
    if (c >= ncpus(g)) return 0;
    if (off < 0x10000) {
        uint64_t mp = g->m->cpus[c] ? g->m->cpus[c]->mpidr : (uint64_t)c;
        switch (off & ~7ull) {
        case 0x0000: v = (uint64_t)0x0300043b << 32; break;            /* CTLR 0, IIDR */
        case 0x0008: /* TYPER: affinity, processor number, Last on the final frame */
            v = (mp & 0xffffff) << 32 | (uint64_t)c << 8 | (c == ncpus(g) - 1 ? 1u << 4 : 0);
            break;
        case 0x0010: v = (uint64_t)g->cpu[c].waker << 32; break;        /* STATUSR, WAKER */
        case 0xffe8: v = 0x3b; break;
        default: break;
        }
        v >>= (off & 7) * 8;
    } else {
        uint32_t a = (uint32_t)(off - 0x10000) & ~3u;
        if (a >= 0x80 && a < 0x1000 && bank0(a))
            v = bank_read(g, c, a, 0, 32) >> ((off & 3) * 8);
    }
    return size == 8 ? v : v & ((1ull << (size * 8)) - 1);
}

static uint32_t redist_write_body(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    int c = (int)(off >> 17);
    off &= 0x1ffff;
    if (c >= ncpus(g)) return 0;
    if (off < 0x10000) {
        if ((off & ~3ull) == 0x14) {
            /* WAKER: clearing ProcessorSleep wakes it; ChildrenAsleep follows at once. */
            uint32_t sleep = (v >> (8 * (off & 3))) & 2;
            g->cpu[c].waker = sleep ? 6 : 0;
        }
        return 0;
    }
    uint32_t a = (uint32_t)(off - 0x10000) & ~3u, mask = size_mask(off, size);
    uint32_t word = (uint32_t)(v << ((off & 3) * 8));
    if (a >= 0x80 && a < 0x1000 && bank0(a)) {
        bank_write(g, c, a, word, mask, 0, 32, 1);
        return update_cpu_locked(g, c);
    }
    return 0;
}

/* Every way in takes the GIC's own non-recursive lock, and wakes target CPUs after dropping it.
   Devices call in holding the device lock; the CPUs' ICC registers and timers do not need it. */
void hv_gicv3_update(HvGic *g) {
    pthread_mutex_lock(&g->mu);
    rebuild_masks(g);
    uint32_t wake = update_all_locked(g);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
}

void hv_gicv3_set_irq(HvGic *g, int intid, int level) {
    if (intid < 32 || intid >= HV_GIC_NUM_IRQS) return;
    pthread_mutex_lock(&g->mu);
    uint32_t wake = hv_gicv3_set_irq_body(g, intid, level);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
}

void hv_gicv3_set_ppi(HvGic *g, int c, int intid, int level) {
    /* The timer re-asserts its level at every tick, and only CPU c sets its own
       PPIs: an unchanged level needs no lock (the GIC's is shared by all). */
    if (intid < 16 || intid >= 32 || c < 0 || c >= HV_MAX_CPUS) return;
    if (__atomic_load_n(&g->cpu[c].level[intid], __ATOMIC_RELAXED) == (level != 0))
        return;
    pthread_mutex_lock(&g->mu);
    uint32_t wake = hv_gicv3_set_ppi_body(g, c, intid, level);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
}

void hv_gicv3_pend(HvGic *g, int intid) {
    if (intid < 32 || intid >= HV_GIC_NUM_IRQS) return;
    pthread_mutex_lock(&g->mu);
    uint32_t wake = hv_gicv3_pend_body(g, intid);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
}

static uint64_t icc_read(HvMachine *m, HvCpu *cpu, uint32_t reg) {
    if (reg == R(3, 0, 12, 12, 5)) return 7; /* ICC_SRE_EL1: constant, lock-free */
    HvGic *g = m->gic;
    uint32_t wake = 0;
    pthread_mutex_lock(&g->mu);
    uint64_t v_ = icc_read_body(m, cpu, reg, &wake);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
    return v_;
}

static void icc_write(HvMachine *m, HvCpu *cpu, uint32_t reg, uint64_t v) {
    HvGic *g = m->gic;
    pthread_mutex_lock(&g->mu);
    uint32_t wake = icc_write_body(m, cpu, reg, v);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
}

static uint64_t dist_read(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    pthread_mutex_lock(&g->mu);
    uint64_t v_ = dist_read_body(opaque, off, size);
    pthread_mutex_unlock(&g->mu);
    return v_;
}

static void dist_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    pthread_mutex_lock(&g->mu);
    uint32_t wake = dist_write_body(opaque, off, v, size);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
}

static uint64_t redist_read(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    pthread_mutex_lock(&g->mu);
    uint64_t v_ = redist_read_body(opaque, off, size);
    pthread_mutex_unlock(&g->mu);
    return v_;
}

static void redist_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    pthread_mutex_lock(&g->mu);
    uint32_t wake = redist_write_body(opaque, off, v, size);
    pthread_mutex_unlock(&g->mu);
    if (wake) wake_cpus(g, wake);
}

HvGic *hv_gicv3_create(HvMachine *m, uint64_t dist_pa, uint64_t redist_pa) {
    HvGic *g = calloc(1, sizeof *g);
    pthread_mutex_init(&g->mu, NULL);
    g->m = m;
    for (int c = 0; c < HV_MAX_CPUS; c++) {
        g->cpu[c].waker = 6; /* ProcessorSleep and ChildrenAsleep until the guest wakes it */
        for (int i = 0; i < 16; i++) g->cpu[c].edge[i] = 1;
    }
    m->gic = g;
    m->icc_read = icc_read;
    m->icc_write = icc_write;
    hv_machine_add_mmio(m, dist_pa, 0x10000, g, dist_read, dist_write, "gicv3-dist");
    m->mmio[m->nmmio - 1].self_locked = 1;
    hv_machine_add_mmio(m, redist_pa, 0x400000, g, redist_read, redist_write, "gicv3-redist");
    m->mmio[m->nmmio - 1].self_locked = 1;
    return g;
}
