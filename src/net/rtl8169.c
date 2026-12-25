/* Realtek gigabit family: RTL8169/8110, RTL8111/8168 (most desktop and laptop
 * boards), RTL8101/8102/8103/8105/8106 fast Ethernet, RTL8125 2.5G and
 * RTL8126 5G. Polled, descriptor rings in "C+" mode. The chip generation comes from the
 * TxConfig hardware ID (the same field Linux r8169 uses); only the settings
 * that differ between generations are applied, and the PHY is left as the
 * firmware configured it.
 *
 * The RTL8125/8126 generation is initialised over its 64 KiB memory BAR using the
 * MAC OCP sequence from Linux r8169 (rtl_hw_initialize/rtl_hw_reset, then
 * rtl_hw_start_8125/rtl_hw_start_8125_common). Unlike the older parts these
 * registers extend well past the 256-byte I/O BAR (0x382, 0xa00.., 0x1880,
 * 0x4500, 0x4800, 0x6048); an adapter without a usable memory BAR is refused
 * rather than driven half-initialised. */
#include "kernel.h"
#include "net.h"
#include "devmgr.h"

#define IDR0      0x00
#define MAC4      0x04
#define MAR0      0x08
#define TNPDS     0x20          /* transmit descriptors, low/high */
#define CR        0x37
#define TPPOLL    0x38
#define TPPOLL_8125 0x90
#define IMR       0x3C
#define ISR       0x3E
#define IMR_8125  0x38
#define ISR_8125  0x3C
#define TCR       0x40
#define RCR       0x44
#define CFG9346   0x50
#define CONFIG1   0x52
#define CONFIG2   0x53
#define CONFIG3   0x54
#define CONFIG5   0x56
#define PHYSTATUS 0x6C
#define RMS       0xDA
#define CPCR      0xE0
#define RDSAR     0xE4          /* receive descriptors, low/high */
#define MTPS      0xEC
#define MISC      0xF0
#define OCPDR     0xB0          /* MAC OCP register access (RTL8125/8126) */
#define EPHYAR    0x80          /* EPHY register access (RTL8125A/B) */
#define INT_CFG0_8125 0x34
#define INT_CFG1_8125 0x7A
#define EEE_TXIDLE_8125 0x6048
#define MAC0_BKP  0x19E0
#define CSIAR     0x68
#define CSIDR     0x64

#define NRX 64
#define NTX 32
#define BUFSZ 2048

#define OWN (1u << 31)
#define EOR (1u << 30)
#define FS  (1u << 29)
#define LS  (1u << 28)
#define RX_RES (1u << 21)

typedef struct PACKED { uint32_t opts1, opts2; uint64_t addr; } rdesc_t;

enum { RTL_VER_OLD, RTL_VER_8168, RTL_VER_8125A, RTL_VER_8125B, RTL_VER_8126 };

static uint16_t io;
static volatile uint8_t *mmio;
static bool use_mmio;
static rdesc_t *rx, *tx;
static uint8_t *rxbuf, *txbuf;
static uint32_t rx_cur, tx_cur;
static uint32_t macver;
static bool is8125_family;
static uint16_t last_xid;
static uint8_t last_fn;

#ifndef RTL8169_HOST_TEST
typedef uint16_t __attribute__((may_alias)) mmio16_t;
typedef uint32_t __attribute__((may_alias)) mmio32_t;
#endif

