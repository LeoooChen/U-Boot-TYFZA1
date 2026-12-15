import ctypes as C
import errno
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]


class UbiUpdateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        code = (ROOT/'build/u-boot/cmd/ubi.c').read_text()
        body = code[code.index('int ubi_volume_get_size('):code.index('static int ubi_remove_vol(')]
        body += code[code.index('static int ubi_volume_continue_write('):code.index('static int ubi_volume_offset_write(')]
        prelude = r'''
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
struct ubi_volume {int reserved_pebs,data_pad,usable_leb_size,updating,changing_leb,vol_id,corrupted,checked,upd_marker;long long used_bytes,upd_bytes,upd_received;void *upd_buf;};
static struct ubi_volume vol;
static struct {int leb_size;} dev={4096}, *ubi=&dev;
static int starts,chunks,notified,crc_result;
#define ubi_warn(...) ((void)0)
static struct ubi_volume *ubi_find_volume(char *name){(void)name;return &vol;}
static int ubi_start_update(void *u,struct ubi_volume *v,long long total){(void)u;starts++;v->upd_received=0;v->upd_bytes=total;v->updating=v->upd_marker=!!total;v->upd_buf=v;return 0;}
static int ubi_more_update_data(void *u,struct ubi_volume *v,void *buf,int count){(void)u;(void)buf;chunks++;
 int remain=v->upd_bytes-v->upd_received;if(count>remain)count=remain;v->upd_received+=count;
 if(v->upd_received==v->upd_bytes){v->updating=v->upd_marker=0;return count;}return 0;}
static int ubi_check_volume(void *u,int id){(void)u;(void)id;return crc_result;}
static void ubi_gluebi_updated(struct ubi_volume *v){(void)v;notified++;}
'''
        tail = r'''
void setup(int crc){memset(&vol,0,sizeof(vol));vol.reserved_pebs=1;vol.usable_leb_size=4096;starts=chunks=notified=0;crc_result=crc;}
int begin(size_t n,size_t total){return ubi_volume_begin_write("kernel",NULL,n,total);}
int more(size_t n){return ubi_volume_continue_write("kernel",NULL,n);}
int metric(int key){return key==0?starts:key==1?chunks:key==2?notified:vol.corrupted;}
void interrupted(void){vol.upd_marker=1;}
int query(int backup){size_t size;return ubi_volume_get_size("kernel",backup?&size:NULL,backup?NULL:&size);}
'''
        work = ROOT/'build/ubi-update-test';work.mkdir(exist_ok=True,parents=True)
        library = work/'update.so'
        subprocess.run(['cc','-x','c','-shared','-fPIC','-O2','-Wall','-Werror','-','-o',str(library)],
                       input=prelude+body+tail,text=True,check=True)
        cls.lib = C.CDLL(str(library))
        cls.lib.begin.argtypes = [C.c_size_t,C.c_size_t]
        cls.lib.more.argtypes = [C.c_size_t]

    def test_failed_static_crc_is_not_reported_as_written(self):
        self.lib.setup(1)
        self.assertEqual(self.lib.begin(4096,4096),errno.EBADMSG)
        self.assertEqual((self.lib.metric(2),self.lib.metric(3)),(0,1))
        self.assertEqual(self.lib.query(1),errno.EBADMSG)

    def test_unfinished_volume_is_repairable_but_not_exported_as_empty(self):
        self.lib.setup(0)
        self.assertEqual(self.lib.query(1),0)
        self.assertEqual(self.lib.begin(128,512),0)
        self.assertEqual(self.lib.query(1),errno.EBUSY)
        self.lib.setup(0);self.lib.interrupted()
        self.assertEqual(self.lib.query(1),errno.EBADMSG)
        self.assertEqual(self.lib.query(0),0)
        self.assertEqual(self.lib.begin(4096,4096),0)

    def test_invalid_update_length_never_starts_erase(self):
        for first,total in ((64,4097),(512,64),(1,0)):
            self.lib.setup(0)
            self.assertNotEqual(self.lib.begin(first,total),0)
            self.assertEqual(self.lib.metric(0),0)

    def test_live_update_and_excess_chunk_leave_original_update_resumable(self):
        self.lib.setup(0)
        self.assertEqual(self.lib.begin(128,512),0)
        self.assertEqual(self.lib.begin(256,256),errno.EBUSY)
        self.assertNotEqual(self.lib.more(385),0)
        self.assertEqual((self.lib.metric(0),self.lib.metric(1)),(1,1))
        self.assertEqual(self.lib.more(384),0)
        self.assertEqual(self.lib.metric(2),1)
