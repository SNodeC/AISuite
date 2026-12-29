if(DEFINED ENV{DEPENDENCIES_JSON})
    set(dependencies "$ENV{DEPENDENCIES_JSON}")
    string(JSON count LENGTH "${dependencies}")
    if(NOT count EQUAL 1)
        message(FATAL_ERROR "Expected the resolved snodec dependency")
    endif()
    string(JSON package GET "${dependencies}" 0 package)
    string(JSON version GET "${dependencies}" 0 version)
    string(JSON revision GET "${dependencies}" 0 revision)
    if(NOT package STREQUAL "snodec"
       OR NOT version MATCHES "^7[.]"
       OR NOT revision MATCHES "^[1-9][0-9]*$"
    )
        message(FATAL_ERROR "Unexpected resolved dependency: ${package}")
    endif()
    if(CPACK_GENERATOR STREQUAL "DEB")
        string(JSON codename GET "$ENV{TARGET_JSON}" codename)
        set(bound " (= ${version}-${revision}~${codename})")
    else()
        string(JSON disttag GET "$ENV{TARGET_JSON}" disttag)
        set(bound " = ${version}-${revision}.${disttag}")
    endif()
endif()

# A packaged SNode.C supplies exact shlibs records to dpkg-shlibdeps. RPM's
# SONAMEs and unpackaged local SDKs do not identify a package revision.
if(CPACK_GENERATOR STREQUAL "DEB")
    execute_process(
        COMMAND dpkg-query -W "-f=\${db:Status-Status}" snodec-core
        OUTPUT_VARIABLE db_status
        ERROR_QUIET
    )
endif()

set(root "${CPACK_TEMPORARY_DIRECTORY}")
file(GLOB_RECURSE binaries "${root}/aisuite/codex-*")
set(required "")
if(binaries AND NOT db_status STREQUAL "installed")
    execute_process(
        COMMAND env LC_ALL=C readelf -d ${binaries}
        OUTPUT_VARIABLE dynamic
        RESULT_VARIABLE status
    )
    if(NOT status EQUAL 0)
        message(FATAL_ERROR "Cannot inspect staged ELF dependencies")
    endif()
    string(REGEX MATCHALL
                 "Shared library: \\[libsnodec-[a-z0-9-]+[.]so[.0-9]+\\]"
                 required "${dynamic}"
    )
    list(TRANSFORM required REPLACE ".*lib(snodec-[a-z0-9-]+)[.]so.*"
                                    "\\1${bound}"
    )
    list(REMOVE_DUPLICATES required)
endif()

# Static archives expose both public and LINK_ONLY targets to consumers.
file(GLOB_RECURSE exports "${root}/aisuite-dev/AISuiteTargets.cmake")
file(READ "${exports}" targets)
string(REGEX MATCHALL "snodec::[a-z0-9-]+" sdk "${targets}")
list(REMOVE_DUPLICATES sdk)
list(TRANSFORM sdk REPLACE "^snodec::" "snodec-")
list(TRANSFORM sdk APPEND "${bound}")
set(deb ${sdk} nlohmann-json3-dev)
set(rpm ${sdk} json-devel)
if(targets MATCHES "snodec::http-")
    list(APPEND deb libmagic-dev)
    list(APPEND rpm file-devel)
endif()
if(targets MATCHES "OpenSSL::")
    list(APPEND deb libssl-dev)
    list(APPEND rpm openssl-devel)
    list(APPEND required ca-certificates)
endif()
list(JOIN deb ", " CPACK_DEBIAN_AISUITE-DEV_PACKAGE_DEPENDS)
list(JOIN rpm ", " CPACK_RPM_AISUITE-DEV_PACKAGE_REQUIRES)
list(JOIN required ", " CPACK_DEBIAN_AISUITE_PACKAGE_DEPENDS)
list(JOIN required ", " CPACK_RPM_AISUITE_PACKAGE_REQUIRES)
