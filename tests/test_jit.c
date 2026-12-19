#include "harness.h"

#include <stdlib.h>

DECLARE_PROGRAM(arith);
DECLARE_PROGRAM(loop);
DECLARE_PROGRAM(condbr);
DECLARE_PROGRAM(csel_ops);
DECLARE_PROGRAM(bl_sub);
DECLARE_PROGRAM(simd_fp);
DECLARE_PROGRAM(stolen);
DECLARE_PROGRAM(pcrel);
DECLARE_PROGRAM(long_block);
DECLARE_PROGRAM(pstate_bits);
DECLARE_PROGRAM(pac);
extern const char jit_programs_begin[], jit_programs_finish[];

static const TestProgram programs[] = {
    TEST_PROGRAM(arith),   TEST_PROGRAM(loop),   TEST_PROGRAM(condbr),
    TEST_PROGRAM(csel_ops), TEST_PROGRAM(bl_sub), TEST_PROGRAM(simd_fp),
    TEST_PROGRAM(stolen),  TEST_PROGRAM(pcrel),  TEST_PROGRAM(long_block), TEST_PROGRAM(pstate_bits),
};

typedef struct {
    HvCpu *cpu;
    uint64_t pc, follow;
    uint64_t value;
    int failed;
} BankRun;

/* Each new host thread needs its own JIT allocation chunk. With 1 MiB banks
   this fills a bank on each run and exercises the real capacity-exhaustion path. */
static void *run_bank_guest(void *opaque) {
    BankRun *r = opaque;
    r->cpu->pc = r->pc;
    r->cpu->x[0] = 0;
    if (hv_run(r->cpu) != HV_EXIT_HALT) r->failed = 1;
    if (!r->failed && r->follow) {
        r->cpu->pc = r->follow;
        if (hv_run(r->cpu) != HV_EXIT_HALT) r->failed = 1;
    }
    r->value = r->cpu->x[0];
    return NULL;
}

static int run_bank_thread(BankRun *r) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, run_bank_guest, r) != 0) return 1;
    if (pthread_join(thread, NULL) != 0) return 1;
    return r->failed;
}

