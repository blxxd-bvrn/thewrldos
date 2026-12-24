#ifndef SWAPDISK_H
#define SWAPDISK_H
#include "kernel.h"
int swapdisk_present(void);                 /* lazy probe; 1 when a Linux swap partition is usable */
uint64_t swapdisk_total_pages(void);        /* usable 4096-byte pages after the swap header page */
int swapdisk_read_page(uint64_t idx, void *buf);          /* 4096 bytes; 1 ok, 0 fail */
int swapdisk_write_page(uint64_t idx, const void *buf);   /* 1 ok, 0 fail */
const char *swapdisk_name(void);            /* e.g. "disk 0 partition 1 (Linux swap)" or "" */
#endif
