<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# Explicit mDNS-to-DMesgNet Integration

**Status: Phase 9.1 is implemented with the concurrency limitations below;
Phase 9.2 authentication and cross-process qualification remain.**

This specification defines the separate Phase 9 feature that may connect
`Dmn_DiscoveryClient` observations to `Dmn_DMesgNet`. Discovery remains a
local, unauthenticated observation. A discovered hostname, port or TXT record
is never sufficient by itself to create a DMesgNet connection.

## 1. Scope and non-goals

The feature provides an explicit opt-in coordinator that:

- is shipped as a reusable Dmn library component for CLIs and other clients;
- accepts owned discovery events from a caller-owned
  `Dmn_DiscoveryClient` browser;
- filters observations by a caller-selected service type, domain and
  interface;
- validates an application-owned service identity, protocol version and
  transport metadata from untrusted TXT data;
- creates and retires transport sessions through an injected factory;
- provides an explicit environment-trusted TCP/framed adapter for deployments
  that already enforce network isolation;
- feeds serialized DMesgNet frames through the existing `Dmn_Io<std::string>`
  boundary;
- reports peer admission, readiness, loss, retry, authentication failure and
  shutdown as owned status values;
- preserves bounded queues, cooperative shutdown and the existing
  `Dmn_DMesgNet` election behavior.

The first implementation does not add implicit peer discovery to
`Dmn_DMesgNet`, change its wire format, or make mDNS an authentication
mechanism. It does not define application-level authorization, consensus,
leader election changes, or reliable delivery beyond the existing DMesgNet
contract. It also does not provide a CLI, `main()` function, argument parser,
configuration file format, logging policy or a cryptographically authenticated
transport.

### 1.1 Delivery profiles

Phase 9 is delivered in two deliberately small profiles:

1. **Environment-trusted profile (Phase 9.1).** The library connects to the
   validated mDNS address and port using a length-prefixed TCP stream, then
   constructs `Dmn_DMesgNet` over that stream. No cryptographic authentication
   is performed. The profile is explicit, reports `ConnectedUnverified`, and
   is suitable only when the deployment already enforces network isolation and
   node admission outside Dmn.
2. **Authenticated profile (Phase 9.2).** A future adapter reuses the same
   coordinator/session boundary and performs TLS/mTLS or another approved
   handshake before creating `Dmn_DMesgNet`. It reports authenticated
   readiness only after the handshake and authorization policy succeed.

The environment-trusted profile is operationally usable in a controlled
network, but it is not cryptographically secure. mDNS metadata is still
untrusted and spoofable.

## 2. Proposed boundary

The coordinator is the separate public library type
`Dmn_DMesgNetDiscovery`, rather than a constructor mode on
`Dmn_DMesgNet`. It owns:

1. one explicit event-consumption boundary for a caller-owned
   `Dmn_DiscoveryClient` browser;
2. one bounded peer registry keyed by the discovery service key;
3. one injected `Dmn_DMesgNet` transport-session factory;
4. one mutex-serialized caller control path for discovery events, session
   state and retry; the coordinator does not own an unbounded event queue;
5. one owned status snapshot and ordered status callback.

Current implementation limitation: status callbacks can overlap or arrive out
of order when callers invoke coordinator operations concurrently. `shutdown()`
does not drain concurrent factory calls or status callbacks. Callers must
serialize callbacks as needed and quiesce concurrent operations before
destroying the coordinator. The ordered-callback and shutdown-drain
requirements above and in section 3.4 are not yet met.

The public header exposes only Dmn value types, standard-library ownership and
the injected factory contract. No implementation may expose Avahi, Bonjour,
socket or TLS-specific types in the public header.

### 2.1 Library boundary

The installed library target is the product. A client integrates it by:

1. creating a `Dmn_DiscoveryClient` and browser;
2. constructing `Dmn_DMesgNetDiscovery` with a policy and session factory
   (the Phase 9.1 reference factory is environment-trusted; authenticated
   factories are reserved for Phase 9.2);
3. forwarding browser events to the coordinator;
4. consuming coordinator status and owning application behavior.

