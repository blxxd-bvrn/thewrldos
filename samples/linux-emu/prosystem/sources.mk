# Vendored ProSystem libretro core sources (relative to samples/linux-emu/prosystem).
PROSYSTEM_SOURCES := $(PROSYSTEM_DIR)/core/libretro.c \
    $(PROSYSTEM_DIR)/core/Bios.c \
    $(PROSYSTEM_DIR)/core/BupChip.c \
    $(PROSYSTEM_DIR)/core/Cartridge.c \
    $(PROSYSTEM_DIR)/core/Database.c \
    $(PROSYSTEM_DIR)/core/Hash.c \
    $(PROSYSTEM_DIR)/core/Maria.c \
    $(PROSYSTEM_DIR)/core/Memory.c \
    $(PROSYSTEM_DIR)/core/Palette.c \
    $(PROSYSTEM_DIR)/core/Pokey.c \
    $(PROSYSTEM_DIR)/core/ProSystem.c \
    $(PROSYSTEM_DIR)/core/Region.c \
    $(PROSYSTEM_DIR)/core/Riot.c \
    $(PROSYSTEM_DIR)/core/Sally.c \
    $(PROSYSTEM_DIR)/core/Tia.c \
    $(PROSYSTEM_DIR)/bupboop/coretone/channel.c \
    $(PROSYSTEM_DIR)/bupboop/coretone/coretone.c \
    $(PROSYSTEM_DIR)/bupboop/coretone/music.c \
    $(PROSYSTEM_DIR)/bupboop/coretone/sample.c \
    $(PROSYSTEM_DIR)/libretro-common/compat/compat_posix_string.c \
    $(PROSYSTEM_DIR)/libretro-common/compat/compat_strcasestr.c \
    $(PROSYSTEM_DIR)/libretro-common/compat/compat_snprintf.c \
    $(PROSYSTEM_DIR)/libretro-common/compat/compat_strl.c \
    $(PROSYSTEM_DIR)/libretro-common/compat/fopen_utf8.c \
    $(PROSYSTEM_DIR)/libretro-common/encodings/encoding_utf.c \
    $(PROSYSTEM_DIR)/libretro-common/file/file_path.c \
    $(PROSYSTEM_DIR)/libretro-common/file/file_path_io.c \
    $(PROSYSTEM_DIR)/libretro-common/streams/file_stream.c \
    $(PROSYSTEM_DIR)/libretro-common/streams/file_stream_transforms.c \
    $(PROSYSTEM_DIR)/libretro-common/string/stdstring.c \
    $(PROSYSTEM_DIR)/libretro-common/time/rtime.c \
    $(PROSYSTEM_DIR)/libretro-common/vfs/vfs_implementation.c