static uint8_t reg_r8(uint32_t off) {
#ifdef RTL8169_HOST_TEST
    extern uint8_t rtl8169_test_r8(uint32_t off, bool is_mmio);
    return rtl8169_test_r8(off, use_mmio);
#else
    return use_mmio ? *(volatile uint8_t *)(mmio + off) : inb((uint16_t)(io + off));
#endif
}
static uint16_t reg_r16(uint32_t off) {
#ifdef RTL8169_HOST_TEST
    extern uint16_t rtl8169_test_r16(uint32_t off, bool is_mmio);
    return rtl8169_test_r16(off, use_mmio);
#else
    return use_mmio ? *(volatile mmio16_t *)(mmio + off) : inw((uint16_t)(io + off));
#endif
}
static uint32_t reg_r32(uint32_t off) {
#ifdef RTL8169_HOST_TEST
    extern uint32_t rtl8169_test_r32(uint32_t off, bool is_mmio);
    return rtl8169_test_r32(off, use_mmio);
#else
    return use_mmio ? *(volatile mmio32_t *)(mmio + off) : inl((uint16_t)(io + off));
#endif
}
static void reg_w8(uint32_t off, uint8_t v) {
#ifdef RTL8169_HOST_TEST
    extern void rtl8169_test_w8(uint32_t off, uint8_t v, bool is_mmio);
    rtl8169_test_w8(off, v, use_mmio);
#else
    if (use_mmio) *(volatile uint8_t *)(mmio + off) = v; else outb((uint16_t)(io + off), v);
#endif
}
static void reg_w16(uint32_t off, uint16_t v) {
#ifdef RTL8169_HOST_TEST
    extern void rtl8169_test_w16(uint32_t off, uint16_t v, bool is_mmio);
    rtl8169_test_w16(off, v, use_mmio);
#else
    if (use_mmio) *(volatile mmio16_t *)(mmio + off) = v;
    else outw((uint16_t)(io + off), v);
#endif
}
static void reg_w32(uint32_t off, uint32_t v) {
#ifdef RTL8169_HOST_TEST
    extern void rtl8169_test_w32(uint32_t off, uint32_t v, bool is_mmio);
    rtl8169_test_w32(off, v, use_mmio);
#else
    if (use_mmio) *(volatile mmio32_t *)(mmio + off) = v;
    else outl((uint16_t)(io + off), v);
#endif
}

static inline void dma_barrier(void) { __sync_synchronize(); }

static uint16_t mac_ocp_read(uint16_t reg) {
    reg_w32(OCPDR, (uint32_t)reg << 15);
    return (uint16_t)reg_r32(OCPDR);
}
static void mac_ocp_write(uint16_t reg, uint16_t value) {
    reg_w32(OCPDR, 0x80000000u | ((uint32_t)reg << 15) | value);
}
static void mac_ocp_modify(uint16_t reg, uint16_t mask, uint16_t set) {
    uint16_t v = mac_ocp_read(reg);
    mac_ocp_write(reg, (uint16_t)((v & ~mask) | set));
}

static void ephy_write(uint8_t reg, uint16_t value) {
    reg_w32(EPHYAR, 0x80000000u | ((uint32_t)(reg & 0x1F) << 16) | value);
    for (int n = 0; n < 20 && (reg_r32(EPHYAR) & 0x80000000u); n++) sleep_ms(1);
    sleep_ms(1);                                            /* Linux udelay(10) */
}
static uint16_t ephy_read(uint8_t reg) {
    reg_w32(EPHYAR, (uint32_t)(reg & 0x1F) << 16);
    for (int n = 0; n < 20; n++) {
        uint32_t v = reg_r32(EPHYAR);
        if (v & 0x80000000u) return (uint16_t)v;
        sleep_ms(1);
    }
    return 0xFFFF;
}

/* Extended PCIe configuration byte 0x70f through the Realtek CSI window, as
 * Linux r8169 does when ECAM is not available to the driver. */
static uint32_t csi_read(uint16_t addr) {
    reg_w32(CSIAR, (uint32_t)(addr & 0xFFF) | ((uint32_t)last_fn & 7) << 16 | 0xF000u);
    for (int n = 0; n < 20; n++) {
        uint32_t v = reg_r32(CSIAR);
        if (v & 0x80000000u) return reg_r32(CSIDR);
        sleep_ms(1);
    }
    return 0xFFFFFFFFu;
}
static void csi_write(uint16_t addr, uint32_t value) {
    reg_w32(CSIDR, value);
    reg_w32(CSIAR, 0x80000000u | (uint32_t)(addr & 0xFFF) | ((uint32_t)last_fn & 7) << 16 | 0xF000u);
    for (int n = 0; n < 20; n++) {
        if (!(reg_r32(CSIAR) & 0x80000000u)) break;
        sleep_ms(1);
    }
}
static void set_def_aspm_latency(void) {
    /* L0 7us, L1 16us: extended config 0x70f (CSI address 0x70c byte 3). */
    uint32_t csi = csi_read(0x070C);
    if (csi == 0xFFFFFFFFu) return;
    csi_write(0x070C, (csi & 0x00FFFFFFu) | (0x27u << 24));
}

