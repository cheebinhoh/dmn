<!-- Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved. -->

# Feature Spec: DMesgNet Hardening and Conflict-Resolution Refactor

**Status: Proposed; not implemented.**

This specification defines the hardening work for `Dmn_DMesgNet` identified
by the code-derived review in [`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md)
and listed in [`TODOS`](../../TODOS) ("refactor conflict detection between
Dmn_DMesgNet nodes", "refactor conflict resolution protocol between
Dmn_DMesgNet level"). It is written to be executed by an agentic AI or an
engineer using a spec-driven, test-first workflow: each phase names the
failing tests to add before the implementation change.

## 1. Summary

`Dmn_DMesgNet` exchanges DMesg topic state between nodes over injected
`Dmn_Io<std::string>` endpoints. The current implementation is a useful
best-effort protocol, but its design review documents concrete weaknesses:

- incoming envelopes are only partially validated, and node identity is taken
  from the payload with no consistency check against the sender;
- master-conflict reconciliation compares wall-clock initialization
  timestamps, which can tie or move backward, with no deterministic
  tie-break;
- general membership has no liveness expiry: only the followed master is
  timed out, and silent peers remain in `nodeList` until an explicit
  `Destroyed` arrives;
- replay (playback of cached last values) is triggered by neighbor-count
  growth, so replacing one peer with another at the same count never triggers
  it, and replay is not idempotent per peer;
- outbound protobuf serialization results are ignored on some paths;
- integration tests `dmn-test-dmesgnet-7` through `-9` are disabled, and
  several active tests assert protocol outcomes after fixed sleeps.

This feature closes those gaps **without changing the best-effort contract**.
The protocol remains without authentication, durable history, consensus,
exactly-once delivery, or guaranteed remote application of messages. Every
change below improves convergence and observability only.

## 2. Design objectives and constraints

Objectives:

1. Invalid input must never mutate membership or topic state, and every
   rejection must be observable through `Dmn_DMesgNet::Status`.
2. All protocol ordering and timeout decisions must be deterministic:
   monotonic elapsed time for local timeouts, stable identifiers for
   tie-breaks, wall-clock time only as informational metadata.
3. Conflict detection and repair must be safe when the per-topic cache or
   the output handler is absent, and must report when repair was impossible.
4. Tests must be deterministic: injected heartbeat sources and controllable
   fake I/O, no sleep-based protocol assertions.

Constraints (adhering to the existing design approach):

- **Keep it simple.** Prefer small, explicit state transitions and counters
  over new subsystems. No new public class hierarchy; extend `Options`,
  `Status`, and internal state.
- **Delegation pattern.** New responsibilities (clock reading, liveness
  tracking) are delegated to small injectable helpers, following the existing
  `m_heartbeat_factory` injection, not added as virtual base classes.
- **API stability.** Existing constructors and public methods keep their
  signatures; new behavior is additive through `Options` fields with
  defaults that preserve current behavior where a change could break
  existing consumers, and through additive `Status` counters.
- **Threading model unchanged.** All protocol work continues to run on the
  DMesgNet async context; the input `Dmn_Proc` reader and the heartbeat timer
  only schedule work onto it.
- **No consensus.** Do not add ballots, terms, quorum, or leader leases.
  Master election remains best-effort self-election with deterministic
  conflict reconciliation.

## 3. Scope and non-goals

### In scope

- Envelope and identity validation on the inbound path, with observable
  rejection counters.
- Outbound serialization error checks and counters.
- Deterministic master-conflict reconciliation (stable tie-break).
- Monotonic-clock-based master sync timeout and general membership liveness
  (suspect/expiry) tracking.
- A per-node incarnation identifier carried in sys messages, with
  stale-incarnation rejection.
- Replay triggered by peer joins (identifier + incarnation), idempotent per
  peer, replacing neighbor-count triggers.
- Conflict-repair safety and repair-outcome reporting.
- Test modernization: re-enable or replace disabled tests, remove
  sleep-driven assertions from the DMesgNet suite.

### Out of scope

- Authentication, encryption, or authorization (see
  [`dmn-discovery-phase-9-2-spec.md`](dmn-discovery-phase-9-2-spec.md) for
  the transport-level authentication profile).
- Consensus, quorum, RAFT-style election, or fencing. The `Dmn_DLock`
  prototype must not be extended to claim network-safe locks on top of this
  protocol.
- Reliable delivery, acknowledgements, durable history, or exactly-once
  semantics.
- Multi-peer fan-out transport redesign; `Dmn_DMesgNet` keeps its single
  input/single output `Dmn_Io<std::string>` model.
- Wire-format changes to application (non-sys) messages.

## 4. Current behavior baseline

The authoritative description of current behavior is
[`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md). The load-bearing facts for
this specification:

