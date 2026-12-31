ROOT := ../../..
NDK_LLVM_BIN := $(shell dirname "$$(command -v clang 2>/dev/null)" 2>/dev/null)
ifeq ($(origin CC),default)
CC := $(NDK_LLVM_BIN)/clang
endif

CFLAGS := --target=aarch64-none-elf -std=gnu11 -Os -Wall -Wextra -Werror
CFLAGS += -ffreestanding -nostdlib -fno-builtin -fno-stack-protector
CFLAGS += -fno-pic -fno-pie -mgeneral-regs-only -I$(ROOT)/include -I.
CFLAGS += -MMD -MP

.PHONY: all clean verify

all: module.xox

entry.o: entry.c sm8750_sde_regs.h sde_render_api.h
	$(CC) $(CFLAGS) -c $< -o $@

module.xox: entry.o manifest.json
	python3 $(ROOT)/scripts/elf2xox.py entry.o --manifest manifest.json -o module.xox

verify: module.xox
	python3 $(ROOT)/scripts/xox4_tool.py verify module.xox

clean:
	rm -f entry.o entry.d module.xox

-include entry.d
