<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# Appliance presence: library ABI, wrappers, and applications

**Status: proposed.** This is the next Linux batch for Avahi, BlueZ, and
appliance discovery. It does not replace
[dmn-mdns-discovery-spec.md](dmn-mdns-discovery-spec.md),
[dmn-discover-bootstrap-spec.md](dmn-discover-bootstrap-spec.md),
[bluez-discovery-cli-spec.md](bluez-discovery-cli-spec.md), or
[dmn-bluetooth-gtk-app-spec.md](dmn-bluetooth-gtk-app-spec.md). Those remain
the contracts for what is already built. This document specifies only the
gaps a client codebase, a sample CLI, and a sample GUI still have to close.

C++ is the implementation language. C is the stable integration language.
Rust is assessed in section 5 and is not a second implementation.

Every merge gate uses a harness this repository already runs: gtest under
`ctest -L dmn`, the private D-Bus bus in `test/dmn-test-bluez-device-list.cpp`,
the isolated Avahi script in `test/cmake-avahi/`, or a CLI check that does
not open a display. This batch does not add a sanitizer job, a fake injection
point on `Dmn_DiscoveryClient::create()`, or a GTK display requirement.

## 1. Review baseline

Verified against the current tree. A later phase must not assume a feature
exists because a nearby spec mentions it.

| Surface | What a client can use today | What is absent |
| --- | --- | --- |
| `Dmn_DiscoveryClient` | `create`, `browse`, `advertise`, `shutdown`; browser `snapshot`, `refresh`, `clearCache`, `stop`; registration `status`, `stop` | C ABI, service-type enumeration, subtype browse, interface-name lookup, connect |
| `dmn-discovery-bootstrap.hpp` | TXT format checks and `resolveFirstDiscoveryBootstrap()` | Trust decision, reachability probe, long-running watch |
| `dmn-discover` | `browse`, `resolve`, `advertise`; human lines; timeout then exit | `watch`, JSON, type list, daemon mode |
| `Dmn_BluezClient` | Inventory, events, explicit discovery, pair, connect, disconnect. Device fields include path, address, names, RSSI, paired, connected, services-resolved | `Battery1`, discovery filter, set alias/trusted, remove device, pairing agent, LE advertiser |
| `Dmn_BluezGattClient` | Wait for services resolved, discover services, notify, write | Not exposed by `dmn-bluez-cli` |
| `dmn-bluez-cli` | Inventory CSV, `--discovery`, `--pair`, `--connect`, `--disconnect` | Specified but unimplemented `--wait-services-resolved` and `--list-services` |
| `dmn-bluetooth-cli` | `monitor DEVICE` for ANCS | Not an appliance board |
| GTK / COSMIC | Shared engine, saved devices, connect, ANCS monitor, alerts. COSMIC calls `dmn-bluetooth-cabi` | No mDNS board, no battery percentage |
| Package | `Dmn::dmn`, `Dmn::dmn-bluez`, `SameMajorVersion`. No `SOVERSION` | No discovery or BlueZ C ABI target. No `COMPONENTS`. No pkg-config |

`validateServiceType()` accepts only `_name._tcp` and `_name._udp`. Browsing
`_services._dns-sd._udp` is therefore not a way to enumerate types. Type
enumeration needs its own operation.

The GTK application is an ANCS monitor. Do not add LAN discovery to it.
`dmn-discover` must not grow BlueZ flags. Avahi and BlueZ stay separate
libraries that a higher wrapper may observe together.

## 2. Decision

Ship three integration surfaces, in this order:

1. A versioned C ABI over the existing C++ discovery and BlueZ clients, so a
   client codebase can link without including C++23 headers.
2. A few additive C++ operations that an application cannot implement
   portably on top of the current API.
3. A presence model with no native calls, then CLI and GUI programs that
   are complete applications of that model.

A feature belongs at the lowest layer that can test it.

