/* Host checks for the GSP firmware core (src/kernel/gsp.c, gsp_fw.c).
 * DMA, MMIO, timers and firmware files are mocked; the firmware bundles are
 * synthetic containers built here. No NVIDIA blob or hardware is needed. */
#include "kernel.h"
#include "gsp.h"
#include "gsp_hw.h"

extern int printf(const char *, ...);
extern int vsnprintf(char *, size_t, const char *, va_list);
extern void *malloc(size_t);
extern void free(void *);

void *kmalloc(size_t n) { return malloc(n ? n : 1); }
void kfree(void *p) { free(p); }
size_t strlcpy(char *d, const char *s, size_t n) {
    size_t l = 0; while (s[l]) l++;
    if (n) { size_t c = l >= n ? n - 1 : l; memcpy(d, s, c); d[c] = 0; }
    return l;
}

static int checks, failures;
static void check(const char *name, bool ok) {
    checks++;
    if (!ok) { printf("FAIL %s\n", name); failures++; }
}

/* ---------------- little-endian helpers ---------------- */
static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void w64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t r32(const uint8_t *p) { uint32_t v = 0; for (int i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i); return v; }
static uint64_t r64(const uint8_t *p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i); return v; }

/* ---------------- mock file map ---------------- */
static char file_paths[24][192];
static uint8_t *file_data[24];
static size_t file_size[24];
static int file_count, file_reads;

static void files_clear(void) {
    for (int i = 0; i < file_count; i++) { free(file_data[i]); file_data[i] = NULL; }
    file_count = 0;
}
static void file_add(const char *path, const uint8_t *data, size_t size) {
    for (int i = 0; i < file_count; i++) {
        if (!strcmp(file_paths[i], path)) {
            free(file_data[i]);
            file_data[i] = malloc(size ? size : 1);
            memcpy(file_data[i], data, size);
            file_size[i] = size;
            return;
        }
    }
    if (file_count >= 24) return;
    strlcpy(file_paths[file_count], path, sizeof file_paths[0]);
    file_data[file_count] = malloc(size ? size : 1);
    memcpy(file_data[file_count], data, size);
    file_size[file_count] = size;
    file_count++;
}
static bool mock_fw_read(void *ctx, const char *path, uint8_t **data, size_t *size) {
    (void)ctx;
    for (int i = 0; i < file_count; i++) {
        if (!strcmp(file_paths[i], path)) {
            uint8_t *b = malloc(file_size[i] ? file_size[i] : 1);
            if (!b) return false;
            memcpy(b, file_data[i], file_size[i]);
            *data = b; *size = file_size[i]; file_reads++;
            return true;
        }
    }
    return false;
}
static void mock_fw_free(void *ctx, uint8_t *data) { (void)ctx; free(data); }

/* ---------------- synthetic firmware builders ---------------- */
static size_t build_elf(uint8_t *out, size_t cap, const uint8_t *fw, size_t fwlen,
                        const uint8_t *sig, size_t siglen, const char *sig_section) {
    char names[128];
    size_t no = 0;
    names[no++] = 0;
    size_t fw_name = no; memcpy(names + no, ".fwimage", 9); no += 9;
    size_t sig_name = no; memcpy(names + no, sig_section, strlen(sig_section) + 1); no += strlen(sig_section) + 1;
    size_t str_name = no; memcpy(names + no, ".shstrtab", 10); no += 10;
    size_t fw_off = 64;
    size_t sig_off = (fw_off + fwlen + 7) & ~(size_t)7;
    size_t str_off = sig_off + siglen;
    size_t shoff = (str_off + no + 7) & ~(size_t)7;
    size_t total = shoff + 4 * 64;
    if (total > cap) return 0;
    memset(out, 0, total);
    out[0] = 0x7f; out[1] = 'E'; out[2] = 'L'; out[3] = 'F';
    out[4] = 2; out[5] = 1; out[6] = 1;
    w64(out + 40, shoff);
    w16(out + 58, 64); w16(out + 60, 4); w16(out + 62, 3);
    memcpy(out + fw_off, fw, fwlen);
    memcpy(out + sig_off, sig, siglen);
    memcpy(out + str_off, names, no);
    uint8_t *sh = out + shoff;
    /* section 1: .fwimage */
    w32(sh + 64 * 1 + 0, (uint32_t)fw_name); w32(sh + 64 * 1 + 4, 1);
    w64(sh + 64 * 1 + 24, fw_off); w64(sh + 64 * 1 + 32, fwlen); w64(sh + 64 * 1 + 48, 16);
    /* section 2: signature */
    w32(sh + 64 * 2 + 0, (uint32_t)sig_name); w32(sh + 64 * 2 + 4, 1);
    w64(sh + 64 * 2 + 24, sig_off); w64(sh + 64 * 2 + 32, siglen); w64(sh + 64 * 2 + 48, 16);
    /* section 3: .shstrtab */
    w32(sh + 64 * 3 + 0, (uint32_t)str_name); w32(sh + 64 * 3 + 4, 3);
    w64(sh + 64 * 3 + 24, str_off); w64(sh + 64 * 3 + 32, no);
    return total;
}

static size_t build_bootloader(uint8_t *out, size_t cap, uint32_t appver) {
    const uint32_t data_off = 0x200, data_size = 0x2000, hdr_off = 0x80, total = data_off + data_size;
    if (total > cap) return 0;
    memset(out, 0, total);
    w32(out + 0, 0x4e465742u); w32(out + 4, 1); w32(out + 8, total);
    w32(out + 12, hdr_off); w32(out + 16, data_off); w32(out + 20, data_size);
    uint32_t *d = (uint32_t *)(out + hdr_off);
    d[0] = 5; d[1] = 0x100; d[2] = 0x1000; d[3] = 0x200; d[4] = 0x100;
    d[5] = 0x300; d[6] = 0x1000; d[7] = appver;
    d[8] = 0x100; d[9] = 0x100; d[10] = 0x400; d[11] = 0x200;
    d[12] = 0x800; d[13] = 0x800;
    for (uint32_t i = 0; i < data_size; i++) out[data_off + i] = (uint8_t)(i * 7 + 3);
    return total;
}

static size_t build_hs(uint8_t *out, size_t cap, uint32_t fuse, uint32_t engine, uint32_t ucode, uint8_t tag) {
    const uint32_t data_off = 0x400, data_size = 0x2000, total = data_off + data_size;
    if (total > cap) return 0;
    memset(out, 0, total);
    w32(out + 0, 0x4e465742u); w32(out + 4, 1); w32(out + 8, total);
    w32(out + 12, 0x80); w32(out + 16, data_off); w32(out + 20, data_size);
    /* patch values */
    w32(out + 0x100, 0x880);      /* patch_loc value: os_data_offset 0x800 + 0x80 */
    w32(out + 0x104, 0x20);       /* patch_sig value */
    w32(out + 0x108, 2);          /* num_sig value */
    /* HS header v2 @0x80 */
    uint8_t *h = out + 0x80;
    w32(h + 0, 0x200); w32(h + 4, 0x100);    /* sig_prod_offset/size */
    w32(h + 8, 0x100); w32(h + 12, 0x104);   /* patch_loc/patch_sig file offsets */
    w32(h + 16, 0x300); w32(h + 20, 12);     /* meta_data_offset/size */
    w32(h + 24, 0x108);                       /* num_sig: file offset of the count word */
    w32(h + 28, 0x120); w32(h + 32, 0x40);   /* load header offset/size */
    /* meta @0x300 */
    w32(out + 0x300, fuse); w32(out + 0x304, engine); w32(out + 0x308, ucode);
    /* load header @0x120 */
    uint8_t *l = out + 0x120;
    w32(l + 0, 0x000); w32(l + 4, 0x400);    /* os_code */
    w32(l + 8, 0x800); w32(l + 12, 0x400);   /* os_data */
    w32(l + 16, 1);                           /* num_apps */
    w32(l + 20, 0x100); w32(l + 24, 0x400);  /* app[0] offset/size */
    for (uint32_t i = 0; i < data_size; i++) out[data_off + i] = (uint8_t)(tag + i);
    return total;
}

