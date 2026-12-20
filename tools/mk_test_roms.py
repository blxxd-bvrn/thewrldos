#!/usr/bin/env python3
"""Generate tiny public-domain test ROMs for WRLD NES and WRLD mGBA.

The ROMs are written from scratch here (no commercial ROM data): the NES test
shows a backdrop colour and turns it red while A is held; the Game Boy and GBA
tests draw a simple pattern and change it while A is held.  The Game Boy header
carries the standard Nintendo logo bytes needed by every emulator's header
check, as all homebrew Game Boy ROMs do.
"""
import os, struct, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "rootfs", "Samples", "ROMs")


class NesAsm:
    def __init__(self):
        self.code = bytearray()
        self.labels = {}
        self.fix = []

    @property
    def pc(self):
        return 0x8000 + len(self.code)

    def label(self, name):
        self.labels[name] = self.pc

    def emit(self, *b):
        self.code.extend(b)

    def imm(self, op, v): self.emit(op, v & 0xFF)
    def ab(self, op, a): self.emit(op, a & 0xFF, a >> 8)
    def absx(self, op, a): self.emit(op, a & 0xFF, a >> 8)
    def br(self, op, name):
        self.emit(op, 0)
        self.fix.append((len(self.code) - 1, name, self.pc))

    def finish(self):
        for at, name, _ in self.fix:
            rel = self.labels[name] - (0x8000 + at + 1)
            assert -128 <= rel <= 127, (name, rel)
            self.code[at] = rel & 0xFF


def make_nes(path):
    a = NesAsm()
    a.label("reset")
    a.emit(0x78)                # SEI
    a.emit(0xD8)                # CLD
    a.imm(0xA2, 0xFF)           # LDX #$FF
    a.emit(0x9A)                # TXS
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x2000)   # LDA #0; STA PPUCTRL
    a.ab(0x8D, 0x2001)                      # STA PPUMASK
    a.label("w1")
    a.ab(0x2C, 0x2002)                      # BIT PPUSTATUS
    a.br(0x10, "w1")                        # BPL w1
    # palette
    a.imm(0xA9, 0x3F); a.ab(0x8D, 0x2006)   # PPUADDR = $3F00
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x2006)
    a.imm(0xA2, 0x00)                       # LDX #0
    a.label("palloop")
    a.absx(0xBD, 0)                         # placeholder patched below
    pal_pos = len(a.code) - 2               # low byte of the absolute address
    a.ab(0x8D, 0x2007)                      # STA $2007
    a.emit(0xE8)                            # INX
    a.imm(0xE0, 0x20)                       # CPX #$20
    a.br(0xD0, "palloop")                   # BNE palloop
    # clear nametable + attributes (1024 bytes of tile 0)
    a.imm(0xA9, 0x20); a.ab(0x8D, 0x2006)
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x2006)
    a.imm(0xA2, 0x00)                       # LDX #0
    a.imm(0xA0, 0x04)                       # LDY #4
    a.label("fill")
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x2007)   # LDA #0; STA $2007
    a.emit(0xE8)                            # INX
    a.br(0xD0, "fill")                      # BNE fill
    a.emit(0x88)                            # DEY
    a.br(0xD0, "fill")                      # BNE fill
    # rendering on: background
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x2000)
    a.imm(0xA9, 0x0A); a.ab(0x8D, 0x2001)
    # APU: pulse 1, constant volume 15, 50% duty, length halted -> a steady tone
    a.imm(0xA9, 0x01); a.ab(0x8D, 0x4015)   # enable pulse 1
    a.imm(0xA9, 0xBF); a.ab(0x8D, 0x4000)   # duty 2, halt length, constant volume 15
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x4001)   # sweep off
    a.imm(0xA9, 0xFD); a.ab(0x8D, 0x4002)   # timer low (~440 Hz)
    a.imm(0xA9, 0x08); a.ab(0x8D, 0x4003)   # timer high 0, length load
    a.label("main")
    a.label("w2")
    a.ab(0x2C, 0x2002)
    a.br(0x10, "w2")
    # strobe controller 1 and read A
    a.imm(0xA9, 0x01); a.ab(0x8D, 0x4016)
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x4016)
    a.ab(0xAD, 0x4016)                      # LDA $4016
    a.imm(0x29, 0x01)                       # AND #1
    a.br(0xF0, "noA")                       # BEQ noA
    a.imm(0xA9, 0x3F); a.ab(0x8D, 0x2006)
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x2006)
    a.imm(0xA9, 0x16); a.ab(0x8D, 0x2007)   # red backdrop
    a.imm(0xA9, 0x7F); a.ab(0x8D, 0x4002)   # higher tone while A is held
    a.ab(0x4C, 0)                           # JMP main (patched)
    jmp_a = len(a.code) - 2
    a.label("noA")
    a.imm(0xA9, 0x3F); a.ab(0x8D, 0x2006)
    a.imm(0xA9, 0x00); a.ab(0x8D, 0x2006)
    a.imm(0xA9, 0x11); a.ab(0x8D, 0x2007)   # blue backdrop
    a.imm(0xA9, 0xFD); a.ab(0x8D, 0x4002)   # back to the lower tone
    a.ab(0x4C, 0)                           # JMP main
    jmp_b = len(a.code) - 2
    a.label("rti")
    a.emit(0x40)
    a.label("paldata")
    pal = [0x11] + [0x30] * 31
    a.emit(*pal)
    a.finish()
    # patch data addresses and jumps
    pal_addr = a.labels["paldata"]
    a.code[pal_pos:pal_pos + 2] = struct.pack("<H", pal_addr)
    main_addr = a.labels["main"]
    a.code[jmp_a:jmp_a + 2] = struct.pack("<H", main_addr)
    a.code[jmp_b:jmp_b + 2] = struct.pack("<H", main_addr)
    prg = bytearray(0x4000)
    prg[:len(a.code)] = a.code
    vec = a.labels["reset"]
    struct.pack_into("<HHH", prg, 0x3FFA, a.labels["rti"], vec, a.labels["rti"])
    header = bytes([0x4E, 0x45, 0x53, 0x1A, 1, 1, 0, 0]) + bytes(8)
    chr_rom = bytes(0x2000)
    with open(path, "wb") as f:
        f.write(header + prg + chr_rom)