static bool wait_cr_reset(uint32_t timeout_ms) {
    uint32_t t0 = timer_ticks();
    while ((reg_r8(CR) & 0x10) && timer_ticks() - t0 < timeout_ms) sleep_ms(1);
    return !(reg_r8(CR) & 0x10);
}
static bool wait_mcu_link_list(void) {
    for (int n = 0; n < 50; n++) {
        if (reg_r8(0xD3) & 0x02) return true;
        sleep_ms(1);
    }
    return false;
}
static void wait_fifo_empty_8125(uint32_t ver) {
    if (ver >= RTL_VER_8125B) {
        reg_w8(CR, (uint8_t)(reg_r8(CR) | 0x80));      /* StopReq */
        for (int n = 0; n < 50; n++) {
            if ((reg_r8(0xD3) & 0x30) == 0x30) break;
            sleep_ms(1);
        }
        for (int n = 0; n < 50; n++) {
            if ((reg_r16(0xE2) & 0x0103) == 0x0103) break;
            sleep_ms(1);
        }
    } else {
        for (int n = 0; n < 50; n++) {
            if ((reg_r8(0xD3) & 0x30) == 0x30) break;
            sleep_ms(1);
        }
    }
}
static void hw_init_8125(uint32_t ver) {
    /* Linux rtl_hw_initialize -> rtl_hw_init_8125. */
    reg_w32(MISC, reg_r32(MISC) | (1u << 19));         /* RXDV gate on */
    sleep_ms(2);
    wait_fifo_empty_8125(ver);
    reg_w8(CR, (uint8_t)(reg_r8(CR) & ~0x0Cu));        /* stop TX/RX */
    sleep_ms(1);
    reg_w8(0xD3, (uint8_t)(reg_r8(0xD3) & ~0x80));     /* MCU Now_is_OOB off */
    mac_ocp_modify(0xE8DE, 0x4000, 0);
    wait_mcu_link_list();
    mac_ocp_write(0xC0AA, 0x07D0);
    mac_ocp_write(0xC0A6, 0x0150);
    mac_ocp_write(0xC01E, 0x5555);
    wait_mcu_link_list();
}

static void ephy_init_8125(uint32_t ver) {
    if (ver == RTL_VER_8125A) {
        static const struct { uint8_t reg; uint16_t value; } tab[] = {
            { 0x04, 0xD000 }, { 0x0A, 0x8653 }, { 0x23, 0xAB66 }, { 0x20, 0x9455 }, { 0x21, 0x99FF }, { 0x29, 0xFE04 },
            { 0x44, 0xD000 }, { 0x4A, 0x8653 }, { 0x63, 0xAB66 }, { 0x60, 0x9455 }, { 0x61, 0x99FF }, { 0x69, 0xFE04 },
        };
        for (unsigned k = 0; k < ARRAY_LEN(tab); k++) ephy_write(tab[k].reg, tab[k].value);
    } else if (ver == RTL_VER_8125B) {
        static const struct { uint8_t reg; uint16_t value; } tab[] = {
            { 0x0B, 0xA908 }, { 0x1E, 0x20EB }, { 0x4B, 0xA908 }, { 0x5E, 0x20EB },
        };
        for (unsigned k = 0; k < ARRAY_LEN(tab); k++) ephy_write(tab[k].reg, tab[k].value);
        ephy_write(0x22, (uint16_t)((ephy_read(0x22) & ~0x0030u) | 0x0020u));
        ephy_write(0x62, (uint16_t)((ephy_read(0x62) & ~0x0030u) | 0x0020u));
    }
}

