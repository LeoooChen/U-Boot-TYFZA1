// SPDX-License-Identifier: GPL-2.0-only
#include "formats.h"
#include <string.h>

static uint64_t le64(const unsigned char *p)
{
	uint64_t n = 0;
	unsigned int i;
	for (i = 0; i < 8; i++)
		n |= (uint64_t)p[i] << (8 * i);
	return n;
}

static int zeros(const unsigned char *p, size_t size)
{
	while (size--)
		if (*p++) return 0;
	return 1;
}

int tyf_parse_fip(const void *data, size_t size, struct tyf_fip *out)
{
	static const unsigned char ids[3][16] = {
		{0x5f,0xf9,0xec,0x0b,0x4d,0x22,0x3e,0x4d,0xa5,0x44,0xc3,0x9d,0x81,0xc7,0x3f,0x0a},
		{0x47,0xd4,0x08,0x6d,0x4c,0xfe,0x98,0x46,0x9b,0x95,0x29,0x50,0xcb,0xbd,0x5a,0x00},
		{0xd6,0xd0,0xee,0xa7,0xfc,0xea,0xd5,0x4b,0x97,0x82,0x99,0x34,0xf2,0x34,0xb6,0xe4},
	};
	struct tyf_payload *payloads[] = { &out->bl2, &out->bl31, &out->bl33 };
	const unsigned char *p = data;
	size_t toc, pos, prev;
	unsigned int i, found = 0;

	memset(out, 0, sizeof(*out));
	if (size < 56 || memcmp(p, "\x01\x00\x64\xaa", 4)) return -1;
	for (toc = 16; toc <= size - 40 && toc < 16 + 32 * 40; toc += 40)
		if (zeros(p + toc, 16)) break;
	if (toc > size - 40 || toc >= 16 + 32 * 40) return -1;
	toc += 40;
	for (pos = 16; pos < toc - 40; pos += 40) {
		uint64_t off = le64(p + pos + 16), len = le64(p + pos + 24);
		if (!len || off < toc || off > size || len > size - off) return -1;
		for (prev = 16; prev < pos; prev += 40) {
			uint64_t old = le64(p + prev + 16), count = le64(p + prev + 24);
			if (!memcmp(p + pos, p + prev, 16) ||
			    (off < old + count && old < off + len)) return -1;
		}
		for (i = 0; i < 3; i++) {
			if (memcmp(p + pos, ids[i], 16)) continue;
			found |= 1U << i;
			payloads[i]->data = p + (size_t)off;
			payloads[i]->size = (size_t)len;
		}
	}
	return found == 7 ? 0 : -1;
}

int tyf_parse_loader(const void *data, size_t size, struct tyf_fip *out)
{
	const unsigned char *p = data;
	struct tyf_fip second;
	if (size != TYF_BOOT_SIZE || memcmp(p + 0x200, "EFI PART", 8) ||
	    memcmp(p + size - 512, "EFI PART", 8) ||
	    tyf_parse_fip(p + TYF_FIP0_OFFSET, TYF_FIP_SIZE, out) ||
	    tyf_parse_fip(p + TYF_FIP1_OFFSET, TYF_FIP_SIZE, &second)) return -1;
	if (out->bl2.size != second.bl2.size || out->bl31.size != second.bl31.size ||
	    out->bl33.size != second.bl33.size ||
	    memcmp(out->bl2.data, second.bl2.data, out->bl2.size) ||
	    memcmp(out->bl31.data, second.bl31.data, out->bl31.size) ||
	    memcmp(out->bl33.data, second.bl33.data, out->bl33.size)) return -1;
	return 0;
}

static uint32_t gpt_crc32(const unsigned char *data, size_t size)
{
	uint32_t crc = 0xffffffffU;
	unsigned int i;
	while (size--) {
		crc ^= *data++;
		for (i = 0; i < 8; i++)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
	}
	return ~crc;
}

