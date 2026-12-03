<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# Codebase assessment for MVP selection

**Status:** Code-derived inventory, December 2026. Sources are the module
specifications in `docs/specs/` and the implementation they cite.

## What Dmn is today

A C++23 library (static, installable, `find_package(Dmn CONFIG)` consumable)
with optional Linux/macOS platform layers and a set of applications:

- **Core infrastructure** (headless, POSIX/pthreads): coroutine-based runtime
  with signal management and priority job scheduling (`Dmn_Runtime`), async
  task/process wrappers (`Dmn_Async`, `Dmn_Proc`), mutex and Michael–Scott
  lock-free blocking queues, in-flight shutdown guards, UDP sockets, FIFO
  pipes, timers, pub/sub observers, caller-driven state machines, and an
  interval B-tree.
- **Messaging**: `Dmn_DMesg` local topic messaging with per-topic counters,
  last-value playback, and conflict detection; `Dmn_DMesgNet` bridges topics
  across injected I/O endpoints (in-process, Kafka, D-Bus) with best-effort
  heartbeats and membership.
- **Discovery**: `Dmn_DiscoveryClient` — DNS-SD browse/resolve/advertise with
  owned TXT metadata and typed errors; Avahi (Linux) and Bonjour (macOS)
  backends; isolated-daemon test fixtures; `Dmn_DMesgNetDiscovery` integration;
  a proven "advertise bootstrap address in TXT, client connects to the TXT
  value" pattern (Kafka TXT-discovery test).
- **Bluetooth**: BlueZ inventory/discovery/pair/connect over D-Bus, a
  backend-neutral GATT client contract, BlueZ GATT implementation, and an ANCS
  (iPhone notification) client validated on real iPhones.
- **Applications**: BlueZ and ANCS CLIs; GTK 4 and COSMIC Bluetooth apps with a
  shared engine and a hardware-free demo backend; Kafka examples; a DMesg
  daemon stub.
- **Quality infrastructure**: feature-gated CMake options, GoogleTest suites,
  private-bus BlueZ/Avahi fakes, fault-injection and Valgrind labels, a Docker
  test image, Doxygen docs, and code-derived specs with honest gap lists.

## Distinctive strengths (reuse leverage)

1. **Discovery with structured metadata.** The TXT-carrying advertisement and
   typed, owned candidate model is rare among C++ wrappers; most projects hand
   users the raw Avahi/Bonjour C APIs. The Kafka test proves the full
   "discover → read TXT → connect elsewhere" flow end to end.
2. **Last-value state topics with conflict detection.** DMesg's per-topic
   counters and playback give "current state" semantics that brokerless
   messaging libraries (ZeroMQ/NNG) do not provide and that full brokers
   (Kafka, MQTT brokers) provide only with infrastructure.
3. **Deterministic test seams.** Injected I/O endpoints, private D-Bus/Avahi
   fixtures, and demo backends let downstream users test without hardware or
   daemons — a strong adoption feature for a library.
4. **Honest specifications.** Every module ships a spec with explicit
   non-goals; this reduces integration surprise and support burden.

## Documented limitations that constrain product claims

- DMesgNet is **best effort**: no reliable/authenticated delivery, no
  consensus, no fencing, timing-driven tests for parts of the suite
  (`docs/specs/dmn-dmesgnet-spec.md`). DMesgNet phase 9.1 coordinator
  callbacks may overlap/out-of-order under concurrency.
- DLock is a **partial prototype**; the specs forbid relying on it for
  distributed locking (`docs/specs/dmn-distributed-lock-spec.md`).
- Kafka `read()` conflates idle timeout and some errors; producer delivery
  correlation has gaps (`docs/specs/kafka-spec.md`).
- Discovery is LAN-scoped, unauthenticated, and not a reachability or
  freshness guarantee (`docs/specs/dmn-mdns-discovery-spec.md`).
- BlueZ/ANCS: single selected-iPhone session, no pairing agent, no reconnect
  workflow, CLI missing specified `--wait-services-resolved`; Linux + D-Bus
  only (`docs/specs/ancs-bluez-client-spec.md`,
  `docs/specs/bluez-discovery-cli-spec.md`).
- GUI apps are process-local with bounded in-memory feeds by design; release
  qualification is outstanding.

## Embedded / downstream integration readiness

| Factor | State | Consequence |
| --- | --- | --- |
| Language | C++23 required | Needs GCC 13+/Clang 17+ class toolchains; fine for embedded Linux (Yocto/Buildroot recent), not for older vendor SDKs or bare-metal/RTOS. |
| OS assumptions | POSIX, pthreads, signals, BSD sockets | Embedded Linux OK; no RTOS/Windows path. |
| Core library deps | None beyond libc/libpthread (+Protobuf/rdkafka only when DMesgNet/Kafka enabled) | Core + discovery subset can stay small. |
| Discovery deps | Avahi daemon + libavahi-client (Linux) or Bonjour (macOS) | Acceptable on embedded Linux that already runs Avahi (common); devices without Avahi need a future self-contained mDNS backend — large effort. |
| Bluetooth deps | D-Bus + BlueZ, Linux only | Not embedded-portable; keep optional. |
| Cross-compiling | Not exercised; Avahi SOURCE provider explicitly refuses cross-compile | Needs qualification before claiming Yocto/Buildroot support. |
| Packaging | `find_package(Dmn CONFIG)` with feature-conditional targets, tested by external consumer fixtures | Ready for library consumers today. |

## Conclusion for MVP selection

Dmn's most defensible product shape is a **library-first** offering: the
discovery + messaging + async core, consumed via CMake, with applications as
reference implementations. The Bluetooth apps remain a separate desktop
product line. Anything claiming distributed-safety guarantees (DLock,
"reliable" DMesgNet) is off the table until the documented gaps are closed.
