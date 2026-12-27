/* NVIDIA GSP (GPU System Processor) firmware loading and boot preparation.
 *
 * This is the driver side of the signed NVIDIA GSP firmware protocol used by
 * Turing, Ampere and Ada Nouveau-style support. It parses the firmware files
 * (gsp-<ver>.bin, bootloader-<ver>.bin, booter_load-<ver>.bin,
 * booter_unload-<ver>.bin), builds the WPR/radix3/LIBOS/shared-queue layout
 * the GSP booter expects, and speaks the vGPU RPC message-queue framing.
 *
 * The firmware images themselves remain NVIDIA-signed proprietary blobs; the
 * OS does not include or replace them. A firmware bundle has to be supplied
 * by the user (see docs/GSP.md and tools/gsp-firmware.py).
 *
 * Hardware boot stages that need VBIOS/FWSEC/SEC2 (FWsec-FRTS and the SEC2
 * booter) are represented as optional operations on the backend. This core
 * is host-testable with mocked DMA/MMIO and a synthetic firmware bundle. */
#ifndef GSP_H
#define GSP_H
#include "kernel.h"

#define GSP_PAGE_SIZE            4096u
#define GSP_QUEUE_SIZE           0x40000u   /* 256 KiB per queue */
#define GSP_QUEUE_MSG_SIZE       0x1000u    /* one 4 KiB page per ring element */
#define GSP_QUEUE_MSG_COUNT      63u        /* (size - header page) / msg size */
#define GSP_SHARED_PTES          ((GSP_QUEUE_SIZE * 2u) / GSP_PAGE_SIZE + 1u)
#define GSP_MAX_MSG_PAGES        16u
#define GSP_MSG_ELEM_HDR_SIZE    48u
#define GSP_RPC_HDR_SIZE         32u
#define GSP_MAX_RPC_SIZE         (GSP_MAX_MSG_PAGES * GSP_PAGE_SIZE - GSP_MSG_ELEM_HDR_SIZE)

/* BAR0 registers used by the GSP path. */
#define GSP_FALCON_BAR0_OFF      0x110000u
#define GSP_FALCON_REG_APP_VER   0x080u
#define GSP_FALCON_REG_DOORBELL  0xc00u
#define GSP_FB_REG_GA10X_SIZE    0x1183a4u  /* value << 20 */
#define GSP_FB_REG_GP10X_SIZE    0x100ce0u  /* lmag/lsca encoding */
#define GSP_VGA_WORKSPACE_REG    0x625f04u

/* vGPU RPC constants (nvrm rpcfn.h / msgfn.h). */
#define GSP_RPC_HEADER_VERSION   0x03000000u
#define GSP_RPC_SIGNATURE        0x43505256u  /* 'C' 'P' 'R' 'V' */
#define GSP_FN_CONTINUATION      71u
#define GSP_FN_GSP_SET_SYSTEM_INFO 72u
#define GSP_FN_SET_REGISTRY      73u
#define GSP_EVENT_GSP_INIT_DONE  0x1001u

#define GSP_WPR_META_SIZE        256u
#define GSP_WPR_META_MAGIC       0xdc3aae21371a60b3ull
#define GSP_WPR_META_REVISION    1ull

typedef enum {
    GSP_OK = 0,
    GSP_ERR_ARG = -1,
    GSP_ERR_NO_DEVICE = -2,
    GSP_ERR_UNSUPPORTED_GPU = -3,
    GSP_ERR_NO_FW = -4,
    GSP_ERR_FW_INVALID = -5,
    GSP_ERR_FW_TOO_BIG = -6,
    GSP_ERR_IO = -7,
    GSP_ERR_NOMEM = -8,
    GSP_ERR_AGAIN = -9,
    GSP_ERR_TIMEOUT = -10,
    GSP_ERR_RPC = -11,
    GSP_ERR_UNSUPPORTED_STAGE = -12,
    GSP_ERR_DRY_RUN = -13,
    GSP_ERR_HW = -14,
} gsp_err_t;

const char *gsp_err_name(gsp_err_t err);

static inline uint64_t gsp_align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static inline uint64_t gsp_align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }

/* ---------------- GPU / firmware family tables ---------------- */