static uint32_t last_appver;
static void add_bundle(const char *chip, const char *version, const char *sig_section,
                       uint32_t appver, uint32_t fuse, uint32_t engine, uint32_t ucode) {
    static uint8_t elf[32768], bl[16384], b1[16384], b2[16384];
    static uint8_t fw[9000], sig[300];
    for (size_t i = 0; i < sizeof fw; i++) fw[i] = (uint8_t)(i * 13 + 5);
    for (size_t i = 0; i < sizeof sig; i++) sig[i] = (uint8_t)(i ^ 0xA5);
    size_t el = build_elf(elf, sizeof elf, fw, sizeof fw, sig, sizeof sig, sig_section);
    size_t l1 = build_bootloader(bl, sizeof bl, appver);
    size_t l2 = build_hs(b1, sizeof b1, fuse, engine, ucode, 0x11);
    size_t l3 = build_hs(b2, sizeof b2, fuse, engine, ucode, 0x22);
    char p[192];
    snprintf(p, sizeof p, "fw\\nvidia\\%s\\gsp\\gsp-%s.bin", chip, version); file_add(p, elf, el);
    snprintf(p, sizeof p, "fw\\nvidia\\%s\\gsp\\bootloader-%s.bin", chip, version); file_add(p, bl, l1);
    snprintf(p, sizeof p, "fw\\nvidia\\%s\\gsp\\booter_load-%s.bin", chip, version); file_add(p, b1, l2);
    snprintf(p, sizeof p, "fw\\nvidia\\%s\\gsp\\booter_unload-%s.bin", chip, version); file_add(p, b2, l3);
    last_appver = appver;
}

/* ---------------- mock hardware / backend ---------------- */
typedef struct {
    uint8_t *p; uint64_t phys; size_t size; bool used;
} mdma_t;
static mdma_t dmas[64];
static int dma_alloc_calls, dma_free_calls;
static uint64_t next_phys;
static uint32_t mmio_reads[64], mmio_writes_off[64], mmio_writes_val[64];
static int nreads, nwrites;
static uint32_t reg_fb_ga10x, reg_fb_gp10x, reg_vga;
static uint32_t reg_boot0, reg_boot1, reg_falcon_app, reg_falcon_doorbell;
static char logs[16][256];
static int nlogs;

static void reset_mocks(void) {
    for (int i = 0; i < 64; i++) if (dmas[i].used) { free(dmas[i].p); dmas[i].used = false; }
    memset(dmas, 0, sizeof dmas);
    dma_alloc_calls = dma_free_calls = 0; next_phys = 0x100000000ull;
    nreads = nwrites = 0; nlogs = 0;
    memset(mmio_reads, 0, sizeof mmio_reads); memset(mmio_writes_off, 0, sizeof mmio_writes_off);
    memset(mmio_writes_val, 0, sizeof mmio_writes_val);
    memset(logs, 0, sizeof logs);
    reg_fb_ga10x = 8192; reg_fb_gp10x = 0; reg_vga = 0;
    reg_boot0 = 0x12345678u; reg_boot1 = 0x9ABCDEF0u;
    reg_falcon_app = 0x00AD1060u; reg_falcon_doorbell = 0;
}
static uint32_t mock_mmio_read(void *ctx, uint32_t off) {
    (void)ctx;
    if (nreads < 64) mmio_reads[nreads++] = off;
    if (off == GSP_HW_REG_BOOT0) return reg_boot0;
    if (off == GSP_HW_REG_BOOT1) return reg_boot1;
    if (off == GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_APP_VER) return reg_falcon_app;
    if (off == GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_DOORBELL) return reg_falcon_doorbell;
    if (off == GSP_FB_REG_GA10X_SIZE) return reg_fb_ga10x;
    if (off == GSP_FB_REG_GP10X_SIZE) return reg_fb_gp10x;
    if (off == GSP_VGA_WORKSPACE_REG) return reg_vga;
    return 0;
}
static void mock_mmio_write(void *ctx, uint32_t off, uint32_t val) {
    (void)ctx;
    if (nwrites < 64) { mmio_writes_off[nwrites] = off; mmio_writes_val[nwrites] = val; nwrites++; }
}
static bool mock_dma_alloc(void *ctx, size_t size, size_t align, void **virt, uint64_t *phys) {
    (void)ctx;
    if (!size || dma_alloc_calls >= 64) return false;
    int slot = -1;
    for (int i = 0; i < 64; i++) if (!dmas[i].used) { slot = i; break; }
    if (slot < 0) return false;
    if (!align) align = 16;
    if (align & (align - 1)) return false;
    void *v = malloc(size);
    if (!v) return false;
    memset(v, 0, size);
    next_phys = (next_phys + align - 1) & ~(uint64_t)(align - 1);
    uint64_t p = next_phys;
    next_phys = (next_phys + size + 0x1000 + 0xfff) & ~(uint64_t)0xfff;
    dmas[slot].p = v; dmas[slot].phys = p; dmas[slot].size = size; dmas[slot].used = true;
    dma_alloc_calls++;
    *virt = v; *phys = p;
    return true;
}
static void mock_dma_free(void *ctx, void *virt, size_t size, uint64_t phys) {
    (void)ctx; (void)size; (void)phys;
    for (int i = 0; i < 64; i++) if (dmas[i].used && dmas[i].p == virt) {
        free(dmas[i].p); dmas[i].used = false; dma_free_calls++; return;
    }
    failures++; printf("FAIL free of unknown DMA buffer\n");
}
static void mock_log(void *ctx, const char *fmt, ...) {
    (void)ctx;
    if (nlogs >= 16) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(logs[nlogs], sizeof logs[0], fmt, ap);
    va_end(ap); nlogs++;
}
static bool logs_contain(const char *s) {
    for (int i = 0; i < nlogs; i++) if (strstr(logs[i], s)) return true;
    return false;
}

static gsp_ops_t make_ops(void) {
    gsp_ops_t o; memset(&o, 0, sizeof o);
    o.mmio_read = mock_mmio_read; o.mmio_write = mock_mmio_write;
    o.dma_alloc = mock_dma_alloc; o.dma_free = mock_dma_free;
    o.fw_read = mock_fw_read; o.fw_free = mock_fw_free;
    o.log = mock_log; o.delay_ms = NULL;
    return o;
}
static gsp_fw_io_t make_fwio(void) {
    gsp_fw_io_t f; memset(&f, 0, sizeof f);
    f.read = mock_fw_read; f.free = mock_fw_free; f.log = mock_log;
    return f;
}
static void make_search(gsp_fw_search_t *s, const char *v0, const char *v1) {
    memset(s, 0, sizeof *s);
    s->roots[0] = "fw\\"; s->root_count = 1;
    s->versions[0] = v0; s->versions[1] = v1;
    s->version_count = (v1 ? 2 : 1);
}
static gsp_state_t S;

/* ---------------- tests ---------------- */
static void test_chip_and_errors(void) {
    const gsp_chip_t *c = gsp_chip_for_device(0x2805);
    check("ad106 chip mapping", c && !strcmp(c->chip, "ad106") && c->fallback_chip && !strcmp(c->fallback_chip, "ad102") &&
          !strcmp(c->sig_section, ".fwsignature_ad10x") && c->family == GSP_FAMILY_GA10X);
    c = gsp_chip_for_device(0x2684);
    check("ad102 has no fallback", c && !c->fallback_chip && c->family == GSP_FAMILY_GA10X);
    c = gsp_chip_for_device(0x2204);
    check("ga102 mapping", c && !strcmp(c->chip, "ga102") && !strcmp(c->sig_section, ".fwsignature_ga10x"));
    c = gsp_chip_for_device(0x20B0);
    check("ga100 mapping", c && !strcmp(c->chip, "ga100") && c->family == GSP_FAMILY_GA100 &&
          !strcmp(c->sig_section, ".fwsignature_ga100"));
    c = gsp_chip_for_device(0x2182);
    check("tu116 mapping", c && !strcmp(c->chip, "tu116") && !strcmp(c->sig_section, ".fwsignature_tu11x") &&
          c->family == GSP_FAMILY_TU116);
    c = gsp_chip_for_device(0x1E82);
    check("tu104 mapping", c && !strcmp(c->chip, "tu104") && !strcmp(c->fallback_chip, "tu102"));
    c = gsp_chip_for_device(0x2B85);
    check("blackwell mapping is newer", c && c->family == GSP_FAMILY_NEWER);
    check("pre-GSP GPUs rejected", !gsp_chip_for_device(0x1180) && !gsp_chip_for_device(0x1380) &&
          !gsp_chip_for_device(0x1B81) && !gsp_chip_for_device(0x1234));
    check("family names", !strcmp(gsp_family_name(GSP_FAMILY_GA100), "ga100") &&
          !strcmp(gsp_family_name(GSP_FAMILY_GA10X), "ga10x") && !strcmp(gsp_family_name(GSP_FAMILY_TU116), "tu116"));
    check("error names", !strcmp(gsp_err_name(GSP_OK), "ok") && !strcmp(gsp_err_name(GSP_ERR_NO_FW), "firmware not found") &&
          !strcmp(gsp_err_name(GSP_ERR_UNSUPPORTED_STAGE), "unsupported boot stage") &&
          !strcmp(gsp_err_name((gsp_err_t)-999), "unknown error"));
    check("libos ids", gsp_libos_id8("LOGINIT") == 0x004C4F47494E4954ull &&
          gsp_libos_id8("RMARGS") == 0x0000524D41524753ull);
    gsp_fw_search_t srch; memset(&srch, 0, sizeof srch);
    gsp_fw_default_versions(&srch);
    check("default versions", srch.version_count == 2 && !strcmp(srch.versions[0], "570.144") &&
          !strcmp(srch.versions[1], "535.113.01"));
}

