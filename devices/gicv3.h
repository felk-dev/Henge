#ifndef HENGEVM_GICV3_H
#define HENGEVM_GICV3_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "machine.h"

/* GICv3 with one security state (DS=1), no LPIs or ITS: the distributor, one
   redistributor per CPU, and each CPU's ICC_* system registers. INTIDs 0-15
   are SGIs, 16-31 PPIs (both banked per CPU), 32 and up SPIs. */
#define HV_GIC_NUM_IRQS (256 + 32) /* vmapple: 256 SPIs */

typedef struct HvGicActive {
    uint16_t intid;
    uint8_t prio, group;
} HvGicActive;

/* One CPU's redistributor (its SGIs and PPIs) and CPU interface. */
typedef struct HvGicCpu {
    uint8_t group[32], grpmod[32], enabled[32], latch[32], level[32], active[32], priority[32], edge[32];
    uint32_t waker;
    uint64_t pmr, bpr0, bpr1, icc_ctlr, igrpen0, igrpen1, sre;
    uint64_t ap0r, ap1r;         /* active priority bits, one per priority level >> 3 */
    HvGicActive stack[32];       /* acknowledged, not yet priority-dropped */
    int depth;
} HvGicCpu;

typedef struct HvGic {
    HvMachine *m;
    pthread_mutex_t mu;            /* the GIC's own lock (non-recursive; see gicv3.c) */
    /* Runtime bitmask caches (not serialized; rebuilt in hv_gicv3_update). */
    uint64_t spi_pend[(HV_GIC_NUM_IRQS + 63) / 64];
    uint64_t spi_act[(HV_GIC_NUM_IRQS + 63) / 64];
    uint32_t cpu_en[HV_MAX_CPUS];
    uint32_t cpu_pend[HV_MAX_CPUS];
    uint32_t cpu_act[HV_MAX_CPUS];
    uint32_t ctlr;                 /* GICD_CTLR */
    /* SPIs (INTIDs 32 and up; entries below 32 are unused: see HvGicCpu) */
    uint8_t group[HV_GIC_NUM_IRQS];
    uint8_t grpmod[HV_GIC_NUM_IRQS];
    uint8_t enabled[HV_GIC_NUM_IRQS];
    uint8_t latch[HV_GIC_NUM_IRQS];  /* edge or software pending */
    uint8_t level[HV_GIC_NUM_IRQS];  /* input line */
    uint8_t active[HV_GIC_NUM_IRQS];
    uint8_t priority[HV_GIC_NUM_IRQS];
    uint8_t edge[HV_GIC_NUM_IRQS];   /* ICFGR: 1 = edge-triggered */
    uint64_t route[HV_GIC_NUM_IRQS];
    uint64_t spi_on[(HV_GIC_NUM_IRQS + 63) / 64]; /* SPIs that may be enabled (a superset: hppi checks each) */
    HvGicCpu cpu[HV_MAX_CPUS];
} HvGic;

_Static_assert((offsetof(HvGic, ctlr) & 7) == 0, "HvGic snapshot alignment");

HvGic *hv_gicv3_create(HvMachine *m, uint64_t dist_pa, uint64_t redist_pa);
/* Drive an SPI's input line (32+). */
void hv_gicv3_set_irq(HvGic *g, int intid, int level);
/* Drive one CPU's PPI (16-31). */
void hv_gicv3_set_ppi(HvGic *g, int cpu, int intid, int level);
/* Make an SPI pending, as an MSI write does. */
void hv_gicv3_pend(HvGic *g, int intid);
/* Recompute every CPU's IRQ and FIQ inputs (waking any that just got one). */
void hv_gicv3_update(HvGic *g);

#endif
