cmake_minimum_required(VERSION 3.18)
include(cmake/Version.cmake)

project(
    AISuite
    VERSION ${RELEASE_VERSION}
    DESCRIPTION "Reusable C++ AI integrations based on SNode.C"
    LANGUAGES CXX
)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(format)
include(iwyu)
set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME aisuite-dev)

option(AISUITE_BUILD_APPS "Build AISuite applications" ON)
option(AISUITE_BUILD_FRONTEND_SDK "Package the npm frontend SDK" ON)
option(BUILD_PACKAGING_TESTS "Build functional tests for distribution packages"
       OFF
)
option(BUILD_DEVELOPMENT_TESTS
       "Build additional development and qualification tests" OFF
)
option(AISUITE_ENABLE_ANTHROPIC
       "Build native Anthropic and Codex model compatibility support" ON
)

option(AISUITE_ENABLE_ASAN "Build AISuite with AddressSanitizer" OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(CMAKE_POSITION_INDEPENDENT_CODE "Build a position-independent SDK" ON)
set(CMAKE_BUILD_RPATH_USE_ORIGIN TRUE)
set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(
        -Werror
        -Wall
        -Wextra
        -Wconversion
        -Wuninitialized
        -Wunreachable-code
        -Wfloat-equal
        -fexec-charset=UTF-8
        -ftemplate-backtrace-limit=0
        -Wno-shadow
        -Wno-psabi
        $<$<CXX_COMPILER_ID:Clang>:-Wno-used-but-marked-unused>
        $<$<CXX_COMPILER_ID:Clang>:-Weverything>
        $<$<CXX_COMPILER_ID:Clang>:-Wno-c++98-compat-pedantic>
        $<$<CXX_COMPILER_ID:Clang>:-Wno-exit-time-destructors>
        $<$<CXX_COMPILER_ID:Clang>:-Wno-global-constructors>
        $<$<CXX_COMPILER_ID:Clang>:-Wno-shadow-field>
        $<$<CXX_COMPILER_ID:Clang>:-Wno-padded>
        $<$<CXX_COMPILER_ID:Clang>:-Wno-documentation-unknown-command>
        $<$<AND:$<CXX_COMPILER_ID:Clang>,$<VERSION_GREATER_EQUAL:$<CXX_COMPILER_VERSION>,16.0>>:-Wno-unsafe-buffer-usage>
        $<$<AND:$<CXX_COMPILER_ID:Clang>,$<VERSION_GREATER_EQUAL:$<CXX_COMPILER_VERSION>,18.0>>:-Wno-switch-default>
    )

    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION
                                                  MATCHES "^23([.]|$)"
    )
        # Header-only interfaces and false positives from Clang 23 lifetime
        # analysis.
        add_compile_options(
            -Wno-weak-vtables -Wno-lifetime-safety-suggestions
            -Wno-lifetime-safety-invalidation
        )
    endif()
endif()

if(AISUITE_ENABLE_ASAN)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "AISUITE_ENABLE_ASAN requires GCC or Clang")
    endif()
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer -g)
    add_link_options(LINKER:--as-needed -fsanitize=address)
else()
    add_link_options(LINKER:--as-needed LINKER:--no-undefined)
endif()

find_package(nlohmann_json 3.11 CONFIG REQUIRED)
# These transports are dependencies of the always-built Codex library, not
# merely of the apps/tests. Native streaming HTTP also uses IPv4 plain TCP.
set(AISUITE_SNODEC_COMPONENTS core net-un-stream-legacy net-in-stream-legacy
                              net-in6-stream-legacy
)

find_package(
    snodec 7.0.0 CONFIG REQUIRED COMPONENTS ${AISUITE_SNODEC_COMPONENTS}
)

set(AISUITE_CODEX_FRONTEND_TLS_DEFAULT OFF)
if(EXISTS "${snodec_DIR}/snodec_net-in-stream-tls_Targets.cmake"
   AND EXISTS "${snodec_DIR}/snodec_net-in6-stream-tls_Targets.cmake"
)
    set(AISUITE_CODEX_FRONTEND_TLS_DEFAULT ON)
endif()
option(AISUITE_ENABLE_CODEX_FRONTEND_TLS
       "Build Codex TLS frontend stream transports"
       ${AISUITE_CODEX_FRONTEND_TLS_DEFAULT}
)

set(AISUITE_CODEX_FRONTEND_WEBSOCKET_DEFAULT OFF)
if(EXISTS "${snodec_DIR}/snodec_http-server_Targets.cmake"
   AND EXISTS "${snodec_DIR}/snodec_http-server-express_Targets.cmake"
   AND EXISTS "${snodec_DIR}/snodec_http-server-express-legacy-in_Targets.cmake"
   AND EXISTS
       "${snodec_DIR}/snodec_http-server-express-legacy-in6_Targets.cmake"
   AND EXISTS "${snodec_DIR}/snodec_websocket-server_Targets.cmake"
   AND EXISTS "${snodec_DIR}/snodec_http-client_Targets.cmake"
   AND EXISTS "${snodec_DIR}/snodec_websocket-client_Targets.cmake"
)
    set(AISUITE_CODEX_FRONTEND_WEBSOCKET_DEFAULT ON)
