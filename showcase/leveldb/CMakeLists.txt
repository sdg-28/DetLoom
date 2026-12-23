include(FetchContent)
set(LEVELDB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LEVELDB_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(LEVELDB_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(leveldb
    GIT_REPOSITORY https://github.com/google/leveldb.git
    GIT_TAG 99b3c03b3284f5886f9ef9a4ef703d57373e61be
    GIT_SUBMODULES "")
set(CMAKE_CXX_STANDARD 17)
FetchContent_MakeAvailable(leveldb)
set(CMAKE_CXX_STANDARD 20)
if(DETLOOM_SANITIZERS AND NOT MSVC)
    target_compile_options(leveldb PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(leveldb PUBLIC -fsanitize=address,undefined)
endif()

add_executable(leveldb_recovery recovery.cpp)
target_link_libraries(leveldb_recovery PRIVATE detloom::detloom leveldb)
target_include_directories(leveldb_recovery SYSTEM PRIVATE "${leveldb_SOURCE_DIR}/include")
if(NOT MSVC)
    # Upstream builds its Env base classes without RTTI.
    target_compile_options(leveldb_recovery PRIVATE -fno-rtti)
endif()
detloom_set_warnings(leveldb_recovery)
if(DETLOOM_BUILD_TESTS)
    add_test(NAME detloom_leveldb_recovery COMMAND leveldb_recovery)
    set_tests_properties(detloom_leveldb_recovery PROPERTIES TIMEOUT 60)
endif()
