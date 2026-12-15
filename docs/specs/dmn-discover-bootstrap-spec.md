<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# Discover-then-Connect Bootstrap Library and `dmn-discover` CLI

**Status: implemented and tested on Linux (Avahi); macOS Bonjour and
embedded cross-compile qualification remain environment-dependent.** This
document specifies the minimum viable product
(MVP) derived from [`../research/mvp-proposal.md`](../research/mvp-proposal.md):
a small, production-grade bootstrap layer on top of the existing discovery
library, a diagnostic CLI, promoted examples, and an embedded qualification
slice. Nothing here changes the existing `Dmn_DiscoveryClient` contract; the
[dns-sd discovery specification](dmn-mdns-discovery-spec.md) remains the
source of truth for browse/resolve/advertise behavior, and all of its
non-goals (no authentication, no reachability guarantee, LAN scope) apply to
every artifact defined here.

## 1. Goal and boundaries

Make the proven "advertise bootstrap metadata in TXT; client discovers and
connects to the TXT value" pattern a supported, documented, one-paragraph
integration: an agent advertises where a service lives (possibly a different
host or an internet endpoint), and a client obtains a validated endpoint
string with a single blocking helper call, without learning the browse /
snapshot / TXT-decoding machinery.

### In scope

1. **Bootstrap helper** (`dmn-discovery-bootstrap.hpp`, `namespace dmn`):
   TXT entry validation/encoding, TXT value extraction, and a bounded
   `resolveFirst()` convenience that browses a service type, waits for one
   matching candidate, extracts one TXT key, and returns an owned result.
2. **`dmn-discover` CLI**: human and script-friendly `browse`, `advertise`,
   and `resolve` subcommands over the same library.
3. **Promoted examples**: the existing UDP echo agent/client and Kafka
   TXT-bootstrap tests become documented, installable examples.
4. **Embedded qualification slice**: a documented minimal feature set, a
   cross-compile CI leg, and Avahi-on-image deployment notes.

### Out of scope

- DMesgNet integration, multi-peer fan-out, membership, reliability, or any
  change to `Dmn_DMesgNetDiscovery`; those belong to
  [dmn-dmesgnet-discovery-integration-spec.md](dmn-dmesgnet-discovery-integration-spec.md).
- Authentication, authorization, encryption, or trust decisions on TXT
  content. The library validates **format only**; consumers validate content.
- A self-hosted mDNS responder for Avahi-less targets, Windows support,
  service subtypes, unicast DNS-SD, or long-running daemon mode.
- Persistent discovery history, caching across process runs, or reachability
  probing of discovered endpoints.
- Continuous `watch`, service-type enumeration, a C ABI, and the appliance
  board. Those are proposed in
  [dmn-appliance-presence-spec.md](dmn-appliance-presence-spec.md) and do not
  change this contract.
- The Kafka test's broker fixture; examples document prerequisites instead of
  embedding infrastructure.

## 2. Design principles and conventions

All new code follows [CONSTITUTION.md](../../CONSTITUTION.md) and the existing
discovery patterns, which this specification adopts unchanged:

- **Owned values in, owned values out.** No backend handles, no borrowed
  buffers, no callbacks holding internal references.
- **`std::expected` results.** Helpers return `Dmn_DiscoveryValueResult<T>`;
  they never throw for expected failures and never terminate on bad input.
- **Reuse, don't wrap again.** The bootstrap helper is a thin composition
  over `Dmn_DiscoveryClient`, not a parallel API, and it adds no new public
  backend seam. Verified test seams in the current codebase are:
  (a) detail-level in-memory fakes in `test/dmn-test-discovery-*.cpp`,
  (b) the link-time fake `dns_sd.h` plus `FakeBonjour` API fake in
  `test/cmake-bonjour/` / `test/dmn-test-discovery-bonjour.cpp`, and
  (c) the isolated Avahi daemon fixtures in `test/cmake-avahi/`.
  `Dmn_DiscoveryClient::create()` hardwires the platform backend
  (`src/dmn-discovery.cpp`); there is no client-level fake injection.
  The helper is therefore split into **pure functions** (TXT validation,
  extraction, candidate selection — fully deterministic unit tests) and a
  **thin polling loop** whose snapshot/sleep/stop providers are injected at a
  `dmn::detail` seam for tests. Real-client lifecycle is covered by the
  existing isolated-daemon integration tests refactored onto the helper
  (section 8), not by a new fake client.
