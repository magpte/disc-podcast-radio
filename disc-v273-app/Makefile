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
FIIO_DECODER ?= $(THIRD_PARTY)/fiio_decoder

DSEE_INC := -Idsee/kern/include -Idsee/kern/common -Idsee/kern/common/ext80 \
            -Idsee/kern/open/codebook -Idsee/kern/dsx -Idsee/kern/dsx/band \
            -Idsee/kern/dsx/upsample -Idsee/config/include -Idsee/config/probe
DSEE_SRCS := $(shell find dsee/kern dsee/config -name '*.c' | sort)
DSEE_LTO_SRCS := $(filter-out dsee/kern/common/dsee_msa.c,$(DSEE_SRCS))
DSEE_OBJS := $(patsubst dsee/%.c,build/dsee/%.o,$(DSEE_LTO_SRCS)) build/dsee/kern/common/dsee_msa.o
DSEE_CFLAGS := -O2 -flto -fno-math-errno -std=gnu11 -fno-strict-aliasing -ffp-contract=off -w -fno-stack-protector -U_FORTIFY_SOURCE

CPPFLAGS += $(DSEE_INC)
CPPFLAGS += -I$(LVGL)/include -I$(LVGL)/include/lvgl/src
CPPFLAGS += -I$(FREETYPE)/include/freetype2
CPPFLAGS += -I$(LV_DRIVERS) -I$(LV_DRIVERS)/display -I$(LV_DRIVERS)/indev
CPPFLAGS += -I$(TINYALSA)/include/tinyalsa
CPPFLAGS += -I$(DISC_HW)/include -I$(FIIO_DECODER)/include -Iffmpeg42_inc
CPPFLAGS += -D_GNU_SOURCE -DLV_CONF_INCLUDE_SIMPLE -DLV_LVGL_H_INCLUDE_SIMPLE
CPPFLAGS += -DMAKE_SCREEN_RESOLUTION=2 -DMAKE_FBIO_WAITFORVSYNC -DLV_MAKE_BY_MIPS
CFLAGS += -O2 -Wall -Wextra -fno-stack-protector -U_FORTIFY_SOURCE -pthread -MMD -MP
LDLIBS += -pthread -lm -ldl

DYNAMIC_LINKER ?= /lib/ld-linux-mipsn8.so.1
LDFLAGS += -flto -O2 -ffp-contract=off -fno-math-errno -no-pie -Wl,--dynamic-linker=$(DYNAMIC_LINKER)

TARGET := build/podcast_radio
PACKAGE_DIR := build/tfcard/apps/podcast_radio
OBJECTS := build/main.o build/app.o build/audio_out.o build/stream_io.o build/ff_dec.o \
           build/dsee_stage.o $(DSEE_OBJS) \
           build/dyn_libs.o build/util.o build/store.o build/rss_sync.o build/downloader.o \
           build/mp3_seek.o build/hls_demux.o build/radio_relay.o \
           build/pinyin_ime.o build/pod_discover.o build/discover_ui.o \
           build/player.o build/backend.o \
           build/wireless.o build/ui.o build/key_input.o \
           build/screen_control.o build/status_bar.o build/fbdev_disc.o build/fbdev_msa.o build/evdev.o

DISC_HW_LIB := $(DISC_HW)/lib/libdisc_hw.so.1
TINYALSA_LIB := $(TINYALSA)/lib/libtinyalsa.so
LIBS := $(LVGL)/lib/liblvgl.a $(FREETYPE)/lib/libfreetype.a $(DISC_HW_LIB) $(TINYALSA_LIB)

HOST_CC ?= gcc
HOST_CFLAGS := -O1 -g -D_GNU_SOURCE -I. -I$(DISC_HW)/include -fsanitize=address,undefined -Wall -Wextra -Werror -pthread
HOST_LDFLAGS := -fsanitize=address,undefined -pthread -ldl -lm

.PHONY: all package clean test-host

all: $(TARGET)

package: $(TARGET) app.json icon.png wifi_ctl.sh bt_ctl.sh
	mkdir -p $(PACKAGE_DIR)
	install -m 0755 $(TARGET) $(PACKAGE_DIR)/podcast_radio
	install -m 0755 $(DISC_HW_LIB) $(PACKAGE_DIR)/libdisc_hw.so.1
	install -m 0755 wifi_ctl.sh $(PACKAGE_DIR)/wifi_ctl.sh
	install -m 0755 bt_ctl.sh $(PACKAGE_DIR)/bt_ctl.sh
	install -m 0644 app.json $(PACKAGE_DIR)/app.json
	install -m 0644 icon.png $(PACKAGE_DIR)/icon.png

