include(FetchContent)

# Optional local override for offline / cached builds:
#   -DDETLOOM_NURAFT_SOURCE_DIR=/path/to/NuRaft
set(DETLOOM_NURAFT_SOURCE_DIR "" CACHE PATH "Optional path to an existing unmodified eBay/NuRaft checkout")
set(DETLOOM_NURAFT_GIT_TAG "063bb93e5d56200e75209c7651de39e44bfc2694" CACHE STRING "Pinned unmodified upstream eBay/NuRaft commit")

if(DETLOOM_NURAFT_SOURCE_DIR)
    set(NURAFT_SRC_ROOT "${DETLOOM_NURAFT_SOURCE_DIR}")
    message(STATUS "DetLoom NuRaft showcase: using local eBay/NuRaft at ${NURAFT_SRC_ROOT}")
else()
    FetchContent_Declare(
        upstream_nuraft
        GIT_REPOSITORY https://github.com/eBay/NuRaft.git
        GIT_TAG ${DETLOOM_NURAFT_GIT_TAG}
        GIT_SHALLOW FALSE
        # Populate only. Do not configure the upstream build or its dependencies.
        SOURCE_SUBDIR detloom-no-upstream-build
    )
    if(CMAKE_VERSION VERSION_LESS 3.18)
        FetchContent_GetProperties(upstream_nuraft)
        if(NOT upstream_nuraft_POPULATED)
            FetchContent_Populate(upstream_nuraft)
        endif()
    else()
        FetchContent_MakeAvailable(upstream_nuraft)
    endif()
    set(NURAFT_SRC_ROOT "${upstream_nuraft_SOURCE_DIR}")
    message(STATUS "DetLoom NuRaft showcase: fetched eBay/NuRaft @ ${DETLOOM_NURAFT_GIT_TAG}")
endif()

# Compile ONLY NuRaft's pure-C++ consensus core (no Asio, no Boost, no OpenSSL, no Zlib).
# Zero files in upstream eBay/NuRaft are modified.
set(NURAFT_CORE_SOURCES
    ${NURAFT_SRC_ROOT}/src/buffer.cxx
    ${NURAFT_SRC_ROOT}/src/buffer_serializer.cxx
    ${NURAFT_SRC_ROOT}/src/cluster_config.cxx
    ${NURAFT_SRC_ROOT}/src/crc32.cxx
    ${NURAFT_SRC_ROOT}/src/error_code.cxx
    ${NURAFT_SRC_ROOT}/src/global_mgr.cxx
    ${NURAFT_SRC_ROOT}/src/handle_append_entries.cxx
    ${NURAFT_SRC_ROOT}/src/handle_client_request.cxx
    ${NURAFT_SRC_ROOT}/src/handle_commit.cxx
    ${NURAFT_SRC_ROOT}/src/handle_custom_notification.cxx
    ${NURAFT_SRC_ROOT}/src/handle_join_leave.cxx
    ${NURAFT_SRC_ROOT}/src/handle_priority.cxx
    ${NURAFT_SRC_ROOT}/src/handle_snapshot_sync.cxx
    ${NURAFT_SRC_ROOT}/src/handle_timeout.cxx
    ${NURAFT_SRC_ROOT}/src/handle_user_cmd.cxx
    ${NURAFT_SRC_ROOT}/src/handle_vote.cxx
    ${NURAFT_SRC_ROOT}/src/log_entry.cxx
    ${NURAFT_SRC_ROOT}/src/peer.cxx
    ${NURAFT_SRC_ROOT}/src/raft_server.cxx
    ${NURAFT_SRC_ROOT}/src/snapshot.cxx
    ${NURAFT_SRC_ROOT}/src/snapshot_sync_ctx.cxx
    ${NURAFT_SRC_ROOT}/src/snapshot_sync_req.cxx
    ${NURAFT_SRC_ROOT}/src/srv_config.cxx
    ${NURAFT_SRC_ROOT}/src/stat_mgr.cxx
)

add_library(nuraft_core STATIC ${NURAFT_CORE_SOURCES})
target_include_directories(nuraft_core
    PUBLIC
        $<BUILD_INTERFACE:${NURAFT_SRC_ROOT}/include>
        $<BUILD_INTERFACE:${NURAFT_SRC_ROOT}/include/libnuraft>
    PRIVATE
        ${NURAFT_SRC_ROOT}/src
)
target_compile_definitions(nuraft_core
    PUBLIC
        SSL_LIBRARY_NOT_FOUND=1
        LOGGER_NO_COLOR=1
)
if(MINGW)
    # Upstream NuRaft uses MSVC SAL _Printf_format_string_ under #ifdef _WIN32.
    target_compile_definitions(nuraft_core PRIVATE _Printf_format_string_=)
endif()
target_link_libraries(nuraft_core PUBLIC Threads::Threads)

# Suppress third-party warnings inside unmodified upstream NuRaft while keeping
# strict warnings on our own showcase code.
if(MSVC)
    target_compile_options(nuraft_core PRIVATE /W0)
else()
    target_compile_options(nuraft_core PRIVATE -w)
endif()

add_executable(nuraft_dst_showcase nuraft_dst_showcase.cpp)
target_link_libraries(nuraft_dst_showcase PRIVATE detloom::detloom nuraft_core)
target_include_directories(nuraft_dst_showcase SYSTEM PRIVATE
    ${NURAFT_SRC_ROOT}/include
    ${NURAFT_SRC_ROOT}/include/libnuraft
)
detloom_set_warnings(nuraft_dst_showcase)

if(DETLOOM_BUILD_TESTS)
    add_executable(nuraft_storage_test storage_test.cpp)
    target_link_libraries(nuraft_storage_test PRIVATE detloom::detloom nuraft_core)
    target_include_directories(nuraft_storage_test SYSTEM PRIVATE
        ${NURAFT_SRC_ROOT}/include ${NURAFT_SRC_ROOT}/include/libnuraft)
    detloom_set_warnings(nuraft_storage_test)
    add_test(NAME detloom_nuraft_storage COMMAND nuraft_storage_test)
    set(DETLOOM_NURAFT_PIN_LIBSTDCXX_FP OFF)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        set(DETLOOM_NURAFT_PIN_LIBSTDCXX_FP ON)
    endif()
    add_test(NAME detloom_nuraft_cli COMMAND ${CMAKE_COMMAND}
        -DDEMO=$<TARGET_FILE:nuraft_dst_showcase>
        -DPIN_LIBSTDCXX_FP=${DETLOOM_NURAFT_PIN_LIBSTDCXX_FP}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/check_cli.cmake)
    add_test(NAME detloom_nuraft_showcase
        COMMAND $<TARGET_FILE:nuraft_dst_showcase> --mode chaos --seeds 25 --threads 2 --no-shrink --expect-bug)
endif()