- `Dmn_DMesgNet` extends `Dmn_DMesg`; a local subscriber serializes outgoing
  messages through the injected output handler, and an input `Dmn_Proc`
  reader dispatches inbound frames.
- `Options` already provides `m_max_frame_bytes` (1 MiB),
  `m_max_pending_messages` (1024), `m_max_pending_bytes` (4 MiB), and
  `m_heartbeat_factory`. Pre-ready outbound buffering is already bounded,
  FIFO, and non-coalescing; this specification does not reopen that.
- Election is enabled only when both endpoints exist at construction;
  heartbeat sys messages broadcast every second; a pending node self-elects
  after `DMN_DMESGNET_MASTERPENDING_MAX_COUNTER` (3) ticks, and a ready node
  returns to pending after `DMN_DMESGNET_MASTERSYNC_MAX_COUNTER` (5) ticks
  without master sync.
- Master-conflict reconciliation adopts the claim with the earlier
  wall-clock initialization timestamp.
- `Status` already exposes input/output/repair/overflow/shutdown counters
  and local ready/shutdown flags; this specification extends it.

## 5. Functional requirements

Requirement IDs are normative and are referenced by tests and the acceptance
criteria. MUST/SHOULD follow RFC 2119 conventions.

### 5.1 Inbound validation and observability

- **HARD-1 (MUST):** Before any inbound message mutates membership, sys, or
  topic state, the node MUST validate: protobuf parse success, frame size
  within `m_max_frame_bytes`, presence of all required envelope fields, a
  known message kind, and — for sys messages — that `sys.self.identifier` is
  non-empty and not equal to the local node name. Each rejection category
  MUST increment a distinct `Status` counter.
- **HARD-2 (MUST):** For sys messages that carry a claimed master, the
  claimed-master identifier MUST be validated as a known-shape identifier
  before it can influence election state; a malformed claim is rejected and
  counted, never partially applied.
- **HARD-3 (MUST):** Every outbound path (initial send, pending-queue drain,
  heartbeat, replay, repair, final `Destroyed`) MUST check the protobuf
  serialization result and the output `write()` result. Failures MUST
  increment an output-failure counter and MUST NOT update
  `m_topic_last_dmesgpb` or pending-queue state as if the send succeeded.
- **HARD-4 (MUST):** `Status` MUST distinguish *locally accepted*, *locally
  written to output*, and *repair attempted/unavailable*. Documentation and
  the `Status` field comments MUST state that a successful local `write()` is
  not proof of remote receipt or application.
- **HARD-5 (SHOULD):** Validation failures SHOULD be logged through the
  existing debug facility (`dmn-debug.hpp`) at a rate bounded per peer, so a
  malformed peer cannot flood logs.

### 5.2 Deterministic election and membership

- **HARD-6 (MUST):** Master-seniority comparison MUST be the ordered pair
  `(initialization timestamp, node identifier)`: earlier timestamp wins;
  ties are broken by lexicographically smaller identifier. The comparison
  MUST be total and deterministic across all nodes.
- **HARD-7 (MUST):** All local timeout decisions (master sync timeout,
  membership liveness below) MUST use monotonic elapsed time
  (`std::chrono::steady_clock` or the injected test clock). Wall-clock
  timestamps remain in sys messages only as informational metadata.
- **HARD-8 (MUST):** Each node MUST generate an incarnation identifier at
  construction (a random 64-bit value is sufficient; persistency across
  restarts is not required). Sys messages MUST carry it. A received sys
  message whose `(identifier, incarnation)` is older than the recorded
  incarnation for that identifier MUST be rejected as stale and counted.
