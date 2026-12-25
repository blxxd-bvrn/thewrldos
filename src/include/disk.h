#ifndef DISK_H
#define DISK_H
#include "kernel.h"
#include "fs.h"

/* ---- block devices ----
 * Every disk controller driver (IDE, AHCI/SATA, NVMe, SCSI host adapters,
 * virtio) registers its disks here; everything above (MBR, FAT32, NTFS,
 * Setup, persistence) only uses blk_read / blk_write in 512-byte sectors. */
typedef struct blkdev blkdev_t;

/* ---- storage capability / health matrix ----
 * Drivers advertise only what they actually implement and the device actually
 * reported; nothing here is inferred from a controller family name. */
#define BLK_F_FLUSH        (1ull << 0)   /* device has a working cache flush */
#define BLK_F_TRIM         (1ull << 1)   /* discard / UNMAP / DSM TRIM path */
#define BLK_F_ZEROES       (1ull << 2)   /* hardware write-zeroes / WRITE SAME */
#define BLK_F_NCQ          (1ull << 3)   /* SATA NCQ command path usable */
#define BLK_F_MQ           (1ull << 4)   /* more than one hardware queue created */
#define BLK_F_LBA64        (1ull << 5)   /* 64-bit logical block addressing */
#define BLK_F_FUA          (1ull << 6)   /* forced-unit-access writes supported */
#define BLK_F_WRITE_CACHE  (1ull << 7)   /* volatile write cache is enabled */
#define BLK_F_HOTPLUG      (1ull << 8)   /* driver polls/recovers a removable link */
#define BLK_F_SENSE        (1ull << 9)   /* SCSI sense data is captured and decoded */
#define BLK_F_SMART        (1ull << 10)  /* health telemetry was read from the device */
#define BLK_F_RMW          (1ull << 11)  /* >512 native blocks, partial I/O via RMW */
#define BLK_F_RO           (1ull << 12)  /* read-only medium or write-protected */
#define BLK_F_PASSTHRU     (1ull << 13)  /* driver has a raw command/health hook */

enum { BLK_HEALTH_UNKNOWN = 0, BLK_HEALTH_OK = 1, BLK_HEALTH_WARNING = 2,
       BLK_HEALTH_CRITICAL = 3, BLK_HEALTH_FAILED = 4 };

typedef struct {
    uint64_t features;              /* BLK_F_* */
    uint32_t physical_bsize;        /* physical block size in bytes */
    uint32_t alignment_offset;      /* bytes */
    uint32_t queues;                /* hardware queues/ports actually in use */
    uint32_t queue_depth;           /* command slots per queue (hardware limit) */
    uint32_t max_discard_blocks;    /* native blocks per discard command, 0=driver default */
    uint32_t discard_granularity;   /* native blocks */
    uint32_t max_zeroes_blocks;     /* native blocks per hardware zero command */
    uint32_t resets;                /* controller/port recoveries performed */
    uint32_t errors;                /* failed public block I/O requests */
    uint32_t retries;               /* command retries performed by the driver */
    uint64_t read_blocks;           /* native blocks transferred successfully */
    uint64_t write_blocks;
    uint64_t discard_blocks;
    uint64_t zero_blocks;
    int16_t  temperature_c;
    uint8_t  temp_valid;
    uint8_t  life_used_pct;         /* NVMe percentage used, or 0 when unknown */
    uint8_t  health;                /* BLK_HEALTH_* */
    uint8_t  critical_flags;        /* controller-defined warning bitmap */
    char serial[21];
    char firmware[9];
    char transport[16];
    char last_error[96];
} blk_info_t;