The client may be a CLI, daemon or GUI. It owns presentation and
configuration; the library owns admission, lifecycle and resource bounds.
The coordinator must not create a process-global singleton, read environment
variables, parse command-line arguments, write logs, or start a native mDNS
backend implicitly.

### 2.2 Session factory contract

The injected factory receives an immutable, validated endpoint containing
only copied values. It is responsible for:

- authenticating the remote peer when the selected delivery profile requires
  it; the Phase 9.1 reference factory deliberately does not authenticate;
- creating the concrete `Dmn_Io<std::string>` transport;
- constructing and returning a session that owns the associated
  `Dmn_DMesgNet`;
- reporting whether a failure is transient or permanent for retry policy.

The coordinator must never infer authentication from mDNS TXT data. The
factory must not retain references to the candidate or endpoint arguments.
Factory failure details are caller-supplied diagnostics and must be sanitized;
credentials or other secrets must never be placed in them.

`Dmn_DMesgNetDiscovery::EnvironmentTrusted::factory()` is the reference
Phase 9.1 factory. It owns a connected TCP socket, uses a four-byte
network-order frame length followed by the serialized DMesgNet payload, and
passes the resulting `Dmn_Io<std::string>` to `Dmn_DMesgNet`. It never reports
the session as authenticated.

Each accepted service must provide:

- a unique instance identity;
- an exact supported protocol version;
- an explicit transport scheme and endpoint;
- a stable node identity;
- for Phase 9.2, an authentication credential or verifier input that is not
  treated as trustworthy merely because it came from TXT. The current
  coordinator requires a non-empty `auth` TXT value in both profiles so the
  application can carry an explicit deployment credential or token; Phase
  9.1 passes it through but does not validate it cryptographically.

The coordinator must reject missing, duplicate, malformed, oversized or
unsupported metadata before creating a transport session.

### 2.3 Linux-to-macOS multi-node runbook

This runbook qualifies the implemented Phase 9.1 path between one Linux node
and one macOS node. The repository includes an intentionally small,
one-direction hello qualification executable; production applications may
embed the same API shape for bidirectional or multi-peer operation. The
`dmn-discovery-qualification` consumer and the
`scripts/run-dmn-discovery-*.sh` wrappers still qualify discovery and
withdrawal only, not DMesgNet transport.

#### Prerequisites

- Both hosts are on the same multicast-capable local network and use the same
  `local.` DNS-SD domain.
- Permit UDP 5353 mDNS traffic in both directions and permit the advertised
  TCP listener port between the two hosts. Disable client isolation or
  equivalent Wi-Fi peer blocking for the test network.
- Linux has a running Avahi daemon and the required `avahi-client` development
  files. macOS uses the system Bonjour/mDNSResponder API and requires the
  host application's local-network permission where macOS requests it.
- Use unique node identities and a unique service instance for the test.
  Do not use a production credential or publish a secret in TXT.

#### Build and install on both hosts

Use the normal platform prerequisites, then build the feature-enabled
library and install its Development component:

```sh
cmake -S . -B build-mdns-dmesgnet \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_INSTALL_PREFIX="$PWD/install-mdns-dmesgnet" \
  -DDMN_BUILD_TESTS=ON \
  -DENABLE_DMN_DISCOVERY=ON \
  -DENABLE_DMN_DMESGNET=ON
cmake --build build-mdns-dmesgnet --parallel 2
ctest --test-dir build-mdns-dmesgnet -L 'dmn-discovery|dmn-dmesgnet' \
  --output-on-failure
cmake --install build-mdns-dmesgnet --component Development
```

Run the same sequence on Linux and macOS in separate build/install
directories. The macOS configuration selects Bonjour from the active SDK;
it must not be pointed at Avahi. The installed consumer must link
`Dmn::dmn` and include `dmn-discovery.hpp` and
`dmn-dmesgnet-discovery.hpp`.

#### Application configuration

Each node must:

1. create a TCP listener on a configured nonzero port;
2. create a `Dmn_DiscoveryClient`;
3. advertise one service such as `_dmn-dmesgnet._tcp` with a unique instance,
   the listener port and these binary-safe TXT entries:
   `node=<node-identity>`, `version=1`, `transport=tcp`, and a non-empty
   deployment `auth=<test-token>`;
