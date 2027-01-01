#!/bin/sh
# Boot an ARM64 Linux VM per driver binary and run tests/e2e.c in it.
# KROOT may point at already unpacked Ubuntu arm64 kernel, modules and busybox-static packages.
set -e
cd "$(dirname "$0")/.."
KVER=${KVER:-6.8.0-163}
POOL=http://ports.ubuntu.com/ubuntu-ports/pool/main
KROOT=${KROOT:-build/kroot-$KVER}
B=build/vm-$KVER               # so that runs with different kernels do not get in each other's way
mkdir -p "$B"
if [ ! -d "$KROOT" ]; then
	mkdir -p $B/debs
	for f in l/linux/linux-image-unsigned-$KVER-generic_$KVER.${KVER##*-}_arm64.deb \
	         l/linux/linux-modules-$KVER-generic_$KVER.${KVER##*-}_arm64.deb \
	         l/linux/linux-modules-extra-$KVER-generic_$KVER.${KVER##*-}_arm64.deb \
	         b/busybox/busybox-static_1.36.1-6ubuntu3.1_arm64.deb; do
		curl -sSf -o "$B/debs/$(basename "$f")" "$POOL/$f"
		dpkg-deb -x "$B/debs/$(basename "$f")" "$KROOT"
	done
fi
R=$B/initramfs
rm -rf $R
M=$R/lib/modules/$KVER-generic
mkdir -p $R/bin $R/dev $R/proc $R/sys $R/tmp $M
SRC=$KROOT/lib/modules/$KVER-generic
for m in usbip-core vhci-hcd hid usbhid hid-generic ff-memless xpad joydev; do
	f=$(find "$SRC" -name "$m.ko*")
	case $f in *.zst) zstd -dqf "$f" -o "$M/$m.ko" ;; ?*) cp "$f" "$M/$m.ko" ;; esac    # may be built in
done
cp "$SRC/modules.order" "$SRC/modules.builtin" "$M/"
depmod -b $R "$KVER-generic"
cp "$(find "$KROOT" -name busybox -type f)" build/e2e bin/8bitdo-driver-* $R/bin/
mkdir $R/repo
cp -r install.sh uninstall.sh 8bitdo-start bin tests $R/repo/
mkdir -p $R/usr/bin
cat > $R/usr/bin/luna-send <<'LUNA'
#!/bin/sh
case "$*" in *registerRemoteKeyboard*) touch /tmp/ime; exec tail -n 1 -f /tmp/ime ;;
*getForegroundAppInfo*) touch /tmp/front; exec tail -n 1 -f /tmp/front ;;
*defaultApps*) touch /tmp/home; exec tail -n 1 -f /tmp/home ;;
*getPowerState*) touch /tmp/power; exec tail -n 1 -f /tmp/power ;; esac
echo "$*" >> /tmp/luna
case "$*" in
*launchDefaultApp*) [ -e /tmp/luna-no-default ] &&
	echo '{"returnValue":false,"errorCode":1,"errorText":"no default app is set for the category"}' && exit ;;
esac
echo '{"returnValue":true}'
LUNA
chmod +x $R/usr/bin/luna-send
cat > $R/init <<'INIT'
#!/bin/busybox sh
/bin/busybox --install -s /bin
export PATH=/bin
mount -t proc p /proc; mount -t sysfs s /sys; mount -t devtmpfs d /dev
mkdir -p /dev/pts; mount -t devpts p /dev/pts
for m in vhci-hcd usbhid hid-generic; do modprobe $m; done
read -r line < /proc/cmdline
bin=${line##*drv=}
case $line in
*part=main*) e2e /bin/$bin ;;
*part=tv*) e2e /bin/$bin tv ;;
*part=apps*) e2e /bin/$bin apps ;;
*) e2e /bin/$bin restart; sh /repo/tests/install-test.sh ;;
esac
poweroff -f
INIT
chmod +x $R/init
(cd $R && find . | cpio -o -H newc --quiet | gzip -1) > "$B/initramfs.gz"

for arch in armv7 aarch64; do for part in main tv apps restart; do
	timeout 280 qemu-system-aarch64 -M virt -cpu cortex-a57 -smp 2 -m 512 -nographic -no-reboot \
		-kernel "$(find "$KROOT/boot" -name 'vmlinuz*')" -initrd $B/initramfs.gz \
		-append "console=ttyAMA0 quiet loglevel=3 rdinit=/init part=$part drv=8bitdo-driver-$arch" \
		> $B/$part-$arch.log 2>&1 < /dev/null &
done; done
wait
rc=0
for arch in armv7 aarch64; do for part in main tv apps restart; do
	L=$B/$part-$arch.log
	echo "== $arch, $part: $(grep -a '^E2E' $L || echo 'did not finish')"
	grep -a '^INSTALL' $L || true
	grep -a '^FAIL' $L || true
	grep -aq '^E2E PASSED' $L || rc=1
	[ $part != restart ] || grep -aq '^INSTALL PASSED' $L || rc=1
done; done
exit $rc
