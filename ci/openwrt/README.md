# AISuite on OpenWrt

The [package declaration](../packages.json) covers the OpenWrt 24.10 IPK and 25.12 APK targets from the [SNodeC package catalog](https://github.com/SNodeC/Packages/blob/main/ci/targets.json). Both releases support `aarch64_cortex-a53`, `aarch64_generic`, `arm_cortex-a7_neon-vfpv4`, `arm_cortex-a9`, `mips_24kc`, `mipsel_24kc` and `x86_64`. Use the SDK URL and SHA-256 for the exact target. All catalog SDKs run on Linux x86_64.

## Runtime and SDK files

Install `aisuite` from the [configured feed](https://github.com/SNodeC/Packages#openwrt-2410-opkg) using `opkg install aisuite` on 24.10 or `apk add aisuite` on 25.12. This installs `codex-bridge`, `codex-controller` and their direct runtime requirements. The package manager resolves the remaining libraries. Upgrade AISuite together with the matching SNode.C modules. Existing explicit installations of the complete `snodec` package remain valid.

The official build enables the provider adapters, TLS, HTTP and WebSocket frontends, RFCOMM and both SDKs. To use an external provider, supply a compatible executable or configure a reachable service as described in the [AISuite documentation](../../README.md). A successful build establishes no target-specific availability for a third-party executable or hosted inference service. Bluetooth also requires compatible hardware and device configuration.

The SDK stages C++ headers, static archives, the relocatable `AISuite::` CMake exports, the frontend npm archive and its CMake package in the target staging prefix. These are development inputs for downstream builds. They are excluded from the router runtime. The host builds the TypeScript archive using a checksum-verified Node.js download and the frontend lockfile. No target Node.js installation is needed.

An SDK consumer declares `PKG_BUILD_DEPENDS:=aisuite` alongside its other build requirements and provides the same target nlohmann_json CMake package used by SNode.C. Use `find_package(AISuite 4.0.0 CONFIG REQUIRED)` and link the appropriate target, for example `AISuite::OpenAICodex`. Declare runtime dependencies for the resulting executable and any dynamically loaded modules. An application that links the static SDK can connect to a remote bridge. For an installable consumer, follow the [recipe](Makefile) to remap the staging directory in compiler diagnostics and remove its prefix from ELF search paths. SNode.C configures runtime search paths during package discovery, so inspect the installed binary even when the initial CMake settings disable RPATH.

## Building locally

For a custom build set `SDK_DIR`, `SNODEC_SOURCE_DIR` and `AISUITE_SOURCE_DIR` to absolute paths. Start with a clean SDK and matching SNode.C 7.x and AISuite 4.x release sources.

```sh
cd "$SDK_DIR"
mkdir -p package/local
printf '# CONFIG_ALL is not set\n# CONFIG_ALL_NONSHARED is not set\n# CONFIG_ALL_KMODS is not set\n' > .config
export SNODEC_SOURCE_DIR AISUITE_SOURCE_DIR
cp -R "$SNODEC_SOURCE_DIR/ci/openwrt" package/local/snode.c
cp -R "$AISUITE_SOURCE_DIR/ci/openwrt" package/local/aisuite
./scripts/feeds update -a
./scripts/feeds install $(jq -r '.build_dependencies.openwrt[]' \
    "$SNODEC_SOURCE_DIR/ci/packages.json" "$AISUITE_SOURCE_DIR/ci/packages.json" | sort -u)
printf 'CONFIG_PACKAGE_aisuite=y\n' >> .config
make defconfig
make menuconfig
make package/local/aisuite/compile V=s
```

Use the AISuite build options under Network to customize the provider, frontend transports and TypeScript SDK. The latter requires the catalog host platform. Export `SNODEC_VERSION` to the framework version and revision, for example `7.0.4-r1`, for exact component bindings in custom builds. Without that value the recipe uses unversioned component requirements. The official registration hook always supplies the frozen binding. The worker stages the selected framework before building AISuite and checks the resulting package metadata against the installed ELF files.
