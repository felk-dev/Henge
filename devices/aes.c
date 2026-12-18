#include "aes.h"

#include <CommonCrypto/CommonCryptor.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Command and register layout from QEMU's hw/vmapple/aes.c. */
#define CMD_SHIFT 28
#define CMD_KEY 0x1
#define CMD_IV 0x2
#define CMD_DATA 0x5
#define CMD_STORE_IV 0x6
#define CMD_FLAG 0x8

#define REG_STATUS 0x0c
#define REG_IRQ_STATUS 0x18
#define REG_IRQ_ENABLE 0x1c
#define REG_WATERMARK 0x20
#define REG_Q_STATUS 0x24
#define REG_FLAG_INFO 0x30
#define REG_FIFO 0x200

#define IRQ_INVALID_CMD (1u << 2)
#define IRQ_FLAG (1u << 5)

static const uint32_t key_lens[4] = {16, 24, 32, 64};

/* Built-in keys 1-3, as QEMU defines them: 32 bytes, the first byte is the index. */
static HvAesKey builtin(uint32_t sel) {
    HvAesKey k = {.len = 32};
    k.key[0] = (uint8_t)sel;
    return k;
}

static void update_irq(HvAes *a) {
    hv_gicv3_set_irq(a->gic, a->intid, (a->irq_status & a->irq_enable) != 0);
}

static int has_payload(HvAes *a, uint32_t words) {
    return a->fifo_idx >= words + 1;
}

static int cmd_key(HvAes *a) {
    uint32_t cmd = a->fifo[0];
    uint32_t sel = (cmd >> 24) & 7, ctx = (cmd >> 27) & 1, mode = (cmd >> 16) & 3;
    if (mode > 1) { /* only ECB (0) and CBC (1); drop the command */
        if (a->m->log) fprintf(stderr, "hengevm: aes: key command %08x asks for mode %u (not modelled)\n", cmd, mode);
        return 1;
    }
    a->cbc = mode == 1;
    a->encrypt = (cmd >> 20) & 1;
    if (sel) {
        static unsigned seen;
        if (!(seen & (1u << sel)) && a->m->log) {
            seen |= 1u << sel;
            fprintf(stderr, "hengevm: aes: key select %u (cmd %08x)%s\n", sel, cmd, sel <= 3 ? "" : " not modelled");
        }
        if (sel <= 3) a->key[ctx] = builtin(sel);
        return 1;
    }
    uint32_t len = key_lens[(cmd >> 22) & 3];
    if (len > sizeof a->key[ctx].key) return 1;
    if (!has_payload(a, len / 4)) return 0; /* wait for the key words */
    memcpy(a->key[ctx].key, &a->fifo[1], len);
    a->key[ctx].len = len;
    return 1;
}

static int cmd_iv(HvAes *a) {
    uint32_t ctx = (a->fifo[0] >> 26) & 3;
    if (!has_payload(a, 4)) return 0;
    memcpy(a->iv[ctx], &a->fifo[1], 16);
    return 1;
}

