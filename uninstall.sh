#!/bin/sh
# Remove the driver.   From a computer: sh uninstall.sh root@<tv-ip>   On the TV: sh uninstall.sh
set -e
if [ -n "${1:-}" ]; then
	exec ssh "$1" sh -s < "$0"
fi
for d in /var/lib/webosbrew/8bitdo /media/developer/8bitdo /home/root/8bitdo; do
	[ -f "$d/8bitdo-start" ] || continue
	sh "$d/8bitdo-start" stop
	rm -f "$d/8bitdo-driver" "$d/8bitdo-start" "$d/options" "$d/uninstall.sh"
	rmdir "$d" || true
	echo "removed $d"
done
rm -f /var/lib/webosbrew/init.d/50-8bitdo-driver
