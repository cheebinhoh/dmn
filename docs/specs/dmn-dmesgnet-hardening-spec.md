<!-- Copyright © 2025 - 2026 Chee Bin HOH. All rights reserved. -->

# Feature Spec: DMesgNet Hardening and Conflict-Resolution Refactor

**Status: Implemented. Revision 4** (revisions 1–2 were
reviewed against the codebase and reworked; see section 10).

This specification defines the hardening work for `Dmn_DMesgNet` identified
by the code-derived review in [`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md)
and listed in [`TODOS`](../../TODOS). It is written for a spec-driven,
test-first implementation: each phase names the failing tests to add before
the implementation change.

Design intent: **small, working improvements to the existing protocol**, not
new protocol machinery. Every requirement is implementable inside the
current single-input/single-output `Dmn_Io<std::string>` architecture.

## 1. Summary

`Dmn_DMesgNet` exchanges DMesg topic state between nodes over injected
`Dmn_Io<std::string>` endpoints. This feature closes the documented
weaknesses:

1. Inbound rejections are partly observable through the existing
   `m_oversized_input`, `m_malformed_input`, and `m_invalid_input` counters,
   but the validation gate has no aggregate envelope counter and no check
   that a sys sender is not impersonating the local node name.
2. Master-claim reconciliation compares wall-clock initialization
   timestamps with no tie-break; equal timestamps make the outcome depend
   on message arrival order.
3. Silent peers remain in the membership list until an explicit `Destroyed`
   arrives; only the followed master has a timeout.
4. Replay of cached topic values is triggered by neighbor-count growth, so
   replacing one peer with another at the same count never triggers it, and
   a restarted peer may never receive current state.
5. Integration tests `dmn-test-dmesgnet-2` through `-9` keep their
   assertions in `main()` outside the GoogleTest framework, and several
   assert protocol outcomes after fixed sleeps.

The best-effort contract is unchanged: no authentication, no durable
history, no consensus, no exactly-once delivery, no guarantee that a
locally written message is received or applied remotely.

## 2. Design objectives and constraints

Objectives:

1. Every inbound rejection is observable through `Dmn_DMesgNet::Status`.
2. Election seniority is pairwise deterministic; local timeout behavior is
   driven by delivered heartbeat ticks.
3. A joining, rejoining, or replaced peer reliably triggers one replay of
   cached topic state.
4. All new tests are deterministic: injected heartbeat sources and
   controllable fake I/O, in the style of `test/dmn-test-dmesgnet-phase2.cpp`.

Constraints (existing design approach, kept deliberately):

- **Keep it simple.** Extend `Options`, `Status`, and internal state. No
  new public class hierarchy, no new threads, no persistence.
- **Delegation pattern.** Clock access is delegated to a small injectable
  helper, mirroring the existing `m_heartbeat_factory` injection.
- **API stability.** Existing constructors and public methods keep their
  signatures. All changes are additive `Options`/`Status` fields. Defaults
  preserve current behavior except membership expiry, which is a bug fix
  and can be disabled explicitly (section 6).
- **Threading model unchanged.** All protocol work runs on the DMesgNet
  async context; the input `Dmn_Proc` reader and heartbeat timer only
  schedule work onto it.
- **No consensus.** No ballots, terms, quorum, or leases. Master election
  remains best-effort self-election with deterministic pairwise
  reconciliation.

## 3. Scope and non-goals

### In scope

- Counting and logging of the existing inbound validation gate, plus one
  new anti-self-impersonation check (HARD-1).
- Outbound write-result checks on every send path (HARD-2).
- Deterministic pairwise election tie-break (HARD-5).
- Tick-driven local timeouts (HARD-6).
- A boot-unique incarnation token enabling rejoin detection and membership
  liveness (HARD-7, HARD-8).
- Join-triggered, locally idempotent replay (HARD-9).
- DMesgNet test-suite modernization (HARD-10).

### Out of scope

- Authentication, encryption, authorization (see
  [`dmn-discovery-phase-9-2-spec.md`](dmn-discovery-phase-9-2-spec.md)).
- Consensus, quorum, RAFT-style election, fencing, or any extension of the
  partial `Dmn_DLock` prototype toward network locking.
- Reliable delivery, acknowledgements, durable history, exactly-once
  semantics, or per-peer unicast routing. Output remains a single broadcast
  `Dmn_Io<std::string>`; replay delivery reaches all connected peers.
- Application-message wire-format changes. The only protobuf change is one
  additive field on `DMesgSysNodePb` (section 6).

## 4. Current behavior baseline

Authoritative description: [`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md).
Load-bearing facts, verified against the code:

