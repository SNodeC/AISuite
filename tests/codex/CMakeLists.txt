if(TARGET codex-controller)
    find_package(Python3 REQUIRED)
    set(bridge_test
        ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/bridge_stdio.py
        $<TARGET_FILE:codex-bridge>
        $<TARGET_FILE:CodexFakeStdioAppServer>
        $<TARGET_FILE:codex-controller>
        $<$<TARGET_EXISTS:CodexWebSocketProviderAcceptanceTest>:$<TARGET_FILE:CodexWebSocketProviderAcceptanceTest>>
    )
    if(BUILD_DEVELOPMENT_TESTS)
        add_test(NAME CodexBridgeProcessTest COMMAND ${bridge_test}
                                                     BridgeProcesses
        )
        set_tests_properties(
            CodexBridgeProcessTest
            PROPERTIES LABELS "codex;transport;stdio;procfs" TIMEOUT 45
        )
    endif()
    if(BUILD_PACKAGING_TESTS)
        add_test(
            NAME CodexControllerTest
            COMMAND
                ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/controller.py
                $<TARGET_FILE:codex-controller>
        )
        set_tests_properties(CodexControllerTest PROPERTIES TIMEOUT 45)
        add_test(NAME CodexBridgeStdioTest COMMAND ${bridge_test} BridgeStdio)
        set_tests_properties(
            CodexBridgeStdioTest PROPERTIES LABELS "codex;transport;stdio"
                                            TIMEOUT 45
        )
        add_test(
            NAME CodexClientRuntimePathTest
            COMMAND
                ${CMAKE_COMMAND} -DCLIENT=$<TARGET_FILE:codex-controller>
                -DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/client-runtime-path
                -P ${CMAKE_CURRENT_SOURCE_DIR}/ClientRuntimePathTest.cmake
        )
        set_tests_properties(
            CodexClientRuntimePathTest
            PROPERTIES LABELS "codex;focused;configuration" TIMEOUT 30
        )
    endif()
endif()

if(BUILD_PACKAGING_TESTS OR TARGET codex-controller)
    add_executable(CodexFakeStdioAppServer FakeStdioAppServer.cpp)
    target_compile_features(CodexFakeStdioAppServer PRIVATE cxx_std_20)
    target_link_libraries(
        CodexFakeStdioAppServer PRIVATE nlohmann_json::nlohmann_json
    )
endif()

