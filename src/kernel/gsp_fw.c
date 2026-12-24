/* NVIDIA GSP firmware parsing and loading.
 *
 * Container and descriptor parsing for the firmware files shipped with the
 * NVIDIA driver: the GSP ELF (gsp-<ver>.bin), the bootloader container
 * (bootloader-<ver>.bin) and the two HS booter containers (booter_load and
 * booter_unload).  The files themselves remain NVIDIA-signed proprietary
 * blobs; nothing here validates their cryptographic signatures. */
#include "gsp.h"

#define GSP_FW_MAX_FILE_SIZE (64u * 1024u * 1024u)

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static bool range_ok(uint64_t off, uint64_t len, size_t size) {
    return off <= (uint64_t)size && len <= (uint64_t)size - off;
}

const char *gsp_err_name(gsp_err_t err) {
    switch (err) {
    case GSP_OK:                    return "ok";
    case GSP_ERR_ARG:               return "invalid argument";
    case GSP_ERR_NO_DEVICE:         return "no device";
    case GSP_ERR_UNSUPPORTED_GPU:   return "unsupported GPU";
    case GSP_ERR_NO_FW:             return "firmware not found";
    case GSP_ERR_FW_INVALID:        return "invalid firmware";
    case GSP_ERR_FW_TOO_BIG:        return "firmware too large";
    case GSP_ERR_IO:                return "I/O error";
    case GSP_ERR_NOMEM:             return "out of memory";
    case GSP_ERR_AGAIN:             return "no message";
    case GSP_ERR_TIMEOUT:           return "timeout";
    case GSP_ERR_RPC:               return "RPC error";
    case GSP_ERR_UNSUPPORTED_STAGE: return "unsupported boot stage";
    case GSP_ERR_DRY_RUN:           return "dry run";
    case GSP_ERR_HW:                return "hardware error";
    default:                        return "unknown error";
    }
}

/* ---------------- GPU / firmware family tables ---------------- */

static const gsp_chip_t gsp_chips[] = {
    { 0x1E82, "tu104", "tu102", ".fwsignature_tu10x", GSP_FAMILY_TU102 },
    { 0x1E84, "tu104", "tu102", ".fwsignature_tu10x", GSP_FAMILY_TU102 },
    { 0x1E87, "tu104", "tu102", ".fwsignature_tu10x", GSP_FAMILY_TU102 },
    { 0x1F02, "tu106", "tu102", ".fwsignature_tu10x", GSP_FAMILY_TU102 },
    { 0x1F08, "tu106", "tu102", ".fwsignature_tu10x", GSP_FAMILY_TU102 },
    { 0x1F91, "tu117", "tu116", ".fwsignature_tu11x", GSP_FAMILY_TU116 },
    { 0x20B0, "ga100", NULL,    ".fwsignature_ga100", GSP_FAMILY_GA100 },
    { 0x20B2, "ga100", NULL,    ".fwsignature_ga100", GSP_FAMILY_GA100 },
    { 0x20B5, "ga100", NULL,    ".fwsignature_ga100", GSP_FAMILY_GA100 },
    { 0x20B8, "ga100", NULL,    ".fwsignature_ga100", GSP_FAMILY_GA100 },
    { 0x2182, "tu116", NULL,    ".fwsignature_tu11x", GSP_FAMILY_TU116 },
    { 0x2184, "tu116", NULL,    ".fwsignature_tu11x", GSP_FAMILY_TU116 },
    { 0x2191, "tu116", NULL,    ".fwsignature_tu11x", GSP_FAMILY_TU116 },
    { 0x2203, "ga102", NULL,    ".fwsignature_ga10x", GSP_FAMILY_GA10X },
    { 0x2204, "ga102", NULL,    ".fwsignature_ga10x", GSP_FAMILY_GA10X },
    { 0x2206, "ga102", NULL,    ".fwsignature_ga10x", GSP_FAMILY_GA10X },
    { 0x2324, "gh100", NULL,    ".fwsignature_gh100", GSP_FAMILY_NEWER },
    { 0x2484, "ga104", "ga102", ".fwsignature_ga10x", GSP_FAMILY_GA10X },
    { 0x2503, "ga106", "ga102", ".fwsignature_ga10x", GSP_FAMILY_GA10X },
    { 0x2504, "ga106", "ga102", ".fwsignature_ga10x", GSP_FAMILY_GA10X },
    { 0x2684, "ad102", NULL,    ".fwsignature_ad10x", GSP_FAMILY_GA10X },
    { 0x2704, "ad103", "ad102", ".fwsignature_ad10x", GSP_FAMILY_GA10X },
    { 0x2803, "ad106", "ad102", ".fwsignature_ad10x", GSP_FAMILY_GA10X },
    { 0x2805, "ad106", "ad102", ".fwsignature_ad10x", GSP_FAMILY_GA10X },
    { 0x2882, "ad107", "ad102", ".fwsignature_ad10x", GSP_FAMILY_GA10X },
    { 0x2B85, "gb202", NULL,    ".fwsignature_gb20x", GSP_FAMILY_NEWER },
    { 0x2C02, "gb203", NULL,    ".fwsignature_gb20x", GSP_FAMILY_NEWER },
    { 0x2D04, "gb205", NULL,    ".fwsignature_gb20x", GSP_FAMILY_NEWER },
};