/* Linux rtl_hw_start_8125_common (with per-generation EEE/OCP choices). */
static void hw_start_8125_common(uint32_t ver) {
    reg_w8(CONFIG3, (uint8_t)(reg_r8(CONFIG3) & ~0x02u));            /* Rdy_to_L23 off */
    reg_w16(0x382, 0x221B);
    reg_w8(0x4500, 0x00);
    reg_w16(0x4800, 0x0000);

    mac_ocp_modify(0xD40A, 0x0010, 0x0000);                          /* disable UPS */
    reg_w8(CONFIG1, (uint8_t)(reg_r8(CONFIG1) & ~0x10u));

    mac_ocp_write(0xC140, 0xFFFF);
    mac_ocp_write(0xC142, 0xFFFF);

    mac_ocp_modify(0xD3E2, 0x0FFF, 0x03A9);
    mac_ocp_modify(0xD3E4, 0x00FF, 0x0000);
    mac_ocp_modify(0xE860, 0x0000, 0x0080);

    /* Legacy (non-"new format") TX descriptors, matching rdesc_t. */
    mac_ocp_modify(0xEB58, 0x0001, 0x0000);
    if (ver == RTL_VER_8126)
        reg_w8(0xD8, (uint8_t)(reg_r8(0xD8) & ~0x02u));

    if (ver == RTL_VER_8126) mac_ocp_modify(0xE614, 0x0700, 0x0400);
    else if (ver == RTL_VER_8125B) mac_ocp_modify(0xE614, 0x0700, 0x0200);
    else mac_ocp_modify(0xE614, 0x0700, 0x0300);

    if (ver == RTL_VER_8125B) mac_ocp_modify(0xE63E, 0x0C30, 0x0000);
    else mac_ocp_modify(0xE63E, 0x0C30, 0x0020);

    mac_ocp_modify(0xC0B4, 0x0000, 0x000C);
    mac_ocp_modify(0xEB6A, 0x00FF, 0x0033);
    mac_ocp_modify(0xEB50, 0x03E0, 0x0040);
    mac_ocp_modify(0xE056, 0x00F0, 0x0030);
    mac_ocp_modify(0xE040, 0x1000, 0x0000);
    mac_ocp_modify(0xEA1C, 0x0003, 0x0001);
    if (ver == RTL_VER_8126) mac_ocp_modify(0xEA1C, 0x0300, 0x0000);
    else mac_ocp_modify(0xEA1C, 0x0004, 0x0000);
    mac_ocp_modify(0xE0C0, 0x4F0F, 0x4403);
    mac_ocp_modify(0xE052, 0x0080, 0x0068);
    mac_ocp_modify(0xD430, 0x0FFF, 0x047F);

    mac_ocp_modify(0xEA1C, 0x0004, 0x0000);
    mac_ocp_modify(0xEB54, 0x0000, 0x0001);
    sleep_ms(1);
    mac_ocp_modify(0xEB54, 0x0001, 0x0000);
    reg_w16(0x1880, (uint16_t)(reg_r16(0x1880) & ~0x0030u));

    mac_ocp_write(0xE098, 0xC302);
    for (int n = 0; n < 50; n++) {
        if (mac_ocp_read(0xE00E) & 0x2000) break;
        sleep_ms(1);
    }

    /* EEE MAC configuration (rtl8125a/b_config_eee_mac). */
    if (ver == RTL_VER_8125A) {
        mac_ocp_modify(0xE040, 0x0000, 0x0003);
        mac_ocp_modify(0xEB62, 0x0000, 0x0006);
    } else {
        mac_ocp_modify(0xE040, 0x0000, 0x0003);
    }

    reg_w32(MISC, reg_r32(MISC) & ~(1u << 19));       /* RXDV gate off */
}

/* Linux rtl_hw_start_8125: interrupt config, coalescing off, hw config. */
static void hw_start_8125(uint32_t ver) {
    reg_w8(INT_CFG0_8125, 0x00);
    if (ver == RTL_VER_8125A) {
        for (uint32_t i = 0xA00; i < 0xB00; i += 4) reg_w32(i, 0);
    } else {
        for (uint32_t i = 0xA00; i < 0xA80; i += 4) reg_w32(i, 0);
        reg_w16(INT_CFG1_8125, 0x0000);
    }
    set_def_aspm_latency();
    ephy_init_8125(ver);
    hw_start_8125_common(ver);
}

