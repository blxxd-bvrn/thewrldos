Emulator BIOS files
===================

Put optional emulator firmware here.  The emulator frontends read this
folder as their system directory (/mnt/c/WRLD/BIOS on the Linux layer).

ColecoVision (WRLD ColecoVision / JollyCV)
  Copy your own ColecoVision BIOS (the 8 KiB OS-7 image) to:

      C:\WRLD\BIOS\coleco.rom

  The ColecoVision BIOS is copyrighted and is not included with THE WRLD OS.
  C:\Samples\ROMs\WRLD Test BIOS (ColecoVision).rom is a tiny test-only
  BIOS that boots WRLD Test (ColecoVision).col; it is not a replacement for
  the real BIOS and commercial/homebrew games will not run with it.

Atari 2600 / 5200 / 800 / 7800
  The bundled cores use built-in open Atari OS images (AltirraOS for the
  Atari 800/5200 and the built-in Atari 7800 support) and need no BIOS here.
  An Atari 7800 BIOS is optional; put "7800 BIOS (U).rom" (NTSC) or
  "7800 BIOS (E).rom" (PAL) in this folder if you want to use one.