- `Options` provides `m_max_frame_bytes` (1 MiB), `m_max_pending_messages`
  (1024), `m_max_pending_bytes` (4 MiB), and `m_heartbeat_factory`.
  Pre-ready outbound buffering is already bounded, FIFO, non-coalescing;
  this specification does not reopen it.
- `Status` already contains `m_output_failures` and
  `m_repair_unavailable`; this feature reuses them and adds counters
  (section 6). `getStatus()` returns a by-value snapshot whose fields are
  sampled independently; tests must read it after deterministic
  synchronization points, not concurrently with mutation.
- The existing inbound gate `isValidNetworkMessage()`
  (`src/dmn-dmesgnet.cpp`) already rejects, before any state mutation:
  invalid/`INVALID` message types; non-sys messages on the reserved sys
  topic or carrying a sys body; sys messages not on the sys topic, without
  a `self` record, with an empty `identifier`, with an undefined or
  `Invalid` state, with missing/invalid timestamps, or with a
  state-inconsistent `masterIdentifier` (non-empty iff `Ready`). These
  rejections already update individual input counters and diagnostics, but
  are not exposed as one aggregate envelope-rejection count.
- Election is enabled only when both endpoints exist at construction. A
  pending node self-elects after `DMN_DMESGNET_MASTERPENDING_MAX_COUNTER`
  (3) delivered heartbeat ticks; a ready node returns to pending after
  `DMN_DMESGNET_MASTERSYNC_MAX_COUNTER` (5) ticks without master sync.
  These are tick counters, and this feature keeps them so.
- Master-claim reconciliation (`reconciliateDMesgPbSys`): on receiving a
  `Ready` sys message whose `masterIdentifier` differs from the local
  node's, the local node compares the **sender node's**
  `initializedTimestamp` with the **local node's**; if the sender is
  earlier, the local node adopts the sender's claimed master. There is no
  tie-break for equal timestamps.
- Replay is currently triggered when the observed neighbor count grows; the
  cached last value per topic is written to the single shared output.
- Inbound ordinary application messages whose running counter is not
  greater than the locally cached counter are marked conflicted before
  local write; inbound `force`+`playback` messages go through
  `writeAndCheckConflict()` under playback semantics, and a rejection there
  increments `m_repair_unavailable`.
- `Dmn_Io<T>::write()` returns `void`; output failure is observable only as
  a thrown exception.
- `writeOutput()` already catches output exceptions, increments
  `m_output_failures`, and enters a sticky failed-output state until
  `setOutputHandler()` installs/re-arms an output handler. Tests that exercise
  multiple outbound paths MUST re-arm the handler between paths.
- Tests `dmn-test-dmesgnet-2` through `-9` are registered in
  `test/CMakeLists.txt` and mostly keep assertions in `main()` rather than
  in `TEST()` bodies; `-8` already contains one `TEST()`, so the migration
  must preserve and complete that partial structure. Several use
  `sleep_for`-based protocol assertions.
  `dmn-test-dmesgnet-phase2.cpp` already demonstrates manual/immediate
  heartbeat injection and controllable fake I/O.

## 5. Functional requirements

Requirement IDs are normative; tests and acceptance criteria reference
them. MUST/SHOULD follow RFC 2119 conventions.

### 5.1 Validation and truthful status