typedef struct {
    /* n <= max_blocks native blocks; buf is any kernel memory */
    bool (*read)(blkdev_t *d, uint64_t blk, uint32_t n, void *buf);
    bool (*write)(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf);
    bool (*flush)(blkdev_t *d);
    /* optional native-block discard / hardware zeroing (appended, old drivers
     * keep working with these fields zeroed) */
    bool (*discard)(blkdev_t *d, uint64_t blk, uint32_t n);
    bool (*write_zeroes)(blkdev_t *d, uint64_t blk, uint32_t n);
} blkops_t;
struct blkdev {
    int index;                 /* Disk 0, 1, ... */
    bool dead;                 /* unplugged: out of the list, its I/O fails */
    const blkops_t *ops;
    uint32_t sectors;          /* 512-byte sectors, clamped to the 2 TiB MBR/LBA limit */
    uint64_t total_sectors;    /* the disk's real size, before that clamp */
    uint32_t bsize;            /* native block size (512 or 4096) */
    uint32_t max_blocks;       /* largest single request, in native blocks */
    char model[41];
    const char *kind;          /* "IDE", "SATA", "NVMe", "SCSI", "virtio" */
    const char *driver;        /* the Windows driver name Setup shows: atapi, storahci, ... */
    int busno, id, lun;        /* for "Disk 0 at Id 0 on bus 0 on atapi" */
    void *priv;                /* the driver's own state */
    /* removable media (media.c mounts them as drive letters) */
    bool removable;            /* the medium can change or the device be unplugged (CD/DVD, USB) */
    bool optical;              /* a CD/DVD/Blu-ray drive: 2048-byte blocks, read-only */
    int (*media)(blkdev_t *d); /* 1: a medium is in (sectors set from it), 0: none */
    bool (*eject)(blkdev_t *d);
    /* IDE (ata.c) */
    int bus, slave; uint16_t io, ctl; bool lba48, dma;
    /* ---- storage matrix (appended) ---- */
    blk_info_t info;           /* capabilities, health, counters */
    uint8_t *rmw_buf;          /* private native block scratch for partial 4Kn I/O */
    volatile int io_lock;      /* fallback lock; block layer serializes this disk */
    volatile int *io_lock_ptr; /* optional shared controller/adapter lock */
};
#define BLK_MAX 16
extern char blk_failed[160];               /* a disk that was found but did not work (for Setup) */
void storage_init(void);                    /* probe every controller (once; again re-probes) */
blkdev_t *blk_register(void);               /* drivers: a zeroed slot, or NULL when full */
void blk_commit(blkdev_t *d);               /* drivers: the disk is ready */
void blk_unregister(blkdev_t *d);           /* drivers: the disk was unplugged */
int blk_count(void);
blkdev_t *blk_get(int i);
bool blk_read(blkdev_t *d, uint32_t lba, uint32_t count, void *buf);
bool blk_write(blkdev_t *d, uint32_t lba, uint32_t count, const void *buf);
bool blk_zero(blkdev_t *d, uint32_t lba, uint32_t count);
bool blk_flush(blkdev_t *d);                           /* flush the device's write cache (true when it has none) */
bool blk_discard(blkdev_t *d, uint32_t lba, uint32_t count);  /* whole native blocks only; false if unsupported */
bool blk_write_zeroes(blkdev_t *d, uint32_t lba, uint32_t count); /* hardware zeroing; false if unsupported */
const blk_info_t *blk_info(blkdev_t *d);               /* NULL when dead/unknown; otherwise driver-owned snapshot */
bool blk_has_feature(blkdev_t *d, uint64_t feature);
void blk_set_error(blkdev_t *d, const char *fmt, ...); /* record the last error text */
void blk_clear_error(blkdev_t *d);
const char *blk_health_name(uint8_t health);
void blk_caps_string(const blkdev_t *d, char *buf, int cap);   /* "flush,trim,lba64,..." */
void blk_health_string(const blkdev_t *d, char *buf, int cap); /* "ok, 36 C, life 2%, errors 0, resets 0" */
void blk_describe(blkdev_t *d, char *buf, int cap);   /* "IDE disk 0:1 \"QEMU HARDDISK\" 8192 MB" */
/* drivers (each probes PCI and calls blk_register for every disk it finds) */
void ata_probe(void);
void ahci_probe(void);
void nvme_probe(void);
void virtio_probe(void);
void mpt_probe(void);
void megasas_probe(void);
void pvscsi_probe(void);
/* SCSI/ATAPI multimedia commands shared by the CD/DVD drivers (scsi.c): a command runner, and
 * the TEST UNIT READY + READ CAPACITY / START STOP UNIT built on it */
typedef int (*packet_fn)(blkdev_t *d, const uint8_t *cdb, void *buf, uint32_t len);
int optical_media(blkdev_t *d, packet_fn cmd);
bool optical_eject(blkdev_t *d, packet_fn cmd);
void media_init(void);                      /* the removable-media task (media.c) */
/* SCSI disks behind any host adapter (scsi.c) */
typedef struct scsi_host scsi_host_t;
struct scsi_host {
    /* returns the SCSI status (0 good, 2 check condition) or -1 for a transport
     * error / no device; dir: 0 none, 1 from the device, 2 to the device */
    int (*exec)(scsi_host_t *h, int target, int lun, const uint8_t *cdb, int cdblen, void *buf, uint32_t len, int dir);
    const char *driver;
    int busno, max_target, max_lun;
    uint32_t max_xfer;         /* bytes per command */
    void *priv;
    /* ---- storage matrix (appended) ---- */
    uint32_t queue_depth;      /* command slots the adapter can offer */
    volatile int io_lock;      /* adapters: serialize shared controller state */
    uint8_t sense[64];         /* adapters: CHECK CONDITION sense data, when captured */
    int sense_len;
    char transport[16];        /* "mpt1", "pvscsi", "virtio-scsi", ... */
};
void scsi_scan(scsi_host_t *h);
/* DMA helpers: memory the devices can reach (identity-mapped, below 4 GiB) */

