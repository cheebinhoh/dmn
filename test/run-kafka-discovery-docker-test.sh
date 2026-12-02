#!/bin/sh
# Run a private D-Bus and Avahi daemon in the Docker test container.
set -eu

if [ ! -f /.dockerenv ]; then
  echo "Kafka discovery integration test requires Docker; skipping"
  exit 77
fi

if [ "$#" -ne 2 ]; then
  echo "usage: $0 AVAHI_CONFIG TEST_EXECUTABLE" >&2
  exit 2
fi

exec dbus-run-session -- sh -eu -s -- "$@" <<'BUS'
export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
avahi-daemon --no-drop-root --no-chroot --no-rlimits --file="$1" &
daemon=$!
trap 'kill "$daemon" 2>/dev/null || true; wait "$daemon" 2>/dev/null || true' EXIT
"$2"
BUS
