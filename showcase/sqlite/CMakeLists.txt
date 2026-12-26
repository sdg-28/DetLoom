enable_language(C)
include(FetchContent)

set(DETLOOM_SQLITE_SOURCE_DIR "" CACHE PATH "Optional path to an existing unmodified SQLite 3 amalgamation directory (containing sqlite3.c and sqlite3.h)")
set(DETLOOM_SQLITE_URL "https://www.sqlite.org/2025/sqlite-amalgamation-3490100.zip" CACHE STRING "Official SQLite 3.49.1 amalgamation URL")
set(DETLOOM_SQLITE_SHA256 "6cebd1d8403fc58c30e93939b246f3e6e58d0765a5cd50546f16c00fd805d2c3" CACHE STRING "Verified SHA-256 of official SQLite 3.49.1 amalgamation archive")

if(DETLOOM_SQLITE_SOURCE_DIR)
    set(SQLITE_SRC_DIR "${DETLOOM_SQLITE_SOURCE_DIR}")
    message(STATUS "DetLoom SQLite showcase: using local SQLite 3 amalgamation at ${SQLITE_SRC_DIR}")
else()
    FetchContent_Declare(sqlite_amalg
        URL "${DETLOOM_SQLITE_URL}"
        URL_HASH "SHA256=${DETLOOM_SQLITE_SHA256}"
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(sqlite_amalg)
    set(SQLITE_SRC_DIR "${sqlite_amalg_SOURCE_DIR}")
    message(STATUS "DetLoom SQLite showcase: fetched official SQLite 3.49.1 amalgamation (SHA-256 verified)")
endif()

add_library(sqlite3_core STATIC "${SQLITE_SRC_DIR}/sqlite3.c")
target_include_directories(sqlite3_core PUBLIC "${SQLITE_SRC_DIR}")
target_compile_definitions(sqlite3_core PRIVATE
    SQLITE_THREADSAFE=0
    SQLITE_OMIT_LOAD_EXTENSION=1
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_DQS=0
)
if(DETLOOM_SANITIZERS AND NOT MSVC)
    target_compile_options(sqlite3_core PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(sqlite3_core PUBLIC -fsanitize=address,undefined)
endif()
if(MSVC)
    target_compile_options(sqlite3_core PRIVATE /W0)
else()
    target_compile_options(sqlite3_core PRIVATE -w)
endif()
if(UNIX AND NOT APPLE)
    target_link_libraries(sqlite3_core PUBLIC m)
endif()

add_executable(sqlite_crash_fuzz sqlite_crash_fuzz.cpp)
target_link_libraries(sqlite_crash_fuzz PRIVATE detloom::detloom sqlite3_core)
target_include_directories(sqlite_crash_fuzz SYSTEM PRIVATE "${SQLITE_SRC_DIR}")
detloom_set_warnings(sqlite_crash_fuzz)

# Standalone zero-DetLoom, zero-custom-VFS reproduction of the upstream SQLite
# OP_Checkpoint + PRAGMA table_list transaction-leak bug (linked ONLY to sqlite3_core).
add_executable(sqlite_native_wal_checkpoint_repro native_wal_checkpoint_repro.cpp)
target_link_libraries(sqlite_native_wal_checkpoint_repro PRIVATE sqlite3_core)
target_include_directories(sqlite_native_wal_checkpoint_repro SYSTEM PRIVATE "${SQLITE_SRC_DIR}")
detloom_set_warnings(sqlite_native_wal_checkpoint_repro)

if(DETLOOM_BUILD_TESTS)
    add_test(NAME detloom_sqlite_cli COMMAND ${CMAKE_COMMAND}
        -DDEMO=$<TARGET_FILE:sqlite_crash_fuzz>
        -P ${CMAKE_CURRENT_SOURCE_DIR}/check_cli.cmake)
    set_tests_properties(detloom_sqlite_cli PROPERTIES TIMEOUT 90)

    add_test(NAME detloom_sqlite_fuzz
        COMMAND sqlite_crash_fuzz --mode fuzz --journal both --seeds 24 --ops 32)
    set_tests_properties(detloom_sqlite_fuzz PROPERTIES TIMEOUT 90)

    add_test(NAME detloom_sqlite_native_wal_checkpoint_repro
        COMMAND sqlite_native_wal_checkpoint_repro)
    set_tests_properties(detloom_sqlite_native_wal_checkpoint_repro PROPERTIES TIMEOUT 30)
endif()
