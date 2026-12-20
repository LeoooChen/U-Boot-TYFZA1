import ctypes as C
import errno
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]


class NandEnvTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = ROOT / 'build/nand-env-test'
        work.mkdir(parents=True, exist_ok=True)
        source = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <zlib.h>
#define ENV_VALID 1
#define ENV_REDUND 2
#define CONFIG_ENV_RANGE 0x40000
#define ENV_SIZE (CONFIG_ENV_RANGE - 5)
#define PRIMARY 0x280000
#define SECONDARY 0x2c0000
#define malloc_cache_aligned malloc
typedef unsigned char u_char;
typedef struct { uint32_t crc; u_char flags; u_char data[ENV_SIZE]; } env_t;
struct mtd_info { size_t size, erasesize, writesize; };
struct erase_info { struct mtd_info *mtd; size_t addr, len; };
struct nand_env_location { struct { size_t offset; } erase_opts; };
static struct { int env_valid; } global, *gd = &global;
static struct mtd_info nand = { 0x10000000, 0x20000, 0x800 };
static const struct nand_env_location locations[] = { {{PRIMARY}}, {{SECONDARY}} };
static env_t media[2];
static unsigned int erase_count, erase_mask, writes, export_serial, fault;
static size_t written_offset;
static struct mtd_info *get_nand_dev_by_index(int index) { return index ? NULL : &nand; }
static int mtd_block_isbad(struct mtd_info *mtd, size_t offset) {
    return fault == 1 && offset % CONFIG_ENV_RANGE == mtd->erasesize;
}
static int mtd_erase(struct mtd_info *mtd, struct erase_info *erase) {
    unsigned int copy = erase->addr >= SECONDARY;
    size_t within = erase->addr - locations[copy].erase_opts.offset;
    if (erase->len != mtd->erasesize || within + erase->len > sizeof(env_t)) return -EINVAL;
    if (fault == 2 && within) return -EIO;
    erase_count++;
    erase_mask |= 1U << copy;
    memset((u_char *)&media[copy] + within, 0xff, erase->len);
    return 0;
}
static int mtd_write(struct mtd_info *mtd, size_t offset, size_t length,
                     size_t *done, const u_char *data) {
    (void)mtd;
    unsigned int copy = offset == SECONDARY;
    if (offset != locations[copy].erase_opts.offset || length != sizeof(env_t)) return -EINVAL;
    writes++;
    written_offset = offset;
    *done = fault == 3 ? length / 2 : length;
    memcpy(&media[copy], data, *done);
    return 0;
}
static int mtd_read(struct mtd_info *mtd, size_t offset, size_t length,
                    size_t *done, u_char *data) {
    (void)mtd;
    unsigned int copy = offset == SECONDARY;
    if (offset != locations[copy].erase_opts.offset || length != sizeof(env_t)) return -EINVAL;
    *done = length;
    memcpy(data, &media[copy], length);
    if (fault == 4 && writes && offset == written_offset) data[length - 1] ^= 1;
    return fault == 5 ? -EUCLEAN : 0;
}
static int env_export(env_t *env) {
    env->flags = ++export_serial;
    memset(env->data, 17 + export_serial, sizeof(env->data));
    env->crc = crc32(0, env->data, sizeof(env->data));
    return 0;
}
#include "tyfza1-nand-save.inc"
void reset(int active, unsigned int serial) {
    memset(media, 0xff, sizeof(media));
    gd->env_valid = active;
    if (active) {
        env_t *original = &media[active - 1];
        memset(original->data, 0x62, sizeof(original->data));
        original->crc = crc32(0, original->data, sizeof(original->data));
        original->flags = serial;
    }
    erase_count = erase_mask = writes = export_serial = fault = 0;
}
int save(unsigned int injected) {
    static env_t next;
    erase_count = erase_mask = writes = 0;
    fault = injected;
    return tyfza1_env_nand_save(locations, &next);
}
unsigned int operations(unsigned int key) {
    if (key == 0) return erase_count;
    if (key == 1) return erase_mask;
    if (key == 2) return writes;
    return gd->env_valid;
}
unsigned int flags(unsigned int copy) { return media[copy].flags; }
int original_unchanged(unsigned int copy) {
    size_t index;
    for (index = 0; index < sizeof(media[copy].data); index++)
        if (media[copy].data[index] != 0x62) return 0;
    return tyfza1_env_crc_valid(&media[copy]);
}
'''
        library = work / 'env.so'
        subprocess.run(['cc', '-x', 'c', '-shared', '-fPIC', '-Wall', '-Wextra', '-Werror',
                        '-I'+str(ROOT/'overlay/env'), '-', '-lz', '-o', str(library)],
                       input=source, text=True, check=True)
        cls.lib = C.CDLL(str(library))

    def test_first_save_records_primary_then_next_save_uses_secondary(self):
        self.lib.reset(0, 0)
        self.assertEqual(self.lib.save(0), 0)
        self.assertEqual((self.lib.operations(1), self.lib.operations(3)), (1, 1))
        self.assertEqual(self.lib.save(5), 0)
        self.assertEqual((self.lib.operations(1), self.lib.operations(3)), (2, 2))
        self.assertEqual((self.lib.flags(0), self.lib.flags(1)), (1, 2))

    def test_target_faults_never_touch_active_environment(self):
        for active in (1, 2):
            for fault in (1, 2, 3, 4):
                with self.subTest(active=active, fault=fault):
                    self.lib.reset(active, 11)
                    self.assertEqual(self.lib.save(fault), -errno.EIO)
                    self.assertEqual(self.lib.operations(1), 0 if fault == 1 else 1 << (2 - active))
                    self.assertEqual(self.lib.operations(3), active)
                    self.assertEqual(self.lib.original_unchanged(active - 1), 1)

    def test_failed_attempt_does_not_skip_serial_at_wrap(self):
        self.lib.reset(1, 254)
        self.assertEqual(self.lib.save(3), -errno.EIO)
        self.assertEqual(self.lib.save(0), 0)
        self.assertEqual(self.lib.flags(1), 255)
        self.assertEqual(self.lib.save(0), 0)
        self.assertEqual(self.lib.flags(0), 0)

    def test_initial_readback_error_cannot_erase_newly_discovered_valid_copy(self):
        self.lib.reset(0, 0)
        self.assertEqual(self.lib.save(4), -errno.EIO)
        self.assertEqual(self.lib.operations(3), 0)
        self.assertEqual(self.lib.save(0), -errno.EIO)
        self.assertEqual(self.lib.operations(0), 0)


if __name__ == '__main__':
    unittest.main()