| Need | Layer | Why |
| --- | --- | --- |
| Link from C, Rust, or an older C++ dialect | C ABI | `std::expected`, `std::function`, and exceptions are not a stable ABI |
| Enumerate DNS-SD types | Discovery API | Current validation rejects the meta-query, and the candidate model assumes SRV |
| Show `Battery1.Percentage` | BlueZ API | The percentage is a BlueZ property, not something the GUI should parse from D-Bus |
| Scan for one UUID | BlueZ API | `SetDiscoveryFilter` must happen before `StartDiscovery` inside the client that owns the session |
| Merge a DNS-SD candidate and a BlueZ device into one row | Feature wrapper | No Avahi or BlueZ call is required; both inputs are already owned values |
| Continuous board, JSON lines, copy endpoint | CLI / GUI | Presentation. Must not open sockets or start pairing |

## 3. Non-goals

- A full Avahi or BlueZ binding. No domain browser, arbitrary record browser,
  subtype browse, media player, PAN, or GATT server.
- Pairing-agent registration, trust changes, device removal, alias edits, or
  LE peripheral advertising. Commissioning stays out of scope; Dmn is a
  central and a DNS-SD client.
- Automatic connection, authentication of TXT, or treating a discovered
  endpoint as reachable. TXT remains opaque peer input.
- Folding this work into `Dmn_DMesgNet`, Phase 9.2, or the ANCS window.
- Splitting the `dmn` CMake target. The C ABI libraries are new targets.
- pkg-config in this batch. CMake imported targets are the package contract.
- A Rust reimplementation of discovery or BlueZ.
- Physical-device CI. Private-bus and isolated-daemon tests are the merge
  gate. Hardware smoke stays opt-in.

## 4. Languages

C++23 remains the language of `dmn` and `dmn-bluez`. New native behavior is
written there and covered by the existing fake-backend tests.

C is the only supported boundary for a client that cannot, or should not,
compile against the C++ headers. The boundary is a shared library with an
opaque handle, explicit free functions, and no callbacks into the caller.
That matches `include/app/gui/cabi/dmn-bluetooth-cabi.h`.

Exceptions never cross the C boundary. A C++ exception becomes a non-zero
return and a pulled error record. Destroying a handle joins the library's
workers first. Concurrent use of one handle is forbidden, as it already is
for the Bluetooth engine.

## 5. Rust wrapper assessment

A Rust wrapper is worth doing, but only after the C ABI has a compatibility
test. It is not worth doing as a parallel stack.

The COSMIC frontend already pays for this shape:
`src/app/gui/cosmic/crates/dmn-bluetooth-sys` is a safe crate over
`dmn_bt_engine_*`. It sends commands and pulls messages. That is the right
pattern for an appliance client written in Rust. It is the wrong pattern to
copy blindly into discovery if the payload stays an unversioned JSON string.
The Bluetooth JSON protocol can change with the app. A client-integration ABI
cannot.

Do not use `cxx` or `autocxx` to export `Dmn_DiscoveryClient` directly. The
public C++ types are not stable across compilers, and callbacks plus
exceptions are the bugs this batch is trying to remove from the boundary.

The Rust deliverable, when scheduled, is a thin crate `dmn-discovery-sys`
and, separately, `dmn-bluez-sys`. Each wraps one C library. They return
`Result`, free strings in `Drop`, and do not call Avahi or BlueZ themselves.
They are not published until the C ABI size and symbol versions in section 6
have passed the compatibility test. No safe crate in this batch wraps the
appliance model; that model is still allowed to change.

## 6. C ABI

Two shared libraries. They are not one mixed appliance ABI. The shape copies
`dmn-bluetooth-cabi`: the library allocates, the caller frees, and the caller
pulls. Do not add a callback function pointer and do not export
`std::expected`.

A native callback must copy the event into a bounded queue and return. It
must not block on the caller. A full queue becomes the existing discovery
overflow or BlueZ error result and then stops that session. The bound is 256
records. This is implementable with the queues Dmn already owns.

| Library | CMake target | Wraps | Does not wrap |
| --- | --- | --- | --- |
| `libdmn-discovery-cabi.so.0` | `Dmn::dmn-discovery-cabi` | `Dmn_DiscoveryClient` browse, advertise, snapshot, stop, shutdown | Bootstrap connect, auth, DMesgNet, type enumeration until that C++ API exists |
| `libdmn-bluez-cabi.so.0` | `Dmn::dmn-bluez-cabi` | Inventory snapshot, discovery start/stop, pair, connect, disconnect | GATT, ANCS, the GTK engine, battery until that field exists |