class GbaAsm:
    BASE = 0x08000000
    def __init__(self, off=0xC0):
        self.code = bytearray()
        self.off = off
        self.labels = {}
        self.lits = []
        self.fix_b = []
        self.fix_lit = []

    def pos(self): return self.BASE + self.off + len(self.code)

    def label(self, name):
        self.labels[name] = self.pos()

    def word(self, w):
        self.code.extend(struct.pack("<I", w & 0xFFFFFFFF))

    def lit(self, rd, value):
        idx = len(self.lits)
        self.lits.append(value)
        self.fix_lit.append((len(self.code), rd, idx))
        self.word(0)

    def b(self, cond, label):
        self.fix_b.append((len(self.code), cond, label))
        self.word(0)

    def finish(self):
        # literal pool begins after code, aligned to 4
        while len(self.code) % 4: self.code.append(0)
        pool_off = self.off + len(self.code)
        pool = bytearray()
        for v in self.lits:
            pool.extend(struct.pack("<I", v & 0xFFFFFFFF))
        for at, cond, label in self.fix_b:
            ins_pc = self.BASE + self.off + at
            off = (self.labels[label] - (ins_pc + 8)) >> 2
            assert -0x800000 <= off <= 0x7FFFFF
            w = (cond << 28) | 0x0A000000 | (off & 0xFFFFFF)
            struct.pack_into("<I", self.code, at, w)
        for at, rd, idx in self.fix_lit:
            ins_pc = self.BASE + self.off + at
            lit_pc = self.BASE + pool_off + idx * 4
            off = lit_pc - (ins_pc + 8)
            assert 0 <= off <= 4095 and off % 4 == 0, (at, off)
            w = 0xE59F0000 | (rd << 12) | off
            struct.pack_into("<I", self.code, at, w)
        return bytes(self.code) + bytes(pool)


