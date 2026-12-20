import ctypes as C
import errno
import re
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]


class NandCommands(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        src = (ROOT / 'build/u-boot/board/realtek/tyfza1/vendor/spi_nand/cortina_spi_nand_base.c').read_text()

        def function(name):
            start = re.search(r'^(?:static )?int ' + name + r'\([^;{]*\)\s*\{', src, re.M).start()
            return src[start:src.index('\n}', start)+2] + '\n'

        prelude = r'''
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <sys/types.h>
#include <string.h>
#include <errno.h>
typedef unsigned char u8;
#define CONFIG_SYS_HZ 1000
#define MIN_TRY_COUNT 1
#define STATUS_OIP_MASK 1
#define STATUS_READY 0
#define STATUS_P_FAIL_MASK 8
#define STATUS_P_FAIL 8
#define STATUS_E_FAIL_MASK 4
#define STATUS_E_FAIL 4
#define MTD_OPS_RAW 1
#define SPI_NAND_NEED_DIE_SELECT 1
#define spinand_err(...) ((void)0)
#define spinand_debug(...) ((void)0)
#define spinand_info(...) ((void)0)
#define max(a,b) ((a)>(b)?(a):(b))
#define min(a,b) ((a)<(b)?(a):(b))
#define unlikely(x) (x)
#define MTD_OPS_AUTO_OOB 2
struct layout {int oobavail;};
struct spi_nand_info {int options,page_shift,lun_shift,lun_mask,block_shift,page_mask,page_size,oob_size,block_size; uint64_t size; unsigned ecc_strength,refresh_threshold; bool ecc_restore_pending;
 struct layout *ecclayout; u8 *oobbuf; int(*enable_ecc)(struct spi_nand_info*);int(*disable_ecc)(struct spi_nand_info*);void(*get_ecc_status)(struct spi_nand_info*,unsigned,unsigned*,unsigned*);};
struct mtd_oob_ops {int mode;size_t ooblen,oobretlen,len,retlen;u8 *oobbuf,*datbuf;};
enum {STATUS=1,LOAD,CACHE,WREN,PROGRAM,EXECUTE,DISABLE,ENABLE,MARKER,ERASE};
static unsigned seen; static int fault, marker, statusbyte, page_count, fail_page;
static int op(int id){seen |= 1u<<id;return fault==id && (!fail_page || fail_page==page_count)?-ETIMEDOUT:0;}
static unsigned long get_timer(unsigned long t){return 1-t;}
static int spi_nand_read_status(struct spi_nand_info *i,u8 *s){*s=statusbyte;return op(STATUS);}
static int spi_nand_read_page_to_cache(struct spi_nand_info *i,unsigned page){page_count++;return op(LOAD);}
static int spi_nand_read_from_cache(struct spi_nand_info *i,unsigned page,unsigned col,size_t len,u8 *buf){return op(CACHE);}
static int spi_nand_write_enable(struct spi_nand_info *i){return op(WREN);}
static int spi_nand_program_data_to_cache(struct spi_nand_info *i,unsigned page,unsigned col,size_t len,const u8 *buf,bool clr){return op(PROGRAM);}
static int spi_nand_program_execute(struct spi_nand_info *i,unsigned page){return op(EXECUTE);}
static int spi_nand_erase_one_block(struct spi_nand_info *i,unsigned page){return op(ERASE);}
static int disable(struct spi_nand_info *i){return op(DISABLE);}
static int enable(struct spi_nand_info *i){return op(ENABLE);}
static int spi_nand_lun_select(struct spi_nand_info *i,int die){return 0;}
static void ecc(struct spi_nand_info *i,unsigned s,unsigned *c,unsigned *e){*c=2;*e=0;}
static int spi_nand_do_read_oob(struct spi_nand_info *i,loff_t off,struct mtd_oob_ops *ops){int err=op(MARKER);if(!err){memset(ops->oobbuf,marker,2);ops->oobretlen=2;}return err;}
static void schedule(void){} static void tyfza1_recovery_leds_poll(void){}
'''
        names = ['spi_nand_wait', 'spi_nand_restore_ecc', 'spi_nand_do_read_page', 'spi_nand_do_write_page',
                 'spi_nand_block_isbad', 'spi_nand_read_pages', 'spi_nand_erase', 'spi_nand_erase_with_badblock']
        wrapper = r'''
static struct spi_nand_info info={.page_size=2048,.page_shift=11,.page_mask=2047,.block_shift=17,.block_size=0x20000,.size=0x10000000,.ecc_strength=4,.refresh_threshold=2,.enable_ecc=enable,.disable_ecc=disable,.get_ecc_status=ecc};
int run(int which,int fail,int raw,int value){unsigned corrected=0;u8 buf[4096];struct mtd_oob_ops ops={.len=sizeof(buf),.datbuf=buf};
 seen=page_count=0;fault=fail;marker=value;statusbyte=0;fail_page=which==3?2:0;
 switch(which){case 0:return spi_nand_block_isbad(&info,0);case 1:return spi_nand_do_read_page(&info,0,0,raw,&corrected,buf,2048);case 2:return spi_nand_do_write_page(&info,0,0,buf,2048,raw,true);case 3:return spi_nand_read_pages(&info,0,&ops);case 4:return spi_nand_erase(&info,0,0x20000);default:return spi_nand_erase_with_badblock(&info,0,0x20000);}}
unsigned calls(void){return seen;}
'''
        work = ROOT / 'build/nand-command-test'; work.mkdir(exist_ok=True, parents=True)
        so = work / 'test.so'
        subprocess.run(['cc', '-x', 'c', '-shared', '-fPIC', '-O2', '-', '-o', str(so)],
                       input=prelude + ''.join(map(function, names)) + wrapper, text=True, check=True)
        cls.lib = C.CDLL(str(so))

    def test_marker_error_is_not_a_bad_block(self):
        self.assertEqual(self.lib.run(0, 9, 0, 255), -errno.ETIMEDOUT)
        self.assertEqual(self.lib.run(0, 0, 0, 255), 0)
        self.assertEqual(self.lib.run(0, 0, 0, 0), 1)

    def test_read_error_never_consumes_stale_cache(self):
        for fault in (1, 2):
            self.assertEqual(self.lib.run(1, fault, 1, 0), -errno.ETIMEDOUT)
            self.assertFalse(self.lib.calls() & (1 << 3))
            self.assertTrue(self.lib.calls() & (1 << 8))

    def test_failed_program_setup_never_executes(self):
        for fault in (4, 5, 6):
            self.assertEqual(self.lib.run(2, fault, 1, 0), -errno.ETIMEDOUT)
            if fault != 6:
                self.assertFalse(self.lib.calls() & (1 << 6))
            self.assertTrue(self.lib.calls() & (1 << 8))

    def test_ecc_must_be_restored_before_reading_normal_data(self):
        self.assertEqual(self.lib.run(1, 8, 1, 0), -errno.ETIMEDOUT)
        self.assertEqual(self.lib.run(1, 8, 0, 0), -errno.ETIMEDOUT)
        self.assertFalse(self.lib.calls() & (1 << 2))
        self.assertEqual(self.lib.run(1, 0, 0, 0), 0)
        self.assertTrue(self.lib.calls() & (1 << 8))

    def test_later_io_error_outweighs_earlier_corrected_ecc(self):
        self.assertEqual(self.lib.run(3, 3, 0, 0), -errno.ETIMEDOUT)
        self.assertEqual(self.lib.run(3, 0, 0, 0), -errno.EUCLEAN)

    def test_erase_stops_at_first_failed_command(self):
        for fault in (9, 4, 10):
            self.assertEqual(self.lib.run(4, fault, 0, 255), -errno.ETIMEDOUT)
            self.assertFalse(self.lib.calls() & (1 << 1))
            if fault != 10:
                self.assertFalse(self.lib.calls() & (1 << 10))
        self.assertEqual(self.lib.run(4, 0, 0, 0), -errno.EIO)
        self.assertFalse(self.lib.calls() & (1 << 10))
        self.assertEqual(self.lib.run(4, 0, 0, 255), 0)
        for fault in (4, 10):
            self.assertEqual(self.lib.run(5, fault, 0, 255), -errno.ETIMEDOUT)
            self.assertFalse(self.lib.calls() & (1 << 1))
