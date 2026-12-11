cmake_minimum_required(VERSION 3.16)
project(sweeks LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Quieter FetchContent builds
set(BUILD_TESTING OFF CACHE INTERNAL "")
set(JSON_BuildTests OFF CACHE INTERNAL "")
set(HTTPLIB_REQUIRE_OPENSSL OFF CACHE INTERNAL "")
set(HTTPLIB_USE_ZLIB OFF CACHE INTERNAL "")

include(FetchContent)

FetchContent_Declare(json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
FetchContent_MakeAvailable(json)

FetchContent_Declare(httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
  GIT_TAG v0.15.3)
FetchContent_MakeAvailable(httplib)

find_package(Threads REQUIRED)

add_executable(sweeks src/main.cpp)
target_link_libraries(sweeks PRIVATE
  nlohmann_json::nlohmann_json
  httplib::httplib
  Threads::Threads)
target_compile_options(sweeks PRIVATE -Wall -Wextra -O2)