static int cmd_data(HvAes *a) {
    if (!has_payload(a, 3)) return 0;
    uint32_t cmd = a->fifo[0];
    uint32_t key_ctx = (cmd >> 27) & 1, iv_ctx = (cmd >> 25) & 3, len = cmd & 0xffffff;
    if (!len) return 1;
    uint64_t src = a->fifo[2] | (((uint64_t)a->fifo[1] << 16) & 0xffff00000000ull);
    uint64_t dst = a->fifo[3] | (((uint64_t)a->fifo[1] << 32) & 0xffff00000000ull);
    HvAesKey *k = &a->key[key_ctx];
    if (k->len != 16 && k->len != 24 && k->len != 32) {
        if (a->m->log) fprintf(stderr, "hengevm: aes: data command %08x with a %u-byte key (not modelled)\n", cmd, k->len);
        return 1;
    }
    if (len & 15) {
        if (a->m->log) fprintf(stderr, "hengevm: aes: cipher failed (%d), length %u\n", (int)kCCAlignmentError, len);
        return 1;
    }
    uint8_t *in = hv_phys_ptr(a->m, src, len), *out = hv_phys_ptr(a->m, dst, len);
    if (!in || !out) {
        if (a->m->log) fprintf(stderr, "hengevm: aes: DMA outside RAM (%llx -> %llx, %u bytes)\n",
                               (unsigned long long)src, (unsigned long long)dst, len);
        return 1;
    }
    uintptr_t ip = (uintptr_t)in, op = (uintptr_t)out;
    int direct = (ip == op) || (ip + len <= op) || (op + len <= ip);
    uint8_t *dst_buf = out;
    if (!direct) {
        if (len > a->scratch_cap) {
            uint8_t *p = realloc(a->scratch, len);
            if (!p) return 1;
            a->scratch = p;
            a->scratch_cap = len;
        }
        dst_buf = a->scratch;
    }
    CCCryptorRef ref = (CCCryptorRef)a->cryptor[key_ctx];
    CCCryptorStatus st = kCCSuccess;
    if (!ref || a->ckey[key_ctx].len != k->len || memcmp(a->ckey[key_ctx].key, k->key, k->len) != 0 ||
        a->cenc[key_ctx] != a->encrypt || a->ccbc[key_ctx] != a->cbc) {
        if (ref) {
            CCCryptorRelease(ref);
            a->cryptor[key_ctx] = NULL;
            ref = NULL;
        }
        CCCryptorRef nref = NULL;
        st = CCCryptorCreate(a->encrypt ? kCCEncrypt : kCCDecrypt, kCCAlgorithmAES, a->cbc ? 0 : kCCOptionECBMode,
                             k->key, k->len, a->cbc ? (const void *)a->iv[iv_ctx] : NULL, &nref);
        if (st == kCCSuccess) {
            ref = nref;
            a->cryptor[key_ctx] = ref;
            a->ckey[key_ctx] = *k;
            a->cenc[key_ctx] = a->encrypt;
            a->ccbc[key_ctx] = a->cbc;
        }
    } else if (a->cbc) {
        st = CCCryptorReset(ref, (const void *)a->iv[iv_ctx]);
    }
    size_t moved = 0;
    if (st == kCCSuccess) st = CCCryptorUpdate(ref, in, len, dst_buf, len, &moved);
    if (st == kCCSuccess && moved == len) {
        if (!direct) memcpy(out, dst_buf, len);
        hv_dma_written(a->m, dst, len);
    } else {
        if (a->cryptor[key_ctx]) {
            CCCryptorRelease((CCCryptorRef)a->cryptor[key_ctx]);
            a->cryptor[key_ctx] = NULL;
        }
        if (a->m->log) fprintf(stderr, "hengevm: aes: cipher failed (%d), length %u\n", (int)st, len);
    }
    return 1;
}

static int cmd_store_iv(HvAes *a) {
    if (!has_payload(a, 1)) return 0;
    uint32_t cmd = a->fifo[0];
    uint32_t ctx = (cmd >> 26) & 3;
    uint64_t addr = a->fifo[1] | (((uint64_t)cmd << 32) & 0xff00000000ull);
    hv_phys_write(a->m, addr, a->iv[ctx], 16);
    return 1;
}