const gsp_chip_t *gsp_chip_for_device(uint16_t device) {
    for (size_t i = 0; i < ARRAY_LEN(gsp_chips); i++) {
        if (gsp_chips[i].device == device)
            return &gsp_chips[i];
    }
    return NULL;
}

const char *gsp_family_name(gsp_family_t family) {
    switch (family) {
    case GSP_FAMILY_TU102: return "tu102";
    case GSP_FAMILY_TU116: return "tu116";
    case GSP_FAMILY_GA100: return "ga100";
    case GSP_FAMILY_GA10X: return "ga10x";
    case GSP_FAMILY_NEWER: return "newer";
    default:               return "unknown";
    }
}

void gsp_fw_default_versions(gsp_fw_search_t *search) {
    if (!search)
        return;
    for (int i = 0; i < GSP_MAX_VERSIONS; i++)
        search->versions[i] = NULL;
    search->versions[0] = "570.144";
    search->versions[1] = "535.113.01";
    search->version_count = 2;
}

/* ---------------- ELF64 section lookup ---------------- */

bool gsp_fw_elf_section(const uint8_t *data, size_t size, const char *name,
                        const uint8_t **out, size_t *out_size) {
    if (!data || !name || !out || !out_size || size < 64)
        return false;
    if (data[0] != 0x7f || data[1] != 'E' || data[2] != 'L' || data[3] != 'F')
        return false;
    if (data[4] != 2 || data[5] != 1)     /* ELFCLASS64, ELFDATA2LSB */
        return false;

    uint64_t shoff = rd64(data + 40);
    uint16_t shentsize = rd16(data + 58);
    uint16_t shnum = rd16(data + 60);
    uint16_t shstrndx = rd16(data + 62);

    if (shentsize < 64 || shnum == 0 || shstrndx >= shnum)
        return false;
    uint64_t table_bytes = (uint64_t)shnum * shentsize;
    if (!range_ok(shoff, table_bytes, size))
        return false;

    uint64_t str_sh = shoff + (uint64_t)shstrndx * shentsize;
    uint64_t str_off = rd64(data + (size_t)str_sh + 24);
    uint64_t str_size = rd64(data + (size_t)str_sh + 32);
    if (str_size == 0 || !range_ok(str_off, str_size, size))
        return false;

    const uint8_t *strtab = data + (size_t)str_off;

    for (uint32_t i = 0; i < shnum; i++) {
        uint64_t sh = shoff + (uint64_t)i * shentsize;
        const uint8_t *p = data + (size_t)sh;
        uint32_t sh_name = rd32(p + 0);
        uint32_t sh_type = rd32(p + 4);
        uint64_t sh_offset = rd64(p + 24);
        uint64_t sh_size = rd64(p + 32);

        if ((uint64_t)sh_name >= str_size)
            return false;
        size_t maxlen = (size_t)(str_size - sh_name);
        if (!memchr(strtab + sh_name, 0, maxlen))
            return false;

        if (strcmp((const char *)(strtab + sh_name), name) != 0)
            continue;

        /* Section 0 is SHT_NULL and carries no data; NOBITS has no file
         * image either.  Firmware sections must contain real bytes. */
        if (sh_type == 8 /* SHT_NOBITS */ || sh_size == 0)
            return false;
        if (!range_ok(sh_offset, sh_size, size))
            return false;

        *out = data + (size_t)sh_offset;
        *out_size = (size_t)sh_size;
        return true;
    }
    return false;
}

