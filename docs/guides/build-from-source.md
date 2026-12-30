<a id="banner"></a>

<!-- snodec:begin page-header -->
<a id="banner"></a><a id="page-overview"></a>
<p><picture><source media="(max-width: 640px)" srcset="../media/nav/banner-guides-compact.svg"><img src="../media/nav/banner-guides.svg" alt="AISuite — Guides" width="100%"></picture></p>
<p><a href="README.md#banner" title="Up to Guides"><picture><source media="(prefers-color-scheme: dark)" srcset="../media/nav/up-guides-dark.svg"><img src="../media/nav/up-guides-light.svg" alt="Up to Guides" title="Up to Guides" width="160" height="28"></picture></a><a href="https://github.com/VolkerChristian#banner" title="Volker Christian account"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/account-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/account-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/account-dark.svg"><img align="right" src="../media/nav/account-light.svg" alt="Volker Christian account" title="Volker Christian account"></picture></a><a href="https://github.com/SNodeC#banner" title="SNode.C organization"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/organization-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/organization-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/organization-dark.svg"><img align="right" src="../media/nav/organization-light.svg" alt="SNode.C organization" title="SNode.C organization"></picture></a><a href="../../README.md#banner" title="AISuite repository"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/repository-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/repository-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/repository-dark.svg"><img align="right" src="../media/nav/repository-light.svg" alt="AISuite repository" title="AISuite repository"></picture></a><br clear="all"></p>
<!-- snodec:end page-header -->

# Build and install AISuite from source

## Prerequisites

- A C++20 toolchain, CMake 3.18+, and a build tool such as Make.
- Python 3 for the documented app-server integration tests.
- Node.js 22+ and npm to build the installed frontend SDK package.
- A compatible [SNode.C](https://github.com/SNodeC/snode.c#project-overview) CMake installation satisfying `find_package(snodec 7.0.0)` and the components requested by the chosen features; use its default-branch source for the documented development build.
- nlohmann-json headers; optional transports require their corresponding SNode.C components.
- For the default Anthropic-enabled build: OpenSSL and SNode.C HTTP client/server plus IPv4 TLS support.
- A configured Codex executable to run an owned app-server. The generated protocol and documented compatibility profile target Codex 0.162.1; [check compatibility](../codex/responses-profile.md#banner) before using another version.

## Configure, build and verify

Clone AISuite from GitHub (Git selects the repository default branch), then replace the SNode.C installation prefix:

```sh
git clone https://github.com/SNodeC/AISuite.git
cd AISuite
```

```sh
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr/local \
  -DCMAKE_PREFIX_PATH="/path/to/snodec/prefix" \
  -DAISUITE_BUILD_APPS=ON \
  -DBUILD_PACKAGING_TESTS=ON
cmake --build build --parallel 14
ctest --test-dir build --output-on-failure --parallel 14
```

Both test switches default to `OFF`. The example runs the functional suite
with local peers. Enable `-DBUILD_DEVELOPMENT_TESTS=ON` independently for
Linux process and descriptor checks. Enable both to run both groups.
[Real app-server tests](agent-providers.md#verification-and-opt-in-coding-turn)
also require an explicit executable path. The billable test has a separate opt-in.

Set `-DAISUITE_ENABLE_ANTHROPIC=OFF` for the direct Codex/OpenAI path without the model-provider HTTP/TLS dependencies. Optional frontend transports are selected from available SNode.C components and can be configured with `AISUITE_ENABLE_CODEX_FRONTEND_TLS`, `AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET` and `AISUITE_ENABLE_CODEX_FRONTEND_RFCOMM`.

## Install the build

Run these commands from the same checkout and build directory used for the source build.

The example installs into `/usr/local` and needs administrator privileges. To use a writable non-system prefix instead, set `CMAKE_INSTALL_PREFIX` at configure time and omit `sudo`; configure consumers and runtime library lookup for that prefix.

```sh
sudo cmake --install build
sudo ldconfig
```

Use `find_package(AISuite 4.0.0 CONFIG REQUIRED)` and link the exported targets, such as `AISuite::OpenAICodex`. The [installed consumer test](../../tests/consumer/CMakeLists.txt) demonstrates discovery and linking. Native CPack builds require version 3.19+ and binutils. See the [package overview](../../README.md#platforms-and-packages) and [OpenWrt SDK instructions](../../ci/openwrt/README.md).

The default installation includes the frontend SDK archive in `share/aisuite/npm/aisuite-frontend.tgz` and standalone `AISuiteFrontend` CMake discovery metadata. Browser consumers do not need an AISuite source checkout or native libraries to use this package. For a custom build set `-DAISUITE_BUILD_FRONTEND_SDK=OFF` to omit the npm build, or `-DAISUITE_BUILD_APPS=OFF` for SDK development without executables.

For frontend SDK development, see the [TypeScript SDK guide](../../packages/codex-frontend/README.md#banner). For a first working bridge connection, return to [First success](../../README.md#first-success).

## Verify the installation

Run `codex-bridge --help` and `codex-controller --help` from the installed prefix. If they are not found, check `PATH`; if shared libraries cannot be loaded, check the prefix and runtime library lookup before continuing. Return to [First success](../../README.md#first-success) to verify a real bridge connection.

## Development checks

The test suites cover routing, framing, callback lifetime, provider behavior and frontend transports. GCC/Clang builds enable warning checks; an optional `AISUITE_ENABLE_ASAN` build enables AddressSanitizer.

For the generated frontend contract:

```sh
npm ci --prefix packages/codex-frontend
npm test --prefix packages/codex-frontend
tools/regenerate-codex-protocol.sh --check
```

Regeneration requires fetching the pinned upstream source. Live provider checks are separately opt-in and may incur API charges; missing prerequisites must not be mistaken for passing coverage. See the [provider verification record](../records/anthropic-verification.md#banner).

## Troubleshooting

- **CMake component missing:** verify the complete SNode.C installation and enabled provider/transport components; use `CMAKE_PREFIX_PATH` for a custom prefix.
- **Executable or shared library missing:** check installation, `PATH`, and runtime library lookup before debugging the protocol.
- **Unix connection fails:** select exactly one client transport and launch bridge and client as the same user with the same runtime environment. If the bridge uses a custom socket, configure the client's `codex-controller-unix remote --sun-path PATH` to match.
- **Provider not ready / protocol error:** inspect the configured Codex executable, operating-system user, authentication and pinned protocol compatibility. Configure that installed executable’s login as the bridge service user (`codex login --help` describes its supported methods); for an owned child, `codex-bridge codex --codex-home PATH` selects its private credential/config home. Do not copy credentials into the frontend or make the runtime directory public. Anthropic provider credentials follow the separate [provider guide](agent-providers.md#banner). A socket connection alone is not app-server readiness.
- **Observer write rejected:** claim an available controller role; changing an envelope's role does not grant permission. Review [access policy](../architecture/codex-bridge.md#access-boundary).

### Dependency version scope

The documented development build uses dependency default-branch source and records the resolved revisions. `find_package(snodec 7.0.0)` requires a compatible 7.x CMake package. Use the same SNode.C installation to build AISuite and its consumers.
