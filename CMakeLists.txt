cmake_minimum_required(VERSION 3.16)

project(cpp_payment_ledger
    VERSION 0.1.0
    DESCRIPTION "Mini Payment & Tamper-Evident Audit Ledger Engine (C++17)"
    LANGUAGES C CXX
)

# ---------------------------------------------------------------------------
# Global C++17 configuration
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS "8.0")
    message(FATAL_ERROR
        "Detected GCC ${CMAKE_CXX_COMPILER_VERSION}, which lacks full C++17 support "
        "(std::scoped_lock, std::from_chars, std::optional, std::variant). "
        "Please install MinGW-w64 GCC >= 9 (e.g., via MSYS2 ucrt64 or winlibs) or MSVC 2019+."
    )
endif()

option(LEDGER_BUILD_TESTS "Build automated test suite (CTest)" ON)
option(LEDGER_WARNINGS_AS_ERRORS "Treat compiler warnings as errors on project targets" ON)
option(LEDGER_STATIC_MINGW_RUNTIME "Link MinGW runtime libraries statically" OFF)

# ---------------------------------------------------------------------------
# Dependencies (zero external packages beyond OS threads & Winsock2 on Win32)
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)

set(LEDGER_SQLITE_C "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3.c")
set(LEDGER_SQLITE_H "${CMAKE_CURRENT_SOURCE_DIR}/third_party/sqlite3.h")

if(NOT EXISTS "${LEDGER_SQLITE_C}" OR NOT EXISTS "${LEDGER_SQLITE_H}")
    message(FATAL_ERROR
        "SQLite amalgamation not found in third_party/.\n"
        "Download the official amalgamation from https://www.sqlite.org/download.html "
        "and place sqlite3.c and sqlite3.h into third_party/."
    )
endif()

add_library(sqlite3_static STATIC "${LEDGER_SQLITE_C}")
target_include_directories(sqlite3_static PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
target_compile_definitions(sqlite3_static PUBLIC
    SQLITE_THREADSAFE=1
    SQLITE_DQS=0
)
if(UNIX)
    target_link_libraries(sqlite3_static PUBLIC ${CMAKE_DL_LIBS})
endif()
if(MSVC)
    target_compile_options(sqlite3_static PRIVATE /W0)
else()
    target_compile_options(sqlite3_static PRIVATE -w)
endif()

# ---------------------------------------------------------------------------
# Project warning & hardening helper (never applied to third_party targets)
# ---------------------------------------------------------------------------
function(ledger_configure_target target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_17)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /permissive- /utf-8)
        if(LEDGER_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow -Wconversion
        )
        # GCC emits known false-positive -Wmaybe-uninitialized warnings inside libstdc++
        # std::variant storage under -O2/-O3; -Wuninitialized remains enabled.
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(${target_name} PRIVATE -Wno-maybe-uninitialized)
        endif()
        if(LEDGER_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()
        if(MINGW AND LEDGER_STATIC_MINGW_RUNTIME)
            target_link_options(${target_name} PRIVATE -static-libgcc -static-libstdc++)
        endif()
    endif()
    if(WIN32)
        target_compile_definitions(${target_name} PRIVATE
            WIN32_LEAN_AND_MEAN
            NOMINMAX
            _WIN32_WINNT=0x0601
        )
    endif()
endfunction()

# ---------------------------------------------------------------------------
# Targets (source files are enabled incrementally across Phases 1-5)
# ---------------------------------------------------------------------------
set(LEDGER_CORE_SOURCES
    # Phase 1: storage/
    src/storage/sqlite_ledger_repository.cpp

    # Phase 2: crypto/
    src/crypto/sha256.cpp
    src/crypto/hash_chain.cpp

    # Phase 3: aml/ & engine/
    src/aml/compliance_rules.cpp
    src/engine/ledger_engine.cpp

    # Phase 4: protocol/
    src/protocol/parser.cpp
    src/protocol/formatter.cpp
    src/protocol/command_dispatcher.cpp

    # Phase 5: net/
    src/net/socket.cpp
    src/net/line_reader.cpp
    src/net/thread_pool.cpp
    src/net/tcp_server.cpp
)

if(LEDGER_CORE_SOURCES)
    add_library(ledger_core STATIC ${LEDGER_CORE_SOURCES})
    target_include_directories(ledger_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(ledger_core PUBLIC sqlite3_static Threads::Threads)
    if(WIN32)
        target_link_libraries(ledger_core PUBLIC ws2_32)
    endif()
    ledger_configure_target(ledger_core)

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
        add_executable(ledger_server src/main.cpp)
        target_link_libraries(ledger_server PRIVATE ledger_core)
        ledger_configure_target(ledger_server)
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/client/client_main.cpp")
        add_executable(ledger_client client/client_main.cpp)
        target_link_libraries(ledger_client PRIVATE ledger_core)
        ledger_configure_target(ledger_client)
    endif()

    if(LEDGER_BUILD_TESTS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ledger.cpp")
        enable_testing()
        add_executable(ledger_tests tests/test_ledger.cpp)
        target_link_libraries(ledger_tests PRIVATE ledger_core)
        ledger_configure_target(ledger_tests)
        add_test(NAME ledger_tests COMMAND ledger_tests)
    endif()
endif()