def make_gba(path):
    a = GbaAsm(0xC0)
    a.label("start")
    a.lit(0, 0x04000000); a.lit(1, 0x0403)
    a.word(0xE5801000)          # str r1,[r0]        DISPCNT = mode 3 + BG2
    a.lit(7, 0x04000130)        # KEYINPUT
    a.word(0xE3A05000)          # mov r5,#0          last A state (0 = blue)
    a.lit(3, 0x7C00)            # blue RGB555
    a.b(0xE, "fill")            # b fill
    a.label("main")
    a.word(0xE1D710B0)          # ldrh r1,[r7]
    a.word(0xE3110001)          # tst r1,#1
    a.b(0x1, "not_a")           # bne not_a (A is active low)
    a.word(0xE3A06001)          # mov r6,#1
    a.b(0xE, "check")
    a.label("not_a")
    a.word(0xE3A06000)          # mov r6,#0
    a.label("check")
    a.word(0xE1560005)          # cmp r6,r5
    a.b(0x0, "main")
    a.word(0xE1A05006)          # mov r5,r6
    a.word(0xE3550000)          # cmp r5,#0
    a.b(0x0, "blue")
    a.lit(3, 0x001F)            # red
    a.b(0xE, "fill")
    a.label("blue")
    a.lit(3, 0x7C00)            # blue
    a.label("fill")
    a.lit(2, 0x06000000)        # VRAM
    a.lit(4, 0x9600)            # 240*160 pixels
    a.label("floop")
    a.word(0xE0C230B2)          # strh r3,[r2],#2
    a.word(0xE2544001)          # subs r4,r4,#1
    a.b(0x1, "floop")
    a.b(0xE, "main")
    code = a.finish()
    rom = bytearray(0x10000)
    # entry ARM branch at 0: b start (start is at offset 0xC0)
    struct.pack_into("<I", rom, 0, 0xEA00002E)
    rom[0xB2] = 0x96            # fixed complement byte
    rom[0xC0:0xC0 + len(code)] = code
    # minimal readable title/code in the header
    rom[0xA0:0xA0 + 12] = b"WRLD TEST\0\0\0"
    rom[0xAC:0xAC + 4] = b"WRLD"
    with open(path, "wb") as f:
        f.write(rom)


class GbAsm:
    def __init__(self, org=0x150):
        self.org = org
        self.code = bytearray()
        self.labels = {}
        self.fix = []

    def pc(self): return self.org + len(self.code)
    def label(self, name): self.labels[name] = self.pc()
    def emit(self, *b): self.code.extend(b)
    def imm(self, op, v): self.emit(op, v & 0xFF)
    def d16(self, op, v): self.emit(op, v & 0xFF, (v >> 8) & 0xFF)
    def ldh(self, op, n): self.emit(op, n & 0xFF)
    def jr(self, op, name):
        self.emit(op, 0)
        self.fix.append((len(self.code) - 1, name, self.pc()))

    def finish(self):
        for at, name, after in self.fix:
            rel = self.labels[name] - after
            assert -128 <= rel <= 127, (name, rel)
            self.code[at] = rel & 0xFF


def make_gb(path):
    a = GbAsm()
    a.emit(0xF3)                    # DI
    a.d16(0x31, 0xFFFE)             # LD SP,$FFFE
    a.label("wait_vbl")
    a.ldh(0xF0, 0x44)               # LDH A,(LY)
    a.imm(0xFE, 144)                # CP 144
    a.jr(0x38, "wait_vbl")          # JR C,wait_vbl
    a.emit(0xAF)                    # XOR A
    a.ldh(0xE0, 0x40)               # LCDC = 0 (LCD off)
    a.imm(0x3E, 0xE4); a.ldh(0xE0, 0x47)  # BGP = E4
    a.d16(0x21, 0x8000)             # LD HL,$8000 (tile 0 data)
    a.d16(0x11, 0)                  # LD DE,tiledata (patched)
    tile_de = len(a.code) - 2
    a.imm(0x06, 16)                 # LD B,16
    a.label("copytile")
    a.emit(0x1A)                    # LD A,(DE)
    a.emit(0x22)                    # LD (HL+),A
    a.emit(0x13)                    # INC DE
    a.emit(0x05)                    # DEC B
    a.jr(0x20, "copytile")          # JR NZ,copytile
    a.imm(0x3E, 0x91); a.ldh(0xE0, 0x40)  # LCD on, BG on, 8000/9800
    a.label("main")
    a.imm(0x3E, 0x10); a.ldh(0xE0, 0x00)  # select action buttons (P15 low)
    a.ldh(0xF0, 0x00)               # read joypad twice
    a.ldh(0xF0, 0x00)
    a.emit(0x2F)                    # CPL
    a.imm(0xE6, 0x01)               # AND 1 (A)
    a.jr(0x28, "not_a")             # JR Z,not_a
    a.imm(0x3E, 0xD2)               # pressed palette
    a.jr(0x18, "setpal")
    a.label("not_a")
    a.imm(0x3E, 0xE4)               # released palette
    a.label("setpal")
    a.ldh(0xE0, 0x47)
    a.d16(0x01, 0x1000)             # LD BC,$1000 delay
    a.label("delay")
    a.emit(0x0B)                    # DEC BC
    a.emit(0x78)                    # LD A,B
    a.emit(0xB1)                    # OR C
    a.jr(0x20, "delay")
    a.jr(0x18, "main")
    a.label("tiledata")
    tile = bytes([0xFF, 0x7E, 0x3C, 0x18, 0x18, 0x3C, 0x7E, 0xFF] + [0x00] * 8)
    a.emit(*tile)
    a.finish()
    a.code[tile_de:tile_de + 2] = struct.pack("<H", a.labels["tiledata"])

    rom = bytearray(0x8000)
    rom[0x100:0x104] = bytes([0x00, 0xC3, 0x50, 0x01])  # NOP; JP $0150
    logo = bytes([0xCE,0xED,0x66,0x66,0xCC,0x0D,0x00,0x0B,0x03,0x73,0x00,0x83,0x00,0x0C,0x00,0x0D,
                  0x00,0x08,0x11,0x1F,0x88,0x89,0x00,0x0E,0xDC,0xCC,0x6E,0xE6,0xDD,0xDD,0xD9,0x99,
                  0xBB,0xBB,0x67,0x63,0x6E,0x0E,0xEC,0xCC,0xDD,0xDC,0x99,0x9F,0xBB,0xB9,0x33,0x3E])
    rom[0x104:0x134] = logo
    title = b"WRLD TEST"
    rom[0x134:0x134 + len(title)] = title
    rom[0x143] = 0x00               # DMG
    rom[0x147] = 0x00               # ROM only
    rom[0x148] = 0x00               # 32 KiB
    rom[0x149] = 0x00               # no RAM
    rom[0x14B] = 0x33
    rom[0x150:0x150 + len(a.code)] = a.code
    # header checksum
    x = 0
    for b in rom[0x134:0x14D]:
        x = (x - b - 1) & 0xFF
    rom[0x14D] = x
    with open(path, "wb") as f:
        f.write(rom)


