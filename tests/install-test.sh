#!/bin/sh
# Installer round trip; run inside the test VM by run-vm.sh with /repo holding the project.
D=/var/lib/webosbrew/8bitdo
H=/var/lib/webosbrew/init.d/50-8bitdo-driver
fail=0
check() { if eval "$2"; then echo "ok    $1"; else echo "FAIL  $1"; fail=1; fi; }
up() { pidof 8bitdo-driver >/dev/null; }

check "refuses a TV without Homebrew Channel" '! sh /repo/install.sh 2>/dev/null'
mkdir -p /var/lib/webosbrew/init.d
touch /var/lib/webosbrew/init.d/48-ultimate2c-bridge
sh /repo/install.sh > /tmp/out 2>&1; rc=$?
cat /tmp/out
check "installs" '[ $rc = 0 ] && up && [ -x $D/8bitdo-driver ]'
check "warns about a competing driver" 'grep -q "WARNING.*48-ultimate2c" /tmp/out'
kill "$(pidof 8bitdo-driver)"; sleep 1
check "boot hook starts it" '! up && $H && sleep 1 && up'
sh /repo/install.sh -- --no-rumble --id 1234:abcd > /dev/null 2>&1
check "update with options" 'tr "\0" " " < /proc/$(pidof 8bitdo-driver)/cmdline | grep -q -- "--no-rumble --id 1234:abcd"'
check "only one instance" '[ $(pidof 8bitdo-driver | wc -w) = 1 ]'
check "rejects shell characters in options" '! sh /repo/install.sh -- "x;reboot" 2>/dev/null'
sh /repo/uninstall.sh
check "uninstalls" '! up && [ ! -e $D ] && [ ! -e $H ]'
[ $fail = 0 ] && echo "INSTALL PASSED" || echo "INSTALL FAILED"