/* Mirror rtl_hw_aspm_clkreq_enable(tp, false): keep the chip's ASPM/clock
 * request disabled; Linux disables it before bring-up as well. */
static void aspm_disable_8125(uint32_t ver) {
    reg_w8(CONFIG5, (uint8_t)(reg_r8(CONFIG5) & ~0x01u));
    if (ver == RTL_VER_8126)
        reg_w8(INT_CFG0_8125, (uint8_t)(reg_r8(INT_CFG0_8125) & ~0x08u));
    else
        reg_w8(CONFIG2, (uint8_t)(reg_r8(CONFIG2) & ~0x80u));
    mac_ocp_modify(0xE092, 0x00FF, 0x0000);
}

static bool re_send(const void *frame, uint32_t len) {
    if (len > BUFSZ) return false;
    rdesc_t *d = &tx[tx_cur];
    uint32_t t0 = timer_ticks();
    while ((*(volatile uint32_t *)&d->opts1 & OWN) && timer_ticks() - t0 < 10) {}
    if (*(volatile uint32_t *)&d->opts1 & OWN) return false;
    memcpy(txbuf + tx_cur * BUFSZ, frame, len);
    if (len < 60) { memset(txbuf + tx_cur * BUFSZ + len, 0, 60 - len); len = 60; }
    d->addr = dma_addr(txbuf + tx_cur * BUFSZ);
    d->opts2 = 0;
    dma_barrier();
    *(volatile uint32_t *)&d->opts1 = OWN | FS | LS | (tx_cur == NTX - 1 ? EOR : 0) | len;
    dma_barrier();
    tx_cur = (tx_cur + 1) % NTX;
    if (is8125_family) reg_w16(TPPOLL_8125, 0x0001); else reg_w8(TPPOLL, 0x40);   /* NPQ */
    return true;
}

static void re_poll(void) {
    for (int n = 0; n < NRX; n++) {
        rdesc_t *d = &rx[rx_cur];
        uint32_t o = *(volatile uint32_t *)&d->opts1;
        if (o & OWN) break;
        uint32_t len = o & 0x3FFF;                      /* includes the 4-byte FCS */
        if ((o & FS) && (o & LS) && !(o & RX_RES) && len > 4 && len <= BUFSZ) net_rx(rxbuf + rx_cur * BUFSZ, len - 4);
        else netif.rx_dropped++;
        d->opts2 = 0;
        dma_barrier();
        *(volatile uint32_t *)&d->opts1 = OWN | (rx_cur == NRX - 1 ? EOR : 0) | BUFSZ;
        rx_cur = (rx_cur + 1) % NRX;
    }
    /* acknowledge status bits (nothing is unmasked, but a full RX FIFO latches) */
    if (is8125_family) { uint32_t s = reg_r32(ISR_8125); if (s) reg_w32(ISR_8125, s); }
    else { uint16_t s = reg_r16(ISR); if (s) reg_w16(ISR, s); }
}

static bool re_link(void) { return (reg_r8(PHYSTATUS) & 0x02) != 0; }

static const char *chip_name(uint32_t ver, uint16_t dev) {
    if (ver == RTL_VER_8126) return "RTL8126 5GbE";
    if (ver == RTL_VER_8125A || ver == RTL_VER_8125B) return "RTL8125 2.5GbE";
    if (dev == 0x8136 || (last_xid & 0x7c0) == 0x340 || (last_xid & 0x7c0) == 0x440 || (last_xid & 0x7cf) == 0x4c8 || (last_xid & 0x7cf) == 0x4c9) return "RTL810x Fast Ethernet";
    if (ver == RTL_VER_OLD) return "RTL8169/8110 Gigabit";
    return "RTL8111/8168 Gigabit";
}

