import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MALI = ROOT / 'qemu-overlay/hw/arm/ch_mali.c'

MOCK_AND_HARNESS = r'''
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t hwaddr;
typedef int *qemu_irq;
typedef struct MachineState { int unused; } MachineState;
typedef struct MemoryRegion { int unused; } MemoryRegion;
typedef struct MemoryRegionOps {
    void *read, *write;
    int endianness;
    struct { int min_access_size, max_access_size; } valid, impl;
} MemoryRegionOps;

#define DEVICE_LITTLE_ENDIAN 0
#define LOG_UNIMP 1
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define HWADDR_PRIx PRIx64
#define OBJECT(x) (x)
#define g_new0(type, n) ((type *)calloc((n), sizeof(type)))

static void qemu_set_irq(qemu_irq irq, int level) { if (irq) *irq = level; }
static void qemu_log_mask(int mask, const char *fmt, ...) { (void)mask; (void)fmt; }
static void memory_region_init_io(MemoryRegion *mr, void *owner,
                                  const MemoryRegionOps *ops, void *opaque,
                                  const char *name, uint64_t size)
{ (void)mr; (void)owner; (void)ops; (void)opaque; (void)name; (void)size; }
static void memory_region_add_subregion_overlap(MemoryRegion *memory, uint64_t addr,
                                                MemoryRegion *mr, int priority)
{ (void)memory; (void)addr; (void)mr; (void)priority; }
static MemoryRegion *get_system_memory(void) { static MemoryRegion sys; return &sys; }
static void qemu_register_reset(void (*reset)(void *), void *opaque)
{ (void)reset; (void)opaque; }

#include "ch_mali_under_test.c"

static int failures;
#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: " fmt "\n", __func__, __LINE__, ##__VA_ARGS__); \
        failures++; \
    } \
} while (0)

static uint32_t rd(ChMaliState *s, hwaddr off)
{
    return (uint32_t)ch_mali_read(s, off, 4);
}

static void wr(ChMaliState *s, hwaddr off, uint32_t value)
{
    ch_mali_write(s, off, value, 4);
}

static void test_reset_and_ids(void)
{
    ChMaliState s;
    int irq = 0;
    memset(&s, 0, sizeof(s));
    s.irq = &irq;
    ch_mali_reset(&s);
    CHECK(rd(&s, 0x006c) == 0x0d070000u, "GP product id %#x", rd(&s, 0x006c));
    CHECK(rd(&s, 0x8000 + 0x1000) == 0xcf080000u, "PP product id %#x", rd(&s, 0x8000 + 0x1000));
    CHECK(rd(&s, 0x3004) == 0x80000008u, "MMU0 reset status %#x", rd(&s, 0x3004));
    CHECK(rd(&s, 0x25004) == 0x80000008u, "broadcast MMU readback %#x", rd(&s, 0x25004));
}

static void test_gp_irq_level_semantics(void)
{
    ChMaliState s;
    int irq = 0;
    memset(&s, 0, sizeof(s));
    s.irq = &irq;
    ch_mali_reset(&s);
    wr(&s, 0x2c, 1);       /* unmask GP VS end */
    wr(&s, 0x20, 1);       /* model completes the trivial job immediately */
    CHECK(rd(&s, 0x24) & 1, "raw GP IRQ missing: %#x", rd(&s, 0x24));
    CHECK(rd(&s, 0x30) & 1, "masked GP IRQ missing: %#x", rd(&s, 0x30));
    CHECK(irq == 1, "qemu IRQ line not raised (%d)", irq);
    wr(&s, 0x28, 1);
    CHECK(!(rd(&s, 0x24) & 1), "GP IRQ not cleared: %#x", rd(&s, 0x24));
    CHECK(irq == 0, "qemu IRQ line not lowered (%d)", irq);
}

static void test_pp_broadcast_and_irq(void)
{
    ChMaliState s;
    int irq = 0;
    memset(&s, 0, sizeof(s));
    s.irq = &irq;
    ch_mali_reset(&s);
    wr(&s, 0x26000 + 0x1028, 1); /* unmask end-of-frame on all real PPs */
    wr(&s, 0x26000 + 0x100c, 1u << 6); /* broadcast start */
    for (hwaddr base = 0x8000; base <= 0xc000; base += 0x2000) {
        CHECK(rd(&s, base + 0x1020) & 1, "PP %#lx end-of-frame missing", (unsigned long)base);
    }
    CHECK(rd(&s, 0x26000 + 0x102c) & 1, "broadcast masked IRQ missing");
    CHECK(irq == 1, "PP IRQ line not raised (%d)", irq);
    wr(&s, 0x26000 + 0x1024, 1);
    CHECK(!(rd(&s, 0x26000 + 0x102c) & 1), "broadcast IRQ clear failed");
    CHECK(irq == 0, "PP IRQ line not lowered (%d)", irq);
}

static void test_pp_reset_completion(void)
{
    ChMaliState s;
    int irq = 0;
    memset(&s, 0, sizeof(s));
    s.irq = &irq;
    ch_mali_reset(&s);
    wr(&s, 0x8000 + 0x1028, 1u << 12);
    wr(&s, 0x8000 + 0x100c, 1u << 5);
    CHECK(rd(&s, 0x8000 + 0x1020) & (1u << 12),
          "PP reset completion missing %#x", rd(&s, 0x8000 + 0x1020));
    CHECK(irq == 1, "reset-completion IRQ line not raised (%d)", irq);
}

static void test_mmu_commands_and_alignment(void)
{
    ChMaliState s;
    int irq = 0;
    memset(&s, 0, sizeof(s));
    s.irq = &irq;
    ch_mali_reset(&s);
    wr(&s, 0x3000, 0x12345);
    CHECK(rd(&s, 0x3000) == 0x12000, "DPT pointer not page-aligned %#x", rd(&s, 0x3000));
    wr(&s, 0x3008, 0); /* enable paging */
    CHECK((rd(&s, 0x3004) & 9) == 9, "paging+idle status %#x", rd(&s, 0x3004));
    wr(&s, 0x3008, 2); /* enable stall */
    CHECK(rd(&s, 0x3004) & 4, "stall-active missing %#x", rd(&s, 0x3004));
    wr(&s, 0x3008, 3); /* disable stall */
    CHECK(!(rd(&s, 0x3004) & 4) && (rd(&s, 0x3004) & 0x80000000u),
          "stall-inactive status %#x", rd(&s, 0x3004));
}

int main(void)
{
    test_reset_and_ids();
    test_gp_irq_level_semantics();
    test_pp_broadcast_and_irq();
    test_pp_reset_completion();
    test_mmu_commands_and_alignment();
    if (failures) {
        fprintf(stderr, "%d Mali model checks failed\n", failures);
        return 1;
    }
    puts("Mali model checks passed");
    return 0;
}
'''


class MaliModelTests(unittest.TestCase):
    def test_register_and_irq_model(self):
        source = MALI.read_text()
        source = source.replace('#include "ch_emulator.h"', '', 1)
        with tempfile.TemporaryDirectory() as td:
            td = Path(td)
            (td / 'ch_mali_under_test.c').write_text(source)
            harness = td / 'harness.c'
            binary = td / 'mali-model-test'
            harness.write_text(MOCK_AND_HARNESS)
            build = subprocess.run(
                ['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-O0',
                 '-I', str(td), str(harness), '-o', str(binary)],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            self.assertEqual(build.returncode, 0, build.stdout)
            run = subprocess.run([str(binary)], stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, text=True)
            self.assertEqual(run.returncode, 0, run.stdout)
            self.assertIn('Mali model checks passed', run.stdout)


if __name__ == '__main__':
    unittest.main()