typedef enum {
    GSP_FAMILY_TU102,     /* TU102/TU104/TU106: tu102 booter layout */
    GSP_FAMILY_TU116,     /* TU116/TU117: tu102 booter layout, tu11x signature */
    GSP_FAMILY_GA100,     /* GA100: WPR2 handled by the booter, no FRTS */
    GSP_FAMILY_GA10X,     /* GA102/103/104/106/107 and AD102/103/104/106/107 */
    GSP_FAMILY_NEWER,     /* Hopper/Blackwell: FSP/FMC flow, not implemented here */
} gsp_family_t;

typedef struct {
    uint16_t device;
    const char *chip;          /* firmware directory, e.g. "ad106" */
    const char *fallback_chip; /* parent chip directory, e.g. "ad102", or NULL */
    const char *sig_section;   /* ELF section holding the FW signature */
    gsp_family_t family;
} gsp_chip_t;

const gsp_chip_t *gsp_chip_for_device(uint16_t device);
const char *gsp_family_name(gsp_family_t family);

/* ---------------- firmware containers ---------------- */

typedef struct {
    uint32_t bin_magic;
    uint32_t bin_ver;
    uint32_t bin_size;
    uint32_t header_offset;
    uint32_t data_offset;
    uint32_t data_size;
} gsp_bin_hdr_t;

typedef struct {
    uint32_t sig_prod_offset, sig_prod_size;
    uint32_t patch_loc, patch_sig;
    uint32_t meta_data_offset, meta_data_size;
    uint32_t num_sig;                 /* file offset of the signature-count u32 */
    uint32_t header_offset, header_size;
} gsp_hs_header_t;

typedef struct {
    uint32_t os_code_offset, os_code_size;
    uint32_t os_data_offset, os_data_size;
    uint32_t num_apps;
    uint32_t app_offset, app_size;     /* app[0] */
} gsp_hs_load_header_t;

typedef struct {
    gsp_bin_hdr_t bin;
    gsp_hs_header_t hs;
    gsp_hs_load_header_t load;
    uint32_t meta[3];                 /* fuse version, engine id, ucode id */
    uint32_t patch_loc_value;
    uint32_t patch_sig_value;
    uint32_t num_sig_value;
    uint32_t dmem_sign;               /* patch_loc_value - os_data_offset */
    const uint8_t *data;              /* bin.data_offset in the file */
    uint32_t data_size;               /* bin.data_size */
    uint32_t file_data_offset;
} gsp_hs_desc_t;

typedef struct {
    gsp_bin_hdr_t bin;
    uint32_t desc_version;
    uint32_t bootloader_offset, bootloader_size;
    uint32_t app_version;
    uint32_t manifest_offset, manifest_size;
    uint32_t monitor_data_offset, monitor_data_size;
    uint32_t monitor_code_offset, monitor_code_size;
    uint32_t swbrom_code_offset, swbrom_code_size;
    uint32_t swbrom_data_offset, swbrom_data_size;
    const uint8_t *data;              /* bin.data_offset in the file */
    uint32_t data_size;
} gsp_bootloader_t;

typedef struct {
    uint16_t device;
    const gsp_chip_t *chip;
    uint32_t version_id;              /* 1 = 535.113.01, 2 = 570.144 */
    char version[16];
    char chip_used[16];
    char prefix[128];                 /* directory prefix of the loaded files */
    uint8_t *gsp_file; size_t gsp_file_size;
    uint8_t *bootloader_file; size_t bootloader_file_size;
    uint8_t *booter_load_file; size_t booter_load_file_size;
    uint8_t *booter_unload_file; size_t booter_unload_file_size;
    const uint8_t *fwimage; size_t fwimage_size;
    const uint8_t *sig; size_t sig_size;
    gsp_bootloader_t bootloader;
    gsp_hs_desc_t booter_load;
    gsp_hs_desc_t booter_unload;
    char missing[192];                /* last path that could not be loaded */
} gsp_fw_bundle_t;

/* File I/O used by the firmware loader (VFS in the kernel, a map in tests). */
typedef struct {
    void *ctx;
    bool (*read)(void *ctx, const char *path, uint8_t **data, size_t *size);
    void (*free)(void *ctx, uint8_t *data);
    void (*log)(void *ctx, const char *fmt, ...);
} gsp_fw_io_t;

#define GSP_MAX_SEARCH_ROOTS 6
#define GSP_MAX_VERSIONS     4

