cmake_minimum_required(VERSION 3.16)
project(DetLoom VERSION 1.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(DETLOOM_BUILD_TESTS "Build DetLoom unit tests" ON)
option(DETLOOM_BUILD_EXAMPLES "Build DetLoom example demos" ON)
option(DETLOOM_BUILD_LEVELDB_SHOWCASE "Build the Google LevelDB crash recovery showcase" OFF)
option(DETLOOM_BUILD_NURAFT_SHOWCASE "Build real-world eBay/NuRaft DST bug-reproduction showcase (fetches upstream eBay/NuRaft)" OFF)
option(DETLOOM_BUILD_SQLITE_SHOWCASE "Build the unmodified SQLite 3 VFS crash-consistency showcase" OFF)
option(DETLOOM_WERROR "Treat compiler warnings as errors" OFF)
option(DETLOOM_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer (GCC/Clang)" OFF)

add_library(detloom
    src/sim.cpp
    src/tcp.cpp
    src/disk.cpp
    src/chaos.cpp
    src/profiles.cpp
    src/linearizability.cpp
)
add_library(detloom::detloom ALIAS detloom)

target_compile_features(detloom PUBLIC cxx_std_20)

target_include_directories(detloom
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

find_package(Threads REQUIRED)
target_link_libraries(detloom PUBLIC Threads::Threads)

if(DETLOOM_SANITIZERS AND NOT MSVC)
    target_compile_options(detloom PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(detloom PUBLIC -fsanitize=address,undefined)
endif()

function(detloom_set_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /permissive-)
        if(DETLOOM_WERROR)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
        if(DETLOOM_WERROR)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()
    endif()
endfunction()

detloom_set_warnings(detloom)

if(DETLOOM_BUILD_TESTS)
    enable_testing()

    set(DETLOOM_TEST_TARGETS
        detloom_core:tests/test_core.cpp
        detloom_tcp:tests/test_tcp.cpp
        detloom_disk:tests/test_disk.cpp
        detloom_chaos_shrink:tests/test_chaos_shrink.cpp
        detloom_pause_campaign:tests/test_pause_campaign.cpp
        detloom_rpc_profiles:tests/test_rpc_profiles.cpp
        detloom_async_lin:tests/test_async_lin.cpp
        detloom_boundaries:tests/test_boundaries.cpp
        detloom_failpoint:tests/test_failpoint.cpp
    )

    foreach(entry ${DETLOOM_TEST_TARGETS})
        string(REPLACE ":" ";" parts ${entry})
        list(GET parts 0 target_name)
        list(GET parts 1 src_file)
        add_executable(${target_name} ${src_file})
        target_link_libraries(${target_name} PRIVATE detloom)
        detloom_set_warnings(${target_name})
        add_test(NAME ${target_name} COMMAND ${target_name})
    endforeach()
endif()

if(DETLOOM_BUILD_EXAMPLES)
    set(DETLOOM_DEMO_TARGETS
        replicated_kv_demo:examples/replicated_kv_demo.cpp
        raft_election_demo:examples/raft_election_demo.cpp
        io_adapter_demo:examples/io_adapter_demo.cpp
        linearizability_kv_demo:examples/linearizability_kv_demo.cpp
        failpoint_demo:examples/failpoint_demo.cpp
    )

    foreach(entry ${DETLOOM_DEMO_TARGETS})
        string(REPLACE ":" ";" parts ${entry})
        list(GET parts 0 target_name)
        list(GET parts 1 src_file)
        add_executable(${target_name} ${src_file})
        target_link_libraries(${target_name} PRIVATE detloom)
        detloom_set_warnings(${target_name})
    endforeach()

    if(DETLOOM_BUILD_TESTS)
        add_test(NAME detloom_cli COMMAND ${CMAKE_COMMAND}
            -DDEMO=$<TARGET_FILE:linearizability_kv_demo>
            -DRAFT=$<TARGET_FILE:raft_election_demo>
            -DWAL=$<TARGET_FILE:replicated_kv_demo>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_cli.cmake)
    endif()
endif()

if(DETLOOM_BUILD_LEVELDB_SHOWCASE)
    add_subdirectory(showcase/leveldb)
endif()

if(DETLOOM_BUILD_NURAFT_SHOWCASE)
    add_subdirectory(showcase/nuraft)
endif()

if(DETLOOM_BUILD_SQLITE_SHOWCASE)
    add_subdirectory(showcase/sqlite)
endif()

install(TARGETS detloom
    EXPORT DetLoomTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY include/detloom
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(EXPORT DetLoomTargets
    FILE DetLoomTargets.cmake
    NAMESPACE detloom::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DetLoom
)

configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/DetLoomConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/DetLoomConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DetLoom
)

write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/DetLoomConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/DetLoomConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/DetLoomConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/DetLoom
)
