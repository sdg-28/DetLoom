include(FetchContent)
set(DETLOOM_LEVELDB_SOURCE_DIR "" CACHE PATH "Optional path to an existing unmodified google/leveldb checkout")
set(DETLOOM_LEVELDB_GIT_TAG "99b3c03b3284f5886f9ef9a4ef703d57373e61be" CACHE STRING "Pinned unmodified upstream google/leveldb commit")
set(LEVELDB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LEVELDB_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(LEVELDB_INSTALL OFF CACHE BOOL "" FORCE)

if(DETLOOM_LEVELDB_SOURCE_DIR)
    set(CMAKE_CXX_STANDARD 17)
    add_subdirectory("${DETLOOM_LEVELDB_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/leveldb_build" EXCLUDE_FROM_ALL)
    set(CMAKE_CXX_STANDARD 20)
    set(LEVELDB_INC_DIR "${DETLOOM_LEVELDB_SOURCE_DIR}/include")
    message(STATUS "DetLoom LevelDB showcase: using local google/leveldb at ${DETLOOM_LEVELDB_SOURCE_DIR}")
else()
    FetchContent_Declare(leveldb
        GIT_REPOSITORY https://github.com/google/leveldb.git
        GIT_TAG ${DETLOOM_LEVELDB_GIT_TAG}
        GIT_SHALLOW FALSE
        GIT_SUBMODULES "")
    set(CMAKE_CXX_STANDARD 17)
    FetchContent_MakeAvailable(leveldb)
    set(CMAKE_CXX_STANDARD 20)
    set(LEVELDB_INC_DIR "${leveldb_SOURCE_DIR}/include")
    message(STATUS "DetLoom LevelDB showcase: fetched google/leveldb @ ${DETLOOM_LEVELDB_GIT_TAG}")
endif()

if(DETLOOM_SANITIZERS AND NOT MSVC)
    # Upstream LevelDB builds with -fno-rtti; disable -fsanitize=vptr (which requires RTTI)
    # so ASan+UBSan compiles cleanly under -Werror on GCC and Clang.
    # Attach -fno-sanitize=vptr via INTERFACE on leveldb (linked after detloom::detloom)
    # so it always appears after detloom's PUBLIC -fsanitize=address,undefined.
    target_compile_options(leveldb PRIVATE -fsanitize=address,undefined -fno-sanitize=vptr -fno-omit-frame-pointer)
    target_compile_options(leveldb INTERFACE -fno-sanitize=vptr)
    target_link_options(leveldb PUBLIC -fsanitize=address,undefined)
endif()

function(detloom_configure_leveldb_exe target_name)
    target_link_libraries(${target_name} PRIVATE detloom::detloom leveldb)
    target_include_directories(${target_name} SYSTEM PRIVATE "${LEVELDB_INC_DIR}")
    if(NOT MSVC)
        # Upstream builds its Env base classes without RTTI.
        target_compile_options(${target_name} PRIVATE -fno-rtti)
    endif()
    detloom_set_warnings(${target_name})
endfunction()

add_executable(leveldb_recovery recovery.cpp)
detloom_configure_leveldb_exe(leveldb_recovery)

add_executable(leveldb_crash_fuzz crash_fuzz.cpp)
detloom_configure_leveldb_exe(leveldb_crash_fuzz)

if(DETLOOM_BUILD_TESTS)
    add_test(NAME detloom_leveldb_recovery COMMAND leveldb_recovery)
    set_tests_properties(detloom_leveldb_recovery PROPERTIES TIMEOUT 60)

    add_test(NAME detloom_leveldb_cli COMMAND ${CMAKE_COMMAND}
        -DDEMO=$<TARGET_FILE:leveldb_crash_fuzz>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/check_cli.cmake)
    set_tests_properties(detloom_leveldb_cli PROPERTIES TIMEOUT 90)

    add_test(NAME detloom_leveldb_fuzz
        COMMAND leveldb_crash_fuzz --mode fuzz --seeds 20 --ops 32)
    set_tests_properties(detloom_leveldb_fuzz PROPERTIES TIMEOUT 90)
endif()
