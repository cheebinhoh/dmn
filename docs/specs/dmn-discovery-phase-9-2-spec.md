<!-- Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved. -->

# Feature Spec: Discovery Phase 9.2 — PSK-Authenticated DMesgNet Sessions

**Status: Proposed; not implemented. Revision 3**

This specification defines the small authenticated-session feature reserved by
the parent discovery specification. It is intentionally limited to mutual
proof of possession of a caller-supplied pre-shared key (PSK) during session
setup. It does **not** encrypt the resulting DMesgNet stream, provide
per-member identity within a shared PSK, provide forward secrecy, or make
discovery metadata trustworthy.

The feature is written for test-first implementation. Each phase names the
tests to add before the implementation change.

## 1. Summary and constraints

Phase 9.1 connects discovered peers over bounded, length-prefixed TCP and
reports `ConnectedUnverified`. Phase 9.2 adds one authenticated factory that
performs a bounded mutual PSK handshake before constructing
`Dmn_DMesgNet`. The coordinator and discovery client remain unchanged except
for typed failure reporting and generation-safe readiness observation.

The implementation MUST keep authentication inside the injected
`TransportFactory`; discovery TXT data is only an untrusted key identifier.
PSKs are caller-supplied at factory construction and MUST NOT be loaded from
files, environment variables, or TXT records. The library MUST NOT log or
return PSKs, nonces, or MACs.

## 2. Current code boundary

`Dmn_DMesgNetDiscovery::TransportFactory` receives a copied `Endpoint`,
including `node_identity` and untrusted `credential` bytes, and returns
`std::expected<std::unique_ptr<Session>, FactoryError>`. `Session::ready()`
means that the constructed DMesgNet session is ready for normal use
(`Dmn_DMesgNet::getStatus().m_ready`); it is not the handshake result.
`authenticated()` is true at construction for the authenticated factory and
remains false for `EnvironmentTrusted`. `EnvironmentTrusted` currently
connects, constructs its stream and DMesgNet together, and performs no
authentication.

The current TCP adapter uses blocking `recv()` and four-byte network-order
length framing. `Dmn_Io::read()` has no deadline. The authenticated factory
MUST therefore use an internal handshake stream with deadline-aware reads,
then restore blocking mode before handing the descriptor to the existing
`TcpIo`; an `EAGAIN` from the post-handshake reader is not an acceptable
handoff behavior.

The Phase 9.1 status callback may be invoked concurrently. This feature does
not claim callback ordering or serialization beyond that existing contract.

## 3. Wire protocol

Handshake frames use the same outer framing as DMesgNet: a four-byte
network-order unsigned length followed by a payload. Reads and writes MUST
handle partial socket I/O, reject zero/oversized/malformed frames, and apply
the configured deadline. Handshake frames are consumed completely before the
first DMesgNet frame.

Payloads are:

1. `C_HELLO 0x01`: `conn_nonce[16]` followed by a length-prefixed
   `conn_identity` (maximum 128 bytes).
2. `A_HELLO 0x02`: `acc_nonce[16]` followed by length-prefixed
   `acc_identity` (maximum 128 bytes).
3. `C_PROOF 0x03`: HMAC-SHA256 using the PSK over
   `"dmn92-connector" || conn_nonce || acc_nonce || conn_identity ||
   acc_identity`.
4. `A_PROOF 0x04`: HMAC-SHA256 using the PSK over
   `"dmn92-acceptor" || acc_nonce || conn_nonce || acc_identity ||
   conn_identity`.
5. `FAIL 0x05`: one-byte reason code and no secret material.

Both nonces MUST be generated with a CSPRNG and MUST be fresh for every
handshake. A recorded proof against a fresh challenge MUST be rejected.
Callers SHOULD provide at least 16 bytes of PSK entropy; the library does not
generate or validate PSK entropy.

## 4. Public seam and factory behavior

- **D92-1 (MUST):** Authentication completes inside the factory, before a
  `Session` containing `Dmn_DMesgNet` is returned. Failed authentication
  MUST construct no DMesgNet session.
- **D92-2 (MUST):** The public authenticator seam MUST not expose an internal
  deadline stream or socket type. It uses the installed
  `Dmn_DiscoveryHandshakeIo` interface with bounded
  `readFrame(deadline)` and `writeFrame(payload)` operations, plus
  role/endpoint context. `Dmn_DiscoveryAuthenticator::authenticate(...)`
  returns `Dmn_DiscoveryAuthResult`, containing success or a sanitized
  transient/permanent failure. Socket polling, framing, and descriptor mode
  changes remain private.
