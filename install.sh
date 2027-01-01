#!/bin/sh
# Install (or update) the driver.
#   From a computer:  sh install.sh root@<tv-ip>
#   On the TV itself: sh install.sh
# Driver options can be given after "--", e.g.  sh install.sh root@tv -- --guide home
# Without "--" an update keeps the options already set; a bare "--" resets them.
set -e
cd "$(dirname "$0")"

HOST=
case "${1:-}" in ""|--) ;; *) HOST=$1; shift ;; esac
KEEP=1
if [ "${1:-}" = "--" ]; then KEEP=; shift; fi
OPTS="$*"
case "$OPTS" in *[!A-Za-z0-9:._\ -]*) echo "bad characters in options: $OPTS" >&2; exit 2 ;; esac

if [ -n "$HOST" ]; then
	ARGS=
	[ -n "$KEEP" ] || ARGS="-- $OPTS"
	# tar over ssh, because the TV's ssh server may lack scp/sftp. Carriage returns are
	# stripped there in case Git for Windows added them to files it already checked out.
	tar cf - install.sh uninstall.sh 8bitdo-start bin | ssh "$HOST" \
		"rm -rf /tmp/8bitdo-install && mkdir /tmp/8bitdo-install && cd /tmp/8bitdo-install &&
		 tar xf - && for f in *.sh 8bitdo-start; do
			tr -d '\\r' < \$f > /tmp/8bitdo-lf && cat /tmp/8bitdo-lf > \$f; done; rm -f /tmp/8bitdo-lf
		 { sh install.sh $ARGS; rc=\$?; cd /; rm -rf /tmp/8bitdo-install; exit \$rc; }"
	exit
fi

[ "$(id -u)" = 0 ] || { echo "must run as root on the TV" >&2; exit 1; }
[ -d /var/lib/webosbrew ] || {
	echo "/var/lib/webosbrew not found. This must run on a TV rooted with Homebrew Channel." >&2; exit 1; }

# Pick a persistent directory that allows executables, and the binary this TV can run.
DIR=
for d in /var/lib/webosbrew/8bitdo /media/developer/8bitdo /home/root/8bitdo; do
	mkdir -p "$d" 2>/dev/null || continue
	for arch in armv7 aarch64; do
		cp "bin/8bitdo-driver-$arch" "$d/8bitdo-driver.new" 2>/dev/null || continue
		chmod 755 "$d/8bitdo-driver.new"
		if v=$("$d/8bitdo-driver.new" --version 2>/dev/null); then DIR=$d; break 2; fi
	done
	rm -f "$d/8bitdo-driver.new"
	rmdir "$d" 2>/dev/null || true
done
[ -n "$DIR" ] || { echo "no driver binary runs on this TV ($(uname -m))" >&2; exit 1; }

[ -z "$KEEP" ] || OPTS=$(cat "$DIR/options" 2>/dev/null || true)
# shellcheck disable=SC2086
"$DIR/8bitdo-driver.new" check $OPTS >/dev/null 2>&1 || {
	rm -f "$DIR/8bitdo-driver.new"; echo "invalid options: $OPTS" >&2; exit 2; }

for other in /var/lib/webosbrew/init.d/*; do
	case "$other" in
	*/00-8bitdo-driver|*/50-8bitdo-driver) ;;
	*8bitdo*|*ultimate2c*)
		echo "WARNING: $other looks like another 8BitDo driver. Two drivers fight over the"
		echo "         adapter: uninstall that one and reboot the TV." ;;
	esac
done

for d in /var/lib/webosbrew/8bitdo /media/developer/8bitdo /home/root/8bitdo; do
	[ -f "$d/8bitdo-start" ] && sh "$d/8bitdo-start" stop
done
mv "$DIR/8bitdo-driver.new" "$DIR/8bitdo-driver"
cp 8bitdo-start uninstall.sh "$DIR/"
chmod 755 "$DIR/8bitdo-start" "$DIR/uninstall.sh"
echo "$OPTS" > "$DIR/options"
mkdir -p /var/lib/webosbrew/init.d
# Homebrew Channel runs everything in init.d at boot, one after the other; names must
# not contain dots.
printf '#!/bin/sh\n[ -x %s ] && %s start\nexit 0\n' "$DIR/8bitdo-start" "$DIR/8bitdo-start" \
	> /var/lib/webosbrew/init.d/00-8bitdo-driver
chmod 755 /var/lib/webosbrew/init.d/00-8bitdo-driver
rm -f /var/lib/webosbrew/init.d/50-8bitdo-driver        # its name before 1.13

"$DIR/8bitdo-start" start
sleep 3
echo "Installed version $v in $DIR"
echo; "$DIR/8bitdo-driver" probe || true
echo; echo "Log (/tmp/8bitdo-driver.log):"; tail -n 20 /tmp/8bitdo-driver.log
