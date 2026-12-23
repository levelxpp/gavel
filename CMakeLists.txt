cmake_minimum_required(VERSION 3.16)
project(gavel LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "Gavel uses Linux namespaces and seccomp: build it on Linux (or in the Docker image).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)

find_package(Threads REQUIRED)

add_library(gavel
  src/sandbox.cpp
  src/json.cpp
  src/problem.cpp
  src/judge.cpp
  src/http.cpp
  src/service.cpp
  src/remote_worker.cpp
  src/event_log.cpp
  src/webui.cpp
)
target_include_directories(gavel PUBLIC include)
add_subdirectory(third_party/kestrel)
target_link_libraries(gavel PUBLIC Threads::Threads kestrel)

foreach(tool run judge server bench chaos worker)
  add_executable(gavel_${tool} tools/gavel_${tool}.cpp)
  target_link_libraries(gavel_${tool} PRIVATE gavel)
  set_target_properties(gavel_${tool} PROPERTIES OUTPUT_NAME gavel-${tool})
endforeach()

enable_testing()
add_executable(gavel_tests
  tests/test_main.cpp
  tests/test_json.cpp
  tests/test_checker.cpp
  tests/test_sandbox.cpp
  tests/test_judge.cpp
  tests/test_service.cpp
  tests/test_distributed.cpp
  tests/test_replicated.cpp
)
target_link_libraries(gavel_tests PRIVATE gavel)
target_compile_definitions(gavel_tests PRIVATE GAVEL_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
add_test(NAME gavel_tests COMMAND gavel_tests)