def make_atari2600(path):
    """4 KiB Atari 2600 cartridge: blue playfield; fire (Z) turns it red."""
    # Code runs at $F000 (offset 0).  TIA registers: COLUBK = $09,
    # INPT4 = $0C (joystick 0 fire, bit 7 low when pressed).
    code = bytes([
        0x78, 0xD8, 0xA2, 0xFF, 0x9A,             # SEI; CLD; LDX #$FF; TXS
        0xA9, 0x00, 0x85, 0x01, 0x85, 0x02,       # LDA #0; STA VBLANK/WSYNC
        0x85, 0x03, 0x85, 0x04, 0x85, 0x05,       # clear TIA registers
        0x85, 0x06, 0x85, 0x07, 0x85, 0x08,
        0x85, 0x09, 0x85, 0x0A, 0x85, 0x0B,
        0xA9, 0x84, 0x85, 0x09,                   # blue background
        # loop ($F021)
        0xA5, 0x0C,                               # LDA INPT4
        0x10, 0x07,                               # BPL pressed
        0xA9, 0x84, 0x85, 0x09,                   # blue
        0x4C, 0x21, 0xF0,                         # JMP loop
        # pressed ($F02C)
        0xA9, 0x46, 0x85, 0x09,                   # red
        0x4C, 0x21, 0xF0,                         # JMP loop
    ])
    rom = bytearray(4096)
    rom[0:len(code)] = code
    struct.pack_into("<HH", rom, 0xFFC, 0xF000, 0xF000)
    with open(path, "wb") as f:
        f.write(rom)


def make_atari800(path):
    """Atari 800 .xex: blue background; fire (Z) turns it red."""
    # Runs at $2000; GTIA COLBK/COLPF registers at $D016-$D01A.
    code = bytes([
        0x78, 0xD8, 0xA2, 0xFF, 0x9A,             # SEI; CLD; LDX #$FF; TXS
        # loop ($2005)
        0xAD, 0x10, 0xD0,                         # LDA TRIG0
        0x29, 0x01,                               # AND #1
        0xF0, 0x04,                               # BEQ pressed
        0xA9, 0x94,                               # blue
        0xD0, 0x02,                               # BNE setcolor
        # pressed ($2010)
        0xA9, 0x46,                               # red
        # setcolor ($2012)
        0x8D, 0x1A, 0xD0, 0x8D, 0x16, 0xD0,
        0x8D, 0x17, 0xD0, 0x8D, 0x18, 0xD0,
        0x8D, 0x19, 0xD0,
        0x4C, 0x05, 0x20,                         # JMP loop
    ])
    header = bytes([0xFF, 0xFF, 0x00, 0x20])
    end = 0x2000 + len(code) - 1
    body = header + struct.pack("<H", end) + code
    with open(path, "wb") as f:
        f.write(body)


