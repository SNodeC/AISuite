# Repository-owned package builds

[Schema 2](packages.json) declares SNode.C 7.x for AISuite releases starting at 4.0.0. Earlier sources lack the OpenWrt SDK support. Core-ci selects a compatible release and freezes the exact version and revision per target. The worker supplies tagged source in `SOURCE_DIR`, packaging files in `CI_DIR` and bindings in `DEPENDENCIES_JSON`. Rocky Linux 9 builds use GCC Toolset 14.

The native and [OpenWrt](openwrt/README.md) hooks enable the applications, provider adapters, TLS, WebSocket, RFCOMM and both SDKs. Native packages separate the bridge and controller from the static SDK and frontend archive. OpenWrt stages development files for subsequent builds. The package checks inspect the resulting archives and SDK exports.

Native DEB and RPM generation requires CPack 3.19+ and binutils. Local CPack uses the same component rules without worker variables. Packaged SNode.C modules supply exact DEB shared library requirements. The packaging script inspects ELF entries for RPM and unpackaged SDKs, and CMake link interfaces for development requirements. The worker pins these modules to the frozen framework version and revision.

## Test selection

Both CMake switches default to `OFF`. DEB and RPM hooks set
`-DBUILD_PACKAGING_TESTS=ON -DBUILD_DEVELOPMENT_TESTS=OFF` and run the entire
selected suite with `ctest --no-tests=error --output-on-failure`. An older
source without the packaging selector needs its matching CI revision.
OpenWrt cross-builds leave both suites off. Package and SDK validation still
runs on the build host.