static void test_parsers(void) {
    static uint8_t fw[9000], sig[300], elf[32768], bl[16384], hs[16384];
    for (size_t i = 0; i < sizeof fw; i++) fw[i] = (uint8_t)(i * 3 + 1);
    for (size_t i = 0; i < sizeof sig; i++) sig[i] = (uint8_t)(i ^ 0x5a);
    size_t el = build_elf(elf, sizeof elf, fw, sizeof fw, sig, sizeof sig, ".fwsignature_ad10x");
    check("ELF builder fits", el > 64);
    const uint8_t *p = NULL; size_t sz = 0;
    check("ELF fwimage section", gsp_fw_elf_section(elf, el, ".fwimage", &p, &sz) && p == elf + 64 && sz == sizeof fw);
    check("ELF signature section", gsp_fw_elf_section(elf, el, ".fwsignature_ad10x", &p, &sz) &&
          sz == sizeof sig && p[0] == sig[0]);
    check("ELF missing section", !gsp_fw_elf_section(elf, el, ".nope", &p, &sz));
    check("ELF bad magic/class", !gsp_fw_elf_section(elf, el, ".fwimage", &p, &sz) == false);
    elf[0] = 'X';
    check("ELF rejects bad magic", !gsp_fw_elf_section(elf, el, ".fwimage", &p, &sz));
    elf[0] = 0x7f; elf[4] = 1;
    check("ELF rejects 32-bit", !gsp_fw_elf_section(elf, el, ".fwimage", &p, &sz));
    elf[4] = 2;
    check("ELF rejects truncation", !gsp_fw_elf_section(elf, el - 20, ".fwimage", &p, &sz));
    uint8_t saved[4]; memcpy(saved, elf + 58, 4);
    w16(elf + 58, 8);
    check("ELF rejects small shentsize", !gsp_fw_elf_section(elf, el, ".fwimage", &p, &sz));
    memcpy(elf + 58, saved, 4);

    size_t b1 = build_bootloader(bl, sizeof bl, 0x12345678);
    gsp_bin_hdr_t bh;
    check("BIN header parse", gsp_fw_parse_bin(bl, b1, &bh) && bh.bin_ver == 1 && bh.data_offset == 0x200 &&
          bh.data_size == 0x2000 && bh.header_offset == 0x80);
    check("BIN rejects truncation", !gsp_fw_parse_bin(bl, b1 - 10, &bh));
    check("BIN rejects zero version", (w32(bl + 4, 0), !gsp_fw_parse_bin(bl, b1, &bh)));
    w32(bl + 4, 1);
    gsp_bootloader_t boot;
    check("bootloader descriptor parse", gsp_fw_parse_bootloader(bl, b1, &boot) &&
          boot.desc_version == 5 && boot.app_version == 0x12345678 && boot.monitor_code_offset == 0x800 &&
          boot.monitor_data_offset == 0x400 && boot.manifest_offset == 0x100 && boot.data == bl + 0x200 &&
          boot.data_size == 0x2000);
    w32(bl + 0x80, 9);
    check("bootloader rejects unknown desc version", !gsp_fw_parse_bootloader(bl, b1, &boot));
    w32(bl + 0x80, 5);
    w32(bl + 0x80 + 48, 0x1f00);
    check("bootloader rejects monitor code out of data", !gsp_fw_parse_bootloader(bl, b1, &boot));
    w32(bl + 0x80 + 48, 0x800);

    size_t h1 = build_hs(hs, sizeof hs, 0x1234, 0x400, 7, 0x33);
    gsp_hs_desc_t hd;
    check("HS descriptor parse", gsp_fw_parse_hs(hs, h1, &hd) && hd.meta[0] == 0x1234 && hd.meta[1] == 0x400 &&
          hd.meta[2] == 7 && hd.dmem_sign == 0x80 && hd.load.app_offset == 0x100 && hd.load.app_size == 0x400 &&
          hd.load.os_data_offset == 0x800 && hd.patch_loc_value == 0x880 && hd.num_sig_value == 2 &&
          hd.hs.num_sig == 0x108);
    w32(hs + 0x108, 0);
    check("HS rejects zero signature count", !gsp_fw_parse_hs(hs, h1, &hd));
    w32(hs + 0x108, 0x200);
    check("HS rejects count larger than sig_prod_size", !gsp_fw_parse_hs(hs, h1, &hd));
    w32(hs + 0x108, 2);
    w32(hs + 0x80 + 24, 0);
    check("HS rejects zero num_sig offset", !gsp_fw_parse_hs(hs, h1, &hd));
    w32(hs + 0x80 + 24, 0x108);
    w32(hs + 0x300 + 0, 0x1234); /* restore meta, now corrupt app size */
    w32(hs + 0x120 + 24, 0);
    check("HS rejects zero app size", !gsp_fw_parse_hs(hs, h1, &hd));
    w32(hs + 0x120 + 24, 0x400);
    w32(hs + 0x100, 0x100);
    check("HS rejects patch_loc before os_data", !gsp_fw_parse_hs(hs, h1, &hd));
    w32(hs + 0x100, 0x880);
    check("HS rejects truncation", !gsp_fw_parse_hs(hs, h1 - 100, &hd));
}

