/* NVIDIA Nouveau-style bring-up.  Default probe is read-only; opt-in stages
 * cover conservative legacy scanout, a host-tested pre-GSP Pascal GP10x
 * VRAM/VMM/PFIFO channel foundation and GSP firmware preparation.  No 3D path
 * or full driver is claimed; physical validation is outstanding. */
#ifndef NOUVEAU_H
#define NOUVEAU_H
#include "kernel.h"
#include "devmgr.h"

bool nouveau_match(const pci_dev_t *p);
bool nouveau_cmdline_requested(void);
bool nouveau_probe(const pci_dev_t *p);
bool nouveau_available(void);
const char *nouveau_name(void);
const char *nouveau_status(void);
const char *nouveau_generation(void);
const char *nouveau_stage_summary(void);
void nouveau_diagnostics(char *out, size_t cap);
extern const driver_t drv_nouveau;
#endif
