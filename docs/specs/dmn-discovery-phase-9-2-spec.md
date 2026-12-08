<!-- Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved. -->

# Feature Spec: Discovery Phase 9.2 — Authenticated DMesgNet Sessions and Cross-Process Qualification

**Status: Proposed; not implemented.**

This specification defines Phase 9.2 of
[`dmn-dmesgnet-discovery-integration-spec.md`](dmn-dmesgnet-discovery-integration-spec.md),
whose own text reserves this scope:

> **Authenticated profile (Phase 9.2).** A future adapter reuses the same
> coordinator/session boundary and performs TLS/mTLS or another approved
> handshake before creating `Dmn_DMesgNet`. It reports authenticated
> readiness only after the handshake and authorization policy succeed.

It is written to be executed by an agentic AI or an engineer using a
spec-driven, test-first workflow: each phase names the failing tests to add
before the implementation change.

## 1. Summary

Phase 9.1 (`Dmn_DMesgNetDiscovery` plus the
`EnvironmentTrusted::factory()` reference factory) connects discovered peers
over length-prefixed TCP without cryptographic authentication and reports
`ConnectedUnverified`. Phase 9.2 adds:

1. an **authentication seam** at the existing session-factory boundary, so
   authentication is a property of the factory/session, never of discovery;
2. a **reference authenticated factory** implementing a mutual
   challenge-response handshake over the connected stream *before*
   `Dmn_DMesgNet` is constructed;
3. **cross-process qualification**: two independent OS processes exchanging
   DMesgNet messages over the authenticated session, on loopback and (as
   recorded manual/automated qualification) across real networks and
   platforms.

The discovery library (`Dmn_DiscoveryClient`, browsers, TXT records) does
not change. mDNS metadata remains untrusted and is never evidence of
authentication.

## 2. Design objectives and constraints

Objectives:

1. Authentication happens exactly once per session, inside the injected
   `TransportFactory`, before the session reports readiness.
2. A peer that fails authentication never causes a `Dmn_DMesgNet` instance
   to be constructed, and the failure is observable through coordinator
   status as `AuthenticationFailed` (permanent) or retryable (transient).
3. The design stays fake-first: every behavior is testable with scripted
   fakes and deterministic clocks, without a network, a daemon, or real
   cryptography in the default test path.

Constraints (adhering to the existing design approach):

- **Keep it simple.** One handshake protocol, one reference authenticator,
  one new optional library component. No PKI, certificate management, key
  rotation, or authorization framework.
- **Delegation pattern.** Cryptographic verification is delegated to an
  injected `Authenticator` interface; the reference implementation is one
  concrete authenticator behind a CMake option, mirroring how
  `TransportFactory` is injected into the coordinator today.
- **Existing boundaries unchanged.** The coordinator
  (`Dmn_DMesgNetDiscovery`), the discovery client API, and `Dmn_DMesgNet`
  keep their current public contracts. `Session::authenticated()` already
  exists and is the single readiness/trust signal.
- **Secrets hygiene.** Credentials are caller-supplied at runtime, never
  read from environment variables, files, or TXT records by the library,
  and never appear in status values, diagnostics, or logs.
- **No new singletons, no hidden globals**, consistent with the Phase 9.1
  coordinator rules.

## 3. Scope and non-goals

### In scope

- An `Authenticator` delegate interface and its injection into a new
  `Authenticated` reference factory in `include/dmn-dmesgnet-discovery.hpp`
  / `src/dmn-dmesgnet-discovery.cpp` (or a new sibling pair of files if the
  implementation grows past the existing ones).
- A reference PSK + HMAC-SHA256 mutual challenge-response authenticator,
  compiled only under a new `ENABLE_DMN_AUTHENTICATED_DISCOVERY` CMake
  option (default `OFF`), using the system OpenSSL HMAC/EVP APIs.
- Handshake framing on the connected TCP stream before any DMesgNet frame.
- Coordinator/factory status reporting for authentication outcomes.
- Cross-process qualification tests and a recorded real-network
  qualification checklist.

### Out of scope

- TLS/mTLS, X.509, PKI, or integration with system trust stores. The PSK
  handshake is the "another approved handshake" allowed by the parent spec;
  TLS remains a possible future authenticator behind the same interface.
- Changes to the discovery library, TXT schema beyond the existing `auth`
  key-identifier convention, or the bootstrap helper.
- Authorization beyond a caller-supplied peer-admission policy callback.
- Encryption of the DMesgNet session after the handshake. The handshake
  authenticates; it does not establish a secure channel. This limitation
  MUST be documented wherever the profile is described.
- Embedded/cross-compile qualification (tracked by
  [`dmn-discover-bootstrap-spec.md`](dmn-discover-bootstrap-spec.md)).

## 4. Current behavior baseline

From the Phase 9.1 implementation:

- The coordinator owns a bounded peer registry keyed by discovery service
  key and calls the injected `TransportFactory` with an immutable, validated
  `Endpoint` (service key, node identity, protocol version, transport,
  hostname, port, address, and the untrusted `auth` TXT byte vector).
