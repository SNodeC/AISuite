add_library(
    ai-openai-codex STATIC
    bridge/CodexBridge.cpp
    bridge/CodexBridge.h
    bridge/Endpoint.h
    frontend/CodexAgent.cpp
    frontend/CodexAgent.h
    frontend/CodexBridge.cpp
    frontend/CodexBridge.h
    frontend/AutonomousController.cpp
    frontend/AutonomousController.h
    frontend/Observations.cpp
    frontend/Observations.h
    frontend/client/ClientConnection.cpp
    frontend/client/ClientConnection.h
    frontend/client/StreamSocketContext.cpp
    frontend/client/StreamSocketContext.h
    frontend/client/StreamSocketContextFactory.cpp
    frontend/client/StreamSocketContextFactory.h
    frontend/StreamSocketContext.cpp
    frontend/StreamSocketContext.h
    frontend/StreamSocketContextFactory.cpp
    frontend/StreamSocketContextFactory.h
    protocol/Envelope.cpp
    protocol/Envelope.h
    protocol/generated/ProtocolTypes.h
    protocol/JsonLineFramer.cpp
    protocol/JsonLineFramer.h
    protocol/RuntimePaths.cpp
    protocol/RuntimePaths.h
    provider/ChildExitObserver.cpp
    provider/ChildExitObserver.h
    provider/StdioAppServer.cpp
    provider/StdioAppServer.h
)
add_library(AISuite::OpenAICodex ALIAS ai-openai-codex)
if(AISUITE_ENABLE_ANTHROPIC)
    target_sources(
        ai-openai-codex
        PRIVATE model/ResponsesAdapter.cpp model/ResponsesAdapter.h
                model/ResponsesService.cpp model/ResponsesService.h
                model/ProviderProfile.cpp model/ProviderProfile.h
    )
    target_link_libraries(
        ai-openai-codex
        PUBLIC AISuite::Model
        PRIVATE snodec::http-server OpenSSL::Crypto
    )
    target_compile_definitions(ai-openai-codex PUBLIC AISUITE_MODEL_PROVIDERS=1)
endif()
set_target_properties(ai-openai-codex PROPERTIES EXPORT_NAME OpenAICodex)
target_include_directories(
    ai-openai-codex
    PUBLIC "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>"
           "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/aisuite>"
)
target_compile_features(ai-openai-codex PUBLIC cxx_std_20)
target_link_libraries(
    ai-openai-codex
    PUBLIC AISuite::Agent nlohmann_json::nlohmann_json snodec::core
    PRIVATE snodec::net-un-stream-legacy snodec::net-in-stream-legacy
            snodec::net-in6-stream-legacy
)
if(AISUITE_ENABLE_CODEX_FRONTEND_WEBSOCKET)
    target_sources(
        ai-openai-codex
        PRIVATE frontend/WebSocketSubProtocol.cpp
                frontend/WebSocketSubProtocol.h
                frontend/WebSocketUpgrade.cpp
                frontend/WebSocketUpgrade.h
                frontend/client/WebSocketClient.cpp
                frontend/client/WebSocketClient.h
                provider/WebSocketAppServer.cpp
                provider/WebSocketAppServer.h
    )
    target_compile_definitions(
        ai-openai-codex PUBLIC AISUITE_CODEX_FRONTEND_WEBSOCKET=1
    )
    target_link_libraries(
        ai-openai-codex PUBLIC snodec::websocket-server snodec::http-client
                               snodec::websocket-client
    )
endif()
install(
    TARGETS ai-openai-codex
    EXPORT AISuiteTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT aisuite-dev
)
get_target_property(headers ai-openai-codex SOURCES)
list(FILTER headers INCLUDE REGEX "[.]h$")
foreach(header IN LISTS headers)
    get_filename_component(header_dir "${header}" DIRECTORY)
    install(
        FILES "${header}"
        DESTINATION
            "${CMAKE_INSTALL_INCLUDEDIR}/aisuite/ai/openai/codex/${header_dir}"
    )
endforeach()
