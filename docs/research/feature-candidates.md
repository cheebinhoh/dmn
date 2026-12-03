<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# Feature candidates for a Dmn MVP

**Status:** Hypotheses ranked by repository fit and pain-point evidence, not
measured demand. Validate with prospective users before committing (see the
decision gates in [mvp-proposal.md](mvp-proposal.md)).

## Evaluation criteria

1. **Real pain point** — a workaround people actually use today (hardcoded
   addresses, heavyweight brokers, manual commissioning).
2. **Dmn leverage** — builds on implemented, tested code rather than new
   subsystems.
3. **Niche, not mimicry** — mature incumbents (ZeroMQ/NNG, MQTT brokers,
   Kafka, Matter, KDE Connect, GNOME Bluetooth) already win the broad cases.
4. **Software-only, truthful claims** — no custom hardware, no claims beyond
   documented semantics.

## Candidate A — "Discover-then-connect" bootstrap library (highest fit)

**Pain point.** Services on a LAN/embedded fleet still ship with hardcoded
IPs, config files, or setup wizards. The raw Avahi/Bonjour C APIs are
callback-heavy and error-prone; embedded C++ options are thin (mature choices
are per-language — python-zeroconf, hashicorp/mdns — or brand new, e.g.
mdnspp). Multi-interface machines and containers make naïve mDNS use flaky.

**Dmn asset.** `Dmn_DiscoveryClient` is implemented on Linux and macOS with
owned TXT metadata, typed errors, cancellation, and isolated-daemon tests.
The Kafka TXT-discovery test demonstrates the differentiating pattern: an
agent advertises *configuration* (a bootstrap address), not just its own SRV
endpoint, and clients connect to the TXT value. That supports the "local
agent points at a remote/internet service" topology the team already cares
about.

**MVP scope.** A small documented library slice — discovery only, no DMesgNet
coupling — plus a `dmn-discover` diagnostic CLI and two examples (UDP echo
agent/client already exist as tests; promote to examples). Explicitly document
non-goals: TXT is untrusted input; discovery is not authentication;
cross-subnet needs a reflector or a registry.

**Effort/risk.** Small-to-medium. Risks: Avahi daemon dependency on embedded
images; C++23 toolchain requirement narrows old-SDK adopters; unvalidated
demand.

## Candidate B — Brokerless LAN state-sync layer for device fleets

**Pain point.** Small fleets (test rigs, kiosks, lab instruments, home-lab
nodes) want shared "current state" topics without running Kafka/MQTT
infrastructure. ZeroMQ/NNG are brokerless but message-oriented: no last-value
cache, no playback, no conflict surface. Full brokers are heavy for a
closet-sized deployment.

**Dmn asset.** DMesg already provides last-value playback, per-topic
counters, and conflict detection; DMesgNet bridges over injected I/O;
discovery (Candidate A) supplies peer bootstrap.

**Gap to close first.** DMesgNet today takes one input and one output
endpoint; multi-peer fan-out, peer registry, and the documented reliability
gaps (validation, bounded pre-ready queues, observable failure status) must
be addressed before this is a product. All claims stay **best effort** — no
consensus, no fencing, no exactly-once.

**Effort/risk.** Medium-to-large, phased: harden DMesgNet observability →
multi-peer UDP transport → discovery-driven membership. Do not start before
Candidate A ships and the DMesgNet spec's gap list is burned down.

## Candidate C — Lightweight headless-device commissioning helper

**Pain point.** Headless embedded devices (no screen/keyboard) need first-boot
network/service provisioning. Matter's BLE commissioning path is the reference
but is a very large stack; many products roll ad-hoc AP-mode or open-BLE
provisioning with poor security and poor UX.

**Dmn asset.** A backend-neutral GATT client, BlueZ central-side operations,
ANCS lessons learned, and discovery for the post-commissioning rendezvous.

**Fit check.** Weakest leverage: Dmn's BLE is central-side (client), while
commissioning needs peripheral-side (GATT server) support, which does not
exist in the codebase. Secure credential exchange (PASE-like) is new
cryptographic work. This is a different product, not an extension.

**Effort/risk.** Large. Defer unless a concrete partner/device program
appears; note Matter/connectedhomeip already covers the standardized path.

## Candidate D — Bluetooth peripheral battery/health visibility

Carried over from
[`../feature-opportunities.md`](../feature-opportunities.md): decode BlueZ
`Battery1.Percentage` into the existing inventory, show only what devices
report, opt-in low-battery alerts. Small, contained, desktop-facing; demand
and device support unverified. Good first desktop increment, not an MVP
product by itself.

## Candidate E — MQTT transport for DMesgNet

Carried over unchanged: an optional `Dmn_Io<std::string>` MQTT adapter behind
its own CMake flag, honest about QoS vs. Dmn-level convergence. Proceed only
if target users already run MQTT brokers and reject Kafka's cost. A
lighter-weight bridge to Candidate B's brokerless story, not a replacement.

## Candidate F — Complete DLock

Explicitly **not recommended** as an MVP feature. The specs forbid relying on
the prototype; truthful completion requires lease/fencing design and failure
testing that the project has not scoped. Revisit only after Candidate B's
messaging hardening exists, and even then market it as coordination for
non-safety-critical tooling.

## Candidate G — Embedded qualification program (enabler, not a feature)

**Pain point.** Library consumers on Yocto/Buildroot need proof a dependency
cross-builds and runs on their image.

**Scope.** Cross-compile CI (e.g., aarch64-linux-gnu), musl and glibc builds,
a documented minimal feature set (`dmn` core + discovery), Avahi-daemon
requirement documented with an image recipe example, and a runtime smoke test
on emulated ARM (qemu-user) if feasible.

**Effort/risk.** Small-to-medium; directly unlocks the "software layer for
embedded devices" goal for Candidates A and B.

## Ranking summary

| Priority | Candidate | Pain-point confidence | Dmn leverage | Effort |
| --- | --- | --- | --- | --- |
| 1 | A — Discover-then-connect bootstrap | High (universal hardcoding pain) | Implemented, tested | S–M |
| 2 | G — Embedded qualification | High for the embedded goal | Build/CI work only | S–M |
| 3 | B — Brokerless LAN state sync | Medium-high | Core exists, needs hardening | M–L |
| 4 | D — BLE battery visibility | Medium | Contained extension | S–M |
| 5 | E — MQTT transport | Medium, demand-gated | Adapter pattern exists | M |
| 6 | C — Commissioning helper | Medium | Wrong side of BLE today | L |
| 7 | F — Complete DLock | Medium | Prototype only, safety risk | L |
