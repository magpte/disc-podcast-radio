ifeq ($(OS),Windows_NT)
$(error Build must run inside WSL/Linux)
endif

SDK_ROOT ?= $(HOME)/snowsky_disc_sdk
THIRD_PARTY := $(SDK_ROOT)/third_party

TOOLCHAIN := $(SDK_ROOT)/toolchain/bin/mips-linux-gnu-
ifeq ($(wildcard $(TOOLCHAIN)gcc),)
CROSS_COMPILE ?= mips-linux-gnu-
else
CROSS_COMPILE ?= $(TOOLCHAIN)
endif
CC := $(CROSS_COMPILE)gcc

LVGL ?= $(THIRD_PARTY)/lvgl
FREETYPE ?= $(THIRD_PARTY)/freetype
LV_DRIVERS ?= $(THIRD_PARTY)/lv_drivers
TINYALSA ?= $(THIRD_PARTY)/tinyalsa
DISC_HW ?= $(SDK_ROOT)

DSEE_DIR := ../dsee
DSEE_INC := -I$(DSEE_DIR)/kern/include \
            -I$(DSEE_DIR)/kern/common \
            -I$(DSEE_DIR)/kern/common/ext80 \
            -I$(DSEE_DIR)/kern/open/codebook \
            -I$(DSEE_DIR)/kern/dsx \
            -I$(DSEE_DIR)/kern/dsx/band \
            -I$(DSEE_DIR)/kern/dsx/upsample \
            -I$(DSEE_DIR)/config/include \
            -I$(DSEE_DIR)/config/probe

DSEE_SRCS := $(shell find $(DSEE_DIR)/kern $(DSEE_DIR)/config -name '*.c' | sort)
DSEE_LTO_SRCS := $(filter-out $(DSEE_DIR)/kern/common/dsee_msa.c,$(DSEE_SRCS))
DSEE_OBJS := $(patsubst $(DSEE_DIR)/%.c,build/dsee/%.o,$(DSEE_LTO_SRCS)) build/dsee/kern/common/dsee_msa.o

CPPFLAGS += $(DSEE_INC)
CPPFLAGS += -I$(LVGL)/include -I$(LVGL)/include/lvgl/src
CPPFLAGS += -I$(FREETYPE)/include/freetype2
CPPFLAGS += -I$(LV_DRIVERS) -I$(LV_DRIVERS)/display -I$(LV_DRIVERS)/indev
CPPFLAGS += -I$(TINYALSA)/include/tinyalsa
CPPFLAGS += -I$(DISC_HW)/include -I..
CPPFLAGS += -D_GNU_SOURCE -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE
CPPFLAGS += -DMAKE_SCREEN_RESOLUTION=2 -DMAKE_FBIO_WAITFORVSYNC -DLV_MAKE_BY_MIPS

CFLAGS := -O2 -DDSEE_PROFILE_STAGES -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -pthread -MMD -MP
DSEE_CFLAGS := -O2 -flto -fno-math-errno -DDSEE_PROFILE_STAGES -std=gnu11 -fno-strict-aliasing -ffp-contract=off -w -fno-stack-protector -U_FORTIFY_SOURCE
LDLIBS += -pthread -lm -ldl

DYNAMIC_LINKER ?= /lib/ld-linux-mipsn8.so.1
LDFLAGS += -flto -O2 -ffp-contract=off -fno-math-errno -no-pie -Wl,--dynamic-linker=$(DYNAMIC_LINKER)

TARGET := build/dsee_bench
MIPS_CLI_TARGET := build/dsee_bench_mips_cli
PACKAGE_DIR := build/tfcard/apps/dsee_bench
OBJECTS := build/dsee_bench.o build/msa_probe.o build/madd4_probe.o build/fbdev_disc.o build/fbdev_msa.o build/evdev.o $(DSEE_OBJS)

DISC_HW_LIB := $(DISC_HW)/lib/libdisc_hw.so.1
TINYALSA_LIB := $(TINYALSA)/lib/libtinyalsa.so
LIBS := $(LVGL)/lib/liblvgl.a $(FREETYPE)/lib/libfreetype.a $(DISC_HW_LIB) $(TINYALSA_LIB)

HOST_CC ?= gcc
HOST_TARGET := build/dsee_bench_host
HOST_SAN_TARGET := build/dsee_bench_host_san
HOST_COMMON := -D_GNU_SOURCE -DDSEE_BENCH_HOST -DDSEE_PROFILE_STAGES $(DSEE_INC) -std=gnu11 -ffp-contract=off -fno-strict-aliasing

.PHONY: all package mips-cli host host-san clean

all: $(TARGET)