static void test_fw_loader(void) {
    gsp_fw_search_t srch; make_search(&srch, "570.144", "535.113.01");
    gsp_fw_io_t io = make_fwio();
    gsp_fw_bundle_t fw;

    files_clear();
    add_bundle("ad106", "570.144", ".fwsignature_ad10x", 0x12345678, 0x1234, 0x400, 7);
    gsp_err_t e = gsp_fw_load(&io, &srch, 0x2805, &fw);
    check("fw load ad106 570", e == GSP_OK && fw.version_id == 2 && !strcmp(fw.version, "570.144") &&
          !strcmp(fw.chip_used, "ad106") && fw.fwimage_size == 9000 && fw.sig_size == 300 &&
          fw.bootloader.app_version == 0x12345678 && fw.booter_load.meta[1] == 0x400 &&
          fw.booter_unload.meta[2] == 7 && strstr(fw.prefix, "ad106") != NULL);
    gsp_fw_free(&io, &fw);
    check("fw free zeroes pointers", fw.gsp_file == NULL && fw.bootloader_file == NULL);

    /* Chip fallback: only the parent directory has the files. */
    files_clear();
    add_bundle("ad102", "570.144", ".fwsignature_ad10x", 0x22222222, 0x11, 0x22, 3);
    e = gsp_fw_load(&io, &srch, 0x2805, &fw);
    check("fw load falls back to parent chip", e == GSP_OK && !strcmp(fw.chip_used, "ad102") &&
          fw.bootloader.app_version == 0x22222222);
    gsp_fw_free(&io, &fw);

    /* Newest version wins, older picked only when newest is absent. */
    files_clear();
    add_bundle("ad106", "570.144", ".fwsignature_ad10x", 0x570, 1, 2, 1);
    add_bundle("ad106", "535.113.01", ".fwsignature_ad10x", 0x535, 1, 2, 1);
    e = gsp_fw_load(&io, &srch, 0x2805, &fw);
    check("fw prefers newest version", e == GSP_OK && fw.version_id == 2 && fw.bootloader.app_version == 0x570);
    gsp_fw_free(&io, &fw);
    files_clear();
    add_bundle("ad106", "535.113.01", ".fwsignature_ad10x", 0x535, 1, 2, 1);
    e = gsp_fw_load(&io, &srch, 0x2805, &fw);
    check("fw falls back to 535", e == GSP_OK && fw.version_id == 1 && fw.bootloader.app_version == 0x535);
    gsp_fw_free(&io, &fw);

    /* Force a chip directory. */
    files_clear();
    add_bundle("ad106", "570.144", ".fwsignature_ad10x", 0x1, 1, 2, 1);
    add_bundle("ad102", "570.144", ".fwsignature_ad10x", 0x2, 1, 2, 1);
    srch.force_chip = "ad102";
    e = gsp_fw_load(&io, &srch, 0x2805, &fw);
    check("fw force_chip", e == GSP_OK && !strcmp(fw.chip_used, "ad102"));
    gsp_fw_free(&io, &fw);
    srch.force_chip = NULL;

    files_clear();
    e = gsp_fw_load(&io, &srch, 0x2805, &fw);
    check("fw missing reports path", e == GSP_ERR_NO_FW && strstr(fw.missing, "gsp-") && strstr(fw.missing, ".bin"));

    static uint8_t badhs[16384];
    add_bundle("ad106", "570.144", ".fwsignature_ad10x", 0x1, 1, 2, 1);
    size_t hlen = build_hs(badhs, sizeof badhs, 1, 2, 3, 1);
    file_add("fw\\nvidia\\ad106\\gsp\\booter_load-570.144.bin", badhs, hlen - 64);
    srch.force_chip = "ad106";
    int saved_versions = srch.version_count;
    srch.version_count = 1;
    e = gsp_fw_load(&io, &srch, 0x2805, &fw);
    check("fw invalid container rejected", e == GSP_ERR_FW_INVALID && strstr(fw.missing, "booter_load-570.144.bin"));
    srch.version_count = saved_versions;
    srch.force_chip = NULL;

    e = gsp_fw_load(&io, &srch, 0x1180, &fw);
    check("fw rejects pre-Turing GPU", e == GSP_ERR_UNSUPPORTED_GPU);
    files_clear();
}

/* fake GSP pieces */
static int transact_mode;      /* 0: reply, 1: event then reply, 2: timeout, 3: rpc error */
static int transact_delay_calls;
static uint32_t transact_last_fn, transact_last_len;
static bool transact_registry_ok;

static void push_rpc(gsp_state_t *g, bool status_queue, uint32_t fn, const void *payload,
                     uint32_t plen, uint32_t result) {
    uint8_t *buf = malloc(GSP_MAX_RPC_SIZE);
    if (!buf) return;
    uint32_t n = gsp_rpc_build(buf, GSP_MAX_RPC_SIZE, fn, payload, plen, 0);
    if (n) {
        w32(buf + 16, result);
        gsp_queue_push(g, status_queue, buf, n);
    }
    free(buf);
}

static bool registry_payload_ok(const uint8_t *rpc, uint32_t len) {
    if (len < 32) return false;
    uint32_t hl = r32(rpc + 8), fn = r32(rpc + 12);
    if (fn != GSP_FN_SET_REGISTRY || hl != len) return false;
    const uint8_t *p = rpc + 32;
    uint32_t plen = hl - 32;
    if (plen < 8) return false;
    uint32_t size = r32(p), n = r32(p + 4);
    if (size != plen || n != 3) return false;
    static const char *keys[3] = { "RMSecBusResetEnable", "RMForcePcieConfigSave", "RMDevidCheckIgnore" };
    for (uint32_t i = 0; i < 3; i++) {
        const uint8_t *e = p + 8 + i * 16;
        if (r32(e + 0) >= plen || e[4] != 1 || r32(e + 8) != 1 || r32(e + 12) != 4) return false;
        size_t klen = strlen(keys[i]);
        if (r32(e + 0) + klen + 1 > plen) return false;
        if (memcmp(p + r32(e + 0), keys[i], klen + 1) != 0) return false;
    }
    return true;
}

static void transact_delay(void *ctx, uint32_t ms) {
    (void)ctx; (void)ms;
    transact_delay_calls++;
    uint8_t *buf = malloc(GSP_MAX_RPC_SIZE);
    if (!buf) return;
    uint32_t len = 0;
    if (gsp_queue_pop(&S, false, buf, GSP_MAX_RPC_SIZE, &len) == GSP_OK) {
        uint32_t fn = r32(buf + 12);
        transact_last_fn = fn; transact_last_len = len;
        if (fn == GSP_FN_SET_REGISTRY) {
            transact_registry_ok = registry_payload_ok(buf, len);
            if (transact_mode == 1) push_rpc(&S, true, GSP_EVENT_GSP_INIT_DONE, NULL, 0, 0);
            uint8_t rp[8];
            w32(rp, 0x11112222u); w32(rp + 4, 0x33334444u);
            if (transact_mode == 3) push_rpc(&S, true, fn, NULL, 0, 0x51);
            else if (transact_mode != 2) push_rpc(&S, true, fn, rp, sizeof rp, 0);
        }
    }
    free(buf);
}

static int frts_calls, falcon_calls, booter_calls, rm_calls, order_count, order[8];
static int frts_ret, falcon_ret, booter_ret, rm_ret;
static uint32_t frts_seen_size;
static bool boot_sequence_init;

static gsp_err_t mock_frts(void *ctx, gsp_state_t *g) {
    (void)ctx;
    frts_calls++;
    if (order_count < 8) order[order_count++] = 1;
    frts_seen_size = g->layout.frts_size;
    const gsp_wpr_meta_t *m = (const gsp_wpr_meta_t *)g->wpr_meta;
    if (!m || m->magic != GSP_WPR_META_MAGIC || m->revision != GSP_WPR_META_REVISION) frts_ret = GSP_ERR_HW;
    return (gsp_err_t)frts_ret;
}
static gsp_err_t mock_falcon(void *ctx, gsp_state_t *g) {
    (void)ctx;
    falcon_calls++;
    if (order_count < 8) order[order_count++] = 2;
    if (falcon_ret) return (gsp_err_t)falcon_ret;
    const gsp_wpr_meta_t *m = (const gsp_wpr_meta_t *)g->wpr_meta;
    return (m && m->magic == GSP_WPR_META_MAGIC) ? GSP_OK : GSP_ERR_HW;
}
static gsp_err_t mock_booter(void *ctx, gsp_state_t *g) {
    (void)ctx;
    booter_calls++;
    if (order_count < 8) order[order_count++] = 3;
    if (booter_ret) return (gsp_err_t)booter_ret;
    uint8_t *buf = malloc(GSP_MAX_RPC_SIZE);
    if (buf) {
        uint32_t len = 0;
        while (gsp_queue_pop(g, false, buf, GSP_MAX_RPC_SIZE, &len) == GSP_OK) {
            if (r32(buf + 12) == GSP_FN_SET_REGISTRY && registry_payload_ok(buf, len))
                boot_sequence_init = true;
        }
        free(buf);
    }
    push_rpc(g, true, GSP_EVENT_GSP_INIT_DONE, NULL, 0, 0);
    return GSP_OK;
}
static gsp_err_t mock_rm_init(void *ctx, gsp_state_t *g) {
    (void)ctx;
    rm_calls++;
    if (order_count < 8) order[order_count++] = 4;
    if (rm_ret) return (gsp_err_t)rm_ret;
    return (g && g->prepared) ? GSP_OK : GSP_ERR_HW;
}
static gsp_err_t no_event_booter(void *ctx, gsp_state_t *g) { (void)ctx; (void)g; return GSP_OK; }

