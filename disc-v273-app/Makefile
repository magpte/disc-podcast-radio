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
LDFLAGS += -no-pie -Wl,--dynamic-linker=$(DYNAMIC_LINKER)

TARGET := build/podcast_radio
PACKAGE_DIR := build/tfcard/apps/podcast_radio
OBJECTS := build/main.o build/app.o build/audio_out.o build/stream_io.o build/ff_dec.o \
           build/player.o build/backend.o \
           build/wireless.o build/ui.o build/key_input.o \
           build/screen_control.o build/status_bar.o build/fbdev.o build/evdev.o

DISC_HW_LIB := $(DISC_HW)/lib/libdisc_hw.so.1
TINYALSA_LIB := $(TINYALSA)/lib/libtinyalsa.so
LIBS := $(LVGL)/lib/liblvgl.a $(FREETYPE)/lib/libfreetype.a $(DISC_HW_LIB) $(TINYALSA_LIB)

.PHONY: all package clean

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

build/fbdev.o: $(LV_DRIVERS)/display/fbdev.c | build
	$(CC) $(CPPFLAGS) $(filter-out -Wextra,$(CFLAGS)) -c $< -o $@

build/evdev.o: $(LV_DRIVERS)/indev/evdev.c | build
	$(CC) $(CPPFLAGS) $(filter-out -Wextra,$(CFLAGS)) -c $< -o $@

build:
	mkdir -p $@

clean:
	rm -rf build

-include $(OBJECTS:.o=.d)
