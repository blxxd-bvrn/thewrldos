/* Shared pieces of the administrative tools (src/apps/admin): a list view with columns, a
 * tree view, the header band, sizes and times. Each tool is one file here; Character Map is
 * with the accessories. */
#ifndef ADMIN_H
#define ADMIN_H
#include "kernel.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "apps.h"
#include "disk.h"

/* what a list or tree reports from one paint */
enum { ADM_NONE, ADM_SELECT, ADM_ACTIVATE, ADM_CONTEXT, ADM_TOGGLE };

/* a list with column headers; w of the last column (or any w <= 0) takes what is left */
typedef struct { const char *title; int w; } adm_col_t;
typedef void (*adm_cell_fn)(void *ctx, int row, int col, char *buf, int cap);
typedef int (*adm_icon_fn)(void *ctx, int row);           /* -1: no icon */
int adm_table(window_t *w, rect_t r, const adm_col_t *cols, int ncols, int nrows,
              adm_cell_fn cell, adm_icon_fn icon, void *ctx, int *sel, int *scroll);

/* a tree, as the flat list of its visible rows */
typedef struct { char label[96]; int depth, icon; bool kids, open; int tag; } adm_node_t;
int adm_tree(window_t *w, rect_t r, adm_node_t *nodes, int n, int *sel, int *scroll);

/* the band across the top of a tool: icon, title and a line under it */
void adm_header(canvas_t *c, rect_t r, int icon, const char *title, const char *sub);
/* where the pointer is, in screen coordinates (for popup menus) */
void adm_mouse_screen(window_t *w, int *x, int *y);
/* 1.5 KB, 12.3 MB, 4.0 GB */
void adm_size(uint64_t bytes, char *buf, int cap);
/* "2026-11-30 14:05" (local time) */
void adm_now(char *buf, int cap);
void adm_date(char *buf, int cap);                       /* "2026-11-30" */
/* run a command line: a program, document or application name, else in a Command Prompt */
bool adm_run(const char *cmdline, const char *title);
/* a whole folder tree's size, for 64-bit sums */
uint64_t adm_tree_bytes(vnode_t *n);
/* deletes a folder's contents (not the folder); returns the bytes freed */
uint64_t adm_empty_folder(const char *path, const char *keep);

/* the Task Scheduler's service (taskschd.c): runs due tasks; from shell_tick */
void sched_tick(void);
void sched_logon(void);                                   /* "At log on" tasks and the Startup folder */
int sched_task_count(void);
const char *sched_task_line(int i, char *buf, int cap);  /* "name: trigger, next run" for Computer Management */

/* Disk Management's volume list, shared with Computer Management and the defragmenter */
typedef struct { char letter; char label[48], fs[24], status[64], layout[24], type[24]; uint64_t total, free; bool system, removable; } adm_volume_t;
int adm_volumes(adm_volume_t *out, int max);

/* System Restore (rstrui.c): a restore point before a change, if System Restore is on */
bool restore_point_create(const char *description, char *err, int cap);
void restore_point_daily(void);                           /* "System Checkpoint", once a day at log on */
int restore_point_count(void);
uint64_t restore_points_bytes(bool all_but_newest);
int restore_points_prune(void);                           /* deletes all but the newest; returns how many */
#endif
