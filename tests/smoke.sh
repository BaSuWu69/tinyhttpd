#!/usr/bin/env bash
# Starts the server, checks every route and edge case with curl, then stops it.
set -u
PORT=${PORT:-18080}
./tinyhttpd -p "$PORT" -t 4 -r ./public >/tmp/tinyhttpd.log 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null' EXIT
sleep 0.5
pass=0; fail=0
check() { # name expected actual
  if [ "$2" = "$3" ]; then echo "PASS  $1"; pass=$((pass+1)); else echo "FAIL  $1 (expected $2, got $3)"; fail=$((fail+1)); fi
}
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
B="http://127.0.0.1:$PORT"
check "index page"           200 "$(code $B/)"
check "content type"         "text/html; charset=utf-8" "$(curl -s -o /dev/null -w '%{content_type}' $B/index.html)"
check "health api"           200 "$(code $B/api/health)"
check "time api json"        1   "$(curl -s $B/api/time | grep -c '"utc"')"
check "echo POST"            "hello tinyhttpd" "$(curl -s -X POST --data 'hello tinyhttpd' $B/api/echo)"
check "echo GET rejected"    405 "$(code $B/api/echo)"
check "missing file"         404 "$(code $B/nope.html)"
check "path traversal"       403 "$(curl -s -o /dev/null -w '%{http_code}' --path-as-is $B/../Makefile)"
check "encoded traversal"    403 "$(curl -s -o /dev/null -w '%{http_code}' --path-as-is $B/%2e%2e/Makefile)"
check "HEAD request"         200 "$(curl -s -o /dev/null -w '%{http_code}' -I $B/)"
check "keep-alive reuse"     1   "$(curl -s -v $B/ $B/api/time 2>&1 | grep -c -E 'Re-using|Reusing')"
# 200 concurrent requests across the thread pool
ok=$(seq 200 | xargs -P 32 -I{} curl -s -o /dev/null -w '%{http_code}\n' $B/api/time | grep -c 200)
check "200 concurrent"       200 "$ok"
echo "----"; echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