endif()
option(AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET
       "Build Codex HTTP and WebSocket frontend transports"
       ${AISUITE_CODEX_FRONTEND_WEBSOCKET_DEFAULT}
)

set(AISUITE_CODEX_FRONTEND_RFCOMM_DEFAULT OFF)
if(EXISTS "${snodec_DIR}/snodec_net-rc-stream-legacy_Targets.cmake"
   AND EXISTS "${snodec_DIR}/snodec_net-rc-stream-tls_Targets.cmake"
)
    set(AISUITE_CODEX_FRONTEND_RFCOMM_DEFAULT ON)
endif()
option(AISUITE_ENABLE_CODEX_FRONTEND_RFCOMM
       "Build Codex RFCOMM frontend stream transports"
       ${AISUITE_CODEX_FRONTEND_RFCOMM_DEFAULT}
)

# The static SDK exports both public and link-only dependencies.
if(AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET)
    list(APPEND AISUITE_SNODEC_COMPONENTS websocket-server http-client
         websocket-client
    )
endif()
if(AISUITE_ENABLE_ANTHROPIC)
    find_package(OpenSSL REQUIRED)
    list(APPEND AISUITE_SNODEC_COMPONENTS http-client http-server
         net-in-stream-tls
    )
endif()
list(REMOVE_DUPLICATES AISUITE_SNODEC_COMPONENTS)

set(AISUITE_SNODEC_OPTIONAL_COMPONENTS)
if(AISUITE_BUILD_APPS)
    list(APPEND AISUITE_SNODEC_OPTIONAL_COMPONENTS net-stdio-stream)
endif()
if(AISUITE_BUILD_APPS
   OR BUILD_PACKAGING_TESTS
   OR BUILD_DEVELOPMENT_TESTS
)
    if(AISUITE_ENABLE_CODEX_FRONTEND_TLS)
        list(APPEND AISUITE_SNODEC_OPTIONAL_COMPONENTS net-in-stream-tls
             net-in6-stream-tls
        )
    endif()
    if(AISUITE_ENABLE_CODEX_FRONTEND_RFCOMM)
        list(APPEND AISUITE_SNODEC_OPTIONAL_COMPONENTS net-rc-stream-legacy
             net-rc-stream-tls
        )
    endif()
    if(AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET)
        list(APPEND AISUITE_SNODEC_OPTIONAL_COMPONENTS http-server
             http-server-express http-server-express-legacy-in
             http-server-express-legacy-in6
        )
        if(BUILD_PACKAGING_TESTS OR BUILD_DEVELOPMENT_TESTS)
            list(APPEND AISUITE_SNODEC_OPTIONAL_COMPONENTS
                 http-server-express-legacy-un
            )
        endif()
        if(AISUITE_ENABLE_CODEX_FRONTEND_TLS)
            list(APPEND AISUITE_SNODEC_OPTIONAL_COMPONENTS
                 http-server-express-tls-in http-server-express-tls-in6
            )
        endif()
    endif()
endif()
find_package(
    snodec 7.0.0 CONFIG REQUIRED
    COMPONENTS ${AISUITE_SNODEC_COMPONENTS}
               ${AISUITE_SNODEC_OPTIONAL_COMPONENTS}
)

if(AISUITE_BUILD_FRONTEND_SDK)
    add_subdirectory(packages/codex-frontend)
endif()

add_subdirectory(src/ai/agent)
add_subdirectory(src/ai/model)
if(AISUITE_ENABLE_ANTHROPIC)
    add_subdirectory(src/ai/http)
    add_subdirectory(src/ai/providers/anthropic)
endif()
add_subdirectory(src/ai/openai/codex)

if(AISUITE_BUILD_APPS)
    add_subdirectory(src/apps/codex-bridge)
    add_subdirectory(src/apps/codex-controller)
endif()

enable_testing()
if(BUILD_PACKAGING_TESTS OR BUILD_DEVELOPMENT_TESTS)
    if(BUILD_DEVELOPMENT_TESTS)
        set(AISUITE_CODEX_CODEX_EXECUTABLE
            ""
            CACHE FILEPATH "Codex executable for real app-server tests"
        )
    endif()
    add_subdirectory(tests/codex)
    if(AISUITE_ENABLE_ANTHROPIC)
        add_subdirectory(tests/model)
    endif()
endif()

configure_package_config_file(
    cmake/AISuiteConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/AISuiteConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/AISuite"
    NO_SET_AND_CHECK_MACRO
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/AISuiteConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
)

install(
    EXPORT AISuiteTargets
    FILE AISuiteTargets.cmake
    NAMESPACE AISuite::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/AISuite"
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/AISuiteConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/AISuiteConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/AISuite"
)

include(Packing)