$(TARGET): $(OBJECTS) $(LIBS) Makefile
	$(CC) $(LDFLAGS) -Wl,-rpath,'$$ORIGIN' $(OBJECTS) $(LIBS) $(LDLIBS) -o $@

build/%.o: %.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

build/dsee/kern/common/dsee_msa.o: dsee/kern/common/dsee_msa.c dsee/kern/common/dsee_msa.h
	@mkdir -p $(dir $@)
	$(CC) $(DSEE_INC) -D_GNU_SOURCE -O2 -march=mips32r5 -mmsa -fno-tree-vectorize -fno-lto -fno-math-errno -std=gnu11 -fno-strict-aliasing -ffp-contract=off -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -c $< -o $@

build/dsee/%.o: dsee/%.c
	@mkdir -p $(dir $@)
	$(CC) $(DSEE_INC) -D_GNU_SOURCE $(DSEE_CFLAGS) -c $< -o $@

build/fbdev_disc.o: fbdev_disc.c fbdev_msa.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -fno-lto -c $< -o $@

build/fbdev_msa.o: fbdev_msa.c fbdev_msa.h | build
	$(CC) -D_GNU_SOURCE -O2 -march=mips32r5 -mmsa -fno-tree-vectorize -fno-lto -Wall -Wextra -Werror -fno-stack-protector -U_FORTIFY_SOURCE -c $< -o $@

build/evdev.o: $(LV_DRIVERS)/indev/evdev.c | build
	$(CC) $(CPPFLAGS) $(filter-out -Wextra,$(CFLAGS)) -c $< -o $@

build:
	mkdir -p $@

test-host: | build
	$(HOST_CC) $(HOST_CFLAGS) tests/test_stream_io.c tests/test_stub_log.c \
		stream_io.c dyn_libs.c util.c mp3_seek.c $(HOST_LDFLAGS) -o build/test_stream_io
	$(HOST_CC) $(HOST_CFLAGS) tests/test_store_rss.c tests/test_stub_log.c \
		store.c rss_sync.c dyn_libs.c util.c $(HOST_LDFLAGS) -o build/test_store_rss
	$(HOST_CC) $(HOST_CFLAGS) tests/test_mp3_hls.c tests/test_stub_log.c \
		mp3_seek.c hls_demux.c radio_relay.c stream_io.c rss_sync.c store.c dyn_libs.c util.c \
		$(HOST_LDFLAGS) -o build/test_mp3_hls
	$(HOST_CC) $(HOST_CFLAGS) tests/test_downloader.c tests/test_stub_log.c \
		downloader.c store.c dyn_libs.c util.c $(HOST_LDFLAGS) -o build/test_downloader
	$(HOST_CC) $(HOST_CFLAGS) tests/test_discover_pinyin.c tests/test_stub_log.c \
		pinyin_ime.c pod_discover.c rss_sync.c store.c dyn_libs.c util.c \
		$(HOST_LDFLAGS) -o build/test_discover_pinyin
	$(HOST_CC) -O1 -g -D_GNU_SOURCE -I. $(DSEE_INC) -std=gnu11 -fno-strict-aliasing -ffp-contract=off \
		-fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror \
		-c dsee_stage.c -o build/test_dsee_stage_impl.o
	$(HOST_CC) -O1 -g -D_GNU_SOURCE -I. $(DSEE_INC) -std=gnu11 -fno-strict-aliasing -ffp-contract=off \
		-fsanitize=address,undefined -fno-sanitize-recover=undefined -Wall -Wextra -Werror \
		-c tests/test_dsee_stage.c -o build/test_dsee_stage_main.o
	$(HOST_CC) -O1 -g -D_GNU_SOURCE $(DSEE_INC) -std=gnu11 -fno-strict-aliasing -ffp-contract=off \
		-fsanitize=address,undefined -fno-sanitize-recover=undefined -w \
		build/test_dsee_stage_main.o build/test_dsee_stage_impl.o $(DSEE_SRCS) -lm -o build/test_dsee_stage
	python3 tests/run_host_tests.py build

clean:
	rm -rf build

-include $(OBJECTS:.o=.d)