static uint32_t le32(const unsigned char *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
	       (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int gpt_checksums_valid(const unsigned char *data)
{
	unsigned char header[92];
	unsigned int i;
	for (i = 0; i < 2; i++) {
		size_t h = i ? TYF_BOOT_SIZE - 0x200 : 0x200;
		size_t e = i ? TYF_BOOT_SIZE - 0x4200 : 0x400;
		/* Validate the fixed GPT geometry used by the identity mask below. */
		if (memcmp(data + h, "EFI PART", 8) || le32(data + h + 12) != sizeof(header) ||
		    le64(data + h + 72) != e / 512 || le32(data + h + 80) != 128 ||
		    le32(data + h + 84) != 128) return 0;
		memcpy(header, data + h, sizeof(header));
		memset(header + 16, 0, 4);
		if (gpt_crc32(header, sizeof(header)) != le32(data + h + 16) ||
		    gpt_crc32(data + e, 0x4000) != le32(data + h + 88)) return 0;
	}
	return 1;
}

static uint64_t fip_used_bytes(const unsigned char *fip)
{
	uint64_t used = 0;
	size_t pos;
	for (pos = 16; !zeros(fip + pos, 16); pos += 40) {
		uint64_t end = le64(fip + pos + 16) + le64(fip + pos + 24);
		if (end > used) used = end;
	}
	return used;
}

static int gpt_fip_sizes_valid(const unsigned char *data, const unsigned char *next)
{
	const size_t offsets[] = { TYF_FIP0_OFFSET, TYF_FIP1_OFFSET };
	const size_t tables[] = { 0x400, TYF_BOOT_SIZE - 0x4200 };
	unsigned int i, j;
	for (i = 0; i < 2; i++) {
		const unsigned char *fip = next + offsets[i];
		/* next has already passed tyf_parse_loader(), including ToC bounds. */
		uint64_t used = fip_used_bytes(fip);
		for (j = 0; j < 2; j++) {
			const unsigned char *entry = data + tables[j] + i * 128;
			uint64_t first = le64(entry + 32), last = le64(entry + 40);
			if (first != offsets[i] / 512 || last < first ||
			    last >= (offsets[i] + TYF_FIP_SIZE) / 512 ||
			    last - first + 1 < (used + 511) / 512 ||
			    last != le64(data + tables[0] + i * 128 + 40)) return 0;
		}
	}
	return 1;
}

/* GUIDs/CRCs vary per device; bounded FIP lengths vary with the OEM build. */
static int gpt_variable(size_t off)
{
	static const size_t headers[] = { 0x200, TYF_BOOT_SIZE - 0x200 };
	static const size_t entries[] = { 0x400, TYF_BOOT_SIZE - 0x4200 };
	unsigned int i;
	for (i = 0; i < 2; i++) {
		size_t h = headers[i], e = entries[i];
		if ((off >= h + 0x10 && off < h + 0x14) || (off >= h + 0x38 && off < h + 0x48) ||
		    (off >= h + 0x58 && off < h + 0x5c) ||
		    (off >= e && off < e + 0x100 && (off - e) % 0x80 >= 0x28 && (off - e) % 0x80 < 0x30) ||
		    (off >= e && off < e + 0x4000 && (off - e) % 0x80 >= 0x10 && (off - e) % 0x80 < 0x20))
			return 1;
	}
	return 0;
}

static int same_boot_layout(const unsigned char *current, const unsigned char *next,
			    size_t start, size_t end)
{
	for (; start < end; start++)
		if (current[start] != next[start] && !gpt_variable(start)) return 0;
	return 1;
}

unsigned int tyf_loader_compatible_copies(const void *next_data, size_t next_size,
					  const void *current_data, size_t current_size)
{
	const unsigned char *next = next_data, *current = current_data;
	const size_t offsets[] = { TYF_FIP0_OFFSET, TYF_FIP1_OFFSET };
	struct tyf_fip image, old;
	unsigned int i, matched = 0;
	if (current_size != TYF_BOOT_SIZE || tyf_parse_loader(next, next_size, &image) ||
	    !gpt_checksums_valid(current) || !gpt_checksums_valid(next) ||
	    !gpt_fip_sizes_valid(current, next) || !gpt_fip_sizes_valid(next, next) ||
	    !same_boot_layout(current, next, 0, TYF_FIP0_OFFSET) ||
	    !same_boot_layout(current, next, 0x1c0000, TYF_BOOT_SIZE)) return 0;
	/* An interrupted update may leave old/new BL33s or one invalid ToC. */
	for (i = 0; i < 2; i++) {
		uint64_t last = le64(current + 0x400 + i * 128 + 40);
		uint64_t capacity = (last + 1) * 512 - offsets[i];
		if (tyf_parse_fip(current + offsets[i], TYF_FIP_SIZE, &old)) continue;
		if (fip_used_bytes(current + offsets[i]) > capacity) continue;
		if (old.bl2.size != image.bl2.size || old.bl31.size != image.bl31.size ||
		    memcmp(old.bl2.data, image.bl2.data, old.bl2.size) ||
		    memcmp(old.bl31.data, image.bl31.data, old.bl31.size)) continue;
		matched |= 1U << i;
	}
	return matched;
}

int tyf_loader_preserves_device(const void *next, size_t next_size,
			       const void *current, size_t current_size)
{
	return tyf_loader_compatible_copies(next, next_size, current, current_size) ? 0 : -1;
}

int tyf_select_loader(const void *data, size_t size, const char *variant,
		      struct tyf_payload *out)
{
	const unsigned char *p = data;
	struct tyf_fip image;
	unsigned int index;
	memset(out, 0, sizeof(*out));
	if (!variant || (strcmp(variant, "4ge") && strcmp(variant, "2p5g"))) return -1;
	if (size == TYF_BOOT_SIZE) {
		out->data = p;
	} else {
		if (size != TYF_BUNDLE_HEADER + 2 * TYF_BOOT_SIZE ||
		    memcmp(p, TYF_BUNDLE_MAGIC, TYF_BUNDLE_HEADER)) return -1;
		for (index = 0; index < 2; index++)
			if (tyf_parse_loader(p + TYF_BUNDLE_HEADER + index * TYF_BOOT_SIZE,
					     TYF_BOOT_SIZE, &image)) return -1;
		out->data = p + TYF_BUNDLE_HEADER + (!strcmp(variant, "2p5g") ? TYF_BOOT_SIZE : 0);
	}
	out->size = TYF_BOOT_SIZE;
	return tyf_parse_loader(out->data, out->size, &image);
}

static int octal(const unsigned char *p, size_t size, uint64_t *value)
{
	size_t i = 0;
	uint64_t n = 0;
	while (i < size && p[i] == ' ') i++;
	for (; i < size && p[i] >= '0' && p[i] <= '7'; i++) {
		if (n > (UINT64_MAX - 7) / 8) return -1;
		n = n * 8 + p[i] - '0';
	}
	for (; i < size; i++)
		if (p[i] && p[i] != ' ') return -1;
	*value = n;
	return 0;
}

int tyf_parse_sysupgrade(const void *data, size_t size, struct tyf_firmware *out)
{
	const unsigned char *p = data;
	size_t pos = 0, i;
	char directory[101] = {0};
	int finished = 0;
	memset(out, 0, sizeof(*out));
	while (pos <= size && size - pos >= 512) {
		const unsigned char *h = p + pos;
		const char *name = (const char *)h, *slash;
		uint64_t len, check, sum = 0;
		size_t dirlen, padded;
		struct tyf_payload *target = NULL;
		if (zeros(h, 512)) {
			if (size - pos >= 1024 && zeros(h + 512, 512)) finished = 1;
			break;
		}
		if (!memchr(name, 0, 100) || memcmp(h + 257, "ustar", 5) ||
		    h[345] || octal(h + 124, 12, &len) || octal(h + 148, 8, &check)) return -1;
		for (i = 0; i < 512; i++) sum += i >= 148 && i < 156 ? ' ' : h[i];
		if (sum != check || len > size - pos - 512 || len > SIZE_MAX - 511) return -1;
		slash = strchr(name, '/');
		if (!slash) return -1;
		dirlen = slash - name;
		if (dirlen >= sizeof(directory)) return -1;
		if (!directory[0]) {
			if (!((dirlen == strlen("sysupgrade-tianyi_tyfza1") &&
			       !memcmp(name, "sysupgrade-tianyi_tyfza1", dirlen)) ||
			      (dirlen == strlen("sysupgrade-tianyi_tyfza1-2p5g") &&
			       !memcmp(name, "sysupgrade-tianyi_tyfza1-2p5g", dirlen)))) return -1;
			memcpy(directory, name, dirlen);
		}
		if (strlen(directory) != dirlen || memcmp(directory, name, dirlen)) return -1;
		if (!strcmp(slash + 1, "kernel")) target = &out->kernel;
		else if (!strcmp(slash + 1, "root")) target = &out->root;
		else if (strcmp(slash + 1, "CONTROL") && !(h[156] == '5' && !slash[1])) return -1;
		if (target) {
			if ((h[156] && h[156] != '0') || !len || target->data) return -1;
			target->data = h + 512;
			target->size = (size_t)len;
		} else if (len || (h[156] != '5' && h[156] && h[156] != '0')) {
			/* CONTROL is a regular non-empty file; all other entries are directories. */
			if (strcmp(slash + 1, "CONTROL") || (h[156] && h[156] != '0')) return -1;
		}
		padded = ((size_t)len + 511) & ~(size_t)511;
		if (padded > size - pos - 512) return -1;
		pos += 512 + padded;
	}
	if (!finished || !out->kernel.data || !out->root.data || out->kernel.size > 0x600000 ||
	    out->kernel.size < 40 || memcmp(out->kernel.data, "\xd0\x0d\xfe\xed", 4) ||
	    out->root.size < 96 || memcmp(out->root.data, "hsqs", 4) ||
	    le64(out->root.data + 40) < 96 || le64(out->root.data + 40) > out->root.size) return -1;
	return 0;
}
