#!/bin/sh
# Round-trip the promoted echo examples against the isolated Avahi daemon:
# start the agent, run the client, then stop the agent with SIGINT.
set -eu

if [ "$#" -ne 2 ]; then
  echo "usage: $0 ECHO_AGENT_EXECUTABLE ECHO_CLIENT_EXECUTABLE" >&2
  exit 2
fi

agent="$1"
client="$2"
"$agent" >/run/echo-agent.log 2>&1 &
agent_pid=$!
trap 'kill -INT "$agent_pid" 2>/dev/null || true; wait "$agent_pid" 2>/dev/null || true' EXIT

ready=0
for _ in $(seq 1 100); do
  if grep -q '^echo-agent: advertising ' /run/echo-agent.log 2>/dev/null; then
    ready=1
    break
  fi

  sleep 0.1
done

if [ "$ready" -ne 1 ]; then
  echo "echo agent did not start" >&2
  cat /run/echo-agent.log >&2 || true
  exit 1
fi

"$client" first second third || {
  echo "echo client failed" >&2
  exit 1
}

kill -INT "$agent_pid"
wait "$agent_pid"
trap - EXIT
echo "discover-examples-test: echo agent/client round trip passed"