- **D92-3 (MUST):** `Session::authenticated()` is true at the returned
  session's construction only after successful handshake and admission
  policy. `Session::ready()` reports DMesgNet readiness and may initially be
  false while election/setup completes. The factory holds a
  `std::shared_ptr<Dmn_DiscoveryAuthenticator>` for the session's lifetime.
- **D92-4 (MUST):** The reference authenticator implements the protocol in
  section 3 and uses constant-time MAC comparison.
- **D92-5 (MUST):** A connector receives a caller-supplied
  `PskProvider`, for example
  `function<optional<vector<uint8_t>>(span<const uint8_t> key_id)>`, and
  calls it with `Endpoint.credential` as a local key identifier. The
  credential is never sent on the wire. Missing or unknown keys are
  permanent `Authentication` failures. The acceptor is constructed with one
  caller-supplied PSK, or with an `AcceptorPskProvider` defined as
  `function<optional<vector<uint8_t>>(string_view peer_identity)>`, called
  after `C_HELLO`. The acceptor's verified identity is the
  `conn_identity` from that hello. The connector MUST compare the verified
  acceptor identity from `A_HELLO` with the discovered `Endpoint.node_identity`
  when that endpoint identity is non-empty; mismatch is permanent failure.
- **D92-6 (MUST):** The handshake has one configurable deadline (default 5 s)
  and maximum frame size (default 1 KiB). Timeout is transient; malformed,
  oversized, wrong-key, replayed, and identity-mismatch frames are permanent.
- **D92-7 (MUST):** After the acceptor verifies `C_PROOF`, it runs the
  admission callback before sending `A_PROOF`. A successful admission then
  permits `A_PROOF`; rejection sends `FAIL 0x05` with the admission reason
  before closing. Rejection is permanent and has a distinct typed reason;
  the connector maps it to the same permanent `Admission` reason.
- **D92-8 (MUST):** Diagnostics and statuses never contain credentials,
  nonces, proofs, or key material.
- **D92-9 (MUST):** An opt-in qualification runs two independent processes
  through the real authenticated session boundary, exchanges DMesgNet
  messages in both directions, and verifies equal topic state. It also
  verifies wrong-PSK rejection and no session construction.
- **D92-10 (SHOULD):** Real-network qualification records Linux two-host,
  Linux-to-macOS, and macOS-to-macOS results when hardware is available.
- **D92-11 (MUST):** Qualification tests are opt-in ctest targets labelled
  `qualification`, require no root privileges, and clean up child processes
  and sockets on failure.

On a permanent C_PROOF failure, the acceptor MUST send `FAIL 0x05` with a
reason code before closing. The connector maps this to
`AuthenticationFailed` and a non-transient `FactoryError`, rather than
misclassifying EOF as transport loss.

The authenticated transport supplies two roles. `PskProvider` is the
installed connector alias
`function<optional<vector<uint8_t>>(span<const uint8_t>)>` for connector
key-ID lookup; `AcceptorPskProvider` is the installed acceptor alias
`function<optional<vector<uint8_t>>(string_view)>`. `Dmn_DiscoveryHandshakeIo`
and
`Dmn_DiscoveryAuthenticator` are the installed public seam types. A
connector factory has the
shape
`factory(local_identity, connector_psk_provider, authenticator, options)`
and returns the existing `TransportFactory`; it opens the discovered
endpoint, runs the connector handshake, and returns a session. An
`Authenticated::Acceptor` has an explicit
`accept(accepted_fd, local_identity, acceptor_psk_provider, authenticator,
options)` operation returning
`expected<unique_ptr<Session>, FactoryError>`, owns the accepted descriptor
until success/failure, and performs the acceptor handshake before
constructing the server-side session.
The caller owns the listening socket, accept loop, and thread/executor; the
library starts no listener thread. The advertised `Endpoint.port` is the
port bound by that caller-owned listener. Accepted descriptors are closed by
the acceptor on every failed handshake and are transferred to the returned
session only on success. Direct-endpoint qualification may use a socketpair
and this same accepted-descriptor seam.

## 5. Coordinator API and readiness

Append `AuthenticationFailed` to `StatusKind` without renumbering existing
values. Extend `FactoryError` with a typed `Reason` enum, appended without
changing existing layout semantics, including at least `Transport`,
`Authentication`, `Admission`, `Protocol`, and `Resource`. Coordinator
classification MUST use this enum, never diagnostic text.

