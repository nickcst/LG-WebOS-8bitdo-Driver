#!/bin/sh
# Installer round trip; run inside the test VM by run-vm.sh with /repo holding the project.
D=/var/lib/webosbrew/8bitdo
H=/var/lib/webosbrew/init.d/00-8bitdo-driver
fail=0
check() { if eval "$2"; then echo "ok    $1"; else echo "FAIL  $1"; fail=1; fi; }
up() { pidof 8bitdo-driver >/dev/null; }

check "refuses a TV without Homebrew Channel" '! sh /repo/install.sh 2>/dev/null'
mkdir -p /var/lib/webosbrew/init.d
touch /var/lib/webosbrew/init.d/48-ultimate2c-bridge /var/lib/webosbrew/init.d/50-8bitdo-driver
sh /repo/install.sh > /tmp/out 2>&1; rc=$?
cat /tmp/out
check "installs" '[ $rc = 0 ] && up && [ -x $D/8bitdo-driver ]'
check "warns about a competing driver" 'grep -q "WARNING.*48-ultimate2c" /tmp/out'
kill "$(pidof 8bitdo-driver)"; sleep 1
check "boot hook of older versions is gone" '[ ! -e /var/lib/webosbrew/init.d/50-8bitdo-driver ]'
check "boot hook starts it" '! up && $H && sleep 1 && up'
sh /repo/install.sh -- --no-rumble --id 1234:abcd > /dev/null 2>&1
check "update with options" 'tr "\0" " " < /proc/$(pidof 8bitdo-driver)/cmdline | grep -q -- "--no-rumble --id 1234:abcd"'
sh /repo/install.sh > /dev/null 2>&1
check "update without options keeps them" 'grep -q -- "--no-rumble --id 1234:abcd" $D/options'
sh /repo/install.sh -- --pad nope > /dev/null 2>&1
check "invalid options leave the working driver alone" 'up && grep -q -- "--no-rumble" $D/options'
pid=$(pidof 8bitdo-driver)
$D/8bitdo-start set --pad ds4 --guide app:com.example.game_1
sleep 1
check "set applies options without a restart" '[ "$(pidof 8bitdo-driver)" = "$pid" ] && tail -n 1 /tmp/8bitdo-driver.log | grep -q "options changed"'
check "set rejects invalid options" '! $D/8bitdo-start set --pad nope 2>/dev/null && grep -q ds4 $D/options && up'
check "status" '$D/8bitdo-start status | tee /dev/stderr | grep -q "^{\"options\":\"--pad ds4 --guide app:com.example.game_1\",\"driver\":{\"version\":\"[0-9.]*\",\"running\":true,\"adapters\":\[\],\"extra\":\"[^\"]*\",\"extraCount\":[0-9]*}}$"'
check "only one instance" '[ $(pidof 8bitdo-driver | wc -w) = 1 ]'
check "rejects shell characters in options" '! sh /repo/install.sh -- "x;reboot" 2>/dev/null'
sh /repo/install.sh -- > /dev/null 2>&1
check "bare -- resets options" '[ -z "$(cat $D/options)" ]'
sh /repo/uninstall.sh
check "uninstalls" '! up && [ ! -e $D ] && [ ! -e $H ]'
[ $fail = 0 ] && echo "INSTALL PASSED" || echo "INSTALL FAILED"