static gsp_err_t prepare_state(uint16_t device, const char *version, const char *sig_section,
                               bool dry_run, bool half_sec2) {
    gsp_ops_t ops = make_ops();
    gsp_fw_io_t io = make_fwio();
    gsp_fw_search_t srch; make_search(&srch, version, NULL);
    gsp_config_t cfg; memset(&cfg, 0, sizeof cfg);
    cfg.device = device; cfg.bar0_phys = 0xfe000000ull; cfg.dry_run = dry_run;
    cfg.rpc_timeout_polls = 4;
    last_appver = 0;
    add_bundle(device == 0x20B0 ? "ga100" : "ad106", version, sig_section,
               device == 0x20B0 ? 0x6A100u : 0x12345678u, 0x1234, 0x400, 7);
    if (half_sec2) { ops.fwsec_frts = mock_frts; ops.falcon_reset = mock_falcon; }
    else if (!dry_run) {
        ops.fwsec_frts = mock_frts; ops.falcon_reset = mock_falcon;
        ops.sec2_booter_load = mock_booter; ops.rm_init = mock_rm_init;
    }
    return gsp_prepare(&S, &cfg, &ops, &io, &srch);
}

static void test_layout_and_queue(void) {
    reset_mocks(); files_clear();
    boot_sequence_init = false;
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    frts_ret = falcon_ret = booter_ret = rm_ret = 0;
    gsp_err_t e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", false, false);
    check("prepare ad106 OK", e == GSP_OK && S.prepared && !S.booted);
    if (!S.prepared) { failures++; checks++; return; }
    const gsp_layout_t *L = &S.layout;
    check("layout fb/vga", L->fb_size == (8ull << 30) && L->vga_workspace_offset == (8ull << 30) - (1ull << 20) &&
          L->vga_workspace_size == (1ull << 20));
    check("layout frts/boot/elf ordering", L->frts_size == 0x100000 &&
          L->frts_offset == gsp_align_down(L->vga_workspace_offset, 0x20000) - 0x100000 &&
          L->boot_bin_offset == gsp_align_down(L->frts_offset - 0x2000, 0x1000) &&
          L->gsp_fw_offset == gsp_align_down(L->boot_bin_offset - 9000, 0x10000));
    check("layout heap/wpr consistency", L->heap_size > 0 && !(L->heap_offset & 0xfffff) && !(L->heap_size & 0xfffff) &&
          L->gsp_fw_wpr_start == gsp_align_down(L->heap_offset - 256, 0x100000) &&
          L->non_wpr_heap_offset == L->gsp_fw_wpr_start - 0x100000 && L->non_wpr_heap_size == 0x100000 &&
          L->gsp_fw_rsvd_start == L->non_wpr_heap_offset &&
          L->gsp_fw_wpr_end == gsp_align_down(L->vga_workspace_offset, 0x20000) &&
          L->frts_offset + L->frts_size == L->gsp_fw_wpr_end);
    check("layout boot descriptor fields", L->boot_fw_size == 0x2000 && L->boot_app_version == 0x12345678 &&
          L->boot_code_offset == 0x800 && L->boot_data_offset == 0x400 && L->boot_manifest_offset == 0x100);
    check("layout DMA mounts and alignment", dma_alloc_calls == 13 && L->shm_ptes == 129 &&
          L->fw_phys % 4096 == 0 && L->radix3_lvl0_phys % 4096 == 0 && L->boot_fw_phys % 4096 == 0 &&
          L->shm_phys % 4096 == 0 && L->wpr_meta_phys % 4096 == 0);
    const uint64_t *l0 = (const uint64_t *)S.radix3_lvl0, *l1 = (const uint64_t *)S.radix3_lvl1, *l2 = (const uint64_t *)S.radix3_lvl2;
    check("radix3 tables", S.radix3_lvl0 && S.radix3_lvl1 && S.radix3_lvl2 &&
          l0[0] == L->radix3_lvl1_phys && l1[0] == L->radix3_lvl2_phys &&
          L->radix3_lvl2_pages == 3 && L->radix3_lvl2_size == 4096 &&
          l2[0] == L->fw_phys && l2[1] == L->fw_phys + 4096 && l2[2] == L->fw_phys + 8192 &&
          l2[3] == 0);
    check("signature padding", L->sig_size == 512 && S.sig[0] == (0 ^ 0xa5) && S.sig[299] == ((uint8_t)(299 ^ 0xa5)) &&
          S.sig[300] == 0 && S.sig[511] == 0);
    check("fwimage copy", S.fwimage[0] == 5 && S.fwimage[8999] == (uint8_t)(8999 * 13 + 5) && S.fwimage[9000] == 0);
    const gsp_libos_region_t *reg = (const gsp_libos_region_t *)S.libos;
    check("libos regions", reg[0].id8 == gsp_libos_id8("LOGINIT") && reg[0].pa == L->loginit_phys &&
          reg[0].size == 0x10000 && reg[0].kind == 1 && reg[0].loc == 1 &&
          reg[1].id8 == gsp_libos_id8("LOGINTR") && reg[2].id8 == gsp_libos_id8("LOGRM") &&
          reg[3].id8 == gsp_libos_id8("RMARGS") && reg[3].pa == L->rmargs_phys && reg[3].size == 4096);
    const uint64_t *lpt = (const uint64_t *)S.loginit;
    check("libos log PTEs", lpt[0] == 0 && lpt[1] == L->loginit_phys && lpt[2] == L->loginit_phys + 4096 &&
          lpt[16] == L->loginit_phys + 15 * 4096);
    const uint64_t *ptes = (const uint64_t *)S.shm;
    check("shared PTE array", ptes[0] == L->shm_phys && ptes[1] == L->shm_phys + 4096 &&
          ptes[128] == L->shm_phys + 128 * 4096);
    const gsp_queue_hdr_t *cq = (const gsp_queue_hdr_t *)(S.shm + L->cmdq_offset);
    const gsp_queue_hdr_t *mq = (const gsp_queue_hdr_t *)(S.shm + L->msgq_offset);
    check("shared queue headers", cq->version == 0 && cq->size == 0x40000 && cq->msg_size == 4096 &&
          cq->msg_count == 63 && cq->flags == 1 && cq->rx_hdr_off == 32 && cq->entry_off == 4096 &&
          cq->write_ptr == 0 && cq->read_ptr == 0 && mq->msg_count == 63 && mq->write_ptr == 0 && mq->read_ptr == 0);
    const gsp_args_570_t *a570 = (const gsp_args_570_t *)S.rmargs;
    check("570 GSP arguments", a570->shared_mem_phys == L->shm_phys && a570->page_table_entries == 129 &&
          a570->cmd_queue_offset == 0x1000 && a570->stat_queue_offset == 0x41000 &&
          a570->sr_old_level == 0 && a570->sr_flags == 0 && a570->sr_pm_transition == 0 &&
          a570->gpu_instance == 0 && a570->dmem_stack == 1 && a570->profiler_pa == 0 && a570->profiler_size == 0);
    const gsp_wpr_meta_t *m = (const gsp_wpr_meta_t *)S.wpr_meta;
    check("WPR meta identity", m->magic == GSP_WPR_META_MAGIC && m->revision == GSP_WPR_META_REVISION &&
          m->verified == 0 && m->vf_partition_count == 0 && m->flags == 0 && m->pmu_reserved_size == 0);
    check("WPR meta sysmem pointers", m->radix3_elf_addr == L->radix3_lvl0_phys && m->radix3_elf_size == 9000 &&
          m->bootloader_addr == L->boot_fw_phys && m->bootloader_size == 0x2000 &&
          m->bootloader_code_offset == 0x800 && m->bootloader_data_offset == 0x400 &&
          m->bootloader_manifest_offset == 0x100 &&
          m->signature_addr == L->sig_phys && m->signature_size == 512);
    check("WPR meta FB layout", m->reserved_start == L->gsp_fw_rsvd_start &&
          m->non_wpr_heap_offset == L->non_wpr_heap_offset && m->non_wpr_heap_size == 0x100000 &&
          m->wpr_start == L->gsp_fw_wpr_start && m->heap_offset == L->heap_offset &&
          m->heap_size == L->heap_size && m->gsp_fw_offset == L->gsp_fw_offset &&
          m->boot_bin_offset == L->boot_bin_offset && m->frts_offset == L->frts_offset &&
          m->frts_size == L->frts_size && m->wpr_end == L->gsp_fw_wpr_end && m->fb_size == L->fb_size &&
          m->vga_workspace_offset == L->vga_workspace_offset && m->vga_workspace_size == L->vga_workspace_size &&
          m->boot_count == 0);

    /* RPC header and registry builders */
    static uint8_t rpc[GSP_MAX_RPC_SIZE];
    uint8_t pay[5] = { 1, 2, 3, 4, 5 };
    uint32_t rl = gsp_rpc_build(rpc, sizeof rpc, 72, pay, sizeof pay, 9);
    check("RPC build", rl == 37 && r32(rpc + 0) == GSP_RPC_HEADER_VERSION && r32(rpc + 4) == GSP_RPC_SIGNATURE &&
          r32(rpc + 8) == 37 && r32(rpc + 12) == 72 && r32(rpc + 16) == 0xffffffffu &&
          r32(rpc + 24) == 9 && !memcmp(rpc + 32, pay, 5));
    check("RPC build rejects small/oversize", gsp_rpc_build(rpc, 10, 1, pay, 5, 0) == 0 &&
          gsp_rpc_build(rpc, sizeof rpc, 1, pay, GSP_MAX_RPC_SIZE, 0) == 0);
    uint8_t regtbl[256];
    uint32_t reglen = gsp_registry_build(regtbl, sizeof regtbl, 2);
    check("registry build", reglen == 117 && r32(regtbl) == 117 && r32(regtbl + 4) == 3 &&
          r32(regtbl + 8) == 56 && regtbl[8 + 4] == 1 && r32(regtbl + 8 + 8) == 1 && r32(regtbl + 8 + 12) == 4 &&
          !strcmp((char *)regtbl + 56, "RMSecBusResetEnable"));
    check("registry build rejects small cap", gsp_registry_build(regtbl, 20, 2) == 0);

    /* Queue framing, checksum and wrapping in both directions. */
    gsp_state_t *g = &S;
    uint32_t nlen = 0;
    static uint8_t out[8192];
    uint8_t big[6000]; for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 11 + 1);
    uint32_t bl = gsp_rpc_build(rpc, GSP_MAX_RPC_SIZE, 72, big, sizeof big, 3);
    check("big RPC builds", bl == 32 + sizeof big);
    check("cmdq push big", gsp_queue_push(g, false, rpc, bl) == GSP_OK);
    check("cmdq element header", r32((uint8_t *)cq + 4096 + 32) != 0 && r32((uint8_t *)cq + 4096 + 36) == 0 &&
          r32((uint8_t *)cq + 4096 + 40) == 2 && cq->write_ptr == 2);
    /* checksum: XOR of all message qwords with the checksum field zeroed, folded to 32 bits */
    uint64_t xsum = 0;
    for (int pg = 0; pg < 2; pg++) {
        const uint8_t *ep = (const uint8_t *)cq + 4096 + (size_t)pg * 4096;
        for (int i = 0; i < 4096; i += 8) {
            if (pg == 0 && i == 32) continue;
            xsum ^= r64(ep + i);
        }
    }
    uint32_t expect_csum = (uint32_t)(xsum >> 32) ^ (uint32_t)xsum;
    check("cmdq checksum", r32((uint8_t *)cq + 4096 + 32) == expect_csum && expect_csum != 0);
    check("cmdq pop big", gsp_queue_pop(g, false, out, sizeof out, &nlen) == GSP_OK && nlen == bl &&
          !memcmp(out, rpc, bl) && mq->read_ptr == 2);
    check("cmdq empty after pop", gsp_queue_pop(g, false, out, sizeof out, &nlen) == GSP_ERR_AGAIN);
    /* status queue reply */
    uint32_t sl = gsp_rpc_build(rpc, sizeof rpc, 73, pay, sizeof pay, 0);
    w32(rpc + 16, 0);
    check("status push", gsp_queue_push(g, true, rpc, sl) == GSP_OK && mq->write_ptr == 1);
    nlen = 0;
    check("status pop", gsp_queue_pop(g, true, out, sizeof out, &nlen) == GSP_OK && nlen == sl &&
          !memcmp(out, rpc, sl) && cq->read_ptr == 1);
    check("status empty", gsp_queue_pop(g, true, out, sizeof out, &nlen) == GSP_ERR_AGAIN);
    /* Wrap the command ring: 60 one-page messages from wptr=2 -> wptr=62, then one more wraps to 0. */
    int push_ok = 1;
    for (int i = 0; i < 60; i++) {
        uint32_t one = gsp_rpc_build(rpc, sizeof rpc, 70 + (uint32_t)i, NULL, 0, (uint32_t)i);
        if (gsp_queue_push(g, false, rpc, one) != GSP_OK) { push_ok = 0; break; }
    }
    check("ring fill near wrap", push_ok && cq->write_ptr == 62);
    uint32_t one = gsp_rpc_build(rpc, sizeof rpc, 99, NULL, 0, 99);
    check("ring wrap push", gsp_queue_push(g, false, rpc, one) == GSP_OK && cq->write_ptr == 0);
    int pop_ok = 1;
    for (int i = 0; i < 60; i++) {
        if (gsp_queue_pop(g, false, out, sizeof out, &nlen) != GSP_OK || nlen != 32 || r32(out + 12) != (uint32_t)(70 + i))
            pop_ok = 0;
    }
    if (gsp_queue_pop(g, false, out, sizeof out, &nlen) != GSP_OK || r32(out + 12) != 99) pop_ok = 0;
    check("ring wrap pop order", pop_ok && mq->read_ptr == 0);
    uint32_t tiny = gsp_rpc_build(rpc, sizeof rpc, 5, NULL, 0, 0);
    check("queue rejects short RPC", gsp_queue_push(g, false, rpc, tiny - 1) == GSP_ERR_ARG);
    /* Queue full: fill 62 pages, 63rd must return AGAIN. */
    int fill = 1;
    for (int i = 0; i < 62; i++) {
        uint32_t q = gsp_rpc_build(rpc, sizeof rpc, 10, NULL, 0, (uint32_t)i);
        if (gsp_queue_push(g, false, rpc, q) != GSP_OK) { fill = 0; break; }
    }
    uint32_t q = gsp_rpc_build(rpc, sizeof rpc, 10, NULL, 0, 0);
    check("queue full handling", fill && gsp_queue_push(g, false, rpc, q) == GSP_ERR_AGAIN);
    for (int i = 0; i < 62; i++) gsp_queue_pop(g, false, out, sizeof out, &nlen);

    /* RPC transact with a fake GSP replying on the status queue. */
    transact_mode = 0; transact_delay_calls = 0; transact_last_fn = 0; transact_last_len = 0; transact_registry_ok = false;
    S.ops.delay_ms = transact_delay;
    uint32_t retlen = 0; uint8_t rep[16];
    e = gsp_rpc_transact(g, GSP_FN_SET_REGISTRY, regtbl, reglen, rep, sizeof rep, &retlen);
    check("rpc transact reply", e == GSP_OK && retlen == 8 && r32(rep) == 0x11112222u && r32(rep + 4) == 0x33334444u &&
          transact_last_fn == GSP_FN_SET_REGISTRY && transact_registry_ok && nwrites >= 1 &&
          mmio_writes_off[nwrites - 1] == GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_DOORBELL);
    transact_mode = 1; transact_delay_calls = 0; transact_last_fn = 0;
    retlen = 0;
    e = gsp_rpc_transact(g, GSP_FN_SET_REGISTRY, regtbl, reglen, rep, sizeof rep, &retlen);
    check("rpc transact skips event", e == GSP_OK && retlen == 8 && transact_delay_calls == 1);
    transact_mode = 2; transact_delay_calls = 0;
    e = gsp_rpc_transact(g, GSP_FN_SET_REGISTRY, regtbl, reglen, rep, sizeof rep, &retlen);
    check("rpc transact timeout", e == GSP_ERR_TIMEOUT && transact_delay_calls >= 1);
    transact_mode = 3; transact_delay_calls = 0;
    e = gsp_rpc_transact(g, GSP_FN_SET_REGISTRY, regtbl, reglen, rep, sizeof rep, &retlen);
    check("rpc transact error result", e == GSP_ERR_RPC);
    transact_mode = 0;
    /* push_async */
    nwrites = 0;
    check("rpc push async", gsp_rpc_push_async(g, GSP_FN_SET_REGISTRY, regtbl, reglen) == GSP_OK &&
          nwrites == 1 && mmio_writes_off[0] == GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_DOORBELL);
    /* drain the async command */
    gsp_queue_pop(g, false, out, sizeof out, &nlen);

    char diag[768];
    gsp_diagnose(g, diag, sizeof diag);
    check("diagnose prepared", strstr(diag, "ad106") && strstr(diag, "570.144") && strstr(diag, "WPR") &&
          strstr(diag, "FB 8192 MiB") && strstr(diag, "hardware boot still needs"));
    gsp_release(g);
    check("release frees all DMA", dma_alloc_calls == dma_free_calls && dma_alloc_calls == 13 && !S.prepared && S.ndma == 0);

    /* 535 layout gets the older rmargs structure (no dmem stack field). */
    reset_mocks(); files_clear();
    e = prepare_state(0x2805, "535.113.01", ".fwsignature_ad10x", true, false);
    const gsp_args_535_t *a535 = (const gsp_args_535_t *)S.rmargs;
    check("535 prepare + rmargs", e == GSP_OK && S.fw.version_id == 1 && a535->shared_mem_phys == S.layout.shm_phys &&
          a535->page_table_entries == 129 && a535->cmd_queue_offset == 0x1000 &&
          a535->stat_queue_offset == 0x41000 && a535->lockless_cmd_queue_offset == 0 &&
          a535->profiler_pa == 0 && a535->profiler_size == 0);
    gsp_release(&S);
}

