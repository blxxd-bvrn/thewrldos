# Vendored JollyCV libretro core sources (relative to samples/linux-emu/jollycv).
JOLLYCV_SOURCES := $(JOLLYCV_DIR)/libretro/libretro.c \
    $(JOLLYCV_DIR)/libretro/md5.c \
    $(JOLLYCV_DIR)/deps/speex/resample.c \
    $(JOLLYCV_DIR)/src/m6502/m6502.c \
    $(JOLLYCV_DIR)/src/z80/z80.c \
    $(JOLLYCV_DIR)/src/jcv_coleco.c \
    $(JOLLYCV_DIR)/src/jcv_crvision.c \
    $(JOLLYCV_DIR)/src/jcv_db.c \
    $(JOLLYCV_DIR)/src/jcv_m6502.c \
    $(JOLLYCV_DIR)/src/jcv_mixer.c \
    $(JOLLYCV_DIR)/src/jcv_myvision.c \
    $(JOLLYCV_DIR)/src/jcv_serial.c \
    $(JOLLYCV_DIR)/src/jcv_z80.c \
    $(JOLLYCV_DIR)/src/jollycv.c \
    $(JOLLYCV_DIR)/src/ay38910.c \
    $(JOLLYCV_DIR)/src/sn76489.c \
    $(JOLLYCV_DIR)/src/tms9918.c \
    $(JOLLYCV_DIR)/src/eep24cxx.c