`SOVERSION` is 0. A new field is a new symbol. Reordering or removing a
field requires `SOVERSION` 1. The first record layout is version 1, stored as
an integer in the record, not as a caller-allocated size prefix. This repo
has no size-prefix ABI to test, so this batch does not invent one.

Strings and records are allocated by the library and released with
`dmn_discovery_string_free` or `dmn_bluez_string_free`. NULL is ignored.
Handles are created, used, and destroyed on one caller thread. Pull waits up
to the caller's timeout and returns NULL on timeout. There is no function
pointer in the public header.

The first discovery symbols are `dmn_discovery_version`,
`dmn_discovery_create`, `dmn_discovery_browse`, `dmn_discovery_advertise`,
`dmn_discovery_next`, `dmn_discovery_stop`, `dmn_discovery_shutdown`, and
`dmn_discovery_string_free`. The first BlueZ symbols are `dmn_bluez_version`,
`dmn_bluez_create`, `dmn_bluez_snapshot`, `dmn_bluez_start_discovery`,
`dmn_bluez_stop_discovery`, `dmn_bluez_connect`, `dmn_bluez_disconnect`,
`dmn_bluez_next`, `dmn_bluez_shutdown`, and `dmn_bluez_string_free`.
`dmn_bluez_create` takes a bus address; NULL means the system bus, and a
non-NULL address is the private-bus path the C++ client already accepts.

Discovery pull kinds are added, changed, removed, reset, backend unavailable,
overflow, error, and advertisement state. They carry the same facts as
`Dmn_DiscoveryEvent`. BlueZ pull kinds are inventory changed, discovery
state, operation result, and error. They carry the same facts as the current
device snapshot. Neither record contains a socket or a borrowed pointer.

`Dmn_DiscoveryClient::create()` connects to the platform daemon, and there is
no client-level fake. Default ctest therefore cannot require a successful
discovery create. The unit tests are argument and lifetime tests. A live
browse is an Avahi application test, same as `discover-cli-test.sh`.

Unit tests, in `test/dmn-test-discovery-cabi.c` and
`test/dmn-test-bluez-cabi.c`, registered with gtest's C equivalent or a
small C `main` under `ctest -L dmn`:

- NULL handle, NULL string, and a zero browse type return a non-zero error
  and do not abort.
- An installed C consumer links `Dmn::dmn-discovery-cabi`, includes only the
  C header, and calls `dmn_discovery_version`.

The private-bus application test, not the unit test, calls
`dmn_bluez_create` with the `PrivateBus` address, snapshots an empty
inventory, and shuts down. Discovery `next` after a live create belongs to
the Avahi script, not to default ctest.

Do not require a test that injects a C++ exception into an Avahi or BlueZ
worker. The C boundary catches exceptions from its own entry points; that is
covered by the invalid-argument cases. There is no existing seam for a
forced worker exception, and this batch does not add one.

## 7. Additive C++ APIs

These are the only new native operations. Each lands behind a failing test.

### 7.1 Service-type enumeration

Add `Dmn_DiscoveryClient::browseServiceTypes(domain, interface, handler)`.
It is not `browse()` of a magic type. Results are instance names that are
themselves service types, with no SRV, TXT, or address requirement. The
existing candidate model is unchanged.

Reject malformed domain and interface index the same way browse does. Do not
accept subtypes. Do not recurse into each returned type. The caller browses
a returned type with the existing `browse()` if it wants instances.

`Dmn_DiscoveryClient::create()` hardwires the backend, so a unit test cannot
feed it a fake. Tests that can run without a daemon are argument tests on
the public method and a detail-level test of the type record, following
`test/dmn-test-discovery-core.cpp`. The live result is an application test.

Unit tests:

- An empty domain or interface index 0 returns `InvalidArgument` and does
  not start a browser.