static void test_boot_and_variants(void) {
    reset_mocks(); files_clear();
    static uint8_t elf[32768], bl[16384], b1[16384], b2[16384], fw[9000], sig[300];
    for (size_t i = 0; i < sizeof fw; i++) fw[i] = (uint8_t)i;
    for (size_t i = 0; i < sizeof sig; i++) sig[i] = (uint8_t)i;
    size_t el = build_elf(elf, sizeof elf, fw, sizeof fw, sig, sizeof sig, ".fwsignature_ga100");
    size_t l1 = build_bootloader(bl, sizeof bl, 0xABCDEF01);
    size_t l2 = build_hs(b1, sizeof b1, 0x10, 0x20, 0x30, 1);
    size_t l3 = build_hs(b2, sizeof b2, 0x10, 0x20, 0x30, 2);
    char p[192];
    snprintf(p, sizeof p, "fw\\nvidia\\ga100\\gsp\\gsp-570.144.bin"); file_add(p, elf, el);
    snprintf(p, sizeof p, "fw\\nvidia\\ga100\\gsp\\bootloader-570.144.bin"); file_add(p, bl, l1);
    snprintf(p, sizeof p, "fw\\nvidia\\ga100\\gsp\\booter_load-570.144.bin"); file_add(p, b1, l2);
    snprintf(p, sizeof p, "fw\\nvidia\\ga100\\gsp\\booter_unload-570.144.bin"); file_add(p, b2, l3);

    gsp_ops_t ops = make_ops();
    gsp_fw_io_t io = make_fwio();
    gsp_fw_search_t srch; make_search(&srch, "570.144", NULL);
    gsp_config_t cfg; memset(&cfg, 0, sizeof cfg);
    cfg.device = 0x20B0; cfg.fb_size = 8ull << 30; cfg.dry_run = false; cfg.rpc_timeout_polls = 4;
    cfg.wpr_os_carveout_size = 0; cfg.wpr_base_size = 8u << 20;
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    frts_ret = falcon_ret = booter_ret = rm_ret = 0; order_count = 0; boot_sequence_init = false;
    gsp_err_t e = gsp_prepare(&S, &cfg, &ops, &io, &srch);
    check("GA100 prepare no FRTS", e == GSP_OK && S.layout.frts_size == 0 &&
          S.layout.frts_offset == gsp_align_down(S.layout.vga_workspace_offset, 0x20000));
    /* No hooks: must fail before any MMIO write or queue push. */
    e = gsp_boot(&S);
    check("GA100 boot needs Falcon hook", e == GSP_ERR_UNSUPPORTED_STAGE && strstr(S.last_error, "Falcon") &&
          nwrites == 0 && !S.booted);
    S.ops.falcon_reset = mock_falcon;
    e = gsp_boot(&S);
    check("GA100 boot needs SEC2 hook", e == GSP_ERR_UNSUPPORTED_STAGE && strstr(S.last_error, "SEC2") &&
          nwrites == 0 && falcon_calls == 0 && !S.booted);
    /* Add both hooks: GA100 skips FWsec-FRTS and proceeds through the booter. */
    S.ops.fwsec_frts = mock_frts;
    S.ops.sec2_booter_load = mock_booter;
    nwrites = 0;
    e = gsp_boot(&S);
    check("GA100 boot fake path", e == GSP_OK && S.booted && !strcmp(gsp_state_stage(&S), "init_done") &&
          frts_calls == 0 && falcon_calls == 1 && booter_calls == 1 && boot_sequence_init &&
          order_count == 2 && order[0] == 2 && order[1] == 3 &&
          nwrites >= 2 && mmio_writes_off[0] == GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_DOORBELL &&
          mmio_writes_off[1] == GSP_FALCON_BAR0_OFF + GSP_FALCON_REG_APP_VER &&
          mmio_writes_val[1] == 0xABCDEF01);
    gsp_release(&S);

    /* AD106 requires FRTS, Falcon and SEC2 hooks before the booter. */
    reset_mocks(); files_clear();
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    order_count = 0; frts_ret = falcon_ret = booter_ret = rm_ret = 0; boot_sequence_init = false;
    e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", false, false);
    check("ad106 prepare with hooks OK", e == GSP_OK);
    /* Remove hooks one by one to verify no writes on refusal. */
    S.ops.fwsec_frts = NULL;
    nwrites = 0;
    e = gsp_boot(&S);
    check("AD106 boot needs FRTS hook", e == GSP_ERR_UNSUPPORTED_STAGE && strstr(S.last_error, "FWsec") &&
          nwrites == 0 && frts_calls == 0 && falcon_calls == 0 && booter_calls == 0);
    S.ops.fwsec_frts = mock_frts; S.ops.falcon_reset = NULL;
    e = gsp_boot(&S);
    check("AD106 boot needs Falcon hook", e == GSP_ERR_UNSUPPORTED_STAGE && strstr(S.last_error, "Falcon") &&
          nwrites == 0 && frts_calls == 0 && falcon_calls == 0 && booter_calls == 0);
    S.ops.falcon_reset = mock_falcon; S.ops.sec2_booter_load = NULL;
    e = gsp_boot(&S);
    check("AD106 boot needs SEC2 hook", e == GSP_ERR_UNSUPPORTED_STAGE && strstr(S.last_error, "SEC2") &&
          nwrites == 0 && frts_calls == 0 && falcon_calls == 0 && booter_calls == 0);
    S.ops.sec2_booter_load = mock_booter;
    nwrites = 0;
    e = gsp_boot(&S);
    check("AD106 full fake boot order", e == GSP_OK && S.booted &&
          frts_calls == 1 && falcon_calls == 1 && booter_calls == 1 && rm_calls == 1 &&
          S.frts_called == 1 && S.falcon_called == 1 && S.booter_called == 1 && S.rm_init_called == 1 &&
          order_count == 4 && order[0] == 1 && order[1] == 2 && order[2] == 3 && order[3] == 4 &&
          frts_seen_size == 0x100000 && boot_sequence_init && nwrites == 2 && mmio_writes_val[1] == 0x12345678);
    gsp_release(&S);

    /* Dry-run refuses boot. */
    reset_mocks(); files_clear();
    e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", true, false);
    check("dry run refuses boot", e == GSP_OK && gsp_boot(&S) == GSP_ERR_DRY_RUN && nwrites == 0);
    gsp_release(&S);

    /* Hook failures propagate. */
    reset_mocks(); files_clear();
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    frts_ret = GSP_ERR_HW; falcon_ret = booter_ret = rm_ret = 0;
    e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", false, false);
    e = gsp_boot(&S);
    check("FRTS failure propagates", e == GSP_ERR_HW && frts_calls == 1 && falcon_calls == 0 &&
          booter_calls == 0 && rm_calls == 0 && !S.booted);
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    frts_ret = 0; falcon_ret = GSP_ERR_HW;
    e = gsp_boot(&S);
    check("Falcon reset failure propagates", e == GSP_ERR_HW && frts_calls == 1 && falcon_calls == 1 &&
          booter_calls == 0 && rm_calls == 0 && !S.booted);
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    falcon_ret = 0; booter_ret = GSP_ERR_IO;
    e = gsp_boot(&S);
    check("booter failure propagates", e == GSP_ERR_IO && frts_calls == 1 && falcon_calls == 1 &&
          booter_calls == 1 && rm_calls == 0 && !S.booted);
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    booter_ret = 0; rm_ret = GSP_ERR_RPC;
    e = gsp_boot(&S);
    check("GSP-RM init failure propagates", e == GSP_ERR_RPC && rm_calls == 1 &&
          strstr(S.last_error, "GSP-RM") && !S.booted);
    gsp_release(&S);

    /* Init-done timeout. */
    reset_mocks(); files_clear();
    frts_calls = falcon_calls = booter_calls = rm_calls = 0;
    frts_ret = falcon_ret = booter_ret = rm_ret = 0;
    e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", false, false);
    S.ops.sec2_booter_load = no_event_booter;
    S.cfg.rpc_timeout_polls = 3;
    e = gsp_boot(&S);
    check("init-done timeout", e == GSP_ERR_TIMEOUT && strstr(S.last_error, "GSP_INIT_DONE") &&
          rm_calls == 0 && !S.booted);
    gsp_release(&S);

    /* Variants: vga workspace register, 535/GA100 and errors. */
    reset_mocks(); files_clear();
    reg_vga = 0x01FFF808u;    /* workspace at fb_size - 0x80000, inside the reserved top 1 MiB */
    e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", true, false);
    check("vga workspace from register", e == GSP_OK &&
          S.layout.vga_workspace_offset == ((uint64_t)(reg_vga & 0xffffff00u) << 8));
    gsp_release(&S);

    reset_mocks(); files_clear();
    reg_vga = 0x00000008u; /* address below FB base -> fallback to fb_size - 0x20000 */
    e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", true, false);
    check("vga workspace low address fallback", e == GSP_OK &&
          S.layout.vga_workspace_offset == (8ull << 30) - 0x20000);
    gsp_release(&S);

    /* FB size register decode (GA10x and GP10x formulas). */
    reset_mocks(); files_clear();
    gsp_state_t tmp; memset(&tmp, 0, sizeof tmp);
    tmp.chip = *gsp_chip_for_device(0x2805); tmp.ops = make_ops();
    reg_fb_ga10x = 4096; uint64_t fbs = 0;
    check("fb size GA10X register", gsp_fb_size_read(&tmp, &fbs) == GSP_OK && fbs == 4ull << 30);
    reset_mocks();
    tmp.chip = *gsp_chip_for_device(0x1E82); tmp.ops = make_ops();
    reg_fb_gp10x = (16u << 4) | 10u; /* lmag=16, lsca=10 -> 16 GiB */
    check("fb size GP10X register", gsp_fb_size_read(&tmp, &fbs) == GSP_OK && fbs == 16ull << 30);
    reg_fb_gp10x |= 0x40000000u; /* 15/16 of the size */
    check("fb size GP10X row remap", gsp_fb_size_read(&tmp, &fbs) == GSP_OK && fbs == (16ull << 30) / 16 * 15);

    /* Tiny FB, newer GPU, unknown GPU and missing firmware. */
    reset_mocks(); files_clear();
    ops = make_ops(); io = make_fwio(); make_search(&srch, "570.144", NULL);
    memset(&cfg, 0, sizeof cfg); cfg.device = 0x2805; cfg.fb_size = 0x100000; cfg.dry_run = true;
    add_bundle("ad106", "570.144", ".fwsignature_ad10x", 1, 1, 2, 3);
    e = gsp_prepare(&tmp, &cfg, &ops, &io, &srch);
    check("tiny FB rejected", e == GSP_ERR_ARG && !tmp.prepared);
    gsp_release(&tmp);
    cfg.fb_size = 8ull << 30;
    cfg.device = 0x2B85;
    e = gsp_prepare(&tmp, &cfg, &ops, &io, &srch);
    check("newer GPU rejected by GSP core", e == GSP_ERR_UNSUPPORTED_STAGE && !tmp.prepared);
    gsp_release(&tmp);
    cfg.device = 0x1180;
    e = gsp_prepare(&tmp, &cfg, &ops, &io, &srch);
    check("unknown/pre-GSP rejected", e == GSP_ERR_UNSUPPORTED_GPU);
    gsp_release(&tmp);
    files_clear();
    cfg.device = 0x2805;
    e = gsp_prepare(&tmp, &cfg, &ops, &io, &srch);
    check("missing firmware reported", e == GSP_ERR_NO_FW && strstr(tmp.last_error, "not found"));
    gsp_release(&tmp);
}