def make_atari7800(path):
    """Atari 7800 .a78 cartridge: blue screen; fire (Z) turns it red."""
    code = bytes([
        0x78, 0xD8, 0xA2, 0xFF, 0x9A,             # SEI; CLD; LDX #$FF; TXS
        0xA9, 0x40, 0x85, 0x3C,                   # CTRL = $40 (MARIA on)
        0xA9, 0x84, 0x85, 0x20,                   # BACKGRND = $84
        # loop ($800D)
        0xA5, 0x0C,                               # LDA INPT4 (fire)
        0x10, 0x07,                               # BPL pressed
        0xA9, 0x84, 0x85, 0x20,                   # blue
        0x4C, 0x0D, 0x80,                         # JMP loop
        # pressed ($8018)
        0xA9, 0x46, 0x85, 0x20,                   # red
        0x4C, 0x0D, 0x80,                         # JMP loop
    ])
    rom = bytearray(32768)
    rom[0:len(code)] = code
    struct.pack_into("<HH", rom, 0x7FFC, 0x8000, 0x8000)
    header = bytearray(128)
    header[0] = 0x01
    header[1:10] = b"ATARI7800"
    struct.pack_into(">I", header, 49, len(rom))
    header[54] = 0x00                         # normal (non-banked) cartridge
    header[55] = 1                            # joystick
    header[57] = 0                            # NTSC
    with open(path, "wb") as f:
        f.write(header + rom)


def make_coleco(path, bios_path):
    """Tiny ColecoVision test BIOS + cartridge.

    The BIOS (8 KiB) simply jumps to $8002; the cartridge (8 KiB) sets the
    TMS9918A backdrop colour blue and turns it red while fire (Z) is held.
    Both are written from scratch for the tests and are not a replacement for
    the real ColecoVision BIOS.
    """
    # Z80: DI; LD SP,$7000; JP $8002
    bios = bytearray(8192)
    bios[:8] = bytes([0xF3, 0x31, 0x00, 0x70, 0xC3, 0x02, 0x80, 0x00])
    with open(bios_path, "wb") as f:
        f.write(bios)

    code = bytearray(b"\xAA\x55")             # standard ColecoVision header
    def emit(*b): code.extend(b)
    # Write VDP register 7 = 0x04 (blue backdrop): value then $80|reg, both to $BF
    emit(0x3E, 0x04, 0xD3, 0xBF, 0x3E, 0x87, 0xD3, 0xBF)
    # Write VDP register 1 = 0x40 (display enable)
    emit(0x3E, 0x40, 0xD3, 0xBF, 0x3E, 0x81, 0xD3, 0xBF)
    # Select joystick/fire-left strobe segment.
    emit(0x3E, 0x00, 0xD3, 0xC0)
    loop = len(code)
    emit(0xDB, 0xFC)                          # IN A,($FC)
    emit(0xE6, 0x40)                          # AND #$40 (0 = fire-left pressed)
    emit(0x28, 0x0A)                          # JR Z, pressed
    emit(0x3E, 0x04, 0xD3, 0xBF, 0x3E, 0x87, 0xD3, 0xBF)  # blue backdrop
    emit(0x18, 0x00)                          # JR loop (patched)
    jr1 = len(code) - 1
    pressed = len(code)
    emit(0x3E, 0x08, 0xD3, 0xBF, 0x3E, 0x87, 0xD3, 0xBF)  # red backdrop
    emit(0x18, 0x00)                          # JR loop (patched)
    jr2 = len(code) - 1
    for pos in (jr1, jr2):
        rel = loop - (pos + 1)
        assert -128 <= rel <= 127, rel
        code[pos] = rel & 0xFF
    assert pressed == 0x26, hex(pressed)
    rom = bytearray(8192)
    rom[:len(code)] = code
    with open(path, "wb") as f:
        f.write(rom)


