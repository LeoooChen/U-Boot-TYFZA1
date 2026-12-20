/* SPDX-License-Identifier: GPL-2.0-only */
static struct nand_ecclayout fm25g02d_ecc_layout = {
    .eccbytes = 32,
    .eccpos = {
        8, 9, 10, 11, 12, 13, 14, 15,
        24, 25, 26, 27, 28, 29, 30, 31,
        40, 41, 42, 43, 44, 45, 46, 47,
        56, 57, 58, 59, 60, 61, 62, 63},
    .oobavail = 24,
    .oobfree = {{2, 6}, {18, 6}, {34, 6}, {50, 6}},
};

static int spi_nand_fm25g02d_set_ecc(struct spi_nand_info *info, int enable)
{
    u8 cfg;
    int ret = spi_nand_get_feature_register(info, 0x90, &cfg);

    if (ret)
        return ret;
    if (enable)
        cfg |= CFG_ECC_ENABLE;
    else
        cfg &= ~CFG_ECC_ENABLE;
    return spi_nand_set_feature_register(info, 0x90, &cfg);
}

static void spi_nand_ds35q2gbs_ecc_status(struct spi_nand_info *info,
        uint32_t status, uint32_t *corrected, uint32_t *ecc_error)
{
    *corrected = 0;
    *ecc_error = 0;
    switch (status & 0x70) {
        case 0x00: break;
        case 0x10: *corrected = 3; break;
        case 0x30: *corrected = 6; break;
        case 0x50: *corrected = 8; break;
        default: *ecc_error = 1; break;
    }
}

static void spi_nand_fm25g02d_ecc_status(struct spi_nand_info *info,
        uint32_t status, uint32_t *corrected, uint32_t *ecc_error)
{
    uint32_t ecc = (status & 0x70) >> 4;

    *corrected = 0;
    *ecc_error = 0;
    if (ecc <= 4)
        *corrected = ecc;
    else
        *ecc_error = 1;
}