- **HARD-9 (MUST):** Membership liveness MUST be tracked per peer using the
  monotonic clock: a peer with no inbound sys message within
  `m_membership_expiry_ticks` heartbeat intervals (new `Options` field,
  default 10) transitions to *suspected*; after
  `m_membership_removal_ticks` (default 15) it is removed from membership.
  Removal by timeout MUST be reported in `Status` and MUST NOT be treated as
  authority revocation, election input, or proof of failure — it only stops
  the node from routing state toward and displaying a silent peer.
- **HARD-10 (SHOULD):** Clock access SHOULD be delegated to a small
  injectable clock helper (defaulting to `steady_clock`) so tests can
  advance time deterministically, following the `m_heartbeat_factory`
  injection pattern.

### 5.3 Replay and conflict-resolution refactor

- **HARD-11 (MUST):** Replay MUST be triggered by an observed peer *join* — a
  previously unknown `(identifier, incarnation)` pair — not by
  neighbor-count growth. Peer replacement at equal membership count MUST
  therefore trigger replay exactly once for the new incarnation.
- **HARD-12 (MUST):** Replay MUST be idempotent per peer incarnation: a
  second join notification for the same `(identifier, incarnation)` MUST NOT
  resend cached values. Tracking MUST be bounded (one entry per current
  peer, discarded on peer removal).
- **HARD-13 (MUST):** Conflict repair (sending cached state with
  `force`+`playback`) MUST be a no-op with an observable
  `repair_unavailable` status increment when the per-topic cache or the
  output handler is absent; it MUST NOT dereference either. This completes
  and regression-tests the partially existing guard.
- **HARD-14 (MUST):** The conflict-resolution contract MUST be restated in
  the header documentation of `dmn-dmesgnet.hpp`: replay is best-effort
  cache synchronization with no per-peer cursor, snapshot consistency, or
  acknowledgement; conflict resolution converges topic counters but does not
  guarantee identical topic histories.

### 5.4 Test determinism

- **HARD-15 (MUST):** Every test added by this feature MUST use an injected
  manual/immediate heartbeat and fake or loopback-controllable I/O, in the
  style of `dmn-test-dmesgnet-phase2.cpp`. No new test may assert a protocol
  outcome after an unconditional `sleep_for`.
- **HARD-16 (MUST):** Disabled tests `dmn-test-dmesgnet-7` through `-9` MUST
  be either fixed and registered, or replaced by equivalent deterministic
  tests and removed. Sleep-driven assertions in `dmn-test-dmesgnet-2`
  through `-6` SHOULD be converted to event/wait-based assertions where the
  tested behavior allows it; any remaining sleeps MUST be documented as
  integration timing margins, not protocol assertions.

## 6. API changes

All changes are additive to `include/dmn-dmesgnet.hpp`:

```cpp
struct Options {
  // ... existing fields unchanged ...
  std::size_t m_membership_expiry_ticks{10};   // HARD-9
  std::size_t m_membership_removal_ticks{15};  // HARD-9
  // optional injected monotonic clock for tests (HARD-10); default real clock
};

struct Status {
  // ... existing fields unchanged ...
  std::size_t m_invalid_envelopes{};     // HARD-1
  std::size_t m_invalid_claims{};        // HARD-2
  std::size_t m_output_failures{};       // HARD-3
  std::size_t m_stale_incarnations{};    // HARD-8
  std::size_t m_peers_suspected{};       // HARD-9
  std::size_t m_peers_expired{};         // HARD-9
  std::size_t m_replays_sent{};          // HARD-11
  std::size_t m_repair_unavailable{};    // HARD-13
};
```

No constructor, method signature, protobuf schema for application messages,
or public behavior of `Dmn_DMesg` changes. The sys message gains an
incarnation field; nodes that do not send it (older peers) are treated as
incarnation-zero peers — validation of their other fields still applies, and
the interaction MUST be covered by a mixed-version test.

## 7. Implementation phases (test-first)

Each phase: (1) add the named failing tests, (2) implement the smallest
change that passes them, (3) run
`cd build && ctest -L dmn --output-on-failure` and, when built with
`ENABLE_VALGRIND=ON`, `ctest -L valgrind --output-on-failure` for the touched
tests. New test files follow the `test/dmn-test-<name>.cpp` convention and
are registered with `ADD_TEST_EXECUTABLE(...)` in `test/CMakeLists.txt`.

