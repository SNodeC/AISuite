# The native generators stage each package before resolving its requirements.
if(CPACK_GENERATOR MATCHES "^(DEB|RPM)$")
    if(CMAKE_VERSION VERSION_LESS 3.19)
        message(
            FATAL_ERROR
                "Native dependency discovery requires CPack 3.19 or later"
        )
    endif()
    list(APPEND CPACK_PRE_BUILD_SCRIPTS
         "${CMAKE_CURRENT_LIST_DIR}/dependencies.cmake"
    )
endif()

# The worker accepts only package archives at the output root.
if(NOT DEFINED ENV{OUTPUT_DIR})
    foreach(component IN LISTS CPACK_COMPONENTS_ALL)
        string(TOUPPER "${component}" component)
        list(APPEND groups "${CPACK_COMPONENT_${component}_GROUP}")
    endforeach()
    list(REMOVE_DUPLICATES groups)
    list(SORT groups)
    list(JOIN groups "\n" names)
    file(MAKE_DIRECTORY "${CPACK_OUTPUT_FILE_PREFIX}")
    file(WRITE "${CPACK_OUTPUT_FILE_PREFIX}/aisuite.packages" "${names}\n")
endif()