- **HARD-1 (MUST):** Every rejection by the existing
  `isValidNetworkMessage()` gate (enumerated in section 4), the frame-size
  check, and the protobuf parse check MUST increment the new aggregate
  `Status::m_invalid_envelopes` in addition to preserving the existing input
  counters, and be logged via `dmn-debug.hpp`,
  rate-bounded to at most one log line per peer identifier per heartbeat
  interval; frames that fail before a peer identifier is available are
  logged without one. One new check is added after the existing checks and
  after the local-echo skip: a sys message whose `self.identifier` equals the
  local node name, and whose `sourcewritehandleridentifier` is not the local
  node, is rejected (self-impersonation). A frame stamped with this node's
  `sourcewritehandleridentifier` is an echo of a local write. Transports are
  not assumed to suppress echoes, so that frame is ignored and is not an
  invalid envelope. No existing validation check is weakened.
- **HARD-2 (MUST):** Every outbound path (direct send, pending-queue drain,
  heartbeat, replay, conflict repair, final `Destroyed`) MUST be wrapped so
  that an exception thrown by the output `write()` increments the existing
  `Status::m_output_failures` and prevents any cache or pending-queue
  update that would record the message as sent. An absent output handler is
  not a failure: those paths remain guarded no-ops and MUST NOT increment
  `m_output_failures`. Tests inject failure with a fake output handler
  whose `write()` throws, and separately cover the absent-output no-op.
  A replay write failure MUST NOT skip the heartbeat's membership and
  election bookkeeping; the failed replay may be retried on a later eligible
  join/master event.
- **HARD-3 (MUST):** Conflict repair (sending cached state with
  `force`+`playback`) MUST remain a counted no-op — incrementing the
  existing `Status::m_repair_unavailable` — whenever the per-topic cache or
  the output handler is absent. This requirement regression-tests the
  existing guard and extends it to any repair path that lacks it.
- **HARD-4 (MUST):** The `Status` field comments and the
  `dmn-dmesgnet.hpp` header documentation MUST state that a successful
  local `write()` means only local acceptance by the output handler, not
  remote receipt or application.

### 5.2 Deterministic election and timeouts

- **HARD-5 (MUST):** Master-claim reconciliation keeps the current
  structure — the local node compares the sender node's seniority against
  its own — with seniority defined as the ordered pair
  `(initializedTimestamp, identifier)`: earlier timestamp wins; equal
  timestamps are broken by the lexicographically smaller node identifier.
  The comparison MUST be total and deterministic for any pair of nodes.
  Wall-clock initialization timestamps remain the seniority input and are
  documented as best-effort seniority metadata (this feature does not
  correct clock skew); they MUST NOT be used for any local timeout.
  Convergence contract: among nodes that claim themselves master, pairwise
  reconciliation deterministically selects one claimant; followers may
  transiently adopt different claims while competing claimants resolve, and
  MUST converge to the surviving claimant's master within one heartbeat
  propagation after the claimants resolve, assuming timely heartbeat
  delivery. Tests assert the final converged state under controlled
  delivery (including equal timestamps and reordered claims), not
  intermediate follower states.
- **HARD-6 (MUST):** Election pending (3), sync (5), and membership
  liveness thresholds remain counts of delivered heartbeat ticks. A late
  heartbeat evaluates the current counters when it executes; no wall-clock
  time or clock delegate is introduced. Tests inject a manual heartbeat and
  advance ticks explicitly; no test may depend on real elapsed time.

### 5.3 Incarnation and membership liveness

- **HARD-7 (MUST):** Each node generates one incarnation token at
  construction: a random 64-bit nonzero value. The sys message carries it
  as the additive proto3 field `uint64 incarnation = 6;` on
  `DMesgSysNodePb`. Incarnations are **not ordered**; the protocol never
  compares incarnation ages. Each node keeps a bounded FIFO seen-ledger of
  recently observed `(identifier, incarnation)` pairs (fixed capacity 64;
  eviction drops the oldest). The semantics are:
  - each identifier also retains its latest accepted incarnation after a
    membership record is removed. If a current record exists, a different
    pair is a rejoin: the record is replaced with liveness reset, the pair
    is appended to the ledger, replay is triggered per HARD-9, and
    `m_incarnation_changes` increments;
  - a sys message whose pair equals the latest incarnation and the current
    membership record is a normal heartbeat: only liveness is refreshed. If
    the record is absent, the same pair re-creates it with liveness reset and
    no replay or incarnation-change increment;
  - if no current record exists and a pair differs from the retained latest
    incarnation, it is a re-delivery of a superseded boot and is ignored
    (no membership change, no replay), even if its ledger entry was evicted;
    a sys message for an identifier with no retained latest incarnation is a
    join. Incarnations are unordered, so this is the only safe way to
    distinguish a new boot from delayed old traffic;
  - a `Destroyed` removes the membership record regardless of incarnation.
    If the peer is actually alive, its next heartbeat re-creates the
    record; because its pair is still in the ledger, no replay is
    triggered — the rejoining view may hold stale topic state until the
    next publisher update. This best-effort gap MUST be documented in the
    header;
  - peers that never send an incarnation (pre-feature software) are
    incarnation-zero peers: they join and are tracked normally; a restart
    of such a peer is not detectable until its explicit `Destroyed` or
    expiry. This mixed-version behavior MUST be covered by a test.
  With timely heartbeat delivery, the membership record converges to a
  peer's current incarnation within one heartbeat interval; delayed sys
  messages older than the ledger retention window can still flap the record
  — a documented best-effort limitation.