/* ---------------- generic NVIDIA bin container ---------------- */

bool gsp_fw_parse_bin(const uint8_t *data, size_t size, gsp_bin_hdr_t *out) {
    if (!data || !out || size < 24)
        return false;

    gsp_bin_hdr_t h;
    h.bin_magic = rd32(data + 0);
    h.bin_ver = rd32(data + 4);
    h.bin_size = rd32(data + 8);
    h.header_offset = rd32(data + 12);
    h.data_offset = rd32(data + 16);
    h.data_size = rd32(data + 20);

    if (h.data_size == 0)
        return false;
    if (h.data_offset < 24)
        return false;
    if (!range_ok(h.data_offset, h.data_size, size))
        return false;
    if (h.header_offset > (uint64_t)size - 24)
        return false;
    if (h.bin_ver == 0 || h.bin_ver > 16)
        return false;
    if (h.bin_size != 0 && (uint64_t)h.bin_size > (uint64_t)size)
        return false;

    *out = h;
    return true;
}

bool gsp_fw_parse_bootloader(const uint8_t *data, size_t size, gsp_bootloader_t *out) {
    if (!data || !out)
        return false;

    gsp_bin_hdr_t bin;
    if (!gsp_fw_parse_bin(data, size, &bin))
        return false;
    if (!range_ok(bin.header_offset, 76, size))
        return false;

    const uint8_t *h = data + bin.header_offset;
    gsp_bootloader_t bl;
    memset(&bl, 0, sizeof(bl));
    bl.bin = bin;
    bl.desc_version = rd32(h + 0);
    bl.bootloader_offset = rd32(h + 4);
    bl.bootloader_size = rd32(h + 8);
    /* h+12 bootloader_param_offset, h+16 bootloader_param_size */
    /* h+20 riscv_elf_offset, h+24 riscv_elf_size */
    bl.app_version = rd32(h + 28);
    bl.manifest_offset = rd32(h + 32);
    bl.manifest_size = rd32(h + 36);
    bl.monitor_data_offset = rd32(h + 40);
    bl.monitor_data_size = rd32(h + 44);
    bl.monitor_code_offset = rd32(h + 48);
    bl.monitor_code_size = rd32(h + 52);
    bl.swbrom_code_offset = rd32(h + 56);
    bl.swbrom_code_size = rd32(h + 60);
    bl.swbrom_data_offset = rd32(h + 64);
    bl.swbrom_data_size = rd32(h + 68);

    if (bl.desc_version < 1 || bl.desc_version > 7)
        return false;
    if (!range_ok(bl.monitor_code_offset, bl.monitor_code_size, bin.data_size))
        return false;
    if (!range_ok(bl.monitor_data_offset, bl.monitor_data_size, bin.data_size))
        return false;
    if (!range_ok(bl.manifest_offset, bl.manifest_size, bin.data_size))
        return false;

    bl.data = data + bin.data_offset;
    bl.data_size = bin.data_size;

    *out = bl;
    return true;
}