- **Explicit lifetimes.** `resolveFirst()` owns a short-lived internal client
  or borrows a caller's client; both forms stop and shut down deterministically
  on every exit path, including timeout and error.
- **Naming.** Types use the `Dmn_` prefix and PascalCase; enum values use
  `k`-prefixed PascalCase; members use `m_`; files are lowercase
  hyphen-separated with paired `.hpp`/`.cpp` basenames.
- **Formatting.** LLVM clang-format via
  `scripts/run-tab-check-and-clang-format.sh`; `-Wall -Wextra -Wpedantic`
  clean.

One deliberate deviation from "match nearby code": the helper is **blocking
with a mandatory deadline**, unlike the event-driven client API. Rationale:
the MVP's adoption story is "three calls instead of a state machine"; the
blocking form is implemented strictly as a composition of the existing
browse + snapshot polling loop already proven by
`test/dmn-test-kafka-discovery.cpp`, and its deadline is required (no
infinite wait is representable). The event-driven API remains the production
tool for long-lived browsing; the CLI and examples document both.

## 3. TXT bootstrap metadata convention

### 3.1 Entry format

A bootstrap TXT entry is one DNS-SD string of the form `key=value` per
[RFC 6763 §6](https://www.rfc-editor.org/rfc/rfc6763). Rules enforced by the
validation helper:

- `key` is 1–63 bytes of printable US-ASCII (0x20–0x7E) excluding `=`;
  case-insensitive on comparison, case-preserving on the wire.
- `value` is opaque UTF-8-compatible bytes; it may be empty (`key=`).
- The total encoded entry is at most 255 bytes (single DNS-SD string).
- An advertisement contains a given key at most once; the encode helper
  rejects duplicates. On extraction, the first occurrence wins and later
  duplicates are ignored, per RFC 6763 §6.4 key comparison rules.

### 3.2 Reserved bootstrap keys

| Key | Meaning | Consumer requirement |
| --- | --- | --- |
| `bootstrap` | `host:port` endpoint string for the advertised service's actual data connection, which may differ from the SRV target. | Parse and connect; reject values failing `validateBootstrapEndpoint()`. |
| `version` | Decimal metadata convention version; currently `1`. | Ignore unknown keys; treat missing `version` as `1`. |

`validateBootstrapEndpoint()` accepts only a DNS hostname, IPv4, or IPv6
literal followed by a colon and a decimal port in 1–65535. It performs **no**
DNS resolution and no connection. Any stronger policy (TLS-required,
allow-lists) belongs to the consumer and must be documented there — as the
Kafka discovery test already does.

### 3.3 Service type naming

Dmn-defined bootstrap services use types matching
`_dmn<name>._tcp` / `_dmn<name>._udp` (for example `_dmnkafka._tcp`,
`_dmnecho._udp`), 1–15 bytes total per RFC 6763 §7. Third parties use their
own registered types; the library never hardcodes a type list.

## 4. Public API

New public header `include/dmn-discovery-bootstrap.hpp`, non-template
implementation in `src/dmn-discovery-bootstrap.cpp`. Like every existing
`dmn-discovery-*.hpp`, the header is **excluded** from the standalone-header
check glob (`test/CMakeLists.txt` skips `dmn-discovery-*`); standalone
compile evidence comes instead from the installed-package consumer fixture
(section 7), which is the stronger check. The helper is built only when
`ENABLE_DMN_DISCOVERY=ON` and is exported as part of the existing `dmn`
target; no new library target is introduced.

```cpp
namespace dmn {

/**
 * @brief Validated TXT entry builder; rejects invalid keys, oversized
 * entries and duplicate keys within one list.
 */
Dmn_DiscoveryValueResult<Dmn_DiscoveryTxtEntry>
encodeDiscoveryTxtEntry(std::string_view key, std::string_view value);

Dmn_DiscoveryResult
validateDiscoveryTxtEntries(const std::vector<Dmn_DiscoveryTxtEntry> &entries);

/**
 * @brief Extract the value of the first TXT entry matching key.
 *
 * Returns empty when the key is absent, the candidate's TXT is absent or
 * unresolved, or the value is empty; returns InvalidArgument when the key is
 * itself invalid. Duplicate keys are not an error: the first occurrence
 * wins, per RFC 6763 section 6.4.
 */
Dmn_DiscoveryValueResult<std::optional<std::string>>
extractDiscoveryTxtValue(const Dmn_DiscoveryCandidate &candidate,
                         std::string_view key);

Dmn_DiscoveryResult
validateBootstrapEndpoint(std::string_view endpoint);

struct Dmn_DiscoveryBootstrapRequest {
  std::string service_type;                          ///< Required, e.g. "_dmnecho._udp".
  std::string domain{"local."};                      ///< Browse domain.
  std::string instance;                              ///< Required instance label; empty = any instance.
  std::string txt_key;                               ///< TXT key to extract; empty skips extraction.
  std::chrono::milliseconds timeout{5000};           ///< Mandatory overall deadline; must be > 0.
  std::optional<std::uint32_t> interface_index{};    ///< Interface selection; empty = all.
  std::vector<Dmn_DiscoveryAddressFamily> address_families{
      Dmn_DiscoveryAddressFamily::IPv4};             ///< Resolve families.
};

struct Dmn_DiscoveryBootstrapResult {
  Dmn_DiscoveryCandidate candidate;                  ///< Owned winning candidate.
  std::optional<std::string> value;                  ///< Extracted TXT value, if requested and present.
};

/**
 * @brief Wait for the first fully resolved candidate and extract its TXT value.
 *
 * The overload taking a client uses the caller's client and a browser owned by
 * the call; the parameterless-client overload creates, stops, and shuts down a
 * short-lived internal client. Both always stop their browser before
 * returning. Failure to observe any candidate with a resolved SRV record
 * before the deadline returns Resolution; a deadline of zero or less returns
 * InvalidArgument. The first candidate is defined by snapshot order at the
 * moment a fully resolved match appears; no preference ranking is applied.
 */
Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
resolveFirstDiscoveryBootstrap(const Dmn_DiscoveryBootstrapRequest &request);

Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
resolveFirstDiscoveryBootstrap(Dmn_DiscoveryClient &client,
                               const Dmn_DiscoveryBootstrapRequest &request);

namespace detail {

/**
 * @brief Test seam: the polling/selection loop with injected providers.
 *
 * The public overloads above are thin wrappers that construct this call with
 * a real browser's snapshot(), a stop check, and std::this_thread::sleep_for.
 * Unit tests inject scripted providers; no discovery client or backend is
 * required. This function is implementation detail and not installed API.
 */
using DiscoveryBootstrapPoll =
    std::function<Dmn_DiscoveryValueResult<Dmn_DiscoverySnapshot>()>;

Dmn_DiscoveryValueResult<Dmn_DiscoveryBootstrapResult>
pollFirstDiscoveryBootstrap(const Dmn_DiscoveryBootstrapRequest &request,
                            const DiscoveryBootstrapPoll &poll,
                            const std::function<void(std::chrono::milliseconds)> &sleep);

} // namespace detail

} // namespace dmn
```

Contract notes:

- `resolveFirst` waits until a candidate has both an SRV record and, when
  `txt_key` is non-empty, TXT state `Present`; partially resolved candidates
  keep waiting until the deadline.
- Polling uses the existing `snapshot()` + `sleep_for` pattern with a 20 ms
  interval (matching `test/dmn-test-kafka-discovery.cpp`); no new threading
  primitives are introduced. `browse()` requires a non-empty handler, so the
  wrapper installs an internal discard handler and never invokes any
  caller-supplied callback.
- `resolveFirst` never calls the caller's event handler; callbacks remain the
  caller's business.
- All errors carry `Dmn_DiscoveryError` with an appropriate
  `Dmn_DiscoveryErrorKind` (`InvalidArgument`, `Resolution`,
  `BackendUnavailable`, `Stopped`).

## 5. `dmn-discover` CLI contract

New executable `dmn-discover` in `src/app/dmn-discover-cli.cpp`, gated by a
new default-OFF option `ENABLE_APP_DISCOVER_CLI` (requires
`ENABLE_DMN_DISCOVERY=ON`), installed with a man page following the
`dmn-bluez-cli` precedent (`src/app/CMakeLists.txt`, `docs/man/`).

### Subcommands

```text
dmn-discover browse   <service-type> [--domain D] [--timeout MS] [--interface N]
dmn-discover resolve  <service-type> [--txt-key K] [--domain D] [--timeout MS] [--interface N]
dmn-discover advertise <instance> <service-type> <port> [--txt K=V]... [--domain D]
```

- `browse` prints one line per candidate as it settles:
  `INSTANCE | TYPE | DOMAIN | HOST | PORT | ADDRESSES | TXT` and exits 0 on a
  clean timeout, 2 on usage error, 1 on discovery failure.
- `resolve` is a thin shell over `resolveFirstDiscoveryBootstrap()`: on
  success it prints only the extracted value (or the SRV `host:port` when no
  `--txt-key` is given) so scripts can capture it; exit 3 when nothing
  resolves before the deadline.
- `advertise` registers, prints `established` on the Established state, then
  blocks until SIGINT/SIGTERM and withdraws; exit 4 on collision, 1 on other
  registration failure. Signal handling uses `Dmn_Runtime_Manager` hooks, not
  raw `signal()`.
- All TXT output renders entries as `key=value` with non-printable bytes
  escaped as `\xNN`. `--timeout` defaults to 5000 ms; `--domain` defaults to
  `local.`.

### Non-goals for the CLI

Continuous watch mode, JSON output, domain enumeration, and service-type
browsing (`_services._dns-sd._udp`) are deferred until requested.

## 6. Promoted examples contract

- `src/app/dmn-example-echo-agent.cpp` and `src/app/dmn-example-echo-client.cpp`:
  the logic of `test/cmake-avahi/discovery-udp-echo-test.cpp`, split into two
  small programs with command-line service type and message arguments. The
  client uses `resolveFirstDiscoveryBootstrap()` with `--txt-key bootstrap`.
- `src/app/dmn-example-kafka-agent.cpp`: advertises `_dmnkafka._tcp` with a
  configurable TXT `bootstrap=` value; the consumer side is documented as
  "use `dmn-discover resolve` or the helper, then construct `Dmn_Kafka`" —
  the existing `test/dmn-test-kafka-discovery.cpp` remains the end-to-end
  proof and is referenced, not duplicated.
- Per CONSTITUTION.md section 2, executables live in `src/app/`; no new
  top-level `examples/` directory is introduced. Examples build under
  `ENABLE_APP_DISCOVER_CLI` (same gate), install under `bin/`, and each
  carries a `docs/man` page. They contain no credentials, no hardcoded
  non-loopback addresses, and print the TXT-is-untrusted reminder on startup.

## 7. Build and packaging contract

- `ENABLE_APP_DISCOVER_CLI` defaults OFF; configuring it with
  `ENABLE_DMN_DISCOVERY=OFF` is a `FATAL_ERROR`, matching the existing
  option-dependency style.
- The bootstrap helper ships in the installed `dmn` target's include set; the
  existing `test/cmake-package/` consumer fixture gains a consumer that calls
  `resolveFirstDiscoveryBootstrap()` to prove the installed surface.
- No new third-party dependencies. The embedded qualification slice adds: a
  documented minimal configuration
  (`-DENABLE_DMN_DMESGNET=OFF -DENABLE_DMN_DISCOVERY=ON` plus the helper), a
  documented `aarch64-linux-gnu` cross-compile recipe (Avahi provider
  `SYSTEM` with a sysroot), and `docs/` deployment notes covering the Avahi
  daemon requirement and `allow-interfaces` guidance for multi-NIC and
  container hosts. Because this repository does not track CI workflows, the
  cross-compile leg is documentation-only in this milestone; automating it is
  follow-up work once a CI home exists.

## 8. Tests and acceptance gates

Every step in section 9 lands only with its tests passing; new tests are
named per `test/dmn-test-<component>.cpp` and registered through
`ADD_TEST_EXECUTABLE` / the existing Avahi fixture scripts.

### Unit tests (deterministic, no daemon) — `test/dmn-test-discovery-bootstrap.cpp`

The test executable compiles `src/dmn-discovery-bootstrap.cpp` directly (the
`dmn-test-discovery-bonjour` pattern) so it can exercise the `dmn::detail`
seam without a client or backend:

1. `encodeDiscoveryTxtEntry` accepts boundary-valid input (1-byte key,
   255-byte entry, empty value) and rejects: empty key, key with `=` or
   non-printable bytes, 256-byte entry, duplicate keys in
   `validateDiscoveryTxtEntries`.
2. `extractDiscoveryTxtValue`: present/absent key, empty value, absent TXT
   (`txt_state != Present`), invalid key, and duplicate key returning the
   first occurrence.
3. `validateBootstrapEndpoint`: accepts `127.0.0.1:9092`, `broker.local:443`,
   `[::1]:9092`; rejects missing port, port 0/65536, empty host, spaces.
4. `detail::pollFirstDiscoveryBootstrap` with scripted providers: returns the
   first fully resolved candidate in snapshot order; keeps waiting while
   candidates are partially resolved (missing SRV, TXT not `Present`);
   propagates a poll failure; returns `Resolution` at the deadline with no
   match; returns `InvalidArgument` for zero/negative timeout, empty service
   type, or invalid `txt_key`; the injected sleep function records the 20 ms
   cadence and the total number of polls is deadline-bounded.

### CLI tests — `test/dmn-test-discover-cli.cpp` plus an opt-in fixture

- Argument parsing and exit codes (0/1/2/3/4): the CLI keeps parsing and
  output formatting in testable free functions (constitution delegation
  pattern), unit-tested without a daemon; end-to-end subcommand behavior is
  covered by the isolated-Avahi fixture below.
- Isolated-Avahi integration test (`test/cmake-avahi/`, default OFF with the
  existing real-daemon option): `advertise` in the background, `resolve`
  prints the TXT value, `browse` lists the instance, SIGINT withdraws.

### End-to-end and packaging gates

- The existing `test/cmake-avahi/discovery-udp-echo-test.cpp` and
  `test/dmn-test-kafka-discovery.cpp` are refactored to call the new helper
  instead of open-coding the poll loop — this is the regression proof that
  the helper is sufficient for the MVP's own use cases.
- A new `test/cmake-package/` consumer links the installed package and calls
  the helper (build-and-run smoke).
- The documented aarch64 cross-compile recipe in
  `docs/dmn-discovery-embedded.md` is followed once manually and the result
  recorded before claiming embedded qualification.
- Full `ctest -L dmn`, `-L dmn-discovery`, and `-L dmn-avahi` suites pass;
  `-L kafka` passes in the Docker image.

### Acceptance criteria

1. A downstream project using only the installed package and the quickstart
   resolves a TXT bootstrap endpoint in ≤ 15 lines of C++.
2. `dmn-discover advertise` + `dmn-discover resolve` round-trip on one
   machine with the system Avahi daemon, no code written.
3. No public API or docstring claims authentication, reachability, freshness,
   or delivery guarantees; the security note (TXT is untrusted) appears in
   the helper's header comment, the CLI man page, and both examples.
4. `git grep` finds no source/build-tree absolute paths in installed
   artifacts; the package consumer tests pass from a relocated prefix.

## 9. Implementation sequence (test-driven)

Each step is a small, independently verifiable change suitable for a single
agentic coding session: write the failing test first, implement, run the
narrowest ctest selection, format, and stop.

1. **TXT helpers.** Tests for `encodeDiscoveryTxtEntry`,
   `validateDiscoveryTxtEntries`, `extractDiscoveryTxtValue`,
   `validateBootstrapEndpoint` → implement → `ctest -R dmn-test-discovery-bootstrap`.
2. **Polling loop.** `detail::pollFirstDiscoveryBootstrap` scripted-provider
   tests → implement → rerun bootstrap tests.
3. **Public overloads.** `resolveFirstDiscoveryBootstrap` (caller-client and
   short-lived-client forms) as thin wrappers; covered indirectly here and
   against a real client in step 4 — no fake client is built.
4. **Refactor existing tests onto the helper.** UDP echo and Kafka discovery
   tests use `resolveFirst`; run `-L dmn-avahi` and the Docker `-L kafka`.
5. **`dmn-discover` CLI.** Parsing/exit-code tests → implement → isolated
   fixture test → man page.
6. **Examples promotion + docs.** Quickstart, security notes, embedded
   deployment notes; examples build under the option.
7. **Packaging consumer + embedded slice.** Package fixture consumer;
   embedded deployment notes and the documented cross-compile recipe.
8. **Qualification.** Full test matrix, valgrind labels, Docker image run;
   update the spec status line and `docs/specs/README.md`.

## 10. Codebase alignment

Reviewed against the current implementation, this specification requires
**no changes to existing library code** and introduces no new conventions:

- It composes `Dmn_DiscoveryClient` as-is; the verified absence of a
  client-level fake seam is handled by the pure-function/`detail`-injection
  split rather than by modifying the client.
- It reuses the existing error type, result aliases, snapshot model, and
  20 ms snapshot-polling idiom already proven in
  `test/dmn-test-kafka-discovery.cpp`.
- It follows the established discovery-header exclusion from the
  standalone-header glob, the `src/app/` executable location, the
  `ADD_TEST_EXECUTABLE` / isolated-fixture test patterns, and the
  default-OFF feature-option style.
- The one deliberate API-shape deviation (a blocking helper with mandatory
  deadline) is documented in section 2 and is additive only.

No codebase-wide refactor is proposed; adopting this spec leaves all existing
contracts and tests valid.

## 11. Risks and explicit decisions

- **Blocking API in an async codebase:** accepted for adoption ergonomics;
  bounded by a mandatory deadline and implemented over the existing snapshot
  loop; the event-driven API remains primary.
- **Avahi dependency on embedded images:** documented requirement with
  `allow-interfaces` guidance; a self-contained backend is a future option,
  not promised.
- **C++23 toolchain floor:** documented; no compatibility shim in scope.
- **TXT trust:** format validation only, stated in every artifact's docs.
- **First-candidate semantics:** snapshot order, no ranking; documented so
  multi-instance selection remains a deliberate consumer choice.

## 12. Relationship to adjacent specifications

- [dmn-mdns-discovery-spec.md](dmn-mdns-discovery-spec.md) — underlying
  client contract; unchanged.
- [dmn-dmesgnet-discovery-integration-spec.md](dmn-dmesgnet-discovery-integration-spec.md)
  — separate DMesgNet integration; untouched.
- [cmake-package-spec.md](cmake-package-spec.md) — packaging mechanism
  reused for the consumer gate.
- [bluez-discovery-cli-spec.md](bluez-discovery-cli-spec.md) — CLI contract
  style precedent (`dmn-bluez-cli`).
- [kafka-spec.md](kafka-spec.md) — the Kafka TXT-discovery test is the
  reference consumer of this MVP.

## 13. Research references

- [RFC 6763 — DNS-Based Service Discovery](https://www.rfc-editor.org/rfc/rfc6763)
  (TXT format §6, service type rules §7).
- [RFC 6762 — Multicast DNS](https://www.rfc-editor.org/rfc/rfc6762).
- [Avahi client API guidance](https://avahi.org/doxygen/html/).
- [`../research/mvp-proposal.md`](../research/mvp-proposal.md) and
  [`../research/feature-candidates.md`](../research/feature-candidates.md) —
  product rationale and ranking.