- A subtype string is rejected as `InvalidArgument`.
- The detail record stores a service type and no SRV.

Application test, added beside `test/cmake-avahi/discover-cli-test.sh` and
labeled so it runs only with the isolated daemon: advertise `_http._tcp`,
run `dmn-discover types`, and expect that type on stdout.

The portable method stays on the header. The Linux backend implements it.
The Bonjour backend returns `Dmn_DiscoveryErrorKind::Unsupported` until a
later batch. That stub is covered by the existing Bonjour fake test, not by
a macOS CI job in this batch.

### 7.2 Interface name

Add a pure helper `discoveryInterfaceName(index) -> std::optional<std::string>`
using `if_indextoname`. Index 0 and an unknown index return empty. This is
not an Avahi call. Do not add a mock resolver.

Unit test in `test/dmn-test-discovery-core.cpp`: index 0 is empty. On Linux,
`if_nametoindex("lo")` is non-zero and the helper returns a non-empty name
for that index. That is the application-free test; no fixture is required.

### 7.3 Battery percentage

Add `std::optional<std::uint8_t> battery_percent` to `Dmn_BluezDevice`.
Empty means BlueZ did not expose `org.bluez.Battery1` or the percentage was
absent. Never store 0 for "unknown". Reject a percentage above 100 as an
inventory error for that property only; the rest of the device remains.
Updates arrive through the existing property-change path.

Do not add a new event kind for a bad percentage. The existing inventory
events do not have a per-property error channel. An out-of-range value leaves
the field empty and leaves the rest of the device unchanged.

Integration tests extend `test/dmn-test-bluez-device-list.cpp` on its private
bus:

- No `Battery1` interface: field is empty.
- Percentage 42: field is 42.
- Percentage 0: field is 0, not empty.
- Percentage 101: field stays empty and the device remains in the snapshot.
- Property change from 42 to 10 updates that device only.

The CLI column test uses the existing `dmn-bluez-cli-test` binary and
`DMN_BLUEZ_TEST_BUS_ADDRESS`. It is an application test, not a second library
test.

### 7.4 Discovery filter

Add an overload. Do not change
`startDiscovery(const std::string &adapterPath)`. The overload takes transport
`auto`, `bredr`, or `le`, and a bounded list of UUID strings. An empty filter
calls the existing method. The overload calls `SetDiscoveryFilter` before
`StartDiscovery` and clears the filter when its session stops. An invalid or
empty UUID fails before any D-Bus start call.

Unit test: an empty UUID string returns the existing invalid-argument result
and does not require a bus. Integration test, on the same private bus: the
fake adapter records `SetDiscoveryFilter` and then `StartDiscovery`, and a
second client is not started by this call. This client still does not own
the adapter exclusively.

## 8. Presence wrapper

`include/dmn-appliance.hpp` is a compiled `Dmn::dmn-appliance` target, not
header-only. The header includes neither Avahi nor BlueZ headers. Conversion
from a discovery candidate or a BlueZ device lives in a separate source file
that the tests can call with already-built values. The board itself never
opens a daemon.

```text
Dmn_DiscoveryCandidate  -->  Dmn_ApplianceObservation  --+
                                                         +--> Dmn_ApplianceBoard
Dmn_BluezDevice         -->  Dmn_ApplianceObservation  --+
```

`Dmn_ApplianceObservation` is an owned value: source enum `kDnsSd` or
`kBluez`, stable id, display name, optional endpoint string, optional
battery percentage, opaque attributes, and a caller-supplied observation
time. The board replaces by id, removes by id, and returns a snapshot sorted
by display name then id. It does not resolve names, open sockets, pair, or
drop a record because TXT failed a content check.

Conversion rules, unit-tested in `test/dmn-test-appliance-board.cpp` with
constructed values and no daemon:

- DNS-SD id is interface index, type, domain, and instance. Endpoint is
  `host:port` only when SRV is present. Addresses are attributes, not a
  promise that connect will work. TXT is copied as opaque pairs.
- BlueZ id is adapter address plus device address. Display name uses alias,
  then reported name, then address. Battery copies the optional field.
  Connected and paired are attributes, not a reason to hide the row.