- **HARD-8 (MUST):** Membership liveness uses delivered heartbeat ticks: a
  peer whose record is not refreshed for `m_membership_expiry_ticks` heartbeat
  ticks (default 10) becomes *suspected* (`Status::m_peers_suspected`
  increments); after `m_membership_removal_ticks` (default 15) it is
  removed from the membership list (`Status::m_peers_expired` increments).
  Setting either option to 0 disables liveness tracking entirely and
  restores legacy behavior. Option validation: nonzero expiry must be
  strictly less than removal; invalid combinations are clamped to the
  defaults. Expiry and removal affect only the local membership view; they
  are not authority revocation, not election input, and not proof of peer
  failure, and the header documentation MUST say so.

### 5.4 Join-triggered replay

- **HARD-9 (MUST):** Replay of cached per-topic last values is triggered by
  a join or rejoin event (HARD-7), replacing the neighbor-count trigger,
  and each replayed message MUST carry the `force`+`playback` flags so
  receiving peers with established topic counters apply playback semantics
  instead of entering conflict. The trigger is idempotent per
  `(identifier, incarnation)` pair via the seen-ledger: one replay pass per
  pair within ledger retention. Delivery remains a single broadcast write
  of each cached value to the shared output — it reaches all peers; the
  playback flags plus the existing `writeAndCheckConflict()` path are what
  keep unaffected established peers free of conflict/repair side effects,
  Only the node whose `m_is_master` is true performs the broadcast replay.
  A join observed while not master is recorded as pending and is replayed
  when that node next becomes master; followers never replay merely because
  they observed a join. All pending joins are covered by one replay pass
  when mastership is obtained. This preserves the existing single-owner
  broadcast behavior and prevents duplicate replay broadcasts. A three-peer test MUST
  demonstrate this. A replay pass with an empty
  cache sends nothing; with an absent output handler it is a guarded
  no-op. `Status::m_replays_sent` counts triggered replay passes. Tests
  MUST cover: replay on new-peer join; replay on rejoin with a new
  incarnation; no replay on a duplicate sys message with the same
  incarnation; replay triggered by peer replacement at equal membership
  count; no side effects on an unaffected established third peer; no crash
  and no counter anomalies when the cache is empty or the output handler is
  absent.

### 5.5 Test-suite modernization

- **HARD-10 (MUST):** All tests added by this feature are deterministic per
  section 2. In addition, the assertions of `dmn-test-dmesgnet-2` through
  `-9` MUST be migrated from `main()` into gtest `TEST()` bodies (or the
  files replaced by equivalent deterministic tests and removed from
  `test/CMakeLists.txt`), so every DMesgNet assertion executes inside the
  gtest framework. Sleep-based protocol assertions SHOULD be converted to
  event/wait-based assertions where the tested behavior allows; any
  remaining sleep MUST carry a comment stating it is an integration timing
  margin, not a protocol assertion. No assertion may be weakened to make
  it pass.

## 6. API changes

Additive only, in `include/dmn-dmesgnet.hpp`:

