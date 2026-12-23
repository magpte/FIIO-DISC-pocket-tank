# pocket-tank for the FiiO SNOWSKY DISC (Ingenic X2000, MIPS32 rel2 LE, hard float)
#
#   make            -> build/pocket_tank
#   make package    -> build/tfcard/apps/pocket_tank/ (copy this folder onto the TF card)
#   make clean
#
# The SDK's bundled toolchain is a Linux x86_64 binary: build inside WSL2.
# Override SDK=/path/to/snowsky_disc_third_party_application if the SDK is not ../sdk.

ifeq ($(OS),Windows_NT)
$(error 工具链是 Linux x86_64 二进制，Windows 原生环境无法编译；请进入 WSL2 后在本目录执行 make（见 README.md）)
endif

SDK ?= ../sdk

TOOLCHAIN := $(SDK)/toolchain/bin/mips-linux-gnu-
ifeq ($(wildcard $(TOOLCHAIN)gcc),)
CROSS_COMPILE ?= mips-linux-gnu-
else
CROSS_COMPILE ?= $(TOOLCHAIN)
endif
CC := $(CROSS_COMPILE)gcc

TINYALSA_DIR := third_party/tinyalsa
DISC_HW_LIB := $(SDK)/lib/libdisc_hw.so.1
TINYALSA_LIB := $(TINYALSA_DIR)/lib/libtinyalsa.so.1.1.1

BUILD := build
OBJ := $(BUILD)/obj
TARGET := $(BUILD)/pocket_tank
PACKAGE_DIR := $(BUILD)/tfcard/apps/pocket_tank

# --- sources -----------------------------------------------------------------
# upstream: the portable core (v0.4.5) - the exact set the firmware builds for
# the round board. p4_tiles.c / render_wide.c / render_big.c / icons_pz.c /
# icons_z.c belong to the big-screen or paged-icon builds and are not built here.
COMMON_NAMES := tank advisor render backgrounds icons vicons icons4 progression setup \
                audio notice sounds battery update wifi_nets advanced shelf boot_show \
                passport link tank_link collection gift sdgift swap jelly octo octopus \
                school piranha_spike lib_thumbs lib_pics xt_notice
LLM_NAMES := q4_model word_tok advisor_core

# upstream: the real touch port, compiled in its host mode (-DTOUCH_PORT_HOST=1)
# and the no-network stubs.
FW_SRC := upstream/firmware_main/touch_port_ft3168.c \
          upstream/firmware_main/net_port_stub.c

# this port: DISC platform layer (display, touch, audio, battery, saves, LLM
# thread, debug log) and the main loop.
PORT_SRC := src/app.c src/audio_port.c src/battery_port.c src/display_port.c \
            src/esp_port.c src/log.c src/main.c src/persist_port.c \
            src/touch_evdev.c src/advisor_llm.c

SRC := $(addprefix upstream/common/,$(addsuffix .c,$(COMMON_NAMES))) \
       $(addprefix upstream/common/llm/,$(addsuffix .c,$(LLM_NAMES))) \
       $(FW_SRC) $(PORT_SRC)
OBJECTS := $(patsubst %.c,$(OBJ)/%.o,$(SRC))

# --- flags -------------------------------------------------------------------
CPPFLAGS += -I src -I src/esp_shim
CPPFLAGS += -I upstream/common -I upstream/common/llm -I upstream/firmware_main
CPPFLAGS += -I $(SDK)/include
CPPFLAGS += -I $(TINYALSA_DIR)/include
CPPFLAGS += -D_GNU_SOURCE -DTANK_ROUND -DTOUCH_PORT_HOST=1
CPPFLAGS += -DPT_VERSION='"disc-v1"'

# -Uunix: upstream progression.h names a parameter `unix`, which GNU-mode gcc
# would otherwise macro-expand to 1.
CFLAGS += -std=gnu11 -Uunix -O2 -fno-fast-math -pthread -MMD -MP
CFLAGS += -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers

# The firmware's loader is the nan2008 one; like the stock apps stay non-PIE.
DYNAMIC_LINKER ?= /lib/ld-linux-mipsn8.so.1
LDFLAGS += -no-pie -Wl,--dynamic-linker=$(DYNAMIC_LINKER) -Wl,-rpath,'$$ORIGIN'
LDLIBS += -pthread -lm -ldl

# --- rules -------------------------------------------------------------------
.PHONY: all package clean check

all: $(TARGET)

$(TARGET): $(OBJECTS) $(DISC_HW_LIB) $(TINYALSA_LIB) Makefile
	$(CC) $(LDFLAGS) $(OBJECTS) $(DISC_HW_LIB) $(TINYALSA_LIB) $(LDLIBS) -o $@

$(OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

# hash tables / palette lookups in vicons.c are sensitive to FP contraction
$(OBJ)/upstream/common/vicons.o: CFLAGS += -ffp-contract=off

# --- TF card package ---------------------------------------------------------
# The card is FAT/exFAT: no symlinks, so libtinyalsa is installed under its
# SONAME (libtinyalsa.so.1) as a real file, next to libdisc_hw.so.1; the
# executable finds both through its $ORIGIN rpath.
package: $(TARGET) app.json icon.png
	rm -rf $(PACKAGE_DIR)
	mkdir -p $(PACKAGE_DIR)
	install -m 0755 $(TARGET) $(PACKAGE_DIR)/pocket_tank
	install -m 0644 $(DISC_HW_LIB) $(PACKAGE_DIR)/libdisc_hw.so.1
	install -m 0644 $(TINYALSA_LIB) $(PACKAGE_DIR)/libtinyalsa.so.1
	install -m 0644 app.json $(PACKAGE_DIR)/app.json
	install -m 0644 icon.png $(PACKAGE_DIR)/icon.png
	install -m 0644 debug.cfg.example $(PACKAGE_DIR)/debug.cfg.example
	install -m 0644 upstream/model/model_q4.bin $(PACKAGE_DIR)/model_q4.bin
	install -m 0644 upstream/model/tokenizer.bin $(PACKAGE_DIR)/tokenizer.bin
	install -m 0644 upstream/assets/sounds.bin $(PACKAGE_DIR)/sounds.bin
	@echo "package ready: $(PACKAGE_DIR)"

# sanity: object list must exist (fails loudly if a source went missing)
check:
	@for f in $(SRC); do test -f $$f || { echo "missing source: $$f"; exit 1; }; done
	@echo "sources ok: $(words $(SRC)) files"

clean:
	rm -rf $(BUILD)

-include $(OBJECTS:.o=.d)
