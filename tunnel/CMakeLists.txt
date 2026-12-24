# a2_broker -- the public rendezvous (signalling + STUN/TURN + optional MQTT).
#
# This is a **separate CMake project**: libdatachannel brings its own build
# system and its libjuice target, and the broker links it together with
# mbedTLS and sqlite3. It is built by the top-level CMakeLists as a nested
# project with the same toolchain, so a Windows cross build works the same
# way as the agent's.
#
cmake_minimum_required(VERSION 3.20)
project(tea_broker LANGUAGES C CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(TEA_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(TEA_3RD ${TEA_ROOT}/3rd)

# The version the broker reports --version with: the same string the agent
# reports. src/version.cpp is the one hand-edited truth in the tree.
set(TEA_TUNNEL_VERSION "unknown")
if(EXISTS ${TEA_ROOT}/src/version.cpp)
  file(READ ${TEA_ROOT}/src/version.cpp _tea_version_source)
  string(REGEX MATCH "kVersionString[ \t]*=[ \t]*\"([^\"]*)\""
         _tea_version_match "${_tea_version_source}")
  if(_tea_version_match)
    set(TEA_TUNNEL_VERSION ${CMAKE_MATCH_1})
  endif()
endif()
message(STATUS "a2_broker version: ${TEA_TUNNEL_VERSION}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             ${TEA_ROOT}/src/version.cpp)

option(TEA_TUNNEL_STATIC_RUNTIME "Link the C++ runtime statically" ON)
option(TEA_TUNNEL_STATIC_LIBC "Link libc statically (a self-contained file)" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_compile_options(-O2)

find_package(Threads REQUIRED)

# --- mbedTLS (the same tree the agent uses) ---------------------------------
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(LINK_WITH_PTHREAD ON CACHE BOOL "" FORCE)
add_subdirectory(${TEA_3RD}/mbedtls ${CMAKE_BINARY_DIR}/mbedtls EXCLUDE_FROM_ALL)

if(NOT TARGET MbedTLS::MbedTLS)
  add_library(MbedTLS::MbedTLS INTERFACE IMPORTED)
  target_link_libraries(MbedTLS::MbedTLS INTERFACE mbedtls mbedx509 mbedcrypto)
endif()

# --- libdatachannel (its libjuice is the broker's STUN/TURN/signalling) -------
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
set(USE_NETTLE OFF CACHE BOOL "" FORCE)
set(NO_MEDIA ON CACHE BOOL "" FORCE)
set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
add_subdirectory(${TEA_3RD}/libdatachannel ${CMAKE_BINARY_DIR}/libdatachannel EXCLUDE_FROM_ALL)

# --- SQLite (the TURN/MQTT account book) -------------------------------------
add_library(tea_sqlite3 STATIC ${TEA_3RD}/sqlite3/sqlite3.c)
target_include_directories(tea_sqlite3 PUBLIC ${TEA_3RD}/sqlite3)
target_compile_definitions(tea_sqlite3 PRIVATE
  SQLITE_OMIT_LOAD_EXTENSION=1
  SQLITE_OMIT_DEPRECATED=1
  SQLITE_DQS=0
  SQLITE_THREADSAFE=1
  SQLITE_DEFAULT_MEMSTATUS=0
  SQLITE_OMIT_SHARED_CACHE=1
  SQLITE_OMIT_TRACE=1
  SQLITE_OMIT_PROGRESS_CALLBACK=1
  SQLITE_OMIT_TCL_VARIABLE=1
  SQLITE_OMIT_INCRBLOB=1)
target_link_libraries(tea_sqlite3 PUBLIC Threads::Threads)
if(NOT WIN32 AND NOT APPLE AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(tea_sqlite3 PRIVATE -fno-pie)
endif()

# --- the broker --------------------------------------------------------------
add_executable(a2_broker ${TEA_ROOT}/src/tunnel_broker.cpp
  ${TEA_ROOT}/src/mqtt_server.cpp)
target_compile_definitions(a2_broker PRIVATE TEA_TUNNEL_VERSION="${TEA_TUNNEL_VERSION}")
if(WIN32)
  # Windows 7 is the floor (see the top-level CMakeLists.txt).
  target_compile_definitions(a2_broker PRIVATE
    _WIN32_WINNT=0x0601 WINVER=0x0601 NTDDI_VERSION=0x06010000
    WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
target_include_directories(a2_broker PRIVATE
  ${TEA_3RD}/nlohmann_json ${TEA_3RD}/libdatachannel/deps/libjuice/include)
target_link_libraries(a2_broker PRIVATE
  juice Threads::Threads mbedtls mbedx509 mbedcrypto tea_sqlite3)

set_target_properties(a2_broker PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(MINGW)
  target_link_options(a2_broker PRIVATE -static-libgcc -static-libstdc++ -static)
  target_link_libraries(a2_broker PRIVATE ws2_32 advapi32 bcrypt)
endif()
if(NOT WIN32 AND NOT APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  if(TEA_TUNNEL_STATIC_RUNTIME)
    target_link_options(a2_broker PRIVATE -static-libstdc++ -static-libgcc)
  endif()
  if(TEA_TUNNEL_STATIC_LIBC)
    target_link_options(a2_broker PRIVATE -static -no-pie)
    target_compile_options(a2_broker PRIVATE -fno-pie)
    target_compile_definitions(a2_broker PRIVATE TEA_STATIC_LIBC=1)
  endif()
endif()
