#!/bin/sh
# install-app.sh against a fake ssh and a fake install service.
cd "$(dirname "$0")/.." || exit 1
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
printf '#!/bin/sh\nshift\nexec sh -c "$1"\n' > "$T/ssh"
cat > "$T/luna-send-pub" <<'X'
#!/bin/sh
cp /tmp/8bitdo-driver.ipk "$T/received"
echo '{"returnValue":true,"subscribed":true}'
echo "$REPLY_JSON"
exec sleep 100
X
chmod +x "$T/ssh" "$T/luna-send-pub"
export T PATH="$T:$PATH"
export REPLY_JSON='{"statusValue":30,"details":{"state":"installed"}}'
if sh install-app.sh root@tv && cmp -s "$T/received" dist/8bitdo-driver-*.ipk; then echo "ok    installs the app"
else echo "FAIL  installs the app"; fail=1; fi
export REPLY_JSON='{"statusValue":22,"details":{"errorCode":-5,"reason":"no"}}'
if sh install-app.sh root@tv 2>/dev/null; then echo "FAIL  reports a refused install"; fail=1
else echo "ok    reports a refused install"; fi
exit $fail
