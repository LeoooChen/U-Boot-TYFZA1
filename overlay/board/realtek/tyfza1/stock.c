// SPDX-License-Identifier: GPL-2.0-only
#include <command.h>
#include <env.h>
#include <image.h>
#include <linux/libfdt.h>
#include <lzma/LzmaTools.h>
#include <malloc.h>
#include <mapmem.h>
#include <stdio.h>
#include <string.h>
#include <tyfza1_recovery.h>

/* Read the OEM verity parameters, never execute the OEM shell script. */
static int stock_value(const char **cursor, size_t *left, const char *key,
                       char *value, size_t capacity, bool hex)
{
	const char *p = *cursor;
	size_t prefix = 7 + strlen(key), n = 0;
	if (*left <= prefix || memcmp(p, "setenv ", 7) ||
	    memcmp(p + 7, key, strlen(key)) || p[prefix] != ' ')
		return -EINVAL;
	prefix++;
	while (prefix + n < *left && p[prefix + n] != '\n') {
		char c = p[prefix + n];
		if (n + 1 >= capacity ||
		    !((c >= '0' && c <= '9') || (hex && c >= 'a' && c <= 'f')))
			return -EINVAL;
		value[n++] = c;
	}
	if (!n || prefix + n == *left || (hex && n != 64)) return -EINVAL;
	value[n] = 0;
	*cursor += prefix + n + 1;
	*left -= prefix + n + 1;
	return 0;
}

static int stock_image(const void *fit, size_t total, int node,
                       const void **data, size_t *size)
{
	uintptr_t start = (uintptr_t)fit, at;
	int child, hashes = 0;
	if (fit_image_get_data(fit, node, data, size)) return -EINVAL;
	at = (uintptr_t)*data;
	if (at < start || *size > total || at - start > total - *size) return -EINVAL;
	/* fit_image_verify alone accepts images without any hashes. */
	fdt_for_each_subnode(child, fit, node) {
		const char *name = fdt_get_name(fit, child, NULL), *algo;
		if (strncmp(name, FIT_HASH_NODENAME, strlen(FIT_HASH_NODENAME))) continue;
		if (fit_image_hash_get_algo(fit, child, &algo) || strcmp(algo, "sha256") ||
		    fdt_getprop(fit, child, FIT_IGNORE_PROP, NULL)) return -EINVAL;
		hashes++;
	}
	return hashes && fit_image_verify(fit, node) ? 0 : -EINVAL;
}

int tyfza1_boot_stock(ulong address, size_t size, int slot)
{
	static const char *const keys[] = {
		"verity_sectors", "verity_data_blocks", "verity_hash_start",
		"verity_data_block_sz", "verity_hash_block_sz", "verity_hash_alg",
		"verity_salt", "verity_root_hash",
	};
	const char *choice = tyfza1_boot_config(), *conf, *script, *previous;
	const char *rootdev = slot ? "31:12" : "31:9";
	const void *fit = map_sysmem(address, size), *data;
	void *dtb = NULL;
	char values[8][65], args[640], *saved = NULL;
	size_t length;
	unsigned long sectors, blocks, hash_start;
	unsigned int i;
	int node, image, ret = -EINVAL;
	u8 type, arch, comp;

	if (!choice || (slot != 0 && slot != 1) || fit_check_format(fit, size)) goto out;
	conf = choice;
	node = fit_conf_get_node(fit, conf);
	if (node == -FDT_ERR_NOTFOUND && !strcmp(choice, "conf-0")) {
		conf = "conf-dts";
		node = fit_conf_get_node(fit, conf);
	}
	if (node < 0) goto out;
	image = fit_conf_get_prop_node(fit, node, FIT_KERNEL_PROP, IH_PHASE_NONE);
	if (image < 0 || fit_image_get_type(fit, image, &type) || type != IH_TYPE_KERNEL ||
	    fit_image_get_arch(fit, image, &arch) || arch != IH_ARCH_ARM64 ||
	    stock_image(fit, size, image, &data, &length)) goto out;
	image = fit_conf_get_prop_node(fit, node, FIT_FDT_PROP, IH_PHASE_NONE);
	if (image < 0 || stock_image(fit, size, image, &data, &length) ||
	    fit_image_get_type(fit, image, &type) || type != IH_TYPE_FLATDT ||
	    fit_image_get_comp(fit, image, &comp)) goto out;
	dtb = malloc(0x20000);
	if (!dtb) { ret = -ENOMEM; goto out; }
	if (comp == IH_COMP_LZMA) {
		SizeT output = 0x20000;
		if (lzmaBuffToBuffDecompress(dtb, &output, (unsigned char *)data, length)) goto out;
		length = output;
	} else if (comp == IH_COMP_NONE && length <= 0x20000) {
		memcpy(dtb, data, length);
	} else goto out;
	if (fdt_check_full(dtb, length) ||
	    fdt_node_check_compatible(dtb, 0, !strcmp(choice, "conf-1") ?
				     "realtek,taurus-asic" : "realtek,taurus")) goto out;
	image = fit_conf_get_prop_node(fit, node, FIT_SCRIPT_PROP, IH_PHASE_NONE);
	if (image < 0 || stock_image(fit, size, image, &data, &length) ||
	    fit_image_get_type(fit, image, &type) || type != IH_TYPE_SCRIPT ||
	    fit_image_get_comp(fit, image, &comp) || comp != IH_COMP_NONE) goto out;
	script = data;
	for (i = 0; i < ARRAY_SIZE(keys); i++) {
		if (i == 5) {
			static const char alg[] = "setenv verity_hash_alg sha256\n";
			if (length < sizeof(alg) - 1 || memcmp(script, alg, sizeof(alg) - 1)) goto out;
			script += sizeof(alg) - 1; length -= sizeof(alg) - 1;
		} else if (stock_value(&script, &length, keys[i], values[i],
				       i < 5 ? 10 : sizeof(values[i]), i >= 6)) goto out;
	}
	sectors = simple_strtoul(values[0], NULL, 10);
	blocks = simple_strtoul(values[1], NULL, 10);
	hash_start = simple_strtoul(values[2], NULL, 10);
	if (strcmp(values[3], "4096") || strcmp(values[4], "4096") ||
	    !blocks || blocks > 0x10000 || sectors != blocks * 8 ||
	    hash_start < blocks || hash_start > blocks + 1) goto out;
	ret = snprintf(args, sizeof(args),
		"earlycon=serial,0xf43291b0 console=ttyS0,115200 "
		"ubi.mtd=4 root=/dev/dm-0 rootfstype=squashfs swiotlb=noforce "
		"mtdparts=ca_spinand_flash:2048K(boot),256K@0x280000(env),"
		"256K@0x2C0000(env2),256K@0x300000(static_conf),251648K@0x340000(ubi_device) "
		"dm-mod.create=\"dm-verity,,0,ro,0 %lu verity 1 %s %s 4096 4096 %lu %lu sha256 %s %s\"",
		sectors, rootdev, rootdev, blocks, hash_start, values[7], values[6]);
	if (ret < 0 || ret >= sizeof(args)) { ret = -E2BIG; goto out; }
	previous = env_get("bootargs");
	if (previous && !(saved = strdup(previous))) { ret = -ENOMEM; goto out; }
	ret = env_set("bootargs", args);
	if (!ret) {
		ret = run_commandf("bootm %lx#%s", address, conf);
		env_set("bootargs", saved);
	}
out:
	free(saved);
	free(dtb);
	unmap_sysmem(fit);
	return ret;
}
