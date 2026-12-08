<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# MVP proposal: Dmn as the "discover-then-connect" library for LAN services

**Status:** Proposal. Requires the Phase 0 validation gate before
implementation beyond polish work. The detailed specification is
[`../specs/dmn-discover-bootstrap-spec.md`](../specs/dmn-discover-bootstrap-spec.md).

## One-sentence product

Dmn is a C++ library that lets a device or service advertise itself — or
advertise where a *service it knows about* lives — over standard DNS-SD, and
lets any client on the network find it and connect with three calls instead
of hardcoded addresses, config files, or raw Avahi/Bonjour programming.

## Why this and not the alternatives

- **Not another messaging library.** ZeroMQ/NNG/MQTT move bytes; none tell you
  what is on the network. Dmn's messaging stays a layer *on top*, not the
  pitch.
- **Not another mDNS stack.** Embedding a new mDNS responder (the mdnspp
  approach) is a large, network-sensitive effort; Dmn deliberately wraps the
  platform daemons (Avahi/Bonjour) that distributions already maintain.
- **Not a platform clone.** No KDE Connect, no Matter, no GNOME Bluetooth
  panel. The niche is the narrow seam between "service exists somewhere" and
  "client has a working connection": TXT-carried bootstrap metadata with a
  typed, testable C++ API.
- **Truthful by construction.** Discovery is not authentication, TXT is
  untrusted, delivery is best effort. The specs already say so; the product
  pages will too.

## What the MVP contains

1. **Library slice** (exists): `Dmn_DiscoveryClient` browse/resolve/advertise,
   Linux Avahi + macOS Bonjour, installed via `find_package(Dmn CONFIG)`.
2. **Two promoted examples** (exist as tests, need polish): the UDP echo
   agent/client pair, and the Kafka-via-TXT agent/client pattern showing
   "local agent, remote service".
3. **A diagnostic CLI** (`dmn-discover`): browse a service type, print
   instance/host/port/TXT; advertise a service with TXT from the command
   line. This is the adoption wedge — useful before anyone writes code.
4. **Documentation set**: 10-minute quickstart, TXT-metadata conventions and
   security notes, embedded-deployment notes (Avahi on the image, interface
   allow-listing for multi-NIC/container hosts — the most common real-world
   mDNS failure), and the C++23/toolchain requirements.
5. **Embedded qualification slice** (Candidate G): one cross-compiled target
   and a minimal-feature build recipe documented.

## Explicitly out of scope for the MVP

- DMesgNet multi-peer fan-out and reliability hardening (Candidate B phase 2).
- Any consensus, locking, fencing, or guaranteed-delivery claim.
- BLE/ANCS features, GUI changes, MQTT, commissioning, Windows, RTOS.
- A self-hosted mDNS responder for Avahi-less devices (possible later
  backend, not MVP).

## Phasing and gates

**Phase 0 — Validate (1–2 weeks, no product code).**
Find 3–5 prospective integrators (embedded Linux gateway, lab/test-rig,
home-lab fleet, or internal services teams). Confirm the workaround they use
today and that a `find_package`-able discovery library with a CLI would
replace it. Exit: written problem statements, or stop.

**Phase 1 — MVP hardening (S–M).**
Promote the two test examples to `src/app` examples with READMEs; build the
`dmn-discover` CLI on the existing client; write the quickstart and security
notes; add the cross-compile CI leg and minimal-feature build documentation.
Exit: a downstream project on a fresh machine discovers and connects using
only the installed package and the docs.

**Phase 2 — Second layer, gated.**
Only with Phase 0 evidence for shared-state demand: begin DMesgNet
hardening per its spec's gap list, then discovery-driven membership. Each
step ships behind its own CMake option with best-effort labeling.

**Phase 3 — Desktop line, independent.**
BLE battery visibility (Candidate D) and the already-specified session
service proceed on user feedback from the GTK/COSMIC apps; they neither block
nor depend on the MVP.

## Success measures

- A new user goes from `find_package(Dmn)` to a working discover-connect
  round trip in under an hour, hardware-free, using the demo/fixture path.
- The CLI is usable for ad-hoc network diagnosis without writing code.
- Zero documentation claims that exceed the module specifications.
- At least one external integrator builds against the installed package
  (the consumer fixtures prove the mechanism; an outsider proves the docs).

## Risks and mitigations

| Risk | Mitigation |
| --- | --- |
| C++23 excludes older embedded SDKs | Document requirement; gauge in Phase 0; consider a compatibility baseline only if demand is proven. |
| Avahi absent on minimal images | Document as a requirement with recipe; keep the door open to a future self-contained backend without promising it. |
| Multi-NIC/container mDNS flakiness | Ship interface-allow-list guidance and CLI flags; the existing `allow-interfaces` test config is the reference pattern. |
| TXT treated as trusted by users | Security notes in every example; validation helpers in the quickstart. |
| Scope creep into messaging reliability | Phase gates; the DMesgNet spec's gap list is the only roadmap into Phase 2. |