When a session is admitted with `ready() == false`, the coordinator's
caller-driven `retry(now)` MUST also poll `ready()` on every admitted peer
whose generation is current. The first false-to-true transition emits
`Ready` with that `(key, generation)`; stale sessions cannot emit readiness
for a replacement. No background thread, callback ordering, or new
serialization guarantee is added.

## 6. Build and compatibility

Add `ENABLE_DMN_AUTHENTICATED_DISCOVERY` with default `OFF`. Enabling it MUST
fail with `FATAL_ERROR` unless `ENABLE_DMN_DISCOVERY` and
`ENABLE_DMN_DMESGNET` are enabled, and MUST use `find_package(OpenSSL
REQUIRED)`. Installed `DmnConfig.cmake` consumers MUST receive
`find_dependency(OpenSSL)` when the authenticated component is enabled.
Seam types and fake tests MUST compile without OpenSSL in the default build.
Existing `EnvironmentTrusted` behavior remains unchanged.

## 7. Test-first implementation phases

### Phase A — seam, typed failures, and fakes

Add `test/dmn-test-dmesgnet-discovery-auth.cpp` and fake handshake/session
tests for success, permanent/transient failure, no session on failure,
identity mismatch, admission rejection, generation-safe readiness, and
secret-free diagnostics. Register it with `ADD_TEST_EXECUTABLE`.

### Phase B — PSK and deadline I/O

Under the opt-in build, add `test/dmn-test-discovery-auth-psk.cpp` using a
socketpair or direct framed fake. Cover known-vector success, wrong PSK,
tampered MAC, recorded proof replayed against a fresh challenge, malformed
and oversized frames, timeout, explicit `FAIL` mapping, partial I/O,
connector identity mismatch, and admission rejection. Verify blocking mode
is restored before `TcpIo` handoff.

### Phase C — opt-in qualification

Add a qualification target controlled by `BUILD_DISCOVERY_AUTH_TEST=ON`,
following the existing `BUILD_KAFKA_TEST` pattern. The direct-endpoint or
socketpair case MUST run without mDNS. A real-discovery case runs only when
an Avahi fixture is available (see `test/cmake-avahi/`); otherwise it is
skipped with a clear message. The qualification uses two independent
processes, authenticates both directions, exchanges DMesgNet messages, and
checks wrong-PSK rejection and no session construction. The connector uses
the discovered endpoint's credential as a key ID for its
`PskProvider`; the acceptor process owns the listener and invokes
`Authenticated::Acceptor` for accepted descriptors. The driver owns process
cleanup and reports failures from either child. For the no-mDNS socketpair
case, the driver forks/execs two independent processes with inherited or
passed descriptors; it MUST not collapse the qualification into two
in-process sessions.

### Phase D — manual real-network checklist

Record manual Linux two-host, Linux-to-macOS, and macOS-to-macOS results when
hardware is available. This phase is not required in the default CI run.

### Requirement-to-test map

| Requirement | First failing coverage |
| --- | --- |
| D92-1, D92-3 | `dmn-test-dmesgnet-discovery-auth.cpp`: factory/session and readiness tests |
| D92-2 | `dmn-test-dmesgnet-discovery-auth.cpp`: fake `Dmn_DiscoveryHandshakeIo` seam |
| D92-4..8 | `dmn-test-discovery-auth-psk.cpp`: vector, key, framing, timeout, policy, and secret-free tests |
| D92-9, D92-11 | `test/cmake-discovery-auth/`: two-process direct-endpoint and optional Avahi qualification |
| D92-10 | Section 8 real-network checklist |

## 8. Acceptance criteria

1. D92-1 through D92-8 have focused tests that fail without their
   implementation; D92-9 and D92-11 have the opt-in direct-endpoint and
   optional real-discovery qualification, with non-root execution and
   process cleanup; D92-10 is covered by the checklist.
2. Default builds have no OpenSSL dependency and pass the normal DMN tests.
3. Opt-in builds pass the PSK suite and qualification without root.
4. Wrong-key failures are typed, explicit on the wire, permanent, and
   secret-free.
5. The post-handshake stream remains compatible with existing length-framed
   `TcpIo`, and stale generations cannot emit readiness.
6. Public headers document authentication-without-encryption and untrusted
   discovery metadata.

## 9. Relationship to other specifications

The parent discovery integration specification owns discovery and coordinator
rules. `dmn-mdns-discovery-spec.md` remains unchanged. This feature is
orthogonal to `dmn-dmesgnet-hardening-spec.md`; authenticated setup does not
provide consensus, reliable delivery, or encrypted transport.