static const struct { uint16_t ven, dev; } ids[] = {
    { 0x10EC, 0x8169 }, { 0x10EC, 0x8167 }, { 0x10EC, 0x8168 }, { 0x10EC, 0x8161 }, { 0x10EC, 0x8162 },
    { 0x10EC, 0x8136 }, { 0x10EC, 0x8125 }, { 0x10EC, 0x8126 }, { 0x10EC, 0x3000 }, { 0x10EC, 0x2502 }, { 0x10EC, 0x2600 },
    { 0x1186, 0x4300 }, { 0x1186, 0x4302 }, { 0x1259, 0xC107 }, { 0x16EC, 0x0116 }, { 0x1737, 0x1032 },
    { 0x10FF, 0x8168 }, { 0x1B86, 0x8168 },
};

static bool rtl8169_match(const pci_dev_t *p) {
    for (unsigned k = 0; k < ARRAY_LEN(ids); k++) if (p->vendor == ids[k].ven && p->device == ids[k].dev) return true;
    return false;
}
DRIVER_PCI(drv_rtl8169, "rtl8169", "Realtek RTL8111/8168/8169/810x/8125/8126 Ethernet", DC_NETWORK, rtl8169_match);

/* First memory BAR, skipping I/O BARs and the upper half of 64-bit BARs. */
static bool find_mmio_bar(const pci_dev_t *p, uint64_t *phys) {
    for (int i = 0; i < 6; i++) {
        uint32_t lo = pci_cfg_read(p->bus, p->dev, p->fn, (uint8_t)(0x10 + i * 4));
        if (lo & 1u) continue;                              /* I/O space */
        uint32_t type = (lo >> 1) & 3u;
        if (type == 1u) continue;                           /* reserved */
        uint64_t addr = lo & ~0x0Full;
        if (type == 2u) {                                   /* 64-bit BAR */
            if (i == 5) break;
            uint32_t hi = pci_cfg_read(p->bus, p->dev, p->fn, (uint8_t)(0x14 + i * 4));
            addr |= (uint64_t)hi << 32;
            i++;
        }
        if (!addr || lo == 0xFFFFFFFFu) continue;
        *phys = addr;
        return true;
    }
    return false;
}

static bool valid_mac(const uint8_t m[6]) {
    if (!(m[0] | m[1] | m[2] | m[3] | m[4] | m[5])) return false;
    if (m[0] & 1u) return false;                            /* multicast/group address */
    if (m[0] == 0xFF && m[1] == 0xFF && m[2] == 0xFF && m[3] == 0xFF && m[4] == 0xFF && m[5] == 0xFF) return false;
    return true;
}

static uint32_t classify(uint16_t dev, uint32_t xid) {
    if (dev == 0x8126 || (xid & 0x7CF) == 0x649 || (xid & 0x7CF) == 0x64A) return RTL_VER_8126;
    if (dev == 0x8125 || dev == 0x3000 || (xid & 0x7C0) == 0x600 || (xid & 0x7C0) == 0x640 ||
        (xid & 0x7CF) == 0x609 || (xid & 0x7CF) == 0x641)
        return (xid & 0x7CF) == 0x609 ? RTL_VER_8125A : RTL_VER_8125B;
    bool old8169 = dev == 0x8169 || dev == 0x8167 || xid < 0x100 || (xid & 0x7C0) == 0x180 || xid == 0x980;
    return old8169 ? RTL_VER_OLD : RTL_VER_8168;
}