def make_snes(path):
    """Minimal public-domain LoROM test: green backdrop (CGRAM[0] = 0x03E0)."""
    code = bytearray()
    # SEI; LDA #$8F; STA $2100 (force blank); LDA #$E0; STA $2122; LDA #$03; STA $2122;
    # LDA #$0F; STA $2100 (display on, brightness 15); JMP self; RTI
    code += bytes([0x78])
    code += bytes([0xA9, 0x8F, 0x8D, 0x00, 0x21])
    code += bytes([0xA9, 0xE0, 0x8D, 0x22, 0x21])
    code += bytes([0xA9, 0x03, 0x8D, 0x22, 0x21])
    code += bytes([0xA9, 0x0F, 0x8D, 0x00, 0x21])
    loop = 0x8000 + len(code)
    code += bytes([0x4C, loop & 0xFF, loop >> 8])
    rti = 0x8000 + len(code)
    code += bytes([0x40])
    rom = bytearray(0x8000)
    rom[:len(code)] = code
    rom[0x7FC0:0x7FC0 + 21] = b"WRLD TEST SNES".ljust(21, b" ")
    rom[0x7FD5] = 0x20          # LoROM
    rom[0x7FD6] = 0x00          # ROM only
    rom[0x7FD7] = 0x05          # 32 KB
    rom[0x7FD8] = 0x00
    rom[0x7FD9] = 0x01          # NTSC
    rom[0x7FDA] = 0x00
    rom[0x7FDB] = 0x00
    reset = 0x8000
    struct.pack_into("<H", rom, 0x7FF4, rti)    # COP
    struct.pack_into("<H", rom, 0x7FF6, rti)    # BRK
    struct.pack_into("<H", rom, 0x7FF8, rti)    # ABORT
    struct.pack_into("<H", rom, 0x7FFA, rti)    # NMI
    struct.pack_into("<H", rom, 0x7FFC, reset)  # RESET
    struct.pack_into("<H", rom, 0x7FFE, rti)    # IRQ/BRK
    chk = sum(rom) & 0xFFFF
    struct.pack_into("<HH", rom, 0x7FDC, chk ^ 0xFFFF, chk)
    with open(path, "wb") as f:
        f.write(rom)


def main():
    os.makedirs(OUT, exist_ok=True)
    make_nes(os.path.join(OUT, "WRLD Test (NES).nes"))
    make_snes(os.path.join(OUT, "WRLD Test (SNES).sfc"))
    make_gb(os.path.join(OUT, "WRLD Test (GB).gb"))
    make_gba(os.path.join(OUT, "WRLD Test (GBA).gba"))
    make_atari2600(os.path.join(OUT, "WRLD Test (Atari 2600).a26"))
    make_atari800(os.path.join(OUT, "WRLD Test (Atari 800).xex"))
    make_atari7800(os.path.join(OUT, "WRLD Test (Atari 7800).a78"))
    make_coleco(os.path.join(OUT, "WRLD Test (ColecoVision).col"),
                os.path.join(OUT, "WRLD Test BIOS (ColecoVision).rom"))
    with open(os.path.join(OUT, "README.txt"), "w", encoding="utf-8", newline="\n") as f:
        f.write("WRLD test ROMs\n"
                "==============\n\n"
                "These tiny ROMs were written from scratch for THE WRLD OS as\n"
                "public-domain homebrew test images.  They contain no commercial\n"
                "game data.  (The Game Boy image carries the standard header logo\n"
                "bytes required by Game Boy emulators and cartridges.)\n\n"
                "WRLD Test (NES).nes  - blue backdrop with a pulse tone; hold Z (A) for red and a higher tone.\n"
                "WRLD Test (SNES).sfc - green backdrop.\n"
                "WRLD Test (GB).gb    - patterned brick; hold Z (A) to invert shades.\n"
                "WRLD Test (GBA).gba  - blue screen; hold Z (A) for red.\n"
                "WRLD Test (Atari 2600).a26 - blue screen; hold Z (fire) for red.\n"
                "WRLD Test (Atari 800).xex  - blue screen; hold Z (fire) for red.\n"
                "WRLD Test (Atari 7800).a78 - blue screen; hold Z (fire) for red.\n"
                "WRLD Test (ColecoVision).col - blue screen; hold Z (fire) for red.\n"
                "  (ColecoVision needs a BIOS at C:\\WRLD\\BIOS\\coleco.rom; the\n"
                "  included WRLD Test BIOS (ColecoVision).rom only boots the test\n"
                "  cartridge and is not a replacement for the real BIOS.)\n")
    print("wrote test ROMs to", OUT)


if __name__ == "__main__":
    main()