```cpp
struct Options {
  // ... existing fields unchanged ...
  std::size_t m_membership_expiry_ticks{10};   // HARD-8; 0 disables liveness
  std::size_t m_membership_removal_ticks{15};  // HARD-8; 0 disables liveness
};

struct Status {
  // ... existing fields unchanged, including m_output_failures and
  // m_repair_unavailable, which this feature reuses ...
  std::uint64_t m_invalid_envelopes{};    // HARD-1
  std::uint64_t m_incarnation_changes{};  // HARD-7
  std::uint64_t m_peers_suspected{};      // HARD-8
  std::uint64_t m_peers_expired{};        // HARD-8
  std::uint64_t m_replays_sent{};         // HARD-9
};
```

Protobuf: `DMesgSysNodePb` in `src/proto/dmn-dmesg-body.proto` gains
`uint64 incarnation = 6;` (fields 1–5 exist; 6 is free). Proto3 additive
field: absent on the wire means 0, defined as the legacy-peer incarnation
(HARD-7). Internal membership state retains the latest accepted pair by
identifier even after expiry/removal, so delayed superseded traffic cannot
recreate an old record.

No constructor, existing method signature, application-message schema, or
`Dmn_DMesg` behavior changes. Existing callers compile unmodified.

## 7. Implementation phases (test-first)

Each phase: (1) add the named failing tests, (2) implement the smallest
change that passes them, (3) run
`cd build && ctest -L dmn --output-on-failure` and, when built with
`ENABLE_VALGRIND=ON`, `ctest -L valgrind --output-on-failure` for the
touched tests. New test files follow the `test/dmn-test-<name>.cpp`
convention and register with `ADD_TEST_EXECUTABLE(...)` in
`test/CMakeLists.txt`.

Dependencies: **H1 is independent. H2 must land before H3 (membership
accounting) and H3 before H4 (join events). H5 may proceed in parallel.**

### Phase H1 — Validation and truthful status (HARD-1..4)

- Tests first: `test/dmn-test-dmesgnet-validation.cpp` — one case per
  existing gate rule plus the new self-impersonation rule, asserting
  `m_invalid_envelopes` deltas and unchanged rejection behavior; a throwing
  fake output on each outbound path asserting `m_output_failures` and no
  cache update (re-arming with `setOutputHandler()` between paths);
  absent-output guarded no-op asserting no counter change; repair with empty
  cache and with absent output handler asserting `m_repair_unavailable` and
  no crash.
- Implementation: counter increments and rate-bounded logging in the input
  dispatch; the self-impersonation check; write-outcome exception guards;
  header documentation updates.

### Phase H2 — Deterministic election and tick thresholds (HARD-5, HARD-6)

- Tests first: `test/dmn-test-dmesgnet-election.cpp` — equal-timestamp
  conflict resolved by identifier in both arrival orders; three-node
  equal-timestamp reordered-claims final convergence under controlled tick
  delivery; pending (3-tick) and sync (5-tick) behavior unchanged with a
  manual heartbeat; membership thresholds are evaluated only when ticks are
  delivered.
- Implementation: delivered-tick membership accounting; ordered-pair
  seniority comparison in `reconciliateDMesgPbSys`.

### Phase H3 — Incarnation and membership liveness (HARD-7, HARD-8)

- Tests first: `test/dmn-test-dmesgnet-membership.cpp` — join; rejoin with
  new incarnation (state reset, `m_incarnation_changes`); superseded-pair
  re-delivery ignored (A→B→delayed-A no flap); delayed `Destroyed` followed
  by heartbeat re-creation without replay; legacy incarnation-zero peer;
  suspect at 10 ticks and removal at 15 ticks on a manual heartbeat;
  expiry followed by a heartbeat re-creates the latest incarnation without
  replay, while a superseded incarnation after removal remains ignored;
  disabled-liveness legacy mode (options 0); invalid option clamping.
- Implementation: incarnation generation and sys field; seen-ledger;
  per-peer last-seen tick counters; suspect/remove transitions in the tick
  handler.

### Phase H4 — Join-triggered replay (HARD-9)

- Tests first: `test/dmn-test-dmesgnet-replay.cpp` — the six cases
  enumerated in HARD-9, including the three-peer no-side-effects case.