- A DNS-SD record and a BlueZ record with the same display name stay two
  rows. The wrapper must not guess they are the same appliance.

## 9. Applications

### 9.1 Refine `dmn-discover`

Add `watch SERVICE-TYPE` and `types`. `watch` uses the existing browse API
and prints one JSON object per event until SIGINT or SIGTERM. It does not
connect. `types` uses section 7.1 and prints one service type per line.
`browse`, `resolve`, and `advertise` stay human-oriented and bounded.

JSON fields are a documented subset: event, instance, type, domain,
interface, host, port, addresses, txt. Unknown fields may be added. Secrets
are not a field.

Unit tests extend `test/dmn-test-discover-cli.cpp`: `watch` and `types` parse,
a missing type is a usage error, and the formatter writes one JSON object
with no socket call. Application test: extend
`test/cmake-avahi/discover-cli-test.sh`, or add a sibling script run by the
same Avahi fixture, so `watch` prints the advertised instance and exits on
SIGINT. That script is the application test. It is not part of the default
daemon-free ctest label.

### 9.2 Refine `dmn-bluez-cli`

Implement the already specified `--wait-services-resolved` and
`--list-services` using `Dmn_BluezGattClient`. Do not redesign them here;
[bluez-discovery-cli-spec.md](bluez-discovery-cli-spec.md) remains the
behavior source. Add a `battery` CSV column, empty when the optional field
is empty. Add `--uuid` and `--transport` as the CLI for section 7.4.
Default invocation remains unfiltered.

Application tests extend `test/dmn-test-bluez-device-list.cpp` and run
`dmn-bluez-cli-test` with `DMN_BLUEZ_TEST_BUS_ADDRESS`. The private bus
already used by that file is sufficient. Do not require a system BlueZ
daemon. Assert `--list-services` prints the fake service UUID, the battery
column is empty or `42` as arranged, and an invalid `--uuid` exits with the
usage status before discovery starts.

### 9.3 Refine the Bluetooth GUI

When the engine snapshot carries `battery_percent`, the device row shows
`42%`. When the field is absent, the row shows no percentage and no fake
zero. This is a display of a library field, not a new monitor mode. No mDNS
pane is added to `dmn-bluetooth-gtk`.

The percentage text is a pure function in the GUI core, unit-tested beside
`test/dmn-test-bluetooth-gui-selection.cpp`: 42 becomes `42%`, empty becomes
an empty string, and 0 becomes `0%`. The GTK widget is not asserted in
gtest. A headless application check is not required for this label because
the core test owns the text.

### 9.4 `dmn-appliance` CLI

A new program. It reads a caller-supplied service-type list, browses each
type, and, when BlueZ is enabled, shows the current inventory. Output is
JSON lines from `Dmn_ApplianceBoard` snapshots after each accepted
observation. Flags select DNS-SD only or BlueZ only. There is no connect
flag in this batch.

Demo mode reads a fixture file of observations and prints the same JSON, so
the CLI formatter is tested without Avahi or BlueZ.

Unit test: the formatter function, called from
`test/dmn-test-appliance-board.cpp`, emits one JSON line per row and does not
link Avahi or BlueZ. Application test: `ctest` runs
`dmn-appliance --demo FIXTURE` and compares stdout to a golden line. The
fixture contains one DNS-SD row and one BlueZ row with the same display
name. The process exit status is 0.

### 9.5 `dmn-appliance-gtk`

A separate thin GTK window, not a page in the ANCS app. Demo mode is the
default test path: two groups, Network and Bluetooth, populated from the
board. Selecting a row does not connect. Copy copies the endpoint or the
device address. Quit stops browsers and the BlueZ client this process
started. The window does not register a pairing agent and does not write
GSettings in the first slice.

GTK is not required for the unit test. The group titles and the copy string
come from the board and are asserted in `test/dmn-test-appliance-board.cpp`.
The application check is `dmn-appliance-gtk --demo --check`. It loads the
same fixture, prints the two group titles and the copy string, and exits 0
without opening a display or calling `gtk_init`. A visual window run is
manual. Do not add an xvfb test in this batch.

