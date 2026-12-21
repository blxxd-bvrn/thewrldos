/* Partition table geometry, validation, editing and file system checking.
 *
 * Everything here works on 512-byte sectors through blk_read/blk_write/mbr_read/
 * mbr_write and the volume interface (vol_mount/vol_format).  Editing operations
 * refuse to touch a GPT disk, the running system disk (for delete/extend) or the
 * running system partition (C:), and write the MBR only through mbr_write with a
 * NULL boot code pointer, so the existing boot code and disk signature survive.
 * Checking never writes to the disk. */
#ifndef PART_H
#define PART_H
#include "disk.h"

#define PART_ALIGN        2048u                 /* 1 MiB alignment, in 512-byte sectors */
#define PART_MIN_MB       64u                   /* smallest volume Disk Management creates */
#define PART_MIN_SECTORS  (PART_MIN_MB * PART_ALIGN)
#define PART_MAX_GPT      32                    /* GPT partitions listed/checked at most */

/* result levels for part_check_t */
enum { PART_OK = 0, PART_WARN = 1, PART_BAD = 2, PART_INFO = 3 };

typedef struct {
    int level;               /* PART_OK / PART_WARN / PART_BAD / PART_INFO */
    char code[32];           /* "Healthy", "Checked (warnings)", "Problems found", ... */
    char detail[1024];       /* human-readable lines, separated by '\n' */
} part_check_t;

/* A gap of unallocated space; start is PART_ALIGN-aligned when produced by part_gaps(). */
typedef struct { uint32_t lba, sectors; } part_gap_t;
typedef struct { int n; part_gap_t gap[8]; } part_gap_list_t;

/* partition table styles */
enum { PART_STYLE_NONE = 0, PART_STYLE_MBR, PART_STYLE_GPT };

typedef struct {
    uint8_t type_guid[16];
    uint64_t first_lba, last_lba;    /* inclusive, as stored in the entry */
    uint64_t attrs;
    char name[48];                   /* UTF-16LE name folded to ASCII */
    char type_name[40];              /* common GUID types, else "GPT partition" */
} part_gpt_part_t;

typedef struct {
    int style;                       /* PART_STYLE_* */
    bool mbr_valid;                  /* sector 0 ends in 0x55AA */
    bool protective;                 /* an MBR entry has type 0xEE */
    bool blank;                      /* no valid table and the entry area is empty */
    bool writable;                   /* !dead && !optical && sectors > 0 */
    uint32_t sectors;                /* addressable 512-byte sectors */
    /* GPT (valid when style == PART_STYLE_GPT) */
    bool gpt_primary_ok;             /* primary header signature + CRC valid */
    bool gpt_entries_ok;             /* entry array CRC valid (primary or backup) */
    bool gpt_backup_ok;              /* backup header signature + CRC valid */
    bool gpt_backup_entries_ok;      /* backup entry array CRC valid */
    bool gpt_using_backup;           /* entries/fields came from the backup header */
    bool gpt_truncated;              /* more used entries than PART_MAX_GPT */
    uint64_t gpt_first_usable, gpt_last_usable;
    uint64_t gpt_backup_lba;         /* where the backup header is expected/found */
    uint32_t gpt_num_entries, gpt_entry_size;
    uint8_t gpt_disk_guid[16];
    int gpt_nparts;                  /* used entries stored in gpt_parts[] */
    part_gpt_part_t gpt_parts[PART_MAX_GPT];
} part_disk_info_t;

/* How part_extend() will grow a partition. */
enum {
    PART_EXT_NONE = 0,               /* cannot be extended safely: see reason */
    PART_EXT_RAW,                    /* no file system recognized: grow the MBR entry only */
    PART_EXT_FAT32_INPLACE,          /* grow BPB/FSInfo/FAT in place, files stay where they are */
    PART_EXT_EMPTY_REFORMAT          /* empty FAT32/NTFS volume: grow and format again */
};

