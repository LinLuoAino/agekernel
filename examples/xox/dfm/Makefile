ROOT := ../../..
NDK_LLVM_BIN := $(shell dirname "$$(command -v clang 2>/dev/null)" 2>/dev/null)
ifeq ($(origin CC),default)
CC := $(NDK_LLVM_BIN)/clang
endif
ifeq ($(origin LD),default)
LD := $(NDK_LLVM_BIN)/ld.lld
endif
SIGNING_KEY ?= $(HOME)/.age/keys/age_ed25519_private.pem

CFLAGS := --target=aarch64-none-elf -std=gnu11 -Os -Wall -Wextra -Werror
CFLAGS += -ffreestanding -nostdlib -fno-builtin -fno-stack-protector
CFLAGS += -fno-pic -fno-pie -I$(ROOT)/include -I.
CFLAGS += -MMD -MP
DFM_TARGET_PID ?= 0
DFM_MODULE_BASE ?= 0
DFM_LOCAL_TEAM ?= 1
CFLAGS += -DDFM_TARGET_PID=$(DFM_TARGET_PID)
CFLAGS += -DDFM_MODULE_BASE=$(DFM_MODULE_BASE)
CFLAGS += -DDFM_LOCAL_TEAM=$(DFM_LOCAL_TEAM)

OBJS := entry.o dfm_core.o dfm_math.o dfm_touch.o dfm_aim.o dfm_esp.o \
        dfm_game.o dfm_misc.o

.PHONY: all clean verify signed host-test

all: module.xox

$(OBJS): %.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

module.o: $(OBJS)
	$(LD) -r $(OBJS) -o $@

module.elf: $(OBJS) module.ld
	$(LD) -nostdlib --build-id=none -T module.ld $(OBJS) -o $@

module.xox: module.o manifest.json
	python3 $(ROOT)/scripts/elf2xox.py module.o --manifest manifest.json \
		-o module.xox

verify: module.xox
	python3 $(ROOT)/scripts/xox4_tool.py verify module.xox

signed: module.xox
	python3 $(ROOT)/scripts/xox4_tool.py sign-ed25519 \
		module.xox $(SIGNING_KEY) -o module.signed.xox

# Host-side validation of the pure logic (no AGE runtime required).
host-test: host_test
	./host_test

host_test: host_test.c dfm_math.c dfm_touch.c dfm_aim.c dfm_esp.c dfm_game.c
	$(CC) -std=gnu11 -O2 -Wall -Wextra -Werror -I. host_test.c \
		dfm_math.c dfm_touch.c dfm_aim.c dfm_esp.c dfm_game.c -lm -o $@

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) module.o module.elf module.xox \
		module.signed.xox host_test

-include $(OBJS:.o=.d)