/* ---- MBR partition tables ---- */
typedef struct { uint8_t type, boot; uint32_t lba, sectors; } part_t;
int mbr_read(blkdev_t *d, part_t parts[4]);     /* returns 1 if a valid MBR is present */
bool mbr_write(blkdev_t *d, const part_t parts[4], const uint8_t *bootcode /* 440 bytes or NULL */);
const char *part_type_name(uint8_t type);

/* ---- writable FAT32 volumes ---- */
typedef struct fatvol fatvol_t;
typedef void (*progress_fn)(int pct, const char *what);
bool fat32_format(blkdev_t *d, uint32_t lba, uint32_t sectors, const char *label, bool full, uint32_t serial, progress_fn cb, char *err, int errcap);
fatvol_t *fat32_mount(blkdev_t *d, uint32_t lba, uint32_t sectors);
void fat32_unmount(fatvol_t *v);
uint32_t fat32_serial(fatvol_t *v);
const char *fat32_label(fatvol_t *v);
uint64_t fat32_free_bytes(fatvol_t *v);
uint64_t fat32_total_bytes(fatvol_t *v);
blkdev_t *fat32_dev(fatvol_t *v);
/* paths are relative to the volume root, '\\' or '/' separated */
bool fat32_exists(fatvol_t *v, const char *path);
bool fat32_mkdir(fatvol_t *v, const char *path);                 /* mkdir -p */
bool fat32_write(fatvol_t *v, const char *path, const void *data, uint32_t len, bool readonly);  /* create/replace */
bool fat32_delete(fatvol_t *v, const char *path);                /* recursive */
bool fat32_rename(fatvol_t *v, const char *from, const char *to);
uint8_t *fat32_read(fatvol_t *v, const char *path, uint32_t *len);
int fat32_load_tree(fatvol_t *v, vnode_t *root);                 /* materialise into the VFS; returns files */
void fat32_sync(fatvol_t *v);
/* ---- volumes: FAT32 or NTFS behind one interface (vol.c, ntfs.c) ---- */
typedef struct vol vol_t;
enum { FS_FAT32 = 1, FS_NTFS = 2 };
extern void (*vol_load_progress)(uint64_t done, uint64_t total);   /* called while a volume's files are loaded */
vol_t *vol_mount(blkdev_t *d, uint32_t lba, uint32_t sectors);       /* FAT32 or NTFS */
void vol_unmount(vol_t *v);
bool vol_format(int kind, blkdev_t *d, uint32_t lba, uint32_t sectors, const char *label, bool full, uint32_t serial, progress_fn cb, char *err, int errcap);
int vol_kind(vol_t *v);
const char *vol_fs_name(vol_t *v);
uint8_t vol_part_type(int kind);                                      /* MBR partition type */
uint32_t vol_serial(vol_t *v);
const char *vol_label(vol_t *v);
uint64_t vol_free_bytes(vol_t *v);
uint64_t vol_total_bytes(vol_t *v);
bool vol_exists(vol_t *v, const char *path);
bool vol_mkdir(vol_t *v, const char *path);
bool vol_write(vol_t *v, const char *path, const void *data, uint32_t len, bool readonly);
bool vol_delete(vol_t *v, const char *path);
bool vol_rename(vol_t *v, const char *from, const char *to);
uint8_t *vol_read(vol_t *v, const char *path, uint32_t *len);
int vol_load_tree(vol_t *v, vnode_t *root);
void vol_sync(vol_t *v);

/* ---- persistence: installed systems keep C: on a FAT32 partition ---- */
extern vol_t *system_volume;        /* NULL when running live from CD/RAM */
extern int system_disk_index, system_part_index;
bool persist_boot_from_disk(uint32_t serial, char *err, int errcap);
void persist_start(void);           /* enable write-back + background flush task */
void persist_flush(void);           /* write everything dirty now (shutdown/restart) */
int persist_pending(void);
void persist_status(char *buf, int cap);   /* "Disk 0, Partition 1: ..." or live session */
void settings_load(void);
void settings_save(void);
const char *settings_get(const char *key);
void settings_set(const char *key, const char *val);
#define SETTINGS_FILE "C:\\WRLD\\wrld.ini"

/* ---- setup ---- */
extern bool boot_setup_mode;        /* "setup" on the kernel command line */
extern uint32_t boot_root_serial;   /* "root=XXXXXXXX" */
void setup_gui_mode(bool from_desktop);     /* graphical installer (default) */
void setup_text_mode(bool from_desktop);   /* blue text-mode fallback: setup=text */
bool setup_oobe_pending(void);
void setup_oobe(void);              /* first-boot "Finishing setup" wizard */
void setup_launch_from_desktop(void);
#endif