- The factory owns transport construction and any authentication; the
  returned `Session` exposes `shutdown()`, `openHandler()`, `ready()`, and
  `authenticated()`.
- `EnvironmentTrusted::factory()` connects TCP, applies four-byte
  network-order framing, constructs `Dmn_DMesgNet`, and never reports the
  session as authenticated.
- The coordinator already requires a non-empty `auth` TXT value in both
  profiles; Phase 9.1 passes it through unvalidated.
- The coordinator already classifies factory failures as transient or
  permanent for retry policy.

## 5. Functional requirements

Requirement IDs are normative and are referenced by tests and the
acceptance criteria. MUST/SHOULD follow RFC 2119 conventions.

### 5.1 Authenticator seam

- **D92-1 (MUST):** Authentication MUST be performed entirely inside the
  injected `TransportFactory`, after TCP connect and frame setup, and before
  `Dmn_DMesgNet` is constructed. A factory that has not completed
  authentication MUST NOT return a session.
- **D92-2 (MUST):** Verification logic MUST be delegated to an injected
  authenticator delegate:

  ```cpp
  // Performs one side of the mutual handshake over the framed stream.
  // Returns success, or a failure classified as transient (retryable) or
  // permanent. Never throws for protocol failures.
  class Dmn_DiscoveryAuthenticator {
  public:
    virtual ~Dmn_DiscoveryAuthenticator() = default;
    virtual Dmn_DiscoveryAuthResult authenticate(
        Dmn_Io<std::string> &stream,
        const Dmn_DMesgNetDiscovery::Endpoint &endpoint,
        std::chrono::milliseconds timeout) = 0;
  };
  ```

  The framed-stream primitives are shared between client and server roles;
  the authenticator runs both roles symmetrically (each side sends a
  challenge and verifies the peer's response).
- **D92-3 (MUST):** `Session::authenticated()` MUST return `true` only after
  the handshake and the caller's admission policy (D92-7) both succeed. The
  coordinator MUST surface authentication success/failure in its owned
  status snapshot and ordered status callback, without including credential
  material.

### 5.2 Reference PSK authenticator

- **D92-4 (MUST):** The reference authenticator MUST implement mutual
  challenge-response: each side sends a fresh 128-bit random nonce; each
  side verifies the peer's `HMAC-SHA256(psk, local_nonce || peer_nonce ||
  endpoint.node_identity)`. Nonce freshness provides replay resistance; no
  timestamps are used.
- **D92-5 (MUST):** The PSK is supplied by the caller at factory
  construction. The library MUST NOT read it from environment variables,
  files, or TXT records. The existing `auth` TXT value MAY be used by the
  caller as a key *identifier* to select among PSKs; it MUST NOT be used as
  key material, and a mismatch MUST be a permanent failure.
- **D92-6 (MUST):** The handshake MUST be bounded: a configurable timeout
  (default 5 s), a maximum handshake frame size (default 1 KiB), and exactly
  one in-flight exchange per role. Exceeding any bound is a transient
  failure (timeout) or permanent failure (oversized/malformed frame).
- **D92-7 (MUST):** The factory MUST accept an optional caller admission
  policy callback `std::function<bool(const Endpoint &)>` evaluated after a
  successful handshake; policy rejection is a permanent failure reported
  distinctly from cryptographic failure.
- **D92-8 (MUST):** Neither the authenticator, the factory, nor the
  coordinator MUST place the PSK, nonces, or MAC values in status values,
  error diagnostics, or log output. Tests MUST assert this for the failure
  paths.

### 5.3 Cross-process qualification

- **D92-9 (MUST):** An opt-in loopback qualification test MUST run two
  independent OS processes (parent/child or peer executables, following the
  existing `test/cmake-avahi/` isolated-fixture pattern) that discover and
  authenticate through the real coordinator and reference authenticator,
  exchange DMesgNet messages in both directions, and assert identical topic
  state. It MUST also assert that a peer configured with the wrong PSK is
  rejected and that the rejecting node reports the failure without
  constructing a session.
- **D92-10 (SHOULD):** Real-network qualification (Linux two-host,
  Linux-to-macOS, macOS-to-macOS when hardware is available) MUST follow a
  checklist recorded in this document's section 8 and MUST be documented in
  the commit or PR that performs it, in the style of the existing BlueZ
  hardware qualification notes.
- **D92-11 (MUST):** All qualification tests MUST be opt-in ctest targets
  (label `qualification`, excluded from the default `dmn` label run), must
  not require root, and must clean up their processes on failure.

### 5.4 Documentation

- **D92-12 (MUST):** On completion, the status lines of
  [`dmn-dmesgnet-discovery-integration-spec.md`](dmn-dmesgnet-discovery-integration-spec.md)
  and this document MUST be updated, and the public header documentation
  MUST state that the profile authenticates peers but does not encrypt
  session traffic, and that discovery metadata remains untrusted.

## 6. Build and API changes

- New CMake option `ENABLE_DMN_AUTHENTICATED_DISCOVERY` (default `OFF`).
  When `ON`, the build links OpenSSL (`find_package(OpenSSL REQUIRED)`) and
  compiles the reference authenticator. Default builds are unaffected.
- New public types in `include/dmn-dmesgnet-discovery.hpp`:
  `Dmn_DiscoveryAuthResult` (owned outcome value with
  success/transient/permanent classification and a sanitized diagnostic
  string), `Dmn_DiscoveryAuthenticator` (delegate interface), and
  `Dmn_DMesgNetDiscovery::Authenticated::factory(psk_provider,
  admission_policy, options)` returning a `TransportFactory`.
- The authenticator delegate interface and result type MUST be usable
  without OpenSSL, so fake-authenticator tests build in default
  configurations.

## 7. Implementation phases (test-first)

Each phase: (1) add the named failing tests, (2) implement the smallest
change that passes them, (3) run
`cd build && ctest -L dmn --output-on-failure` and, when built with
`ENABLE_VALGRIND=ON`, `ctest -L valgrind --output-on-failure` for the
touched tests. New test files follow the `test/dmn-test-<name>.cpp`
convention and are registered with `ADD_TEST_EXECUTABLE(...)` in
`test/CMakeLists.txt`.

### Phase A — Authentication seam with fakes (D92-1, D92-3)

- Tests first: `test/dmn-test-dmesgnet-discovery-auth.cpp` — scripted fake
  authenticators (succeed, transient-fail, permanent-fail, timeout) wired
  into a factory and the existing `FakeSession` coordinator tests; assert
  session creation only on success, correct retry classification, and
  status reporting.
- Implementation: authenticator delegate type, `Authenticated::factory()`
  skeleton, coordinator status plumbing.

### Phase B — Reference PSK authenticator (D92-2, D92-4..8)

- Tests first: `test/dmn-test-discovery-auth-psk.cpp` — in-process framed
  loopback stream pair; test-vector handshake success; wrong-PSK rejection;
  tampered MAC rejection; replayed nonce rejection; timeout; oversized and
  malformed frame rejection; admission-policy rejection; secret-free
  diagnostics. These tests build only under
  `ENABLE_DMN_AUTHENTICATED_DISCOVERY=ON`; the scripted-fake coverage from
  Phase A keeps the default build fully tested.
- Implementation: OpenSSL HMAC/EVP authenticator, bounded single-flight
  handshake on the framed stream.

### Phase C — Loopback cross-process qualification (D92-9, D92-11)

- Tests first: `test/cmake-discovery-auth/` (or an equivalent registered
  fixture) with two small qualification executables and a driver script in
  the style of `test/cmake-avahi/run-isolated-daemon-test.sh`.
- Implementation: qualification executables using the real coordinator,
  discovery over loopback (or direct endpoint injection where mDNS is
  unavailable), and the reference authenticator.

### Phase D — Real-network qualification and documentation (D92-10, D92-12)

- Execute the section 8 checklist; update spec statuses and header
  documentation; no code changes expected.

Phases A and B are sequentially dependent; C depends on B; D depends on C.

## 8. Acceptance criteria and qualification checklist

1. Every requirement ID D92-1 through D92-9 and D92-12 has at least one
   named, registered test or documented checklist item that fails (or is
   unmet) without the corresponding implementation.
2. Default builds (`ENABLE_DMN_AUTHENTICATED_DISCOVERY=OFF`) compile, pass
   `ctest -L dmn`, and contain no OpenSSL dependency.
3. `ENABLE_DMN_AUTHENTICATED_DISCOVERY=ON` builds pass the PSK test suite,
   including wrong-key, tamper, replay, timeout, and policy-rejection cases,
   under `ctest -L valgrind` when valgrind is enabled.
4. The loopback qualification test (D92-9) passes on CI without root and
   without an mDNS dependency beyond the existing discovery fixtures.
5. Real-network qualification records, per D92-10: date, hosts/platforms,
   Dmn and OpenSSL versions, topology, and observed results for:
   - [ ] Linux two-host authenticated exchange
   - [ ] Linux-to-macOS authenticated exchange
   - [ ] macOS-to-macOS authenticated exchange (when available)
   - [ ] Wrong-PSK peer rejected on each tested topology
6. Public headers follow the repository header-documentation format;
   `-Wall -Wextra -Wpedantic` builds remain warning-free; the embedded
   minimal configuration (`ENABLE_DMN_DMESGNET=OFF`) is unaffected.

## 9. Relationship to other specifications

- [`dmn-dmesgnet-discovery-integration-spec.md`](dmn-dmesgnet-discovery-integration-spec.md):
  parent specification; this document implements its Phase 9.2 profile and
  inherits its coordinator rules (no TXT-derived trust, sanitized
  diagnostics, bounded registry).
- [`dmn-mdns-discovery-spec.md`](dmn-mdns-discovery-spec.md): unchanged;
  authentication remains excluded from the discovery library.
- [`dmn-discover-bootstrap-spec.md`](dmn-discover-bootstrap-spec.md):
  unchanged; the bootstrap helper makes no trust decision.
- [`dmn-dmesgnet-hardening-spec.md`](dmn-dmesgnet-hardening-spec.md):
  orthogonal hardening of the protocol carried inside authenticated
  sessions; neither depends on the other, and together they still do not
  constitute consensus or encrypted transport.
