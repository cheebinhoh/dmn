<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# Dmn product research (December 2026)

**Status:** Research and assessment only. Nothing here is an approved
commitment or an implementation plan.

This directory holds a forward-looking review of the Dmn codebase aimed at one
question: what minimal viable product (MVP) can Dmn become — a pure software
library others integrate, a software application, or a software layer shipped
on embedded devices — that solves a specific pain point instead of mimicking
existing tools?

## Documents

| Document | Contents |
| --- | --- |
| [codebase-assessment.md](codebase-assessment.md) | What exists today, what is strong, what is missing, and what blocks embedded reuse. |
| [feature-candidates.md](feature-candidates.md) | Candidate future features, each tied to a pain point, with fit/effort/risk. |
| [mvp-proposal.md](mvp-proposal.md) | The recommended MVP direction, phasing, and validation gates. |

## Relationship to earlier work

[`../feature-opportunities.md`](../feature-opportunities.md) (2026-11) proposed
six opportunities. Since then, two of them landed:

- **Installable CMake package** — implemented and tested by the external
  consumer fixtures under `test/cmake-package/`
  (see [`../specs/cmake-package-spec.md`](../specs/cmake-package-spec.md)).
- **DNS-SD discovery library** — implemented for Linux (Avahi) and macOS
  (Bonjour), including TXT-metadata-driven bootstrap demonstrated by
  `test/dmn-test-kafka-discovery.cpp`
  (see [`../specs/dmn-mdns-discovery-spec.md`](../specs/dmn-mdns-discovery-spec.md)).

This research supersedes the ranking in that document where the two disagree,
and otherwise builds on its constraints: no custom hardware, software-only,
Linux-scoped platform specifics, truthful capability claims.

## Method

- Code and specification inventory of discovery, messaging (DMesg/DMesgNet,
  Kafka, D-Bus), DLock, BlueZ/GATT/ANCS, applications, core infrastructure,
  and build/test infrastructure (December 2026 state).
- Targeted ecosystem reading: mDNS/DNS-SD operational practice, brokerless
  messaging alternatives (ZeroMQ/NNG), embedded MQTT clients, and headless
  device commissioning practice (Matter/connectedhomeip as the heavyweight
  reference point).
- Selection bias: pain points Dmn can plausibly address with its existing
  strengths, not areas where mature incumbents already win.
