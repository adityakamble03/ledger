cmake_minimum_required(VERSION 3.25)
project(ledger VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

option(LEDGER_BUILD_TESTS "Build the unit tests" ON)
option(LEDGER_WERROR "Treat compiler warnings as errors" OFF)
option(LEDGER_PLANTED_BUGS "Compile in the planted bugs used to measure bug finding (all off at run time)" ON)
option(LEDGER_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer (GCC/Clang, Linux/macOS)" OFF)

# Warning flags, applied only to our own targets (never to third-party code).
add_library(ledger_warnings INTERFACE)
if(MSVC)
  target_compile_options(ledger_warnings INTERFACE /W4 /permissive- $<$<BOOL:${LEDGER_WERROR}>:/WX>)
else()
  target_compile_options(ledger_warnings INTERFACE
    -Wall -Wextra -Wpedantic
    -Wconversion -Wsign-conversion   # silent narrowing of amounts is a real bug class in a ledger
    -Wshadow -Wold-style-cast -Wnon-virtual-dtor -Woverloaded-virtual
    -Wimplicit-fallthrough
    $<$<BOOL:${LEDGER_WERROR}>:-Werror>)
endif()

# MinGW: link the GCC runtime statically. Otherwise the binaries load
# whichever libstdc++-6.dll comes first on PATH. Git for Windows ships an
# older one, and from Git Bash a test binary then fails to start (exit 127).
if(MINGW)
  add_link_options(-static)
endif()

if(LEDGER_PLANTED_BUGS)
  add_compile_definitions(LEDGER_PLANTED_BUGS)
endif()

if(LEDGER_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

add_subdirectory(src)

if(LEDGER_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
