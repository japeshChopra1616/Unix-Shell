cmake_minimum_required(VERSION 3.16)
project(jsh VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# -DJSH_SANITIZE=ON builds everything with AddressSanitizer (which includes
# LeakSanitizer) and UndefinedBehaviorSanitizer. The test suite is meant to be
# run against this build: any leak or memory error fails the test that hit it.
option(JSH_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
if(JSH_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow)

# The shell itself: a small library plus a thin main().
add_library(jshcore STATIC
  src/lexer.cpp
  src/parser.cpp
  src/jobs.cpp
  src/shell.cpp
  src/builtins.cpp
)
target_include_directories(jshcore PUBLIC src)

add_executable(jsh src/main.cpp)
target_link_libraries(jsh PRIVATE jshcore)

# Integration tests drive the real jsh binary through pipes and a pseudo-terminal.
enable_testing()
add_executable(integration_tests tests/integration_tests.cpp)
target_link_libraries(integration_tests PRIVATE util)   # forkpty()
add_test(NAME integration COMMAND integration_tests $<TARGET_FILE:jsh>)