4. create a browser for the same service type/domain/interface and forward
   every owned `Dmn_DiscoveryEvent` to `Dmn_DMesgNetDiscovery::handle()`;
5. construct the coordinator with a policy matching the expected remote
   `node_identity`, protocol version, transport and interface; and
6. use `Dmn_DMesgNetDiscovery::EnvironmentTrusted::factory(local-node-id)`
   as the Phase 9.1 `TransportFactory`, or inject an equivalent factory that
   owns the listener's accepted TCP session.

For a two-node test, Linux advertises `linux-node` and browses with a policy
whose `node_identity` is `mac-node`; macOS advertises `mac-node` and browses
with a policy whose `node_identity` is `linux-node`. If one process manages
multiple peers, create one policy/coordinator per expected identity or add a
caller-owned admission layer that applies the equivalent policy before
forwarding events. The `auth` TXT value is required metadata, not proof of
identity; Phase 9.1 remains unauthenticated and reports
`ConnectedUnverified`.

#### Repository hello qualification

The installed-package consumer provides the smallest end-to-end check. Build
and install Dmn on each host, then configure the package consumer against the
installation:

```sh
cmake -S test/cmake-package -B build-qualification \
  -DDmn_DIR="$PWD/install-mdns-dmesgnet/lib/cmake/Dmn" \
  -DDMN_EXPECT_DISCOVERY=ON \
  -DDMN_EXPECT_DMESGNET=ON
cmake --build build-qualification \
  --target dmn-discovery-dmesgnet-qualification --parallel 2
```

Run the listener on the host that owns the TCP endpoint. Run the connector on
the other host; replace the interface argument with the numeric interface
index selected for multicast:

```sh
# Linux listener:
DMN_DMESGNET_DISCOVERY_QUALIFICATION=build-qualification/dmn-discovery-dmesgnet-qualification \
  ./scripts/run-dmn-dmesgnet-discovery-linux.sh listen linux-node 45678 3

# macOS connector:
DMN_DMESGNET_DISCOVERY_QUALIFICATION=build-qualification/dmn-discovery-dmesgnet-qualification \
  ./scripts/run-dmn-dmesgnet-discovery-macos.sh connect mac-node linux-node 4
```

Reverse the roles and use the macOS wrapper for the listener to qualify the
opposite direction. The listener advertises `_dmn-hello._tcp`; the connector
browses for the listener's node identity, forwards resolved events to the
coordinator, admits the Phase 9.1 TCP session, opens a `hello` handler and
sends one `DMesgPb` message. Passing output includes `HELLO_SENT` on the
connector and `HELLO_RECEIVED` on the listener. The qualification token is
required metadata only; it is not a cryptographic credential. The executable
intentionally tests one direction so that it remains a short operational
smoke test; a bidirectional application must keep both TCP listeners alive
and open handlers on both admitted sessions.

#### Run and verify

Record the OS version, interface name/index, hostname, listener port and
local-network privacy setting. The connector should report `ConnectedUnverified`
and `HELLO_SENT`; the listener must report `HELLO_RECEIVED`. A successful
discovery `READY` event without the framed DMesgNet message is not a passing
Phase 9 gate. For a full application qualification, keep both registrations
and listeners alive, exchange deterministic messages in both directions,
verify removal/session loss, and restart one node to verify fresh admission
and bounded retry.

Record packet/transport details, observed statuses, retry timing, shutdown
behavior and all skipped prerequisites. Do not report the run as secure:
the Phase 9.1 TCP adapter provides framing and lifecycle only. Use a future
TLS/mTLS or equivalent authenticated factory for a cryptographically
authenticated deployment.

## 3. TDD test matrix

Tests use a controllable discovery fake, fake clock/backoff, fake transport
factory and fake `Dmn_Io<std::string>`. No test depends on multicast, Avahi,
Bonjour, DNS, a broker or wall-clock sleeps.

### 3.1 Admission and identity

- discovery is ignored until the coordinator is explicitly started;
- the library can be used without constructing a CLI or native mDNS backend;
- service type, domain and interface filters are enforced;
- a candidate with incomplete SRV/TXT/address state is not admitted;
- valid metadata admits exactly one peer;
- duplicate events and equivalent transport observations do not create a
  second session;