- Implementation: join-event replay trigger keyed to the seen-ledger;
  `force`+`playback` flags on replayed messages; one pass covering all
  pending joins when mastership is obtained; removal of the neighbor-count
  trigger; `m_replays_sent`.

### Phase H5 — Suite modernization (HARD-10)

- Migrate `-2` through `-9` assertions into gtest `TEST()` bodies; convert
  feasible sleep-based assertions; annotate any remaining timing margins.

## 8. Acceptance criteria

1. HARD-1, HARD-2, HARD-3, HARD-5, HARD-6, HARD-7, HARD-8, and HARD-9 each
   have named, deterministic, registered `TEST()` coverage that fails
   without the corresponding implementation. HARD-4 is verified by the
   documented header/status review check, and HARD-10 is verified by the
   gtest migration check that no `main()`-only assertion remains in tests
   `-2` through `-9`.
2. `ctest -L dmn` passes; **all** DMesgNet test assertions execute inside
   the gtest framework; the touched tests pass under `ctest -L valgrind`
   when valgrind is enabled.
3. `Status` reports every counter in section 6 (reusing
   `m_output_failures`/`m_repair_unavailable`); field comments state that
   local write success is not remote receipt. `getStatus()` initializes every
   new field explicitly, and each new counter is read after its triggering
   test synchronization point.
4. `dmn-dmesgnet.hpp` header documentation and
   [`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md) are updated to match the
   implementation, including the election convergence contract, the
   incarnation ledger and flap limitation, the spurious-`Destroyed`
   stale-state gap, the membership-expiry semantics (local view only), and
   the continued absence of authentication, consensus, durable history, and
   exactly-once delivery.
5. No public constructor or existing method signature changes; existing
   callers compile unmodified; the only intentional default-behavior change
   is membership expiry (disable via options = 0).
6. `-Wall -Wextra -Wpedantic` builds remain warning-free; changed public
   headers follow the repository header-documentation format.

## 9. Relationship to other specifications

- [`dmn-dmesgnet-spec.md`](dmn-dmesgnet-spec.md): source of the gap
  analysis; update its status as phases land.
- [`dmn-dmesgnet-discovery-integration-spec.md`](dmn-dmesgnet-discovery-integration-spec.md)
  and [`dmn-discovery-phase-9-2-spec.md`](dmn-discovery-phase-9-2-spec.md):
  transport-level concerns, orthogonal to this protocol hardening.
- [`dmn-distributed-lock-spec.md`](dmn-distributed-lock-spec.md) and
  [`dmn-distributed-lock-dmesgnet-spec.md`](dmn-distributed-lock-dmesgnet-spec.md):
  this hardening is not a foundation for network-safe locking.

## 10. Revision history

- **Revision 4 (2026-12-10):** HARD-1 no longer treats a transport echo of a
  local write as self-impersonation. Echoes are identified by
  `sourcewritehandleridentifier` and ignored; only an unstamped sys claim of
  the local node name is rejected.
- **Revision 3 (2026-12-08):** reworked after the second code review.
  HARD-1 now enumerates and preserves the existing
  `isValidNetworkMessage()` gate (adding only the self-impersonation check)
  and defines logging for frames without a peer identifier. HARD-2 uses
  exception injection (write returns `void`) and distinguishes failed
  writes from absent output. HARD-5 states the realistic convergence
  contract: deterministic pairwise claimant resolution, transient follower
  divergence, convergence within one propagation interval after claimants
  resolve, asserted on final state only. HARD-6 keeps election timeouts as
  delivered-tick counts for membership liveness. HARD-7 adds a bounded FIFO
  seen-ledger
  with explicit rules for superseded-pair re-delivery (ignored; no flap)
  and delayed `Destroyed` (documented stale-state gap). HARD-9 requires
  `force`+`playback` flags on replayed messages and a three-peer
  no-side-effects test. HARD-10 extends gtest migration to tests `-2`
  through `-9`, matching the acceptance criterion.
- **Revision 2 (2026-12-08):** incarnation changed to an unordered
  boot-unique token; election tie-break specified; replay redefined as
  join-triggered over broadcast output; validation rules enumerated;
  Status counters deduplicated; test inventory and phase dependencies
  corrected.
- **Revision 1 (2026-12-08):** initial proposal.