typedef struct {
    const char *roots[GSP_MAX_SEARCH_ROOTS];
    int root_count;
    const char *versions[GSP_MAX_VERSIONS];
    int version_count;
    const char *force_chip;           /* optional: only try this chip directory */
} gsp_fw_search_t;

/* Default candidate versions (newest first) used by the kernel glue. */
void gsp_fw_default_versions(gsp_fw_search_t *search);

bool gsp_fw_elf_section(const uint8_t *data, size_t size, const char *name,
                        const uint8_t **out, size_t *out_size);
bool gsp_fw_parse_bin(const uint8_t *data, size_t size, gsp_bin_hdr_t *out);
bool gsp_fw_parse_bootloader(const uint8_t *data, size_t size, gsp_bootloader_t *out);
bool gsp_fw_parse_hs(const uint8_t *data, size_t size, gsp_hs_desc_t *out);
gsp_err_t gsp_fw_load(const gsp_fw_io_t *io, const gsp_fw_search_t *search,
                      uint16_t device, gsp_fw_bundle_t *out);
void gsp_fw_free(const gsp_fw_io_t *io, gsp_fw_bundle_t *out);

/* ---------------- wire structures (NVIDIA ABI) ---------------- */

typedef struct {
    uint32_t header_version;
    uint32_t signature;
    uint32_t length;
    uint32_t function;
    uint32_t rpc_result;
    uint32_t rpc_result_private;
    uint32_t sequence;
    uint32_t spare;
} gsp_rpc_hdr_t;
_Static_assert(sizeof(gsp_rpc_hdr_t) == 32, "gsp_rpc_hdr_t size");

typedef struct {
    uint8_t auth_tag[16];
    uint8_t aad[16];
    uint32_t checksum;
    uint32_t sequence;
    uint32_t elem_count;
    uint32_t pad;
} gsp_msg_elem_hdr_t;
_Static_assert(sizeof(gsp_msg_elem_hdr_t) == 48, "gsp_msg_elem_hdr_t size");

/* Queue header page: msgqTxHeader (32 bytes) followed by msgqRxHeader. */
typedef struct {
    uint32_t version;
    uint32_t size;
    uint32_t msg_size;
    uint32_t msg_count;
    uint32_t write_ptr;
    uint32_t flags;
    uint32_t rx_hdr_off;
    uint32_t entry_off;
    uint32_t read_ptr;
} gsp_queue_hdr_t;
_Static_assert(__builtin_offsetof(gsp_queue_hdr_t, read_ptr) == 32, "queue read_ptr offset");

typedef struct {
    uint32_t name_offset;
    uint8_t type;
    uint8_t pad[3];
    uint32_t data;
    uint32_t length;
} gsp_registry_entry_t;
_Static_assert(sizeof(gsp_registry_entry_t) == 16, "registry entry size");

typedef struct {
    uint32_t size;
    uint32_t num_entries;
    gsp_registry_entry_t entries[];
} gsp_registry_table_t;
_Static_assert(sizeof(gsp_registry_table_t) == 8, "registry table header size");

typedef struct {
    uint64_t id8;
    uint64_t pa;
    uint64_t size;
    uint8_t kind;
    uint8_t loc;
    uint8_t pad[6];                   /* explicit: keep 32 bytes on 32-bit builds too */
} gsp_libos_region_t;
_Static_assert(sizeof(gsp_libos_region_t) == 32, "libos region size");

/* 535.113.01 GSP_ARGUMENTS_CACHED (rmargs). */
typedef struct {
    uint64_t shared_mem_phys;
    uint32_t page_table_entries;
    uint32_t pad;
    uint64_t cmd_queue_offset;
    uint64_t stat_queue_offset;
    uint64_t lockless_cmd_queue_offset;
    uint64_t lockless_stat_queue_offset;
    uint32_t sr_old_level;
    uint32_t sr_flags;
    uint8_t sr_pm_transition;
    uint32_t gpu_instance;
    uint64_t profiler_pa;
    uint64_t profiler_size;
} gsp_args_535_t;
_Static_assert(sizeof(gsp_args_535_t) == 80, "gsp_args_535 size");