bool rtl8169_probe(nic_ops_t *ops) {
    pci_dev_t *devs; int n = pci_list(&devs);
    for (int i = 0; i < n; i++) {
        bool ok = false;
        for (unsigned k = 0; k < ARRAY_LEN(ids); k++) if (devs[i].vendor == ids[k].ven && devs[i].device == ids[k].dev) ok = true;
        if (!ok) continue;
        pci_dev_t *p = &devs[i];

        io = 0; mmio = NULL; use_mmio = false;
        uint64_t mmio_phys = 0;
        bool have_mmio = find_mmio_bar(p, &mmio_phys);
        bool isio = false;
        uintptr_t io_bar = pci_bar(p, 0, &isio);
        bool have_io = io_bar && isio && io_bar <= 0xFFFF;

        if (!have_mmio && !have_io) { klog("rtl8169: no usable BAR"); continue; }

        if (have_mmio) {
            pci_enable(p, false, true);
            uintptr_t mapped = paging_map_mmio(mmio_phys, 0x100u);
            if (mapped) { mmio = (volatile uint8_t *)mapped; use_mmio = true; }
        }
        if (!use_mmio) {
            if (!have_io) { klog("rtl8169: memory BAR could not be mapped"); continue; }
            pci_enable(p, true, false);
            io = (uint16_t)io_bar;
        }

        last_fn = p->fn;
        uint32_t xid = (reg_r32(TCR) >> 20) & 0xFCFu;
        last_xid = (uint16_t)xid;
        macver = classify(p->device, xid);
        is8125_family = macver >= RTL_VER_8125A;
        if (is8125_family && !use_mmio) {
            klog("rtl8169: %04x:%04x needs its memory BAR (XID %03x); I/O BAR alone is unsupported",
                 p->vendor, p->device, xid);
            continue;
        }
        if (is8125_family) {
            /* 8125/8126 use registers up to 0x6048; remap the full 64 KiB BAR. */
            uintptr_t mapped = paging_map_mmio(mmio_phys, 0x10000u);
            if (!mapped) {
                klog("rtl8169: %04x:%04x 64 KiB memory BAR %llx could not be mapped",
                     p->vendor, p->device, (unsigned long long)mmio_phys);
                continue;
            }
            mmio = (volatile uint8_t *)mapped;
        }
        bool old8169 = macver == RTL_VER_OLD;
        bool newgen = macver == RTL_VER_8168 && (xid & 0x7C0) >= 0x4C0;

        /* mask and acknowledge interrupts */
        if (is8125_family) { reg_w32(IMR_8125, 0); reg_w32(ISR_8125, 0xFFFFFFFFu); }
        else { reg_w16(IMR, 0); reg_w16(ISR, 0xFFFF); }

        if (is8125_family) {
            /* Linux order: initial RxConfig, hardware init, then reset. */
            uint32_t rcr0 = (8u << 27) | (7u << 8) | (macver == RTL_VER_8125A ? 0 : (1u << 11));
            reg_w32(RCR, rcr0);
            hw_init_8125(macver);
        }

        reg_w8(CR, 0x10);                                   /* CmdReset */
        if (!wait_cr_reset(100)) { klog("rtl8169: reset did not complete"); continue; }

        /* MAC address: RTL8125/8126 keep the factory copy in MAC0_BKP; fall back to MAC0. */
        bool mac_ok = false;
        if (is8125_family && use_mmio) {
            uint8_t b[6];
            for (int k = 0; k < 6; k++) b[k] = reg_r8(MAC0_BKP + k);
            if (valid_mac(b)) { memcpy(netif.mac, b, 6); mac_ok = true; }
        }
        if (!mac_ok) for (int k = 0; k < 6; k++) netif.mac[k] = reg_r8(IDR0 + k);

        /* rings: 256-byte aligned */
        rx = kmalloc_aligned(sizeof(rdesc_t) * NRX, 256); tx = kmalloc_aligned(sizeof(rdesc_t) * NTX, 256);
        rxbuf = kmalloc_aligned(NRX * BUFSZ, 64); txbuf = kmalloc_aligned(NTX * BUFSZ, 64);
        if (!rx || !tx || !rxbuf || !txbuf) { klog("rtl8169: out of memory for rings"); continue; }
        memset(tx, 0, sizeof(rdesc_t) * NTX);
        tx[NTX - 1].opts1 = EOR;
        for (int k = 0; k < NRX; k++) {
            rx[k].addr = dma_addr(rxbuf + k * BUFSZ); rx[k].opts2 = 0;
            rx[k].opts1 = OWN | (k == NRX - 1 ? EOR : 0) | BUFSZ;
        }
        rx_cur = tx_cur = 0;

        /* Program the active receive address (Linux rtl_rar_set). */
        reg_w8(CFG9346, 0xC0);                              /* unlock configuration registers */
        reg_w32(MAC4, (uint32_t)netif.mac[4] | ((uint32_t)netif.mac[5] << 8));
        (void)reg_r8(CR);
        reg_w32(IDR0, (uint32_t)netif.mac[0] | ((uint32_t)netif.mac[1] << 8) |
                      ((uint32_t)netif.mac[2] << 16) | ((uint32_t)netif.mac[3] << 24));
        (void)reg_r8(CR);

        if (is8125_family) {
            aspm_disable_8125(macver);
        }
        uint16_t cp = reg_r16(CPCR);
        if (is8125_family) cp &= 0x2063;                    /* Linux CPCMD_MASK: Normal_mode + VLAN/CS + INTT */
        cp &= ~((1u << 6) | (1u << 5));                     /* no VLAN tag stripping, no RX checksum offload */
        if (old8169) cp |= (1u << 3);                       /* PCI multiple read/write */
        reg_w16(CPCR, cp);

        if (is8125_family) {
            reg_w16(EEE_TXIDLE_8125, 1546);                 /* MTU 1500 + ETH_HLEN + 0x20 */
            hw_start_8125(macver);
            mac_ocp_modify(0xC0AC, 0x0000, 0x1F80);         /* rtl_enable_exit_l1 */
        }

        reg_w16(RMS, 1600);                                 /* biggest frame accepted into a 2 KB buffer */
        if (!is8125_family) reg_w8(MTPS, 0x3B);
        if (newgen || is8125_family) reg_w32(MISC, reg_r32(MISC) & ~(1u << 19));   /* RXDV gate off */
        reg_w32(TNPDS + 4, (uint32_t)(dma_addr(tx) >> 32)); reg_w32(TNPDS, (uint32_t)dma_addr(tx));
        reg_w32(RDSAR + 4, (uint32_t)(dma_addr(rx) >> 32)); reg_w32(RDSAR, (uint32_t)dma_addr(rx));
        reg_w8(CFG9346, 0x00);
        (void)reg_r8(CR);
        reg_w8(CR, 0x0C);                                   /* TE | RE, before RX/TX configuration as Linux does */
        uint32_t rcr;
        if (is8125_family) {
            rcr = (8u << 27) | (7u << 8) | (macver == RTL_VER_8125A ? 0 : (1u << 11));
            rcr &= ~(3u << 22);                             /* no RX VLAN tag offload (RX_VLAN_8125) */
        } else {
            rcr = old8169 ? ((7u << 13) | (7u << 8)) : ((1u << 15) | (7u << 8));
        }
        reg_w32(RCR, rcr | 0x0E);                           /* accept broadcast, multicast, my MAC */
        uint32_t tcr = (3u << 24) | (7u << 8);
        if (!is8125_family && !old8169 && p->device != 0x8136 && (xid & 0x7C0) >= 0x2C0) tcr |= (1u << 7);   /* auto FIFO */
        reg_w32(TCR, tcr);
        reg_w32(MAR0, 0xFFFFFFFFu); reg_w32(MAR0 + 4, 0xFFFFFFFFu);
        snprintf(netif.driver, sizeof netif.driver, "Realtek %s", chip_name(macver, p->device));
        ops->name = netif.driver; ops->send = re_send; ops->poll = re_poll; ops->link_up = re_link;
        klog("rtl8169: %s (%04x:%04x, XID %03x) at %s %08llx, MAC %02x:%02x:%02x:%02x:%02x:%02x, link %s", netif.driver,
             p->vendor, p->device, xid, use_mmio ? "mmio" : "io", use_mmio ? (unsigned long long)mmio_phys : (unsigned long long)io,
             netif.mac[0], netif.mac[1], netif.mac[2], netif.mac[3], netif.mac[4], netif.mac[5],
             re_link() ? "up" : "down");
        dev_claim(p, &drv_rtl8169, netif.driver);
        return true;
    }
    return false;
}