static int fifo_process(HvAes *a) {
    if (!a->fifo_idx) return 0;
    static int aes_log = -1;
    if (aes_log < 0) aes_log = getenv("HENGEVM_AES_LOG") != NULL;
    if (a->m->log >= 1 && aes_log)
        fprintf(stderr, "hengevm: aes cmd %x (word %u of command %08x)\n", a->fifo[0] >> CMD_SHIFT, a->fifo_idx, a->fifo[0]);
    int done, irq_dirty = 0;
    switch (a->fifo[0] >> CMD_SHIFT) {
    case CMD_KEY: done = cmd_key(a); break;
    case CMD_IV: done = cmd_iv(a); break;
    case CMD_DATA: done = cmd_data(a); break;
    case CMD_STORE_IV: done = cmd_store_iv(a); break;
    case CMD_FLAG:
        /* Commands complete as they arrive, so a flag raises its interrupt at once. */
        if ((a->fifo[0] >> 27) & 1) a->irq_status |= IRQ_FLAG, irq_dirty = 1;
        a->flag_info = a->fifo[0] & 0xff;
        done = 1;
        break;
    default:
        if (a->m->log) fprintf(stderr, "hengevm: aes: unknown command %08x\n", a->fifo[0]);
        a->irq_status |= IRQ_INVALID_CMD;
        irq_dirty = 1;
        done = 1;
        break;
    }
    if (done) a->fifo_idx = 0;
    return irq_dirty;
}

static uint64_t aes1_read(void *opaque, uint64_t off, unsigned size) {
    (void)size;
    HvAes *a = opaque;
    pthread_mutex_lock(&a->mu);
    uint64_t r = 0;
    switch (off) {
    case REG_STATUS: r = a->status; break;
    case REG_IRQ_STATUS: r = a->irq_status; break;
    case REG_IRQ_ENABLE: r = a->irq_enable; break;
    case REG_WATERMARK: r = a->watermark; break;
    case REG_Q_STATUS: r = a->q_status; break;
    case REG_FLAG_INFO: r = a->flag_info; break;
    default:
        if (a->m->log >= 2) fprintf(stderr, "hengevm: aes: read of unknown offset %llx\n", (unsigned long long)off);
        break;
    }
    pthread_mutex_unlock(&a->mu);
    return r;
}

static void aes1_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    (void)size;
    HvAes *a = opaque;
    pthread_mutex_lock(&a->mu);
    int irq_dirty = 0;
    switch (off) {
    case REG_IRQ_STATUS: a->irq_status &= ~(uint32_t)v; irq_dirty = 1; break;
    case REG_IRQ_ENABLE: a->irq_enable = (uint32_t)v; irq_dirty = 1; break;
    case REG_FIFO:
        if (a->fifo_idx < 9) a->fifo[a->fifo_idx++] = (uint32_t)v;
        irq_dirty = fifo_process(a);
        break;
    default:
        if (a->m->log >= 2) fprintf(stderr, "hengevm: aes: write of unknown offset %llx\n", (unsigned long long)off);
        pthread_mutex_unlock(&a->mu);
        return;
    }
    if (irq_dirty) update_irq(a);
    pthread_mutex_unlock(&a->mu);
}

static uint64_t aes2_read(void *opaque, uint64_t off, unsigned size) {
    (void)opaque, (void)off, (void)size;
    return 0;
}

static void aes2_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvAes *a = opaque;
    (void)size;
    if (a->m->log) fprintf(stderr, "hengevm: aes2: write +%llx = %llx (not modelled)\n", (unsigned long long)off, (unsigned long long)v);
}

HvAes *hv_aes_create(HvMachine *m, HvGic *gic, uint64_t pa1, uint64_t pa2, int intid) {
    HvAes *a = calloc(1, sizeof *a);
    pthread_mutex_init(&a->mu, NULL);
    a->m = m;
    a->gic = gic;
    a->intid = intid;
    a->status = 0x3f80; /* QEMU's reset values */
    a->q_status = 2;
    hv_machine_add_mmio(m, pa1, 0x4000, a, aes1_read, aes1_write, "aes");
    m->mmio[m->nmmio - 1].self_locked = 1;
    hv_machine_add_mmio(m, pa2, 0x4000, a, aes2_read, aes2_write, "aes2");
    m->mmio[m->nmmio - 1].self_locked = 1;
    return a;
}

void hv_aes_destroy(HvAes *a) {
    if (!a) return;
    for (int i = 0; i < 2; i++) {
        if (a->cryptor[i]) CCCryptorRelease((CCCryptorRef)a->cryptor[i]);
    }
    free(a->scratch);
    pthread_mutex_destroy(&a->mu);
    free(a);
}
