cmake_minimum_required(VERSION 3.24)
project(OpenNote LANGUAGES CXX)

include(CTest)
find_package(Threads REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(glfw3 3.3 CONFIG REQUIRED)
find_package(OpenGL REQUIRED)
find_package(SQLite3 REQUIRED)
if(WIN32)
    find_package(OpenSSL 3.2 REQUIRED)
else()
    find_package(OpenSSL REQUIRED)
endif()

if(TARGET SQLite3::SQLite3)
    set(opennote_sqlite SQLite3::SQLite3)
else()
    set(opennote_sqlite SQLite::SQLite3)
endif()

add_library(opennote_shared STATIC
    shared/CardImage.cpp
    shared/LanDiscovery.cpp
    shared/PacketTransport.cpp
    shared/Socket.cpp
)
target_compile_features(opennote_shared PUBLIC cxx_std_20)
target_include_directories(opennote_shared PUBLIC shared PRIVATE third_party)
target_link_libraries(opennote_shared PUBLIC
    Threads::Threads OpenSSL::SSL OpenSSL::Crypto nlohmann_json::nlohmann_json
)

add_executable(OpenNoteServer
    server/AccessStore.cpp
    server/AdminServer.cpp
    server/BoardDatabase.cpp
    server/OpenNoteServer.cpp
    server/ServerAccess.cpp
    server/ServerBackup.cpp
    server/ServerBoardCommandProcessor.cpp
    server/ServerConfig.cpp
    server/ServerLogging.cpp
)
target_link_libraries(OpenNoteServer PRIVATE opennote_shared ${opennote_sqlite})

add_library(opennote_client_connection STATIC
    client/ClientConnection.cpp
    client/LocalBoardCommandHandler.cpp
)
target_include_directories(opennote_client_connection PUBLIC client)
target_link_libraries(opennote_client_connection PUBLIC opennote_shared)

add_executable(OpenNoteClient WIN32
    client/BoardInspector.cpp
    client/ClientImageCache.cpp
    client/ClientRenderer.cpp
    client/OpenNoteClient.cpp
    client/PacketCreation.cpp
    imgui/imgui.cpp
    imgui/imgui_draw.cpp
    imgui/imgui_tables.cpp
    imgui/imgui_widgets.cpp
    imgui/backends/imgui_impl_glfw.cpp
    imgui/backends/imgui_impl_opengl3.cpp
)
target_include_directories(OpenNoteClient PRIVATE imgui imgui/backends third_party)
target_link_libraries(OpenNoteClient PRIVATE opennote_client_connection glfw OpenGL::GL ${CMAKE_DL_LIBS})

if(WIN32)
    target_sources(opennote_shared PRIVATE shared/LanDiscoveryWindows.cpp)
    target_compile_definitions(opennote_shared PUBLIC
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00
    )
    target_link_libraries(opennote_shared PUBLIC ws2_32 iphlpapi dnsapi)
    target_link_libraries(OpenNoteClient PRIVATE ole32 shell32 uuid)
else()
    target_sources(opennote_shared PRIVATE shared/LanDiscoveryPosix.cpp)
endif()
if(MINGW)
    target_link_options(OpenNoteServer PRIVATE -municode -static-libgcc -static-libstdc++)
    target_link_options(OpenNoteClient PRIVATE -municode -static-libgcc -static-libstdc++)
endif()
if(MSVC)
    foreach(target opennote_shared opennote_client_connection OpenNoteServer OpenNoteClient)
        target_compile_options(${target} PRIVATE /utf-8)
    endforeach()
endif()

add_custom_command(TARGET OpenNoteClient POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/resources" "$<TARGET_FILE_DIR:OpenNoteClient>/resources"
    VERBATIM
)
install(TARGETS OpenNoteServer OpenNoteClient RUNTIME DESTINATION .)
install(DIRECTORY resources DESTINATION .)

if(BUILD_TESTING)
    add_executable(opennote-discovery-smoke tests/discovery_smoke.cpp)
    target_link_libraries(opennote-discovery-smoke PRIVATE opennote_shared)
    if(MSVC)
        target_compile_options(opennote-discovery-smoke PRIVATE /UNDEBUG)
    else()
        target_compile_options(opennote-discovery-smoke PRIVATE -UNDEBUG)
    endif()
    add_test(NAME discovery-records COMMAND opennote-discovery-smoke)

    add_executable(opennote-lan-connect-smoke tests/lan_connect_smoke.cpp)
    target_link_libraries(opennote-lan-connect-smoke PRIVATE opennote_client_connection)
    if(MINGW)
        target_link_options(opennote-lan-connect-smoke PRIVATE -municode -static-libgcc -static-libstdc++)
    endif()
endif()