## 10. Spec-driven and test-driven sequence

No phase starts by editing production code. The first commit of a phase adds
the failing test named below. Implementation starts only after that test
fails for the missing behavior. A unit test must not start Avahi, BlueZ, or
GTK. An application test may start only the harness named in the row.

| Phase | Unit test, no daemon | Application test | Production change allowed |
| --- | --- | --- | --- |
| 0 | `validateServiceType("_services._dns-sd._udp")` is false. Existing `startDiscovery(path)` still compiles | None | None |
| 1 | C ABI NULL and bad-argument cases in section 6. Package consumer calls `dmn_discovery_version` | Private-bus `dmn_bluez_create` snapshots an empty inventory | The two C ABI libraries only |
| 2 | CLI usage rejects `--list-services` without a device, in the existing help test style | `dmn-bluez-cli-test` on `PrivateBus` prints the fake GATT UUID and waits for services resolved | CLI only, calling the existing GATT API |
| 3 | Public `browseServiceTypes` rejects an empty domain and a subtype. Detail record has no SRV. `types` parses | Isolated Avahi script expects the advertised type | `browseServiceTypes` and the CLI subcommand |
| 4 | `watch` parser and one-object JSON formatter in `dmn-test-discover-cli.cpp` | Isolated Avahi script sees the advertised instance and exits on SIGINT | CLI only |
| 5 | Invalid percentage does not need a bus if parsing is a separate function; otherwise the private-bus test is the first test | Private-bus Battery1 cases, then `dmn-bluez-cli-test` column, then GUI-core `42%` / empty / `0%` | BlueZ field, CLI column, engine field, GUI-core text |
| 6 | Empty UUID fails before a bus call. Existing one-argument start still compiles | Private bus records `SetDiscoveryFilter` then `StartDiscovery` | Overload, then CLI flags |
| 7 | Board merge, same-name non-merge, and removal in `dmn-test-appliance-board.cpp` | None | Presence model only |
| 8 | Formatter emits two JSON lines from the fixture | `ctest` runs `dmn-appliance --demo FIXTURE` | New CLI |
| 9 | Copy string and group titles in the board test | `dmn-appliance-gtk --demo --check` exits 0 with no display | New GTK app |
| 10 | None in default ctest | Rust crate links the installed C ABI and frees one version-1 record. Runs only in the job that already builds the COSMIC crate | Thin sys crates only, after phase 1 |

A phase is done when its unit test and, if the row has one, its application
test pass, and the existing discovery, BlueZ, and ANCS ctest labels still
pass. A missing Avahi fixture skips the Avahi script; it does not fail the
default label. A physical adapter run is recorded manually and is not a merge
gate.

## 11. Acceptance

The batch is accepted when the default `ctest -L dmn` run, with discovery
and BlueZ enabled, shows:

- the C ABI argument tests and the installed C consumer calling
  `dmn_discovery_version` without a C++ discovery header;
- the private-bus BlueZ battery, filter, and `--list-services` tests;
- the board unit tests and `dmn-appliance --demo`;
- the GUI-core percentage text and `dmn-appliance-gtk --demo --check`;
- the existing ANCS GUI tests, with no discovery include added to the GTK
  ANCS app.

The isolated Avahi script is the application test for `watch` and `types`.
It is accepted when that fixture is available. It is not required on a
daemon-free run. No test claims that TXT is trusted or that an endpoint was
reached unless that test owns the socket.

## 12. Relationship to existing specifications

- Discovery browse, advertise, and error semantics stay in the mDNS spec.
  Type enumeration is added beside that contract, not by weakening
  `validateServiceType`.
- Bootstrap helpers stay format-only. `watch` does not call
  `resolveFirstDiscoveryBootstrap()` and does not connect.
- The BlueZ CLI spec remains the source for `--list-services` and
  `--wait-services-resolved`. This document only schedules that unfinished
  work ahead of new appliance features.
- The GTK ANCS spec gains one display field, battery percentage, and no new
  window behavior.
- The CMake package spec's refusal to split `dmn` still holds. The C ABI
  targets are additional exports.