bool gsp_fw_parse_hs(const uint8_t *data, size_t size, gsp_hs_desc_t *out) {
    if (!data || !out)
        return false;

    gsp_bin_hdr_t bin;
    if (!gsp_fw_parse_bin(data, size, &bin))
        return false;
    if (!range_ok(bin.header_offset, 36, size))
        return false;

    const uint8_t *hp = data + bin.header_offset;
    gsp_hs_header_t hs;
    hs.sig_prod_offset = rd32(hp + 0);
    hs.sig_prod_size = rd32(hp + 4);
    hs.patch_loc = rd32(hp + 8);
    hs.patch_sig = rd32(hp + 12);
    hs.meta_data_offset = rd32(hp + 16);
    hs.meta_data_size = rd32(hp + 20);
    hs.num_sig = rd32(hp + 24);
    hs.header_offset = rd32(hp + 28);
    hs.header_size = rd32(hp + 32);

    if (hs.num_sig == 0)              /* file offset of the signature-count word */
        return false;
    if (hs.header_size < 20)
        return false;
    if (hs.sig_prod_size == 0)
        return false;
    if (!range_ok(hs.meta_data_offset, 12, size))
        return false;
    if (hs.meta_data_size < 12)
        return false;
    if (!range_ok(hs.patch_loc, 4, size))
        return false;
    if (!range_ok(hs.patch_sig, 4, size))
        return false;
    if (!range_ok(hs.num_sig, 4, size))
        return false;
    if (!range_ok(hs.sig_prod_offset, hs.sig_prod_size, size))
        return false;

    uint32_t meta[3];
    meta[0] = rd32(data + hs.meta_data_offset + 0);
    meta[1] = rd32(data + hs.meta_data_offset + 4);
    meta[2] = rd32(data + hs.meta_data_offset + 8);

    uint32_t patch_loc_value = rd32(data + hs.patch_loc);
    uint32_t patch_sig_value = rd32(data + hs.patch_sig);
    uint32_t num_sig_value = rd32(data + hs.num_sig);

    if (num_sig_value == 0 || hs.sig_prod_size / num_sig_value == 0)
        return false;
    if (patch_sig_value >= hs.sig_prod_size)
        return false;

    if (!range_ok(hs.header_offset, 20, size))
        return false;
    const uint8_t *lh = data + hs.header_offset;
    gsp_hs_load_header_t load;
    load.os_code_offset = rd32(lh + 0);
    load.os_code_size = rd32(lh + 4);
    load.os_data_offset = rd32(lh + 8);
    load.os_data_size = rd32(lh + 12);
    load.num_apps = rd32(lh + 16);

    if (load.num_apps == 0)
        return false;
    uint64_t apps_bytes = (uint64_t)load.num_apps * 16u;
    if (!range_ok(hs.header_offset, 20ull + apps_bytes, size))
        return false;

    const uint8_t *app0 = lh + 20;
    load.app_offset = rd32(app0 + 0);
    load.app_size = rd32(app0 + 4);

    if (!range_ok(load.app_offset, load.app_size, bin.data_size))
        return false;
    if (!range_ok(load.os_code_offset, load.os_code_size, bin.data_size))
        return false;
    if (!range_ok(load.os_data_offset, load.os_data_size, bin.data_size))
        return false;
    if (load.app_size == 0 || load.os_data_size == 0)
        return false;

    if (patch_loc_value < load.os_data_offset || patch_loc_value > bin.data_size)
        return false;

    gsp_hs_desc_t d;
    memset(&d, 0, sizeof(d));
    d.bin = bin;
    d.hs = hs;
    d.load = load;
    d.meta[0] = meta[0];
    d.meta[1] = meta[1];
    d.meta[2] = meta[2];
    d.patch_loc_value = patch_loc_value;
    d.patch_sig_value = patch_sig_value;
    d.num_sig_value = num_sig_value;
    d.dmem_sign = patch_loc_value - load.os_data_offset;
    d.data = data + bin.data_offset;
    d.data_size = bin.data_size;
    d.file_data_offset = bin.data_offset;

    *out = d;
    return true;
}

/* ---------------- firmware bundle loading ---------------- */

static uint32_t gsp_version_id(const char *version) {
    if (!version)
        return 0;
    if (strcmp(version, "570.144") == 0)
        return 2;
    if (strcmp(version, "535.113.01") == 0)
        return 1;
    return 0;
}

static void gsp_free_file(const gsp_fw_io_t *io, uint8_t **p) {
    if (p && *p) {
        if (io && io->free)
            io->free(io->ctx, *p);
        *p = NULL;
    }
}

static void gsp_set_missing(gsp_fw_bundle_t *out, const char *path) {
    if (path)
        strlcpy(out->missing, path, sizeof(out->missing));
    else
        out->missing[0] = 0;
}