/* 570.144 GSP_ARGUMENTS_CACHED (rmargs). */
typedef struct {
    uint64_t shared_mem_phys;
    uint32_t page_table_entries;
    uint32_t pad;
    uint64_t cmd_queue_offset;
    uint64_t stat_queue_offset;
    uint32_t sr_old_level;
    uint32_t sr_flags;
    uint8_t sr_pm_transition;
    uint32_t gpu_instance;
    uint8_t dmem_stack;
    uint8_t profiler_pad[7];         /* explicit 8-byte alignment on 32-bit builds */
    uint64_t profiler_pa;
    uint64_t profiler_size;
} gsp_args_570_t;
_Static_assert(sizeof(gsp_args_570_t) == 72, "gsp_args_570 size");

/* GspFwWprMeta: 256 bytes, common prefix through the union. */
typedef struct {
    uint64_t magic;
    uint64_t revision;
    uint64_t radix3_elf_addr;
    uint64_t radix3_elf_size;
    uint64_t bootloader_addr;
    uint64_t bootloader_size;
    uint64_t bootloader_code_offset;
    uint64_t bootloader_data_offset;
    uint64_t bootloader_manifest_offset;
    uint64_t signature_addr;
    uint64_t signature_size;
    uint64_t reserved_start;
    uint64_t non_wpr_heap_offset;
    uint64_t non_wpr_heap_size;
    uint64_t wpr_start;
    uint64_t heap_offset;
    uint64_t heap_size;
    uint64_t gsp_fw_offset;
    uint64_t boot_bin_offset;
    uint64_t frts_offset;
    uint64_t frts_size;
    uint64_t wpr_end;
    uint64_t fb_size;
    uint64_t vga_workspace_offset;
    uint64_t vga_workspace_size;
    uint64_t boot_count;
    uint64_t partition_rpc_addr;
    uint16_t partition_rpc_req_off;
    uint16_t partition_rpc_rep_off;
    uint32_t elf_code_offset;
    uint32_t elf_data_offset;
    uint32_t elf_code_size;
    uint32_t elf_data_size;
    uint32_t ls_ucode_version;
    uint8_t vf_partition_count;
    uint8_t flags;
    uint8_t pad_tail[2];
    uint32_t pmu_reserved_size;
    uint64_t verified;
} gsp_wpr_meta_t;
_Static_assert(sizeof(gsp_wpr_meta_t) == GSP_WPR_META_SIZE, "gsp_wpr_meta size");

/* ---------------- backend operations / state ---------------- */

typedef struct gsp_state gsp_state_t;

typedef struct {
    void *ctx;
    uint32_t (*mmio_read)(void *ctx, uint32_t off);
    void (*mmio_write)(void *ctx, uint32_t off, uint32_t val);
    bool (*dma_alloc)(void *ctx, size_t size, size_t align, void **virt, uint64_t *phys);
    void (*dma_free)(void *ctx, void *virt, size_t size, uint64_t phys);
    bool (*fw_read)(void *ctx, const char *path, uint8_t **data, size_t *size);
    void (*fw_free)(void *ctx, uint8_t *data);
    void (*log)(void *ctx, const char *fmt, ...);
    void (*delay_ms)(void *ctx, uint32_t ms);
    /* Optional hardware stages. The real backend leaves these NULL until
     * VBIOS/FWSEC, GSP Falcon reset/select and the SEC2 booter are implemented.
     * rm_init is optional and runs after GSP_INIT_DONE when supplied. */
    gsp_err_t (*fwsec_frts)(void *ctx, gsp_state_t *g);
    gsp_err_t (*falcon_reset)(void *ctx, gsp_state_t *g);
    gsp_err_t (*sec2_booter_load)(void *ctx, gsp_state_t *g);
    gsp_err_t (*rm_init)(void *ctx, gsp_state_t *g);
} gsp_ops_t;

typedef struct {
    uint16_t device;
    uint64_t bar0_phys;
    uint8_t pci_bus, pci_dev, pci_func;
    uint64_t fb_size;                  /* 0: read from the GPU register */
    uint32_t wpr_os_carveout_size;
    uint32_t wpr_base_size;
    uint32_t wpr_heap_size_min;
    uint64_t boot_count;
    bool dry_run;                      /* no MMIO writes */
    uint32_t rpc_timeout_polls;        /* default 1000 */
} gsp_config_t;