static void test_preflight(void) {
    reset_mocks(); files_clear();
    gsp_err_t e = prepare_state(0x2805, "570.144", ".fwsignature_ad10x", false, false);
    check("preflight prepare ad106", e == GSP_OK && S.prepared);
    gsp_hw_preflight_t pf;
    char rep[640];
    nwrites = 0;
    e = gsp_hw_preflight(&S, &pf, rep, sizeof rep);
    check("preflight reads Ada board registers read-only",
          e == GSP_OK && pf.device == 0x2805 && !strcmp(pf.chip, "ad106") &&
          !strcmp(pf.family, "ga10x") && pf.boot0 == reg_boot0 && pf.boot1 == reg_boot1 &&
          pf.boot_live && pf.falcon_app_ver == reg_falcon_app &&
          pf.falcon_doorbell == reg_falcon_doorbell && nwrites == 0);
    check("preflight reports prepared firmware and layout",
          pf.firmware_loaded && pf.layout_valid && pf.need_frts && pf.frts_in_range &&
          pf.wpr_in_range && pf.fb_size_valid && pf.fb_size == (8ull << 30) &&
          pf.vga_workspace_valid && pf.vga_workspace == (8ull << 30) - (1ull << 20));
    check("preflight reports supplied hooks ready",
          pf.fwsec_frts_ready && pf.falcon_reset_ready && pf.sec2_booter_ready &&
          pf.rm_init_ready && strstr(gsp_hw_next_stage(&pf), "none") != NULL &&
          strstr(rep, "GSP-HW preflight") != NULL && strstr(rep, "next missing=none") != NULL);

    S.ops.falcon_reset = NULL;
    S.ops.rm_init = NULL;
    nlogs = 0; nwrites = 0;
    gsp_hw_log_preflight(&S);
    e = gsp_hw_preflight(&S, &pf, rep, sizeof rep);
    check("preflight reports missing Falcon/RM hooks",
          e == GSP_OK && !pf.falcon_reset_ready && !pf.rm_init_ready &&
          !strcmp(gsp_hw_next_stage(&pf), "GSP Falcon reset/select") &&
          nwrites == 0 && logs_contain("gsp-hw: preflight") &&
          logs_contain("FalconReset=0") && logs_contain("RMInit=0") &&
          logs_contain("read-only preflight"));
    gsp_release(&S);

    /* No firmware yet: board info still read-only, next stage is the bundle. */
    reset_mocks(); files_clear();
    gsp_state_t U; memset(&U, 0, sizeof U);
    U.chip = *gsp_chip_for_device(0x2805); U.have_chip = true; U.ops = make_ops();
    nwrites = 0;
    e = gsp_hw_preflight(&U, &pf, rep, sizeof rep);
    check("preflight without firmware reports bundle missing",
          e == GSP_OK && !pf.firmware_loaded && !pf.layout_valid && pf.boot_live &&
          !strcmp(gsp_hw_next_stage(&pf), "firmware bundle/layout") &&
          strstr(rep, "firmware=0") != NULL && nwrites == 0);

    /* Dead all-ones BOOT words are reported, not treated as live. */
    reg_boot0 = reg_boot1 = 0xFFFFFFFFu;
    e = gsp_hw_preflight(&U, &pf, rep, sizeof rep);
    check("preflight detects dead BOOT0/BOOT1", e == GSP_OK && !pf.boot_live);
    files_clear();
}

int main(void) {
    test_chip_and_errors();
    test_parsers();
    test_fw_loader();
    test_layout_and_queue();
    test_boot_and_variants();
    test_preflight();
    files_clear();
    reset_mocks();
    printf("gsptest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
