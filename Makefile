# Cross-compiles static binaries with zig (pip install ziglang, or a zig on the PATH).
ZIG     ?= $(shell command -v zig >/dev/null 2>&1 && echo zig || echo python3 -m ziglang)
VERSION ?= 1.1.0
CFLAGS   = -std=gnu11 -O2 -Wall -Wextra -Wno-gnu-variable-sized-type-not-at-end -static -s -DVERSION='"$(VERSION)"'

all: bin/8bitdo-driver-armv7 bin/8bitdo-driver-aarch64

# Soft-float and static, so it runs on any ARMv7 or newer userspace.
bin/8bitdo-driver-armv7: src/8bitdo-driver.c Makefile
	@mkdir -p bin
	$(ZIG) cc -target arm-linux-musleabi -mcpu=generic+v7a $(CFLAGS) -o $@ $<

bin/8bitdo-driver-aarch64: src/8bitdo-driver.c Makefile
	@mkdir -p bin
	$(ZIG) cc -target aarch64-linux-musl $(CFLAGS) -o $@ $<

build/e2e: tests/e2e.c
	@mkdir -p build
	$(ZIG) cc -target aarch64-linux-musl -std=gnu11 -O1 -Wall -static -o $@ $<

# See README for the tools this needs; downloads an Ubuntu arm64 kernel.
test: all build/e2e
	sh tests/run-vm.sh

clean:
	rm -rf build

.PHONY: all test clean