### Phase H1 — Validation and truthful status (HARD-1..5)

- Tests first: `test/dmn-test-dmesgnet-validation.cpp` — malformed envelope,
  unknown kind, empty/self identifier, malformed master claim, oversized
  frame, and forced serialization/write failure on each outbound path;
  assert the exact `Status` counter deltas.
- Implementation: inbound validation gate in `createInputHandlerProc()`;
  serialization/write checks in `writeOutput()`, pending-drain, heartbeat,
  replay, and shutdown paths.

### Phase H2 — Deterministic election (HARD-6, HARD-7, HARD-10)

- Tests first: `test/dmn-test-dmesgnet-election.cpp` — equal-timestamp
  conflict resolved by identifier; timeout behavior driven by an injected
  clock advanced deterministically; no reliance on wall time.
- Implementation: ordered-pair seniority comparison; monotonic clock helper
  with injection seam.

### Phase H3 — Incarnation and membership liveness (HARD-8, HARD-9)

- Tests first: `test/dmn-test-dmesgnet-membership.cpp` — stale incarnation
  rejection; peer suspected and expired as the injected clock advances past
  the tick bounds; expiry not affecting election authority; status counters.
- Implementation: incarnation generation and sys field; per-peer
  last-seen monotonic timestamps; suspect/remove transitions in the
  heartbeat tick handler.

### Phase H4 — Replay and conflict-repair refactor (HARD-11..14)

- Tests first: `test/dmn-test-dmesgnet-replay.cpp` — replay on new
  incarnation join; no replay on duplicate join; peer replacement at equal
  count triggers replay; repair with missing cache/output is a counted
  no-op; mixed-version peer (no incarnation) still converges.
- Implementation: join detection keyed by `(identifier, incarnation)`;
  bounded per-peer replay ledger; repair guard completion; header
  documentation restatement.

### Phase H5 — Suite modernization (HARD-15, HARD-16)

- Fix or replace `dmn-test-dmesgnet-7` through `-9`; convert feasible
  sleep-based assertions in `-2` through `-6`; document any remaining
  integration timing margins in the test file comments.

Phases H1–H4 are independently mergeable. Phase H5 may proceed in parallel
but MUST NOT be used to weaken a failing assertion into a passing sleep.

## 8. Acceptance criteria

1. All requirement IDs HARD-1 through HARD-14 have at least one named,
  deterministic, registered test that fails without the corresponding
  implementation change.
2. `ctest -L dmn` passes with zero disabled DMesgNet tests (or with disabled
   tests replaced per HARD-16), and the touched tests pass under
   `ctest -L valgrind` when valgrind is enabled.
3. `Dmn_DMesgNet::Status` reports every rejection/failure category listed in
   section 6, and its documentation states that local write success is not
   remote receipt.
4. The header documentation of `dmn-dmesgnet.hpp` and
   [`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md) are updated so the
   documented behavior matches the implementation, and both continue to
   state there is no authentication, consensus, durable history, or
   exactly-once delivery.
5. No public constructor or existing method signature changes; existing
   callers compile unmodified.
6. `-Wall -Wextra -Wpedantic` builds remain warning-free, and new public
   headers follow the repository header-documentation format.

## 9. Relationship to other specifications

- [`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md): source of the gap
  analysis; update its status when phases land.
- [`dmn-dmesgnet-discovery-integration-spec.md`](dmn-dmesgnet-discovery-integration-spec.md):
  consumes `Dmn_DMesgNet` sessions; the hardening changes are orthogonal to
  the coordinator boundary.
- [`dmn-discovery-phase-9-2-spec.md`](dmn-discovery-phase-9-2-spec.md):
  transport-level authentication; explicitly out of scope here.
- [`dmn-distributed-lock-spec.md`](dmn-distributed-lock-spec.md) and
  [`dmn-distributed-lock-dmesgnet-spec.md`](dmn-distributed-lock-dmesgnet-spec.md):
  must not treat this hardening as a foundation for network-safe locking.