gsp_err_t gsp_fw_load(const gsp_fw_io_t *io, const gsp_fw_search_t *search,
                      uint16_t device, gsp_fw_bundle_t *out) {
    if (!out)
        return GSP_ERR_ARG;
    memset(out, 0, sizeof(*out));
    if (!io || !io->read)
        return GSP_ERR_ARG;

    const gsp_chip_t *chip = gsp_chip_for_device(device);
    if (!chip)
        return GSP_ERR_UNSUPPORTED_GPU;

    gsp_fw_search_t local_search;
    if (!search) {
        memset(&local_search, 0, sizeof(local_search));
        gsp_fw_default_versions(&local_search);
        search = &local_search;
    }

    const char *versions[GSP_MAX_VERSIONS];
    int version_count = 0;
    if (search->version_count > 0) {
        int n = search->version_count;
        if (n > GSP_MAX_VERSIONS)
            n = GSP_MAX_VERSIONS;
        for (int i = 0; i < n; i++)
            versions[version_count++] = search->versions[i];
    } else {
        gsp_fw_search_t def;
        memset(&def, 0, sizeof(def));
        gsp_fw_default_versions(&def);
        for (int i = 0; i < def.version_count; i++)
            versions[version_count++] = def.versions[i];
    }

    int root_count = search->root_count;
    if (root_count < 0)
        root_count = 0;
    if (root_count > GSP_MAX_SEARCH_ROOTS)
        root_count = GSP_MAX_SEARCH_ROOTS;

    const char *force = search->force_chip;
    bool use_force = force && force[0] != 0;

    bool saw_invalid = false;
    bool saw_too_big = false;

    for (int vi = 0; vi < version_count; vi++) {
        const char *ver = versions[vi];
        uint32_t vid = gsp_version_id(ver);
        if (!ver || vid == 0)
            continue;

        for (int ri = 0; ri < root_count; ri++) {
            const char *root = search->roots[ri];
            if (!root)
                root = "";

            const char *chip_names[2];
            int chip_count = 0;
            if (use_force) {
                chip_names[chip_count++] = force;
            } else {
                chip_names[chip_count++] = chip->chip;
                if (chip->fallback_chip && chip->fallback_chip[0] &&
                    strcmp(chip->fallback_chip, chip->chip) != 0)
                    chip_names[chip_count++] = chip->fallback_chip;
            }

            for (int ci = 0; ci < chip_count; ci++) {
                const char *cn = chip_names[ci];
                if (!cn || !cn[0])
                    continue;

                char prefix[128];
                int pn;
                size_t rl = strlen(root);
                if (rl > 0 && root[rl - 1] != '\\' && root[rl - 1] != '/')
                    pn = snprintf(prefix, sizeof(prefix), "%s\\nvidia\\%s\\gsp\\", root, cn);
                else
                    pn = snprintf(prefix, sizeof(prefix), "%snvidia\\%s\\gsp\\", root, cn);
                if (pn < 0 || (size_t)pn >= sizeof(prefix)) {
                    saw_invalid = true;
                    out->missing[0] = 0;
                    continue;
                }

                char path[256];
                static const char *const file_fmt[4] = {
                    "gsp-%s.bin",
                    "bootloader-%s.bin",
                    "booter_load-%s.bin",
                    "booter_unload-%s.bin",
                };
                uint8_t *files[4] = { NULL, NULL, NULL, NULL };
                size_t sizes[4] = { 0, 0, 0, 0 };

                bool missing = false;
                for (int fi = 0; fi < 4; fi++) {
                    int fn = snprintf(path, sizeof(path), "%s", prefix);
                    if (fn < 0 || (size_t)fn >= sizeof(path)) {
                        missing = true;
                        break;
                    }
                    int fn2 = snprintf(path + (size_t)fn, sizeof(path) - (size_t)fn,
                                       file_fmt[fi], ver);
                    if (fn2 < 0 || (size_t)fn + (size_t)fn2 >= sizeof(path)) {
                        missing = true;
                        break;
                    }
                    if (!io->read(io->ctx, path, &files[fi], &sizes[fi])) {
                        if (files[fi]) {
                            if (io->free)
                                io->free(io->ctx, files[fi]);
                            files[fi] = NULL;
                        }
                        missing = true;
                        break;
                    }
                }

                if (missing) {
                    gsp_set_missing(out, path);
                    for (int fi = 0; fi < 4; fi++)
                        gsp_free_file(io, &files[fi]);
                    continue;
                }

                /* Size caps and empty-file rejection. */
                int bad_idx = -1;
                bool too_big = false;
                for (int fi = 0; fi < 4; fi++) {
                    if (sizes[fi] > GSP_FW_MAX_FILE_SIZE) {
                        bad_idx = fi;
                        too_big = true;
                        break;
                    }
                    if (sizes[fi] == 0 || !files[fi]) {
                        bad_idx = fi;
                        break;
                    }
                }
                if (bad_idx >= 0) {
                    if (too_big)
                        saw_too_big = true;
                    saw_invalid = true;
                    if (snprintf(path, sizeof(path), "%s", prefix) > 0) {
                        size_t pl = strlen(path);
                        snprintf(path + pl, sizeof(path) - pl, file_fmt[bad_idx], ver);
                    }
                    gsp_set_missing(out, path);
                    for (int fi = 0; fi < 4; fi++)
                        gsp_free_file(io, &files[fi]);
                    continue;
                }

                const uint8_t *fwimage = NULL, *sig = NULL;
                size_t fwimage_size = 0, sig_size = 0;
                gsp_bootloader_t boot;
                gsp_hs_desc_t bload, bunload;
                bool ok = true;
                bad_idx = 0;
                if (ok && !gsp_fw_elf_section(files[0], sizes[0], ".fwimage",
                                              &fwimage, &fwimage_size)) {
                    ok = false;
                    bad_idx = 0;
                }
                if (ok && !gsp_fw_elf_section(files[0], sizes[0], chip->sig_section,
                                              &sig, &sig_size)) {
                    ok = false;
                    bad_idx = 0;
                }
                if (ok && !gsp_fw_parse_bootloader(files[1], sizes[1], &boot)) {
                    ok = false;
                    bad_idx = 1;
                }
                if (ok && !gsp_fw_parse_hs(files[2], sizes[2], &bload)) {
                    ok = false;
                    bad_idx = 2;
                }
                if (ok && !gsp_fw_parse_hs(files[3], sizes[3], &bunload)) {
                    ok = false;
                    bad_idx = 3;
                }

                if (!ok || !fwimage || !sig || fwimage_size == 0 || sig_size == 0) {
                    saw_invalid = true;
                    size_t pl = 0;
                    int n = snprintf(path, sizeof(path), "%s", prefix);
                    if (n > 0) {
                        pl = (size_t)n < sizeof(path) ? (size_t)n : sizeof(path) - 1;
                        if (pl < sizeof(path))
                            snprintf(path + pl, sizeof(path) - pl, file_fmt[bad_idx], ver);
                    }
                    gsp_set_missing(out, path);
                    for (int fi = 0; fi < 4; fi++)
                        gsp_free_file(io, &files[fi]);
                    continue;
                }

                out->device = device;
                out->chip = chip;
                out->version_id = vid;
                strlcpy(out->version, ver, sizeof(out->version));
                strlcpy(out->chip_used, cn, sizeof(out->chip_used));
                strlcpy(out->prefix, prefix, sizeof(out->prefix));
                out->gsp_file = files[0];
                out->gsp_file_size = sizes[0];
                out->bootloader_file = files[1];
                out->bootloader_file_size = sizes[1];
                out->booter_load_file = files[2];
                out->booter_load_file_size = sizes[2];
                out->booter_unload_file = files[3];
                out->booter_unload_file_size = sizes[3];
                out->fwimage = fwimage;
                out->fwimage_size = fwimage_size;
                out->sig = sig;
                out->sig_size = sig_size;
                out->bootloader = boot;
                out->booter_load = bload;
                out->booter_unload = bunload;
                out->missing[0] = 0;
                return GSP_OK;
            }
        }
    }

    if (saw_too_big)
        return GSP_ERR_FW_TOO_BIG;
    if (saw_invalid)
        return GSP_ERR_FW_INVALID;
    return GSP_ERR_NO_FW;
}

void gsp_fw_free(const gsp_fw_io_t *io, gsp_fw_bundle_t *out) {
    if (!out)
        return;
    if (io && io->free) {
        if (out->gsp_file)
            io->free(io->ctx, out->gsp_file);
        if (out->bootloader_file)
            io->free(io->ctx, out->bootloader_file);
        if (out->booter_load_file)
            io->free(io->ctx, out->booter_load_file);
        if (out->booter_unload_file)
            io->free(io->ctx, out->booter_unload_file);
    }
    memset(out, 0, sizeof(*out));
}