- conflicting node identity, protocol version, endpoint or credentials are
  rejected and surfaced;
- TXT size, entry-count and field-length limits are enforced;
- removal before session creation leaves no registry entry or retry task.

### 3.2 Transport and DMesgNet lifecycle

- the factory receives only validated, owned endpoint data;
- the factory is the only component allowed to choose a concrete transport;
- transport construction failure reports an admission failure without a
  leaked session;
- authenticated handshake failure retires the peer and records the reason;
- successful session construction wires both I/O directions to
  `Dmn_DMesgNet`;
- the environment-trusted adapter connects to a real loopback TCP endpoint,
  exchanges framed payloads, and shuts down without leaking the socket;
- inbound and outbound frames remain bounded by the configured limits of the
  returned `Dmn_DMesgNet` session; the coordinator owns no frame queue;
- a peer is not marked ready until the transport and DMesgNet readiness
  contract is satisfied;
- discovery removal closes the session exactly once;
- a stale session cannot close a newer session for the same key.

### 3.3 Loss, retry and reordering

- transient transport loss schedules bounded retry with fake time;
- permanent authentication or metadata errors do not retry indefinitely;
- a newer candidate supersedes an older endpoint generation;
- late discovery, transport and retry callbacks are ignored by generation;
- duplicate retry requests coalesce;
- retry admission failure is observable and does not starve shutdown;
- peer loss does not fabricate a discovery removal event.

### 3.4 Capacity, backpressure and shutdown

- peer, session, command, status and frame limits are independently bounded;
- admission is rejected with a resource-limit status at capacity;
- one peer's blocked callback or full queue cannot stop another peer;
- shutdown rejects new admission, cancels retries, closes sessions and drains
  accepted callbacks before returning;
- concurrent clear, removal, loss, retry and shutdown have deterministic
  ownership and ordering;
- a callback cannot re-enter a barrier operation;
- shutdown remains safe when a discovery handle outlives the coordinator.

### 3.5 Security and protocol handling

- mDNS values are parsed as untrusted input;
- no connection is attempted without an explicit caller policy;
- unsupported schemes, versions, identities and authentication modes fail
  closed;
- malformed frames, oversized frames and invalid peer identities are rejected;
- credentials are not logged or copied into diagnostic status;
- successful transport connection does not imply application authorization.

## 4. Integration gates

1. **Deterministic gate:** all tests in section 3 pass on Linux and macOS
   workflows with no native mDNS daemon requirement.
2. **Library-consumer gate:** a small in-tree test client links the installed
   Dmn target, injects a discovery event, creates a fake authenticated
   session, and verifies that no CLI or native backend is required.
3. **Phase 9.1 loopback gate:** a deterministic TCP listener and the
   environment-trusted factory exchange framed DMesgNet payloads over
   loopback, verify `ConnectedUnverified`, loss, retry and shutdown.
4. **Linux process gate:** two independent processes communicate through a
   loopback transport with an injected discovery result and verify message
   exchange, loss, retry and shutdown.
5. **Linux real-network gate:** two hosts advertise and consume the selected
   mDNS service, then establish authenticated DMesgNet communication. Record
   the transport, interface, authentication setup and packet path.
6. **Linux-to-macOS gate:** repeat the real-network test with one host on each
   platform. A discovery-only `READY` result is not sufficient.
7. **macOS-to-macOS gate:** repeat with two macOS hosts when available.

GitHub-hosted CI may run the deterministic suites and single-host process
tests. It must not claim any real-network gate unless the job explicitly has
two reachable hosts and reports the required environment.

## 5. Implementation order

1. Fix the public library boundary and session-factory contract.
2. Add fake discovery, fake transport and fake clock fixtures.
3. Add the admission, identity and lifecycle tests as the first failing
   contract tests.
4. Implement the coordinator with bounded control and peer state.
5. Implement and test the environment-trusted TCP/framing adapter.
6. Add retry, backpressure, authentication-boundary and shutdown tests.
7. Add the Linux loopback process test.
8. Add opt-in real-network applications only after the deterministic and
   process gates pass.
9. Keep Phase 8 mDNS qualification scripts independent; they validate
   discovery and withdrawal, not this feature's transport communication.

