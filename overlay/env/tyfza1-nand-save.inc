static int tyfza1_read_env(struct mtd_info *mtd, size_t offset, env_t *env)
{
	size_t done;
	int ret = mtd_read(mtd, offset, sizeof(*env), &done, (u_char *)env);
	if (ret == -EUCLEAN && done == sizeof(*env)) ret = 0;
	return ret ? ret : done == sizeof(*env) ? 0 : -EIO;
}

static bool tyfza1_env_crc_valid(const env_t *env)
{
	return crc32(0, env->data, ENV_SIZE) == env->crc;
}

static int tyfza1_env_nand_save(const struct nand_env_location location[2], env_t *next)
{
	struct mtd_info *mtd = get_nand_dev_by_index(0);
	bool has_active = gd->env_valid == ENV_VALID || gd->env_valid == ENV_REDUND;
	int target = gd->env_valid == ENV_VALID;
	size_t base = location[target].erase_opts.offset, offset, done;
	env_t *verify;
	int ret;
	unsigned char flags = 1;

	if (!mtd || mtd->size != 0x10000000 || mtd->erasesize != 0x20000 ||
	    mtd->writesize != 0x800 || CONFIG_ENV_RANGE != sizeof(*next))
		return -EINVAL;
	for (offset = base; offset < base + sizeof(*next); offset += mtd->erasesize) {
		ret = mtd_block_isbad(mtd, offset);
		if (ret) return ret < 0 ? ret : -EIO;
	}
	verify = malloc_cache_aligned(sizeof(*verify));
	if (!verify) return -ENOMEM;
	if (has_active) {
		ret = tyfza1_read_env(mtd, location[target ^ 1].erase_opts.offset, verify);
		if (ret) goto out;
		if (!tyfza1_env_crc_valid(verify)) { ret = -EIO; goto out; }
		flags = verify->flags + 1;
	} else {
		int copy;
		for (copy = 0; copy < 2; copy++) {
			ret = tyfza1_read_env(mtd, location[copy].erase_opts.offset, verify);
			if (ret) goto out;
			if (tyfza1_env_crc_valid(verify)) { ret = -EIO; goto out; }
		}
	}
	ret = env_export(next);
	if (ret) goto out;
	next->flags = flags;
	for (offset = base; offset < base + sizeof(*next); offset += mtd->erasesize) {
		struct erase_info erase = { .mtd = mtd, .addr = offset, .len = mtd->erasesize };
		ret = mtd_erase(mtd, &erase);
		if (ret) goto out;
	}
	ret = mtd_write(mtd, base, sizeof(*next), &done, (u_char *)next);
	if (ret) goto out;
	if (done != sizeof(*next)) { ret = -EIO; goto out; }
	ret = tyfza1_read_env(mtd, base, verify);
	if (ret) goto out;
	if (memcmp(verify, next, sizeof(*next))) { ret = -EIO; goto out; }
	gd->env_valid = target ? ENV_REDUND : ENV_VALID;
out:
	free(verify);
	if (ret)
		puts("Environment save could not be verified; no other copy was erased.\n");
	return ret;
}