mips-cli: $(DSEE_OBJS) build/msa_probe.o build/madd4_probe.o dsee_bench.c | build
	$(CC) -D_GNU_SOURCE -DDSEE_BENCH_HOST -DDSEE_PROFILE_STAGES $(DSEE_INC) -O2 -fno-lto -ffp-contract=off -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -c dsee_bench.c -o build/mips_cli_dsee_bench.o
	$(CC) $(LDFLAGS) build/mips_cli_dsee_bench.o build/msa_probe.o build/madd4_probe.o $(DSEE_OBJS) -lm -o $(MIPS_CLI_TARGET)

package: $(TARGET) app.json icon.png
	mkdir -p $(PACKAGE_DIR)
	install -m 0755 $(TARGET) $(PACKAGE_DIR)/dsee_bench
	install -m 0644 $(DISC_HW_LIB) $(PACKAGE_DIR)/libdisc_hw.so.1
	install -m 0644 app.json $(PACKAGE_DIR)/app.json
	install -m 0644 icon.png $(PACKAGE_DIR)/icon.png

$(TARGET): $(OBJECTS) $(LIBS) Makefile
	$(CC) $(LDFLAGS) -Wl,-rpath,'$$ORIGIN' $(OBJECTS) $(LIBS) $(LDLIBS) -o $@

build/dsee_bench.o: dsee_bench.c msa_probe.h madd4_probe.h $(DSEE_DIR)/kern/common/dsee_prof.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fno-lto -ffp-contract=off -c $< -o $@

build/msa_probe.o: msa_probe.c msa_probe.h | build
	$(CC) $(DSEE_INC) -D_GNU_SOURCE -O2 -march=mips32r5 -mmsa -fno-tree-vectorize -fno-lto -ffp-contract=off -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -c $< -o $@

build/madd4_probe.o: madd4_probe.c madd4_probe.h | build
	$(CC) $(DSEE_INC) -D_GNU_SOURCE -O2 -march=mips32r2 -mmadd4 -fno-strict-aliasing -fno-lto -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -c $< -o $@

build/dsee/kern/common/dsee_msa.o: $(DSEE_DIR)/kern/common/dsee_msa.c $(DSEE_DIR)/kern/common/dsee_msa.h
	@mkdir -p $(dir $@)
	$(CC) $(DSEE_INC) -D_GNU_SOURCE -O2 -march=mips32r5 -mmsa -fno-tree-vectorize -fno-lto -fno-math-errno -std=gnu11 -fno-strict-aliasing -ffp-contract=off -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -c $< -o $@

build/dsee/%.o: $(DSEE_DIR)/%.c $(DSEE_DIR)/kern/common/dsee_prof.h
	@mkdir -p $(dir $@)
	$(CC) $(DSEE_INC) -D_GNU_SOURCE $(DSEE_CFLAGS) -c $< -o $@

build/fbdev_disc.o: ../fbdev_disc.c ../fbdev_msa.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fno-lto -c $< -o $@

build/fbdev_msa.o: ../fbdev_msa.c ../fbdev_msa.h | build
	$(CC) -D_GNU_SOURCE -O2 -march=mips32r5 -mmsa -fno-tree-vectorize -fno-lto -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -c $< -o $@

build/evdev.o: $(LV_DRIVERS)/indev/evdev.c | build
	$(CC) $(CPPFLAGS) -O2 -Wall -fno-stack-protector -U_FORTIFY_SOURCE -pthread -c $< -o $@

host: | build
	$(HOST_CC) $(HOST_COMMON) -O2 -Wall -Wextra -Werror -c dsee_bench.c -o build/host_dsee_bench.o
	$(HOST_CC) $(HOST_COMMON) -O2 -Wall -Wextra -Werror -c msa_probe.c -o build/host_msa_probe.o
	$(HOST_CC) $(HOST_COMMON) -O2 -Wall -Wextra -Werror -c madd4_probe.c -o build/host_madd4_probe.o
	$(HOST_CC) $(HOST_COMMON) -O2 -w $(DSEE_SRCS) build/host_dsee_bench.o build/host_msa_probe.o build/host_madd4_probe.o -lm -o $(HOST_TARGET)

host-san: | build
	$(HOST_CC) $(HOST_COMMON) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror -c dsee_bench.c -o build/host_san_dsee_bench.o
	$(HOST_CC) $(HOST_COMMON) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror -c msa_probe.c -o build/host_san_msa_probe.o
	$(HOST_CC) $(HOST_COMMON) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror -c madd4_probe.c -o build/host_san_madd4_probe.o
	$(HOST_CC) $(HOST_COMMON) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -w $(DSEE_SRCS) build/host_san_dsee_bench.o build/host_san_msa_probe.o build/host_san_madd4_probe.o -lm -o $(HOST_SAN_TARGET)

build:
	mkdir -p $@

clean:
	rm -rf build

-include $(wildcard build/*.d)
