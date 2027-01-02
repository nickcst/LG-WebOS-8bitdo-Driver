# Cross-compiles static binaries with zig (pip install ziglang, or a zig on the PATH).
ZIG     ?= $(shell command -v zig >/dev/null 2>&1 && echo zig || echo python3 -m ziglang)
ARES_PACKAGE ?= npx -y -p @webos-tools/cli@3.2.6 ares-package
VERSION ?= 1.17.0
CFLAGS   = -std=gnu11 -O2 -Wall -Wextra -Wno-gnu-variable-sized-type-not-at-end -static -s -DVERSION='"$(VERSION)"'

all: bin/8bitdo-driver-armv7 bin/8bitdo-driver-aarch64

# Soft-float and static, so it runs on any ARMv7 or newer userspace.
bin/8bitdo-driver-armv7: src/8bitdo-driver.c Makefile
	@mkdir -p bin
	$(ZIG) cc -target arm-linux-musleabi -mcpu=generic+v7a $(CFLAGS) -o $@ $<

bin/8bitdo-driver-aarch64: src/8bitdo-driver.c Makefile
	@mkdir -p bin
	$(ZIG) cc -target aarch64-linux-musl $(CFLAGS) -o $@ $<

# The settings app, with the driver inside. Needs Node.js.
APPFILES = $(wildcard app/*) install.sh uninstall.sh 8bitdo-start
IPK = dist/8bitdo-driver-$(VERSION).ipk
ipk: $(IPK)
$(IPK): all $(APPFILES)
	rm -rf build/app build/ipk
	mkdir -p build/app/driver build/ipk dist
	cp app/* build/app/
	cp -r install.sh uninstall.sh 8bitdo-start bin build/app/driver/
	sed -i.bak 's/"version": "0.0.0"/"version": "$(VERSION)"/' build/app/appinfo.json
	echo 'var BUNDLED_VERSION = "$(VERSION)";' > build/app/version.js
	node -p '"var OLD_CSS = " + JSON.stringify(fs.readFileSync("app/style.css", "utf8")) + ";"' >> build/app/version.js
	rm build/app/*.bak
	$(ARES_PACKAGE) --no-minify -o build/ipk build/app
	rm -f dist/*.ipk
	mv build/ipk/*.ipk $@

build/e2e: tests/e2e.c
	@mkdir -p build
	$(ZIG) cc -target aarch64-linux-musl -std=gnu11 -O1 -Wall -static -o $@ $<

# See README for the tools this needs; downloads an Ubuntu arm64 kernel.
test: all build/e2e
	sh tests/run-vm.sh

# Needs Node.js with playwright and its Chromium.
test-app: ipk
	mkdir -p build/native
	$(ZIG) cc $(CFLAGS) -o build/native/8bitdo-driver src/8bitdo-driver.c
	node tests/app-test.js
	grep -q "$(IPK)" README.md      # the download link
	sh tests/install-app-test.sh

clean:
	rm -rf build

.PHONY: all ipk test test-app clean