if(BUILD_PACKAGING_TESTS)
    add_executable(CodexJsonLineFramerTest JsonLineFramerTest.cpp)
    add_executable(CodexFrontendSdkTest FrontendSdkTest.cpp)
    add_executable(CodexObservationTest ObservationTest.cpp)
    add_executable(CodexBridgeRoutingTest BridgeRoutingTest.cpp)
    add_executable(
        CodexStdioProviderAcceptanceTest StdioProviderAcceptanceTest.cpp
    )

    foreach(target IN ITEMS CodexJsonLineFramerTest CodexFrontendSdkTest
                            CodexObservationTest CodexBridgeRoutingTest
    )
        target_compile_features(${target} PRIVATE cxx_std_20)
        target_include_directories(
            ${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        )
        target_link_libraries(${target} PRIVATE AISuite::OpenAICodex)
    endforeach()

    target_compile_features(CodexStdioProviderAcceptanceTest PRIVATE cxx_std_20)
    target_include_directories(
        CodexStdioProviderAcceptanceTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(
        CodexStdioProviderAcceptanceTest PRIVATE AISuite::OpenAICodex
                                                 snodec::core
    )

    add_test(NAME CodexJsonLineFramerTest COMMAND CodexJsonLineFramerTest)
    add_test(NAME CodexFrontendSdkTest COMMAND CodexFrontendSdkTest)
    add_test(NAME CodexObservationTest COMMAND CodexObservationTest)
    add_test(NAME CodexBridgeRoutingTest COMMAND CodexBridgeRoutingTest)
    add_test(NAME CodexProvider_stdio
             COMMAND CodexStdioProviderAcceptanceTest
                     $<TARGET_FILE:CodexFakeStdioAppServer>
    )

    set_tests_properties(
        CodexJsonLineFramerTest CodexFrontendSdkTest CodexObservationTest
        CodexBridgeRoutingTest PROPERTIES LABELS "codex;focused" TIMEOUT 5
    )
    set_tests_properties(
        CodexProvider_stdio
        PROPERTIES LABELS "codex;provider;transport;stdio;jsonl" TIMEOUT 10
    )
endif()

if(BUILD_PACKAGING_TESTS OR AISUITE_CODEX_CODEX_EXECUTABLE)
    add_executable(
        CodexStreamTransportAcceptanceTest StreamTransportAcceptanceTest.cpp
    )
    target_compile_features(
        CodexStreamTransportAcceptanceTest PRIVATE cxx_std_20
    )
    target_include_directories(
        CodexStreamTransportAcceptanceTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(
        CodexStreamTransportAcceptanceTest
        PRIVATE AISuite::OpenAICodex snodec::core snodec::net-un-stream-legacy
                snodec::net-in-stream-legacy snodec::net-in6-stream-legacy
    )

    set(codex_tls_directory "${CMAKE_CURRENT_BINARY_DIR}/tls")
    set(codex_tls_certificate "${codex_tls_directory}/loopback-cert.pem")
    set(codex_tls_key "${codex_tls_directory}/loopback-key.pem")
    find_program(AISUITE_CODEX_OPENSSL_EXECUTABLE openssl)
    if(AISUITE_ENABLE_CODEX_FRONTEND_TLS
       AND AISUITE_CODEX_OPENSSL_EXECUTABLE
       AND TARGET snodec::net-in-stream-tls
       AND TARGET snodec::net-in6-stream-tls
    )
        target_compile_definitions(
            CodexStreamTransportAcceptanceTest PRIVATE AISUITE_CODEX_TEST_TLS=1
        )
        target_link_libraries(
            CodexStreamTransportAcceptanceTest
            PRIVATE snodec::net-in-stream-tls snodec::net-in6-stream-tls
        )
        add_test(
            NAME CodexGenerateTlsCertificates
            COMMAND
                ${CMAKE_COMMAND}
                -DOPENSSL_EXECUTABLE=${AISUITE_CODEX_OPENSSL_EXECUTABLE}
                -DOUTPUT_DIRECTORY=${codex_tls_directory} -P
                ${CMAKE_CURRENT_SOURCE_DIR}/GenerateTlsCertificates.cmake
        )
        set_tests_properties(
            CodexGenerateTlsCertificates
            PROPERTIES FIXTURES_SETUP codex_tls LABELS "codex;fixture;tls"
                       TIMEOUT 30
        )
    endif()

    # Pair the loopback and real app-server runs of each transport. Both use the
    # same test binary and, for TLS, the same certificate fixture.
    function(add_codex_transport kind transport labels)
        string(REPLACE "-" "_" id "${transport}")
        set(binary Codex${kind}TransportAcceptanceTest)
        set(properties SKIP_RETURN_CODE 77 TIMEOUT 30)
        if(ARGN)
            list(APPEND properties FIXTURES_REQUIRED codex_tls)
        endif()
        if(kind STREQUAL "Stream")
            set(loopback_socket codex-transport.sock)
            set(real_socket
                "${CMAKE_CURRENT_BINARY_DIR}/codex-real-${transport}.sock"
            )
        endif()

        if(BUILD_PACKAGING_TESTS)
            set(name Codex${kind}_${id})
            add_test(NAME ${name} COMMAND ${binary} ${transport}
                                          ${loopback_socket} ${ARGN}
            )
            set_tests_properties(
                ${name} PROPERTIES ${properties} LABELS
                                   "codex;transport;${labels};${transport}"
            )
        endif()
        if(BUILD_DEVELOPMENT_TESTS AND AISUITE_CODEX_CODEX_EXECUTABLE)
            set(name CodexRealAppServer_${kind}_${id})
            add_test(
                NAME ${name}
                COMMAND ${binary} ${transport} ${real_socket} ${ARGN}
                        --real-app-server "${AISUITE_CODEX_CODEX_EXECUTABLE}"
            )
            set_tests_properties(
                ${name}
                PROPERTIES
                    ${properties}
                    LABELS
                    "codex;real-app-server;end-to-end;transport;${labels};${transport}"
            )
        endif()
    endfunction()

    add_codex_transport(Stream unix jsonl)
    foreach(transport IN ITEMS ipv4 ipv6)
        add_codex_transport(Stream ${transport} jsonl)
        if(TEST CodexGenerateTlsCertificates)
            add_codex_transport(
                Stream tls-${transport} "jsonl;tls" ${codex_tls_certificate}
                ${codex_tls_key}
            )
        endif()
    endforeach()
endif()

if(BUILD_PACKAGING_TESTS
   AND AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET
   AND TARGET snodec::http-server-express-legacy-un
   AND TARGET snodec::http-server-express-legacy-in
   AND TARGET snodec::http-server-express-legacy-in6
   AND TARGET snodec::websocket-server
   AND TARGET snodec::http-client
   AND TARGET snodec::websocket-client
)
    add_executable(
        CodexWebSocketProviderAcceptanceTest
        WebSocketProviderAcceptanceTest.cpp
    )
    target_compile_features(
        CodexWebSocketProviderAcceptanceTest PRIVATE cxx_std_20
    )
    target_include_directories(
        CodexWebSocketProviderAcceptanceTest
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(
        CodexWebSocketProviderAcceptanceTest
        PRIVATE AISuite::OpenAICodex
                snodec::core
                snodec::http-server-express-legacy-un
                snodec::http-server-express-legacy-in
                snodec::http-server-express-legacy-in6
                snodec::websocket-server
                snodec::http-client
                snodec::websocket-client
    )
    set(codex_provider_socket "codex-provider.sock")
    foreach(transport IN ITEMS unix ipv4 ipv6)
        add_test(NAME CodexProvider_websocket_${transport}
                 COMMAND CodexWebSocketProviderAcceptanceTest ${transport}
                         ${codex_provider_socket}
        )
        set_tests_properties(
            CodexProvider_websocket_${transport}
            PROPERTIES LABELS "codex;provider;transport;websocket;${transport}"
                       SKIP_RETURN_CODE 77 TIMEOUT 30
        )
    endforeach()
endif()

if(TARGET CodexStreamTransportAcceptanceTest
   AND AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET
   AND TARGET snodec::http-server-express-legacy-in
   AND TARGET snodec::http-server-express-legacy-in6
   AND TARGET snodec::websocket-server
   AND TARGET snodec::http-client
   AND TARGET snodec::websocket-client
)
    add_executable(
        CodexWebSocketTransportAcceptanceTest
        WebSocketTransportAcceptanceTest.cpp
        ${PROJECT_SOURCE_DIR}/src/apps/codex-bridge/WebSocketApplication.cpp
    )
    target_compile_features(
        CodexWebSocketTransportAcceptanceTest PRIVATE cxx_std_20
    )
    target_include_directories(
        CodexWebSocketTransportAcceptanceTest
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src
    )
    target_link_libraries(
        CodexWebSocketTransportAcceptanceTest
        PRIVATE AISuite::OpenAICodex
                snodec::core
                snodec::http-server-express-legacy-in
                snodec::http-server-express-legacy-in6
                snodec::websocket-server
                snodec::http-client
                snodec::websocket-client
    )
    if(BUILD_PACKAGING_TESTS)
        add_executable(
            CodexWebUiPathTest
            WebUiPathTest.cpp
            ${PROJECT_SOURCE_DIR}/src/apps/codex-bridge/WebSocketApplication.cpp
        )
        target_compile_features(CodexWebUiPathTest PRIVATE cxx_std_20)
        target_include_directories(
            CodexWebUiPathTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                                       ${PROJECT_SOURCE_DIR}/src
        )
        target_link_libraries(
            CodexWebUiPathTest
            PRIVATE AISuite::OpenAICodex
                    snodec::core
                    snodec::http-server-express-legacy-in
                    snodec::http-server-express-legacy-in6
                    snodec::websocket-server
                    snodec::http-client
                    snodec::websocket-client
        )
        add_test(NAME CodexWebUiPathTest COMMAND CodexWebUiPathTest)
        set_tests_properties(
            CodexWebUiPathTest PROPERTIES LABELS "codex;webui;focused" TIMEOUT
                                          5
        )
    endif()

    foreach(transport IN ITEMS ipv4 ipv6)
        add_codex_transport(WebSocket websocket-${transport} websocket)
    endforeach()
    if(TEST CodexGenerateTlsCertificates
       AND TARGET snodec::http-server-express-tls-in
       AND TARGET snodec::http-server-express-tls-in6
    )
        target_compile_definitions(
            CodexWebSocketTransportAcceptanceTest
            PRIVATE AISUITE_CODEX_TEST_WEBSOCKET_TLS=1
        )
        target_link_libraries(
            CodexWebSocketTransportAcceptanceTest
            PRIVATE snodec::http-server-express-tls-in
                    snodec::http-server-express-tls-in6
                    snodec::net-in-stream-tls snodec::net-in6-stream-tls
        )
        foreach(transport IN ITEMS ipv4 ipv6)
            add_codex_transport(
                WebSocket wss-${transport} "websocket;wss;tls"
                ${codex_tls_certificate} ${codex_tls_key}
            )
        endforeach()
    endif()
endif()
