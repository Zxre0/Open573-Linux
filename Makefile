# SPDX-License-Identifier: GPL-2.0-only
# Builds gc573d, the GC573 userspace driver. No kernel headers are needed.
CC ?= cc
PKG_CONFIG ?= pkg-config
BUILD ?= .build
CFLAGS ?= -O2 -g
WARNINGS := -std=gnu11 -Wall -Wextra -Werror

PIPEWIRE_CFLAGS := $(shell $(PKG_CONFIG) --cflags libpipewire-0.3)
PIPEWIRE_LIBS := $(shell $(PKG_CONFIG) --libs libpipewire-0.3)

# driver/ holds the register protocol shared with the tests.
SOURCES := $(sort $(wildcard driver/*.c) $(wildcard daemon/*.c))
OBJECTS := $(patsubst %.c,$(BUILD)/obj/%.o,$(SOURCES))

all: $(BUILD)/gc573d

$(BUILD)/gc573d: $(OBJECTS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(PIPEWIRE_LIBS) -lm -pthread

$(BUILD)/obj/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(WARNINGS) $(CFLAGS) -Idriver -Idaemon $(PIPEWIRE_CFLAGS) -pthread -MMD -MP -c -o $@ $<

clean:
	rm -rf $(BUILD)/obj $(BUILD)/gc573d

.PHONY: all clean
-include $(OBJECTS:.o=.d)
