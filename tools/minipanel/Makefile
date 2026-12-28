# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-compile vdminipanel for ARMv7 Kindle (Cortex-A9, zero hardware SDIV/UDIV).
# Expected build environment: vdcross-legacy:gcc5-glibc219 on build host.

CROSS ?= arm-linux-gnueabihf-
CC := $(CROSS)gcc
OBJDUMP := $(CROSS)objdump
STRIP := $(CROSS)strip

FBINK_DIR ?= $(WORK)/rel-2025-build/fbink-build
FBINK_LIB ?= $(FBINK_DIR)/Release/libfbink.a

ARCH_FLAGS := -mcpu=cortex-a9 -ffunction-sections -fdata-sections
OUR_CFLAGS := -O2 -std=gnu99 -Wall -Wextra -Werror $(ARCH_FLAGS) \
              -D_FILE_OFFSET_BITS=64 -I$(FBINK_DIR) -Ithird_party/sqlite -Ithird_party/crypto
THIRDPARTY_CFLAGS := -O2 -std=gnu99 $(ARCH_FLAGS) -Wno-unused-function -Wno-sign-compare -Wno-missing-field-initializers
SQLITE_CFLAGS := -Os -std=gnu99 $(ARCH_FLAGS) \
                 -DSQLITE_THREADSAFE=0 \
                 -DSQLITE_OMIT_LOAD_EXTENSION \
                 -DSQLITE_OMIT_DEPRECATED \
                 -DSQLITE_OMIT_PROGRESS_CALLBACK \
                 -DSQLITE_OMIT_TRACE \
                 -DSQLITE_OMIT_AUTHORIZATION \
                 -DSQLITE_OMIT_EXPLAIN \
                 -DSQLITE_OMIT_DECLTYPE \
                 -DSQLITE_OMIT_GET_TABLE \
                 -DSQLITE_OMIT_JSON \
                 -DSQLITE_OMIT_TCL_VARIABLE \
                 -DSQLITE_DQS=0 \
                 -DSQLITE_DEFAULT_MEMSTATUS=0 \
                 -DSQLITE_DEFAULT_MMAP_SIZE=0 \
                 -DSQLITE_DEFAULT_CACHE_SIZE=-512 \
                 -DSQLITE_TEMP_STORE=3 \
                 -DSQLITE_MAX_MMAP_SIZE=0 \
                 -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare \
                 -Wno-implicit-fallthrough -Wno-cast-function-type

LDFLAGS := -static -Wl,--gc-sections
LDLIBS := $(FBINK_LIB) -lm

TARGET := vdminipanel
OBJS := vdminipanel.o cover_sqlite.o stb_impl.o sha256.o sqlite3.o

.PHONY: all clean check-idiv

all: $(TARGET)

vdminipanel.o: vdminipanel.c cover_sqlite.h stb_impl.h third_party/crypto/sha256.h
	$(CC) $(OUR_CFLAGS) -c -o $@ vdminipanel.c

cover_sqlite.o: cover_sqlite.c cover_sqlite.h third_party/sqlite/sqlite3.h
	$(CC) $(OUR_CFLAGS) -c -o $@ cover_sqlite.c

stb_impl.o: stb_impl.c stb_impl.h third_party/stb/stb_image.h third_party/stb/stb_image_write.h
	$(CC) $(THIRDPARTY_CFLAGS) -c -o $@ stb_impl.c

sha256.o: third_party/crypto/sha256.c third_party/crypto/sha256.h
	$(CC) $(THIRDPARTY_CFLAGS) -c -o $@ third_party/crypto/sha256.c

sqlite3.o: third_party/sqlite/sqlite3.c third_party/sqlite/sqlite3.h
	$(CC) $(SQLITE_CFLAGS) -c -o $@ third_party/sqlite/sqlite3.c

$(TARGET): $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)
	$(STRIP) --strip-debug $@

check-idiv: $(TARGET)
	@cnt=$$($(OBJDUMP) -d $(TARGET) | grep -cE '\b[su]div\b' || true); \
	echo "IDIV_COUNT=$$cnt"; \
	test "$$cnt" -eq 0

clean:
	rm -f $(TARGET) $(OBJS)
