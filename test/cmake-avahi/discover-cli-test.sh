#!/bin/sh
# Round-trip the dmn-discover CLI against the isolated Avahi daemon:
# advertise with TXT, resolve the TXT value, browse the instance, then stop
# the advertiser with SIGINT and confirm a clean exit.
set -eu

if [ "$#" -ne 1 ]; then
  echo "usage: $0 DMN_DISCOVER_EXECUTABLE" >&2
  exit 2
fi

cli="$1"
"$cli" advertise dmn-cli-agent _dmncli._tcp 9 \
  --txt bootstrap=127.0.0.1:9092 --txt version=1 >/run/advertise.log 2>&1 &
advertiser=$!
trap 'kill -INT "$advertiser" 2>/dev/null || true; wait "$advertiser" 2>/dev/null || true' EXIT

established=0
for _ in $(seq 1 100); do
  if grep -q '^established ' /run/advertise.log 2>/dev/null; then
    established=1
    break
  fi

  sleep 0.1
done

if [ "$established" -ne 1 ]; then
  echo "advertise did not establish" >&2
  cat /run/advertise.log >&2 || true
  exit 1
fi

resolved="$("$cli" resolve _dmncli._tcp --txt-key bootstrap --timeout 10000)"
if [ "$resolved" != "127.0.0.1:9092" ]; then
  echo "unexpected resolve output: $resolved" >&2
  exit 1
fi

listed="$("$cli" browse _dmncli._tcp --timeout 5000)"
case "$listed" in
  *"dmn-cli-agent | _dmncli._tcp"*"bootstrap=127.0.0.1:9092"*) ;;
  *)
    echo "browse output missing advertiser: $listed" >&2
    exit 1
    ;;
esac

kill -INT "$advertiser"
wait "$advertiser"
trap - EXIT
echo "discover-cli-test: advertise/resolve/browse round trip passed"
