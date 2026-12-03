# SPDX-License-Identifier: GPL-2.0-only
# Builds gc573d, the GC573 userspace driver. No kernel headers are needed.
CC ?= cc
PKG_CONFIG ?= pkg-config
BUILD ?= .build
CFLAGS ?= -O2 -g
WARNINGS := -std=gnu11 -Wall -Wextra -Werror

PIPEWIRE_CFLAGS := $(shell $(PKG_CONFIG) --cflags libpipewire-0.3)
PIPEWIRE_LIBS := $(shell $(PKG_CONFIG) --libs libpipewire-0.3)

# ../driver holds the register protocol shared with the kernel module; its
# kernel glue and the module build's generated sources are not ours.
PROTOCOL := ../driver
KERNEL_ONLY := gc573_pci.c gc573_capture.c gc573_audio.c
PROTOCOL_SOURCES := $(filter-out $(KERNEL_ONLY) %.mod.c,$(notdir $(wildcard $(PROTOCOL)/*.c)))
DAEMON_SOURCES := $(notdir $(wildcard daemon/*.c))
OBJECTS := $(sort $(PROTOCOL_SOURCES:%.c=$(BUILD)/obj/protocol/%.o) \
	$(DAEMON_SOURCES:%.c=$(BUILD)/obj/daemon/%.o))
COMPILE = $(CC) $(WARNINGS) $(CFLAGS) -I$(PROTOCOL) -Idaemon $(PIPEWIRE_CFLAGS) -pthread -MMD -MP -c -o $@ $<

all: $(BUILD)/gc573d

$(BUILD)/gc573d: $(OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(PIPEWIRE_LIBS) -lm -pthread

$(BUILD)/obj/protocol/%.o: $(PROTOCOL)/%.c
	@mkdir -p $(@D)
	$(COMPILE)

$(BUILD)/obj/daemon/%.o: daemon/%.c
	@mkdir -p $(@D)
	$(COMPILE)

clean:
	rm -rf $(BUILD)/obj $(BUILD)/gc573d

.PHONY: all clean
-include $(OBJECTS:.o=.d)