static int check_jit_banks(void) {
    static HvMachine m;
    static HvCpu cpu;
    const uint32_t page_words = 16384 / sizeof(uint32_t);
    const uint32_t stop_word = page_words + 32;
    uint32_t *ram = aligned_alloc(16384, 32768);
    if (!ram) return 1;
    if (hv_machine_init(&m, 4u << 20) != 0) {
        free(ram);
        return 1;
    }
    int failed = 1;
    const char *stage = "setup";
    if (hv_jit_enable_recycling(&m.jit) != 0) goto done;
    memset(ram, 0, 32768);
    uint64_t base = (uint64_t)(uintptr_t)ram;
    uint64_t target = base + 16384;
    m.stop_pc = base + stop_word * 4;
    ram[0] = 0x14000000u | page_words; /* cross-page B to target */
    ram[page_words] = 0x91000400u;   /* add x0, x0, #1 */
    ram[page_words + 1] = 0x14000000u | (stop_word - page_words - 1);
    for (uint32_t i = page_words + 4; i < page_words + 7; i++)
        ram[i] = 0x14000000u | (stop_word - i);
    if (hv_machine_add_ram(&m, base, 32768, ram, 0) != 0) goto done;
    hv_cpu_reset(&cpu, &m);
    cpu.sp = base + 32768;

    BankRun r = {.cpu = &cpu, .pc = target};
    stage = "reuse after first switch";
    if (run_bank_thread(&r) || r.value != 1 || m.jit.bank != 0 || m.stats.translations != 1) goto done;
    r = (BankRun){.cpu = &cpu, .pc = base};
    if (run_bank_thread(&r) || r.value != 1 || m.jit.bank != 1 || m.stats.translations != 2) goto done;
    uint32_t slot = m.max_slots / HV_JIT_BANKS;
    if (!getenv("HV_NO_XCHAIN") && !(m.slots[slot] && m.slot_xpa[slot])) goto done;

    /* Visiting two empty banks keeps both blocks. Reusing bank 0 must drop the
       old target of the branch in bank 1 before executing the surviving source. */
    stage = "evict a target bank with an incoming cross-page chain";
    for (uint32_t bank = 2; bank < HV_JIT_BANKS; bank++) {
        r = (BankRun){.cpu = &cpu, .pc = target + (bank + 2) * 4};
        if (run_bank_thread(&r) || r.value || m.jit.bank != bank) goto done;
    }
    r = (BankRun){.cpu = &cpu, .pc = target + 24, .follow = base};
    if (run_bank_thread(&r) || r.value != 1 || m.jit.bank != 0 || m.stats.jit_recycles != 1 ||
        m.stats.translations != 6 || m.stats.flush_full != 0) goto done;

    /* A write to a code page still invalidates its incoming cross-page chain. */
    stage = "invalidate a rewritten code page";
    uint32_t add_two = 0x91000800u;
    if (hv_phys_write(&m, target, &add_two, sizeof add_two) != 0 || m.slots[slot] || m.slot_xpa[slot]) goto done;
    r = (BankRun){.cpu = &cpu, .pc = base};
    if (run_bank_thread(&r) || r.value != 2) goto done;

    __atomic_store_n(&m.flush_pending, HV_JIT_FLUSH_ALL, __ATOMIC_RELEASE);
    stage = "explicit full reset";
    r = (BankRun){.cpu = &cpu, .pc = target};
    uint64_t before = m.stats.translations;
    if (run_bank_thread(&r) || r.value != 2 || m.jit.bank != 0 || m.stats.translations != before + 1 ||
        m.stats.flush_full != 1) goto done;
    failed = 0;
done:
    if (failed) printf("JIT bank reuse: FAIL during %s\n", stage);
    else printf("JIT bank reuse, eviction, code write and full reset: ok\n");
    hv_machine_free(&m);
    free(ram);
    return failed;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static HvMachine m;
    if (hv_machine_init(&m, 4 << 20) != 0) {
        printf("machine init failed\n");
        return 1;
    }
    /* The programs' own text is guest RAM at PA = host address, so ADR and
       pointer values agree with the native run. */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                       (void *)jit_programs_begin, 1);
    uint8_t *stack = aligned_alloc(16384, 65536);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;

    m.trace = getenv("HV_TRACE") != NULL;
    int failed = 0;
    size_t count = sizeof programs / sizeof programs[0];
    for (size_t i = 0; i < count; i++) {
        const TestProgram *p = &programs[i];
        /* Two seeds per program: one with flags clear, one with NZCV set going in. */
        for (int variant = 0; variant < 2; variant++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + variant + 1, sp);
            if (variant) init.nzcv = 0xa0000000;
            run_native(p, &init, &native, NULL);
            int bad = run_jit(&m, p, &init, &jit, NULL);
            if (!bad) bad = compare_cpus(p->name, &native, &jit);
            printf("%-12s seed %d: %s\n", p->name, variant, bad ? "FAIL" : "ok");
            failed += bad != 0;
        }
    }
    /* PAC: compare against the inputs, with canonical pointers in the registers. */
    {
        static HvCpu init, jit;
        static const TestProgram pac_prog = TEST_PROGRAM(pac);
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 99, sp);
        for (int r = 0; r < 31; r++) init.x[r] = r & 1 ? 0xfffffe0007123450ull + r * 8 : 0x100004000ull + r * 8;
        int bad = run_jit(&m, &pac_prog, &init, &jit, NULL);
        HvCpu want = init;
        want.x[4] = 0;
        want.x[9] = init.x[30];  /* RETAB came back here, so x30 was restored */
        want.x[10] = init.x[30];
        if (!bad) bad = compare_cpus("pac", &want, &jit);
        printf("%-12s       : %s\n", "pac", bad ? "FAIL" : "ok");
        failed += bad != 0;
    }
    /* Again with a JIT region so small that it fills (and everything is flushed)
       in the middle of a program, chains pending and all. */
    {
        static HvMachine small;
        if (hv_machine_init(&small, 1024) != 0) return 1;
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1);
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
        for (size_t i = 0; i < count; i++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + 1, sp);
            run_native(&programs[i], &init, &native, NULL);
            int bad = run_jit(&small, &programs[i], &init, &jit, NULL);
            if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
            if (bad) printf("%-12s with a full JIT region: FAIL\n", programs[i].name);
            failed += bad != 0;
        }
        printf("with a 1 KB JIT region: %llu flushes\n", (unsigned long long)small.stats.block_flushes);
    }
    failed += check_jit_banks();
    printf("%zu programs x 2 seeds, %d failures, %d blocks translated\n", count, failed, m.nblocks);
    return failed != 0;
}
