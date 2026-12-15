// SPDX-License-Identifier: GPL-2.0-only
#include <config.h>
#include <malloc.h>
#include <memalign.h>
#include <mapmem.h>
#include <mtd.h>
#include <stdio.h>
#include <string.h>
#include <ubi_uboot.h>
#include <tyfza1_recovery.h>
#include "formats.h"

#define RESTORE_CHUNK (4U * 1024 * 1024)
static struct tyfza1_restore_status state;
static struct mtd_info *restore_mtd;
static unsigned char *boot_image;
static u32 generation;
static bool keep_boot, reboot_required;

bool tyfza1_restore_reboot_required(void)
{
	return reboot_required;
}

const struct tyfza1_restore_status *tyfza1_restore_status(void)
{
	return &state;
}

static void restore_release(void)
{
	free(boot_image);
	boot_image = NULL;
	if (restore_mtd) put_mtd_device(restore_mtd);
	restore_mtd = NULL;
	memset(&state, 0, sizeof(state));
}

static int restore_begin(ulong address, size_t size, size_t total, bool preserve_boot)
{
	const void *data;
	size_t offset;
	int ret;
	if (state.active) return -EBUSY;
	if (size != TYF_BOOT_SIZE || total != 0x10000000) return -EINVAL;
	ret = tyfza1_validate_loader(address, size, true);
	if (ret) return ret;
	mtd_probe_devices();
	restore_mtd = get_mtd_device_nm("nand0");
	if (IS_ERR(restore_mtd)) {
		ret = PTR_ERR(restore_mtd); restore_mtd = NULL; return ret;
	}
	if (restore_mtd->size != total || restore_mtd->erasesize != 0x20000 ||
	    restore_mtd->writesize != 0x800) { ret = -EINVAL; goto fail; }
	if (!preserve_boot) {
		for (offset = TYF_FIP0_OFFSET; offset < TYF_FIP1_OFFSET + TYF_FIP_SIZE;
		     offset += restore_mtd->erasesize) {
			ret = mtd_block_isbad(restore_mtd, offset);
			if (ret) { if (ret > 0) ret = -EIO; goto fail; }
		}
		boot_image = malloc_cache_aligned(TYF_BOOT_SIZE);
		if (!boot_image) { ret = -ENOMEM; goto fail; }
		data = map_sysmem(address, size);
		memcpy(boot_image, data, size);
		unmap_sysmem(data);
	}
	ret = tyfza1_detach_for_raw_write();
	if (ret) goto fail;
	keep_boot = preserve_boot;
	if (!++generation) generation++;
	state = (struct tyfza1_restore_status) {
		.active = true, .id = generation, .next = TYF_BOOT_SIZE, .total = total
	};
	puts(preserve_boot ? "Stock restore started; the installed U-Boot will be preserved.\n" :
	     "Full NAND restore started; boot remains untouched until every data chunk is verified.\n");
	return 0;
fail:
	restore_release();
	return ret;
}

static int restore_chunk(ulong address, size_t size, size_t offset, void (*poll)(void))
{
	const unsigned char *input;
	unsigned char *check;
	size_t at, done, i;
	bool bad[RESTORE_CHUNK / 0x20000];
	int ret = 0;
	if (!size || size > RESTORE_CHUNK || offset != state.next || offset < TYF_BOOT_SIZE ||
	    size > state.total - state.next || offset % restore_mtd->erasesize ||
	    size % restore_mtd->erasesize) return -EINVAL;
	check = malloc_cache_aligned(restore_mtd->erasesize);
	if (!check) return -ENOMEM;
	input = map_sysmem(address, size);
	/* Reject lost data before erasing any block in this chunk. */
	for (at = 0; at < size; at += restore_mtd->erasesize) {
		ret = mtd_block_isbad(restore_mtd, offset + at);
		if (ret < 0) goto out;
		bad[at / restore_mtd->erasesize] = ret > 0;
		if (ret > 0)
			for (i = 0; i < restore_mtd->erasesize; i++)
				if (input[at + i] != 0xff) {
					puts("Backup contains data at a bad block; restore refused.\n");
					ret = -EINVAL;
					goto out;
				}
		poll();
	}
	/* Keep physical bad-block gaps in place, matching main-area NAND backups. */
	for (at = 0; at < size; at += restore_mtd->erasesize) {
		struct erase_info erase = { .mtd = restore_mtd, .addr = offset + at,
			.len = restore_mtd->erasesize };
		if (bad[at / restore_mtd->erasesize]) { ret = 0; continue; }
		reboot_required = true;
		ret = mtd_erase(restore_mtd, &erase);
		if (ret) break;
		ret = mtd_write(restore_mtd, offset + at, restore_mtd->erasesize,
				&done, input + at);
		if (ret || done != restore_mtd->erasesize) { ret = ret ? ret : -EIO; break; }
		ret = mtd_read(restore_mtd, offset + at, restore_mtd->erasesize, &done, check);
		if (ret == -EUCLEAN && done == restore_mtd->erasesize) ret = 0;
		if (ret || done != restore_mtd->erasesize || memcmp(check, input + at, done)) {
			ret = ret ? ret : -EIO;
			break;
		}
		poll();
	}
	if (!ret) state.next += size;
out:
	unmap_sysmem(input);
	free(check);
	return ret;
}

int tyfza1_restore_job(const char *operation, ulong address, size_t size,
		       size_t total, size_t offset, u32 id, void (*poll)(void))
{
	int ret;
	if (!strcmp(operation, "restore-start") || !strcmp(operation, "restore-stock-start"))
		return restore_begin(address, size, total, !strcmp(operation, "restore-stock-start"));
	if (!state.active || id != state.id) return -ESTALE;
	if (!strcmp(operation, "restore-cancel")) { restore_release(); return 0; }
	if (!strcmp(operation, "restore-chunk")) return restore_chunk(address, size, offset, poll);
	if (!strcmp(operation, "restore-finish")) {
		if (state.next != state.total) return -EINVAL;
		ret = keep_boot ? 0 : tyfza1_install_loader((ulong)boot_image, TYF_BOOT_SIZE, false, poll);
		if (!ret) {
			puts(keep_boot ? "Stock backup restored; installed U-Boot preserved.\n" :
			     "Full NAND restore complete; both boot FIPs written last and read back.\n");
			puts("Reboot now to load the restored environment; do not save the old in-memory environment.\n");
			restore_release();
		}
		return ret;
	}
	return -EINVAL;
}
