#!/bin/sh
# Install (or update) the settings app on the TV:  sh install-app.sh root@<tv-ip>
set -e
cd "$(dirname "$0")"
[ -n "${1:-}" ] || { echo "usage: sh install-app.sh root@<tv-ip>" >&2; exit 2; }
set -- "$1" dist/8bitdo-driver-*.ipk
[ $# = 2 ] && [ -f "$2" ] || { echo "expected one dist/8bitdo-driver-<version>.ipk" >&2; exit 1; }
IPK=$2
echo "Installing $IPK"

ssh "$1" 'F=/tmp/8bitdo-driver.ipk; L=/tmp/8bitdo-app.log
	cat > $F || exit 1
	luna-send-pub -i "luna://com.webos.appInstallService/dev/install" \
		"{\"id\":\"com.ares.defaultName\",\"ipkUrl\":\"$F\",\"subscribe\":true}" > $L 2>&1 </dev/null &
	pid=$! rc=1 n=0
	while [ $n -lt 60 ]; do
		n=$((n + 1)); sleep 1
		if grep -Eq "\"returnValue\": *false|\"errorCode\": *-?[1-9]" $L; then break; fi
		if grep -Eq "\"statusValue\": *30" $L; then rc=0; break; fi
		kill -0 $pid 2>/dev/null || break
	done
	kill $pid 2>/dev/null
	if [ $rc = 0 ]; then echo "Installed. Open \"8BitDo Driver\" on the TV."
	else echo "The TV did not install the app:" >&2; cat $L >&2; fi
	rm -f $F $L
	exit $rc' < "$IPK"
