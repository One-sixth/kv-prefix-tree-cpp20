cmake_minimum_required(VERSION 3.20)
project(kv_prefix_store VERSION 0.1.0 LANGUAGES C CXX)

include(GNUInstallDirs)
include(CTest)

option(PVS_BUILD_TESTS    "Build unit tests"          ${BUILD_TESTING})
option(PVS_BUILD_EXAMPLES "Build examples"            OFF)
option(PVS_EMBED_SQLITE   "Build bundled sqlite3.c amalgamation" ON)
option(PVS_USE_SYSTEM_XXHASH "Use system xxhash header instead of vendored" OFF)
option(PVS_WINDOWS_SYNTAX_CHECK "Syntax-check the Win32 TU on non-Windows hosts" ON)
set(PVS_XXHASH_INCLUDE_DIR "" CACHE PATH "Optional directory containing xxhash.h")

add_library(kv_prefix_store STATIC
    src/os/posix.cpp
    src/os/win32.cpp
    src/hash_xxh3.cpp
    src/ledger.cpp
)
add_library(kv_prefix_store::kv_prefix_store ALIAS kv_prefix_store)

target_compile_features(kv_prefix_store PUBLIC cxx_std_20)
set_target_properties(kv_prefix_store PROPERTIES
    CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(kv_prefix_store
    PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

if(MSVC)
    target_compile_options(kv_prefix_store PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    target_compile_definitions(kv_prefix_store PRIVATE
        _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    target_compile_options(kv_prefix_store PRIVATE -Wall -Wextra -Wpedantic -Wconversion)
endif()

find_package(Threads REQUIRED)
target_link_libraries(kv_prefix_store PUBLIC Threads::Threads)

# SQLite: system package (Linux / vcpkg / conan) or bundled amalgamation.
if(PVS_EMBED_SQLITE)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite/sqlite3.c")
        message(FATAL_ERROR "PVS_EMBED_SQLITE=ON requires third_party/sqlite/sqlite3.c")
    endif()
    # OBJECT library folded into libkv_prefix_store.a: avoids a raw transitive
    # static-archive file dependency in consumer Makefiles (parallel build race).
    add_library(pvs_sqlite3 OBJECT third_party/sqlite/sqlite3.c)
    target_include_directories(pvs_sqlite3 PUBLIC third_party/sqlite)
    target_include_directories(kv_prefix_store BEFORE PRIVATE third_party/sqlite)
    target_compile_definitions(pvs_sqlite3 PRIVATE SQLITE_THREADSAFE=1)
    target_link_libraries(kv_prefix_store PUBLIC $<TARGET_OBJECTS:pvs_sqlite3>)
    if(WIN32)
        target_link_libraries(kv_prefix_store PUBLIC ws2_32)
    endif()
else()
    find_package(SQLite3 REQUIRED)
    if(SQLite3_VERSION VERSION_LESS 3.24)
        message(FATAL_ERROR "SQLite >= 3.24 required (UPSERT support)")
    endif()
    target_link_libraries(kv_prefix_store PUBLIC SQLite::SQLite3)
endif()

# XXH3: the single private TU src/hash_xxh3.cpp defines XXH_INLINE_ALL and
# includes <xxhash.h>. Vendored 0.8.3 by default for byte-identical hashing on
# Linux and Windows; system header can be selected with PVS_USE_SYSTEM_XXHASH=ON.
if(PVS_USE_SYSTEM_XXHASH)
    find_package(xxhash QUIET)
    if(xxhash_FOUND)
        target_link_libraries(kv_prefix_store PRIVATE xxHash::xxhash)
    else()
        find_path(PVS_XXHASH_HEADER xxhash.h)
        if(NOT PVS_XXHASH_HEADER)
            message(FATAL_ERROR "system xxhash.h not found")
        endif()
        target_include_directories(kv_prefix_store PRIVATE "${PVS_XXHASH_HEADER}")
    endif()
elseif(PVS_XXHASH_INCLUDE_DIR)
    target_include_directories(kv_prefix_store PRIVATE "${PVS_XXHASH_INCLUDE_DIR}")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/xxhash/xxhash.h")
    target_include_directories(kv_prefix_store PRIVATE third_party/xxhash)
else()
    find_path(PVS_XXHASH_HEADER xxhash.h)
    if(NOT PVS_XXHASH_HEADER)
        message(FATAL_ERROR "xxhash.h not found; set PVS_XXHASH_INCLUDE_DIR or vendor it")
    endif()
    target_include_directories(kv_prefix_store PRIVATE "${PVS_XXHASH_HEADER}")
endif()

# Cross-compile syntax check of the Win32 TU (against tests/stubs/windows.h).
if(NOT WIN32 AND PVS_WINDOWS_SYNTAX_CHECK)
    add_library(pvs_win32_syntax OBJECT src/os/win32.cpp)
    target_compile_features(pvs_win32_syntax PRIVATE cxx_std_20)
    set_target_properties(pvs_win32_syntax PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
    target_include_directories(pvs_win32_syntax PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/tests/stubs)
    target_compile_definitions(pvs_win32_syntax PRIVATE PVS_WINDOWS_SYNTAX_CHECK)
    if(MSVC)
        target_compile_options(pvs_win32_syntax PRIVATE /utf-8)
    else()
        target_compile_options(pvs_win32_syntax PRIVATE -Wall -Wextra -Wpedantic -Wconversion)
    endif()
endif()

if(PVS_BUILD_TESTS)
    enable_testing()
    set(PVS_TESTS
        test_ledger test_store test_selfheal test_admit
        test_platform test_portability test_codec test_golden)
    foreach(t ${PVS_TESTS})
        add_executable(${t} tests/${t}.cpp)
        target_link_libraries(${t} PRIVATE kv_prefix_store::kv_prefix_store)
        # Tests rely on assert() with side effects; keep assertions active even
        # in Release builds so CTest exercises the full scenario.
        if(MSVC)
            target_compile_options(${t} PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus /UNDEBUG)
            target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
        else()
            target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -UNDEBUG)
        endif()
        add_test(NAME ${t} COMMAND ${t})
    endforeach()
    target_compile_definitions(test_portability PRIVATE PVS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    if(TARGET pvs_win32_syntax)
        add_test(NAME win32_syntax_check
                 COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                         --target pvs_win32_syntax)
    endif()
endif()

if(PVS_BUILD_EXAMPLES)
    add_executable(minimal_store examples/minimal_store.cpp)
    target_link_libraries(minimal_store PRIVATE kv_prefix_store::kv_prefix_store)
    add_executable(hy4_adapter_skeleton examples/hy4_adapter_skeleton.cpp)
    target_link_libraries(hy4_adapter_skeleton PRIVATE kv_prefix_store::kv_prefix_store)
    if(MSVC)
        target_compile_options(minimal_store hy4_adapter_skeleton PRIVATE /utf-8)
    endif()
endif()

install(TARGETS kv_prefix_store EXPORT kv_prefix_storeTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT kv_prefix_storeTargets NAMESPACE kv_prefix_store::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/kv_prefix_store)
