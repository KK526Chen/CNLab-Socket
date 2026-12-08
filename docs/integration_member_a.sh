#!/usr/bin/env bash
# Member A real client/server integration smoke test.
# Run from the repository root in WSL: bash docs/integration_member_a.sh
set -u

R="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
PID=""
trap 'if [ -n "$PID" ]; then kill "$PID" 2>/dev/null || true; fi; rm -rf "$T"' EXIT
cp "$R/server" "$R/client" "$T"/
mkdir -p "$T/server_files" "$T/client_files"
printf 'server download text\n' > "$T/server_files/down.txt"
dd if=/dev/urandom of="$T/client_files/up.bin" bs=1024 count=128 status=none
cd "$T"

./server >server.log 2>&1 &
PID=$!
sleep 0.4

printf 'ping\nls\npwd\nmkdir demo\ncd demo\ntouch a\nls\nrm a\ncd ..\nrmdir demo\nput up.bin\nget down.txt\nquit\n' | ./client >client.log 2>&1
RC=$?

kill "$PID" 2>/dev/null || true
wait "$PID" 2>/dev/null || true

echo "CLIENT_RC=$RC"
echo "--- client log ---"
cat client.log
echo "--- server log ---"
cat server.log
echo "--- files ---"
find server_files client_files -maxdepth 2 -type f -printf '%p %s\n' | sort
echo "--- hashes ---"
sha256sum client_files/up.bin server_files/up.bin server_files/down.txt client_files/down.txt