typedef struct {
    int mode;                        /* PART_EXT_* */
    int fs;                          /* FS_FAT32 / FS_NTFS, or 0 */
    uint32_t gap_lba, gap_sectors;   /* unallocated space directly after the partition */
    uint32_t max_add_sectors;        /* safe maximum to add, a multiple of PART_ALIGN */
    uint32_t max_mb;                 /* max_add_sectors / PART_ALIGN */
    char reason[220];                /* why mode == PART_EXT_NONE */
    char note[300];                  /* what will happen, shown before confirming */
} part_extend_plan_t;

/* ---- geometry helpers (pure functions over MBR entries) ---- */
uint32_t part_align_up(uint32_t lba);
uint32_t part_align_down(uint32_t sectors);
int part_free_slot(const part_t parts[4]);                 /* 0..3 or -1 when all four are used */
void part_gaps(const part_t parts[4], uint32_t disk_sectors, part_gap_list_t *out);
/* Sectors of unallocated space directly after [lba, lba+sectors), up to the next
 * partition or the end of the disk; 0 if another partition overlaps or none follows. */
uint32_t part_gap_after(const part_t parts[4], uint32_t disk_sectors, uint32_t lba, uint32_t sectors);
bool part_is_extended(uint8_t type);
/* Can this formatter layout a FAT32 volume of `sectors` sectors?  If max_sectors is
 * not NULL it receives the largest supported size (a multiple of PART_ALIGN). */
bool part_fat32_size_ok(uint32_t sectors, uint32_t *max_sectors);

/* ---- read-only probing and checking ---- */
int part_probe_disk(blkdev_t *d, part_disk_info_t *info);  /* detects MBR/GPT, reads GPT entries */
int part_check_mbr(const part_t parts[4], uint32_t disk_sectors, part_check_t *res);
int part_check_table(blkdev_t *d, part_check_t *res);      /* MBR + EBR chain or GPT, with CRC32s */
void part_check_volume(blkdev_t *d, uint32_t lba, uint32_t sectors, uint8_t type_hint, part_check_t *res);
void part_check_mbr_part(blkdev_t *d, int slot, part_check_t *res);   /* MBR entry + volume check */
void part_check_gpt_part(blkdev_t *d, int gpt_index, part_check_t *res); /* GPT entry + volume check */
const char *part_gpt_type_name(const uint8_t type_guid[16]);

/* ---- editing operations (MBR only; all use mbr_write with boot code preserved) ---- */
/* Create a primary partition at gap.lba (clipped to gap.sectors and to mb*2048 sectors),
 * write the MBR entry in the first free slot, then format it quickly as fskind.  The
 * entry is rolled back if formatting fails. */
bool part_create(blkdev_t *d, part_gap_t gap, uint32_t mb, int fskind, const char *label,
                 progress_fn cb, char *err, int errcap, part_t out_parts[4], int *slot_out);
bool part_delete(blkdev_t *d, int slot, part_t out_parts[4], char *err, int errcap);
bool part_format(blkdev_t *d, int slot, int fskind, const char *label, bool full,
                 progress_fn cb, char *err, int errcap, part_t out_parts[4]);
/* Works out whether and how a partition can grow into the unallocated space directly
 * after it. Read-only: it never changes the disk. */
void part_extend_plan(blkdev_t *d, int slot, part_extend_plan_t *plan);
/* Add add_mb megabytes (1..plan.max_mb) to the partition. FAT32 is grown in place
 * when the added clusters fit the existing FAT tables; a raw partition only has its
 * MBR entry enlarged; an empty formatted volume is formatted again at the new size. */
bool part_extend(blkdev_t *d, int slot, uint32_t add_mb, progress_fn cb, char *err, int errcap, part_t out_parts[4]);

/* protection helpers (the running system is system_volume / system_disk_index / system_part_index) */
bool part_is_system_disk(blkdev_t *d);
bool part_is_system_part(blkdev_t *d, int slot);
/* true for a removable disk while any removable volume (drive letter) is mounted */
bool part_has_mounted_removable(void);
#endif
