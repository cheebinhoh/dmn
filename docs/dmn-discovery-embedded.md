<!-- Copyright © 2026 Chee Bin HOH. All rights reserved. -->

# Deploying Dmn discovery on embedded Linux

**Status:** deployment guidance for the discovery bootstrap MVP; see
[`specs/dmn-discover-bootstrap-spec.md`](specs/dmn-discover-bootstrap-spec.md).
Cross-compiled CI qualification is not yet automated; follow the recipe below
and report target-specific failures before relying on a new platform.

## Minimal feature set

The discover-then-connect library slice needs only the core library plus
discovery:

```sh
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_DMN_DMESGNET=OFF \
  -DENABLE_DMN_DISCOVERY=ON \
  -DDMN_BUILD_TESTS=OFF
cmake --build build
cmake --install build --prefix /your/sysroot/usr
```

This configuration has no Protobuf, Kafka, D-Bus-client, BlueZ, GTK, or Rust
requirements. The discovery backend still requires the system Avahi client
library (`libavahi-client` development files) at build time and the Avahi
daemon at run time.

## Toolchain requirements

- C++23: GCC 13+ or Clang 17+ class cross toolchain (recent Yocto or
  Buildroot toolchains qualify; older vendor SDKs may not).
- POSIX threads, signals, and BSD sockets.

## Cross-compile example (aarch64)

```sh
cmake -S . -B build-aarch64 \
  -DCMAKE_TOOLCHAIN_FILE=/path/to/aarch64-toolchain.cmake \
  -DENABLE_DMN_DMESGNET=OFF -DENABLE_DMN_DISCOVERY=ON -DDMN_BUILD_TESTS=OFF \
  -DDMN_AVAHI_PROVIDER=SYSTEM \
  -DCMAKE_FIND_ROOT_PATH=/path/to/sysroot
cmake --build build-aarch64
```

`DMN_AVAHI_PROVIDER=SYSTEM` is required: the Avahi source provider does not
support cross-compiling, so libavahi-client must come from the target
sysroot.

## Runtime image requirements

- `avahi-daemon` running and reachable over the system D-Bus.
- On multi-interface or container hosts, constrain Avahi with
  `allow-interfaces=` in `avahi-daemon.conf` (see
  `test/cmake-avahi/isolated-daemon.conf` for a tested reference); mDNS
  packets sent from the wrong interface are the most common cause of
  "I can see them, they cannot see me" failures.
- mDNS (UDP 5353, multicast 224.0.0.251) permitted by the network.

## Security reminder

Discovery is not authentication and TXT data is untrusted peer input.
Validate endpoints with `dmn::validateBootstrapEndpoint()` and apply your own
content policy (for example, require TLS) before connecting.