typedef struct {
    uint64_t fw_phys;
    uint64_t sig_phys;
    uint32_t sig_size;
    uint64_t radix3_lvl0_phys, radix3_lvl1_phys, radix3_lvl2_phys;
    uint32_t radix3_lvl2_pages;
    uint32_t radix3_lvl2_size;
    uint64_t boot_fw_phys;
    uint32_t boot_fw_size;
    uint32_t boot_code_offset, boot_data_offset, boot_manifest_offset, boot_app_version;
    uint64_t libos_phys;
    uint64_t loginit_phys, logintr_phys, logrm_phys;
    uint64_t shm_phys;
    uint32_t shm_size;
    uint32_t shm_ptes;
    uint32_t cmdq_offset, msgq_offset;
    uint64_t rmargs_phys;
    uint32_t rmargs_size;
    uint64_t wpr_meta_phys;
    uint64_t fb_size;
    uint64_t gsp_fw_rsvd_start;
    uint64_t non_wpr_heap_offset, non_wpr_heap_size;
    uint64_t gsp_fw_wpr_start;
    uint64_t heap_offset, heap_size;
    uint64_t gsp_fw_offset;
    uint64_t boot_bin_offset;
    uint64_t frts_offset, frts_size;
    uint64_t gsp_fw_wpr_end;
    uint64_t vga_workspace_offset, vga_workspace_size;
} gsp_layout_t;

#define GSP_MAX_DMA_BUFS 24

typedef struct {
    void *virt;
    uint64_t phys;
    size_t size;
} gsp_dma_buf_t;

struct gsp_state {
    gsp_config_t cfg;
    gsp_ops_t ops;
    gsp_fw_io_t fwio;
    gsp_fw_bundle_t fw;
    gsp_chip_t chip;
    bool have_chip;
    bool prepared;
    bool booted;
    gsp_layout_t layout;
    /* virtual addresses of the DMA buffers; phys in layout and dma[] */
    uint8_t *fwimage;
    uint8_t *sig;
    uint8_t *radix3_lvl0;
    uint8_t *radix3_lvl1;
    uint8_t *radix3_lvl2;
    uint8_t *boot_fw;
    uint8_t *libos;
    uint8_t *loginit;
    uint8_t *logintr;
    uint8_t *logrm;
    uint8_t *shm;
    uint8_t *rmargs;
    uint8_t *wpr_meta;
    gsp_dma_buf_t dma[GSP_MAX_DMA_BUFS];
    int ndma;
    uint32_t cmdq_seq;
    uint32_t msgq_seq;
    uint32_t rpc_seq;
    char stage[40];
    char last_error[192];
    int frts_called;
    int falcon_called;
    int booter_called;
    int rm_init_called;
};

gsp_err_t gsp_prepare(gsp_state_t *g, const gsp_config_t *cfg, const gsp_ops_t *ops,
                      const gsp_fw_io_t *fwio, const gsp_fw_search_t *search);
gsp_err_t gsp_boot(gsp_state_t *g);
void gsp_release(gsp_state_t *g);
void gsp_diagnose(const gsp_state_t *g, char *out, size_t cap);
const char *gsp_state_stage(const gsp_state_t *g);

/* RPC / message queue helpers. `status_queue` false is the command queue
 * (host to GSP), true is the status/event queue (GSP to host). */
uint32_t gsp_rpc_build(uint8_t *buf, size_t cap, uint32_t fn, const void *payload,
                       uint32_t payload_size, uint32_t seq);
gsp_err_t gsp_queue_push(gsp_state_t *g, bool status_queue, const uint8_t *rpc, uint32_t rpc_len);
gsp_err_t gsp_queue_pop(gsp_state_t *g, bool status_queue, uint8_t *out, uint32_t cap, uint32_t *out_len);
gsp_err_t gsp_rpc_push_async(gsp_state_t *g, uint32_t fn, const void *payload, uint32_t payload_size);
gsp_err_t gsp_rpc_transact(gsp_state_t *g, uint32_t fn, const void *payload, uint32_t payload_size,
                           void *reply, uint32_t reply_cap, uint32_t *reply_len);
uint32_t gsp_registry_build(uint8_t *buf, size_t cap, int version_id);
uint64_t gsp_libos_id8(const char *name);
gsp_err_t gsp_fb_size_read(gsp_state_t *g, uint64_t *out);
gsp_err_t gsp_vga_workspace_addr(gsp_state_t *g, uint64_t fb_size, uint64_t *out);
#endif
