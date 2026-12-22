# SPDX-License-Identifier: GPL-3.0-or-later
#   make host      build/host/usbipd            Linux, invented devices
#   make test      host tests under ASan and UBSan
#   make freebsd   build/freebsd/usbipd, usbipd-list and usbipd-claim, run on FreeBSD
#   make ps5       build/ps5/usbipd.elf and usbipd-list.elf (PS5_PAYLOAD_SDK, default ./.sdk, pinned in sdk.lock.json)
#   make ps5-claim CLAIM_SLOT=1-1 CLAIM_ID=1209:0001       build/ps5/usbipd-claim.elf for that one device
# GNU and BSD make both read this file.

CC ?= cc
CFLAGS ?= -O2 -g
WARN = -std=gnu11 -Wall -Wextra -Werror -pthread
INCLUDES = -Isrc/proto -Isrc/util -Isrc/engine -Isrc/server -Isrc/backend -Isrc/ps5

COMMON = src/proto/usbip.c src/util/json.c src/engine/desc.c src/engine/rules.c src/engine/exclude.c \
         src/engine/export.c src/engine/urb.c src/server/workers.c src/server/devices.c src/server/conn.c \
         src/server/control.c src/server/server.c src/main.c
UGEN = src/backend/ugen_scan.c src/backend/ugen.c
HEADERS = src/*/*.h
SANITIZE = -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer

.PHONY: all host asan unit test freebsd ps5 ps5-claim clean
all: host

host: build/host/usbipd
asan: build/asan/usbipd
unit: build/asan/unit

build/host/usbipd: $(COMMON) src/backend/fake.c $(HEADERS) Makefile
	mkdir -p build/host
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) $(COMMON) src/backend/fake.c -o $@

build/asan/usbipd: $(COMMON) src/backend/fake.c $(HEADERS) Makefile
	mkdir -p build/asan
	$(CC) $(SANITIZE) $(WARN) $(INCLUDES) $(COMMON) src/backend/fake.c -o $@

UNIT = tests/unit.c src/proto/usbip.c src/util/json.c src/engine/desc.c src/engine/rules.c src/engine/exclude.c \
       src/engine/export.c src/backend/fake.c

build/asan/unit: $(UNIT) $(HEADERS) Makefile
	mkdir -p build/asan
	$(CC) $(SANITIZE) $(WARN) $(INCLUDES) $(UNIT) -o $@

test: unit asan
	build/asan/unit
	PYTHONDONTWRITEBYTECODE=1 python3 tests/test_server.py build/asan/usbipd

freebsd: build/freebsd/usbipd build/freebsd/usbipd-list build/freebsd/usbipd-claim

build/freebsd/usbipd: $(COMMON) $(UGEN) src/backend/freebsd.c $(HEADERS) Makefile
	mkdir -p build/freebsd
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) $(COMMON) $(UGEN) src/backend/freebsd.c -o $@

LIST = src/ps5/list_main.c src/backend/ugen_scan.c src/util/json.c src/engine/desc.c src/engine/exclude.c

build/freebsd/usbipd-list: $(LIST) tests/list_env_freebsd.c $(HEADERS) Makefile
	mkdir -p build/freebsd
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) $(LIST) tests/list_env_freebsd.c -o $@

CLAIM = src/ps5/claim_main.c $(UGEN) src/util/json.c src/engine/desc.c src/engine/exclude.c

build/freebsd/usbipd-claim: $(CLAIM) src/backend/freebsd.c tests/list_env_freebsd.c $(HEADERS) Makefile
	mkdir -p build/freebsd
	$(CC) $(CFLAGS) $(WARN) $(INCLUDES) $(CLAIM) src/backend/freebsd.c tests/list_env_freebsd.c -o $@

PS5_PAYLOAD_SDK ?= .sdk
PS5_CC = $(PS5_PAYLOAD_SDK)/bin/prospero-clang
PS5_FLAGS = -O2 -g $(WARN) $(INCLUDES) -DUSBIPD_SONY -ffunction-sections -fdata-sections
PS5_LINK = -Wl,--gc-sections -lkernel_sys

ps5: build/ps5/usbipd.elf build/ps5/usbipd-list.elf

build/ps5/usbipd.elf: $(COMMON) $(UGEN) src/backend/sony.c src/ps5/ps5_env.c $(HEADERS) Makefile
	mkdir -p build/ps5
	$(PS5_CC) $(PS5_FLAGS) $(COMMON) $(UGEN) src/backend/sony.c src/ps5/ps5_env.c $(PS5_LINK) -o $@

# The read-only enumeration of plan phase P6: no claim or transfer code is linked into it.
build/ps5/usbipd-list.elf: $(LIST) src/ps5/ps5_env.c $(HEADERS) Makefile
	mkdir -p build/ps5
	$(PS5_CC) $(PS5_FLAGS) $(LIST) src/ps5/ps5_env.c $(PS5_LINK) -o $@

ps5-claim:
	test -n "$(CLAIM_SLOT)" && test -n "$(CLAIM_ID)"
	mkdir -p build/ps5
	$(PS5_CC) $(PS5_FLAGS) '-DCLAIM_SLOT="$(CLAIM_SLOT)"' '-DCLAIM_ID="$(CLAIM_ID)"' $(CLAIM) src/backend/sony.c \
		src/ps5/ps5_env.c $(PS5_LINK) -o build/ps5/usbipd-claim.elf

clean:
	rm -rf build
