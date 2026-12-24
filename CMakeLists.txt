cmake_minimum_required(VERSION 3.20)

# ---------------------------------------------------------------------------
# Version: one source of truth
# ---------------------------------------------------------------------------
# `src/version.cpp` is what the binary actually reports (--version, the
# User-Agent header, /api/health), so this file parses it instead of carrying
# a second copy. The git commit is build metadata and is generated into the
# build directory (see below), so a build never modifies a tracked file.
# It used to say 0.1.0 while the binary said 0.4.1, which made the configure-time
# line `tea_agent 0.1.0: compiler=...` a lie and left the bump to be done twice
# (and forgotten once). Splitting on the first two dots keeps the build working
# if the string ever gains a pre-release suffix (0.8.2-rc1 -> version 0.8.2).
#
# The string lives in a .cpp and not in a header on purpose: it is used in
# exactly one place, and a constant in version.h would be pulled into the six
# translation units that include it - bumping the version would rebuild all
# six instead of one.
set(TEA_VERSION_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/src/version.cpp)
if(NOT EXISTS ${TEA_VERSION_SOURCE})
  message(FATAL_ERROR "missing ${TEA_VERSION_SOURCE}; it defines the version string")
endif()
file(READ ${TEA_VERSION_SOURCE} _tea_version_source)
# Take the whole quoted literal first (it may end in -rc1), then its leading
# major.minor.patch: project(VERSION) only accepts digits and dots.
string(REGEX MATCH "kVersionString[ \t]*=[ \t]*\"([^\"]*)\""
       _tea_version_literal "${_tea_version_source}")
set(_tea_version_raw "${CMAKE_MATCH_1}")
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" _tea_version_numeric "${_tea_version_raw}")
set(TEA_AGENT_VERSION "${_tea_version_numeric}")
if(NOT TEA_AGENT_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR
    "cannot read the version out of ${TEA_VERSION_SOURCE}; expected\n"
    "  const char* const kVersionString = \"1.13.10\"")
endif()
# The version is read here, at configure time: changing it has to re-run the
# configure step, so make the file a configure dependency.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TEA_VERSION_SOURCE})
project(tea_agent VERSION ${TEA_AGENT_VERSION} LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Toolchain sanity: pointing CMAKE_CXX_COMPILER at a mingw triplet is not a
# cross build, and a "-win32" thread model has no std::mutex before GCC 13
# ---------------------------------------------------------------------------
# Both mistakes produce the same confusing symptom - a C++ error deep inside a
# perfectly correct header ("'mutex' in namespace 'std' does not name a type" in
# src/config.h, which *does* #include <mutex>) - so they are diagnosed here,
# where the fix is a single command line.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  execute_process(COMMAND ${CMAKE_CXX_COMPILER} -dumpmachine
                  OUTPUT_VARIABLE _tea_cxx_target
                  OUTPUT_STRIP_TRAILING_WHITESPACE
                  ERROR_QUIET)
  # `AND NOT WIN32`: on Windows the compiler targeting mingw *is* the native
  # build (scripts\build-mingw.bat / `cmake --preset mingw`), so only a
  # non-Windows host pointing at a mingw triplet without a toolchain file is the
  # mistake this guard is about.
  if(_tea_cxx_target MATCHES "mingw" AND NOT CMAKE_CROSSCOMPILING AND NOT WIN32)
    message(FATAL_ERROR
      "the C++ compiler (${CMAKE_CXX_COMPILER}) targets ${_tea_cxx_target}, but this "
      "build directory is configured for the host (CMAKE_SYSTEM_NAME=${CMAKE_SYSTEM_NAME}).\n"
      "Swapping the compiler alone does not make CMake cross-compile: WIN32 stays false, "
      "the build-time tools stay target binaries, and the result is a host build with a "
      "foreign compiler. Configure a separate directory with the toolchain file instead:\n"
      "  cmake --preset win64-mingw-cross        # -> build-win64\n"
      "  cmake --build --preset win64-mingw-cross")
  endif()

  if(_tea_cxx_target MATCHES "mingw")
    # MinGW-w64 is shipped in two flavours. With -win32 threading, libstdc++
    # leaves bits/std_mutex.h (and <thread>) empty until GCC 13, so std::mutex,
    # std::thread, std::condition_variable are simply undeclared - the headers
    # include fine and the error shows up at the first use.
    execute_process(COMMAND ${CMAKE_CXX_COMPILER} -v
                    OUTPUT_QUIET ERROR_VARIABLE _tea_cxx_v)
    if(_tea_cxx_v MATCHES "Thread model: win32")
      execute_process(COMMAND ${CMAKE_CXX_COMPILER} -dumpversion
                      OUTPUT_VARIABLE _tea_gcc_version
                      OUTPUT_STRIP_TRAILING_WHITESPACE)
      if(_tea_gcc_version VERSION_LESS 13)
        message(FATAL_ERROR
          "${CMAKE_CXX_COMPILER} is GCC ${_tea_gcc_version} with the \"-win32\" thread model. "
          "That libstdc++ has no std::mutex/std::thread/std::condition_variable (GCC 13 added "
          "them for win32 threads), so any C++ program with threads fails to compile with "
          "\"'mutex' in namespace 'std' does not name a type\" - including this one, which is "
          "multi-threaded end to end.\n"
          "Use the POSIX-thread variant instead:\n"
          "  apt install mingw-w64\n"
          "  cmake --preset win64-mingw-cross        # picks x86_64-w64-mingw32-g++-posix\n"
          "or point CMAKE_CXX_COMPILER/CMAKE_C_COMPILER at x86_64-w64-mingw32-{gcc,g++}-posix.")
      endif()
    endif()
  endif()
endif()

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
# The code is written so that it compiles in C++14 mode as well (GCC 6.5 is the
# reference "old" toolchain). Configure with -DTEA_AGENT_CXX_STANDARD=14 to
# verify that claim.
set(TEA_AGENT_CXX_STANDARD "17" CACHE STRING "C++ standard to build with (14 or 17)")
set_property(CACHE TEA_AGENT_CXX_STANDARD PROPERTY STRINGS 14 17)
option(TEA_AGENT_USE_MBEDTLS "Use the bundled mbedTLS for https:// on non-Windows" ON)
option(TEA_AGENT_ANDROID_LIB
       "Build liba2.so (the JNI library the Android app loads) instead of the CLI" OFF)
option(TEA_AGENT_EMBED_TUNNEL
       "Compile the a2_tunnel sidecar features into tea_agent (tea_a2 tunnel ...)" ON)
if(TEA_AGENT_ANDROID_LIB)
  # Android ships the agent inside the APK; the tunnel sidecar is not part of it.
  set(TEA_AGENT_EMBED_TUNNEL OFF CACHE BOOL "" FORCE)
endif()

# ---------------------------------------------------------------------------
# Global settings
# ---------------------------------------------------------------------------
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# C++17 is requested, but the code deliberately avoids C++17-only *language* and
# library features so that GCC 6.5 still works. Notably it does not use
# std::filesystem at all (see src/platform_fs.cpp for why).
set(CMAKE_CXX_STANDARD ${TEA_AGENT_CXX_STANDARD})
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# MinGW-w64 (gcc) is the only compiler this project is built with on Windows -
# MSVC is **not supported** (no build directory in the tree, no CI, no
# workarounds; the Windows 7 API guard below relies on the mingw-w64 headers).
# Its dependency tracking works on its own, so none of the MSVC workarounds are
# needed here.
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

if(WIN32)
  # **Windows 7** (0x0601) is the floor: customers still have machines that
  # old, and a static import of a Windows 8+ API (CreateFile2, say) makes the
  # loader refuse to start the program at all.
  #
  # Setting the ceiling here is not a promise, it is a *guard*: the Windows
  # headers hide everything above it, so an accidental use of a newer API
  # becomes a compile error instead of a binary that dies on the customer's
  # machine.  The vendored cpp-httplib is patched for the same reason (see
  # 3rd/cpp-httplib/httplib.h).
  add_compile_definitions(_WIN32_WINNT=0x0601 WINVER=0x0601 NTDDI_VERSION=0x06010000)
  # WIN32_LEAN_AND_MEAN / NOMINMAX are set on the agent targets below, not
  # globally: usrsctp (inside libdatachannel) uses the min/max macros.
endif()

# ---------------------------------------------------------------------------
# 3rd party dependencies -- everything lives under 3rd/
# ---------------------------------------------------------------------------
set(TEA_3RD ${CMAKE_CURRENT_SOURCE_DIR}/3rd)

# nlohmann/json + cpp-httplib are header only.
add_library(tea_3rd_headers INTERFACE)
target_include_directories(tea_3rd_headers INTERFACE
  ${TEA_3RD}/nlohmann_json
  ${TEA_3RD}/cpp-httplib
)
target_compile_definitions(tea_3rd_headers INTERFACE
  CPPHTTPLIB_THREAD_POOL_COUNT=32
  CPPHTTPLIB_NO_EXCEPTIONS=0
)

# miniz: deflate + the ZIP writer behind GET /api/workspaces/{id}/archive.
# Vendored as the upstream amalgamation (miniz.c + miniz.h, unmodified) and built
# as its own static library: it is C, it is not ours, and its warnings are not
# interesting, so they are turned off for this target only.
add_library(tea_miniz STATIC ${TEA_3RD}/miniz/miniz.c)
target_include_directories(tea_miniz PUBLIC ${TEA_3RD}/miniz)
set_target_properties(tea_miniz PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(tea_miniz PRIVATE -w)

# yaml-cpp is a real library; build it from source inside 3rd/.
set(YAML_CPP_BUILD_TESTS   OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_TOOLS   OFF CACHE BOOL "" FORCE)
set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
set(YAML_CPP_INSTALL       OFF CACHE BOOL "" FORCE)
set(YAML_CPP_FORMAT_SOURCE OFF CACHE BOOL "" FORCE)
# yaml-cpp still declares `cmake_minimum_required(VERSION 3.4)`, which CMake 4.x
# rejects. This escape hatch keeps it working on both CMake 3 and CMake 4.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(_tea_saved_cxx_standard ${CMAKE_CXX_STANDARD})
set(_tea_saved_cxx_required ${CMAKE_CXX_STANDARD_REQUIRED})
add_subdirectory(${TEA_3RD}/yaml-cpp ${CMAKE_BINARY_DIR}/yaml-cpp EXCLUDE_FROM_ALL)
set(CMAKE_CXX_STANDARD ${_tea_saved_cxx_standard})
set(CMAKE_CXX_STANDARD_REQUIRED ${_tea_saved_cxx_required})

# yaml-cpp 0.8.0 predates the libstdc++ transitive-include cleanup of GCC 13 and
# expects <cstdint> to be pulled in by <string>. Force the include instead of
# patching the vendored sources, so 3rd/ stays byte-identical to upstream.
if(TARGET yaml-cpp)
  target_compile_options(yaml-cpp PRIVATE -include cstdint)
endif()

# mbedTLS provides the https:// backend for platforms without WinHTTP.
# It is optional so that a Windows-only build never needs it.
set(TEA_HAVE_MBEDTLS OFF)
if(TEA_AGENT_USE_MBEDTLS AND EXISTS ${TEA_3RD}/mbedtls/CMakeLists.txt)
  set(ENABLE_TESTING              OFF CACHE BOOL "" FORCE)
  set(ENABLE_PROGRAMS             OFF CACHE BOOL "" FORCE)
  set(USE_SHARED_MBEDTLS_LIBRARY  OFF CACHE BOOL "" FORCE)
  set(USE_STATIC_MBEDTLS_LIBRARY  ON  CACHE BOOL "" FORCE)
  set(MBEDTLS_FATAL_WARNINGS      OFF CACHE BOOL "" FORCE)
  # mbedTLS links pthread on POSIX; on Windows it uses the native threading API.
  # Force the flag in both directions so a stale cache cannot leak through.
  if(WIN32)
    set(LINK_WITH_PTHREAD OFF CACHE BOOL "" FORCE)
  elseif(ANDROID)
    # Android's libc carries the pthreads: there is no libpthread to link,
    # and asking for it fails the link with "unable to find library -lpthread".
    set(LINK_WITH_PTHREAD OFF CACHE BOOL "" FORCE)
  else()
    set(LINK_WITH_PTHREAD ON CACHE BOOL "" FORCE)
  endif()
  # mbedTLS 3.x is C99; recent GCC defaults to C23, which is stricter about
  # implicit declarations and K&R style definitions.
  set(CMAKE_C_STANDARD 99)
  set(CMAKE_C_EXTENSIONS ON)
  set(_tea_saved_cxx_standard ${CMAKE_CXX_STANDARD})
  set(_tea_saved_cxx_required ${CMAKE_CXX_STANDARD_REQUIRED})
  add_subdirectory(${TEA_3RD}/mbedtls ${CMAKE_BINARY_DIR}/mbedtls EXCLUDE_FROM_ALL)
  set(CMAKE_CXX_STANDARD ${_tea_saved_cxx_standard})
  set(CMAKE_CXX_STANDARD_REQUIRED ${_tea_saved_cxx_required})
  set(TEA_HAVE_MBEDTLS ON)
  message(STATUS "tea_agent: mbedTLS found in 3rd/ -> https:// support on all platforms")
else()
  message(STATUS "tea_agent: mbedTLS not used (https:// handled by WinHTTP on Windows)")
endif()

add_library(tea_3rd INTERFACE)
target_link_libraries(tea_3rd INTERFACE tea_3rd_headers yaml-cpp::yaml-cpp tea_miniz)
target_compile_definitions(tea_3rd INTERFACE YAML_CPP_STATIC_DEFINE)
if(TEA_HAVE_MBEDTLS)
  target_link_libraries(tea_3rd INTERFACE mbedtls mbedx509 mbedcrypto)
  target_compile_definitions(tea_3rd INTERFACE TEA_HAVE_MBEDTLS=1)
endif()

# ---------------------------------------------------------------------------
# The tunnel sidecar's dependencies (compiled into tea_agent when
# TEA_AGENT_EMBED_TUNNEL is on).
# ---------------------------------------------------------------------------
# libdatachannel (the WebRTC data channel), x264 (H.264) and sqlite3 (the
# TURN/account book) used to live only in the nested tunnel/ project. They
# are added here too, in the same project, so tea_agent can carry the full
# a2_tunnel functionality (tea_a2 tunnel ...). The nested project remains for
# the standalone a2_broker/a2_tunnel compatibility binaries.
if(TEA_AGENT_EMBED_TUNNEL)
  if(NOT TEA_HAVE_MBEDTLS)
    message(FATAL_ERROR
      "TEA_AGENT_EMBED_TUNNEL=ON needs the bundled mbedTLS "
      "(configure with TEA_AGENT_USE_MBEDTLS=ON)")
  endif()
  if(NOT TARGET MbedTLS::MbedTLS)
    add_library(MbedTLS::MbedTLS INTERFACE IMPORTED)
    target_link_libraries(MbedTLS::MbedTLS INTERFACE mbedtls mbedx509 mbedcrypto)
  endif()
  find_package(Threads REQUIRED)

  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(USE_MBEDTLS ON CACHE BOOL "" FORCE)
  set(USE_NETTLE OFF CACHE BOOL "" FORCE)
  set(NO_MEDIA ON CACHE BOOL "" FORCE)
  set(NO_WEBSOCKET ON CACHE BOOL "" FORCE)
  set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
  set(NO_TESTS ON CACHE BOOL "" FORCE)
  set(WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
  add_subdirectory(${TEA_3RD}/libdatachannel ${CMAKE_BINARY_DIR}/libdatachannel EXCLUDE_FROM_ALL)
  add_subdirectory(${TEA_3RD}/x264 ${CMAKE_BINARY_DIR}/x264 EXCLUDE_FROM_ALL)

  # SQLite (the TURN account book), with the same cut-down build as the
  # sidecar project: a single static file, no extension loading.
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
endif()

# ---------------------------------------------------------------------------
# Build-time embedder: turn web/* into a C++ translation unit so that the
# produced binary is fully self-contained.
# ---------------------------------------------------------------------------
# The embedder is a *build-time* helper: it must run on the build host, not on
# the target. When cross-compiling (ARM embedded boards and the like), building
# it with the target toolchain would produce a binary the host cannot execute,
# so it is built as a nested project with the host toolchain instead
# (tools/host_embed builds tea_embed_assets).
#
# TEA_AGENT_USE_HOST_ASSET_TOOL defaults to CMAKE_CROSSCOMPILING; set it to ON
# for a native build as well if you want to exercise that path.
if(NOT DEFINED TEA_AGENT_USE_HOST_ASSET_TOOL)
  set(TEA_AGENT_USE_HOST_ASSET_TOOL ${CMAKE_CROSSCOMPILING})
endif()

set(TEA_WEB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/web)
set(TEA_GEN_DIR ${CMAKE_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${TEA_GEN_DIR})

# The assets that go into the binary. Every one is named explicitly:
# <virtual name>=<path relative to the repository root>. The web UI is in
# web/, the API documentation is in docs/ - and the documentation has to be in
# the binary too, because a device with no network and no repository still has
# to be able to read what the API looks like (GET /api/doc).
set(TEA_ASSET_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
set(TEA_ASSET_SPECS
    index.html=web/index.html
    tokens.css=web/tokens.css
    app.css=web/app.css
    term.js=web/term.js
    app.js=web/app.js
    icon.svg=web/icon.svg
    icon-32.png=web/icon-32.png
    icon-180.png=web/icon-180.png
    favicon.ico=web/favicon.ico
    # KaTeX (LaTeX 公式渲染): the library, its stylesheet, and the woff2
    # fonts it names.  The virtual names are flat (katex.min.css, the font
    # basenames) because the asset route matches a single path segment;
    # the CSS was rewritten to url(./<font>.woff2) to match.
    katex.min.js=web/katex/katex.min.js
    katex.min.css=web/katex/katex.min.css
    KaTeX_AMS-Regular.woff2=web/katex/fonts/KaTeX_AMS-Regular.woff2
    KaTeX_Caligraphic-Bold.woff2=web/katex/fonts/KaTeX_Caligraphic-Bold.woff2
    KaTeX_Caligraphic-Regular.woff2=web/katex/fonts/KaTeX_Caligraphic-Regular.woff2
    KaTeX_Fraktur-Bold.woff2=web/katex/fonts/KaTeX_Fraktur-Bold.woff2
    KaTeX_Fraktur-Regular.woff2=web/katex/fonts/KaTeX_Fraktur-Regular.woff2
    KaTeX_Main-Bold.woff2=web/katex/fonts/KaTeX_Main-Bold.woff2
    KaTeX_Main-BoldItalic.woff2=web/katex/fonts/KaTeX_Main-BoldItalic.woff2
    KaTeX_Main-Italic.woff2=web/katex/fonts/KaTeX_Main-Italic.woff2
    KaTeX_Main-Regular.woff2=web/katex/fonts/KaTeX_Main-Regular.woff2
    KaTeX_Math-BoldItalic.woff2=web/katex/fonts/KaTeX_Math-BoldItalic.woff2
    KaTeX_Math-Italic.woff2=web/katex/fonts/KaTeX_Math-Italic.woff2
    KaTeX_SansSerif-Bold.woff2=web/katex/fonts/KaTeX_SansSerif-Bold.woff2
    KaTeX_SansSerif-Italic.woff2=web/katex/fonts/KaTeX_SansSerif-Italic.woff2
    KaTeX_SansSerif-Regular.woff2=web/katex/fonts/KaTeX_SansSerif-Regular.woff2
    KaTeX_Script-Regular.woff2=web/katex/fonts/KaTeX_Script-Regular.woff2
    KaTeX_Size1-Regular.woff2=web/katex/fonts/KaTeX_Size1-Regular.woff2
    KaTeX_Size2-Regular.woff2=web/katex/fonts/KaTeX_Size2-Regular.woff2
    KaTeX_Size3-Regular.woff2=web/katex/fonts/KaTeX_Size3-Regular.woff2
    KaTeX_Size4-Regular.woff2=web/katex/fonts/KaTeX_Size4-Regular.woff2
    KaTeX_Typewriter-Regular.woff2=web/katex/fonts/KaTeX_Typewriter-Regular.woff2
    api.md=docs/api.md)
if(TEA_AGENT_EMBED_TUNNEL)
  # The tunnel terminal/desktop pages travel in the agent's asset table too:
  # the tunnel code included in tea_a2 serves them from the same lookup.
  list(APPEND TEA_ASSET_SPECS
      tunnel_terminal.html=web/tunnel_terminal.html
      tunnel_terminal.js=web/tunnel_terminal.js
      tunnel_desktop.html=web/tunnel_desktop.html
      tunnel_desktop.js=web/tunnel_desktop.js)
endif()
set(TEA_ASSET_FILES "")
foreach(_spec ${TEA_ASSET_SPECS})
  string(REPLACE "=" ";" _pair ${_spec})
  list(GET _pair 1 _rel)
  list(APPEND TEA_ASSET_FILES ${TEA_ASSET_ROOT}/${_rel})
endforeach()

if(TEA_AGENT_USE_HOST_ASSET_TOOL)
  message(STATUS "tea_agent: building the embedders with the host toolchain")
  set(TEA_HOST_TOOLS_DIR ${CMAKE_BINARY_DIR}/host-tools)
  # Suffix of an executable on the *host*, not on the target: the nested project
  # is compiled with the host toolchain, so cross-compiling to Windows from
  # Linux must expect no ".exe" (CMAKE_EXECUTABLE_SUFFIX is the target's).
  if(CMAKE_HOST_WIN32)
    set(TEA_HOST_EXE_SUFFIX .exe)
  else()
    set(TEA_HOST_EXE_SUFFIX "")
  endif()
  set(TEA_EMBED_EXE
      ${TEA_HOST_TOOLS_DIR}/bin/tea_embed_assets${TEA_HOST_EXE_SUFFIX})
  add_custom_command(
    OUTPUT ${TEA_EMBED_EXE}
    COMMAND ${CMAKE_COMMAND}
            -S ${CMAKE_CURRENT_SOURCE_DIR}/tools/host_embed
            -B ${TEA_HOST_TOOLS_DIR}
            -DCMAKE_BUILD_TYPE=Release
    COMMAND ${CMAKE_COMMAND} --build ${TEA_HOST_TOOLS_DIR} --config Release
    DEPENDS tools/host_embed/CMakeLists.txt
            tools/embed_assets.cpp
    COMMENT "Building host embed tools"
    VERBATIM
  )
  add_custom_target(tea_embed_assets_host
                    DEPENDS ${TEA_EMBED_EXE})
  set(TEA_EMBED_DEP tea_embed_assets_host)
else()
  add_executable(tea_embed_assets tools/embed_assets.cpp)
  set_target_properties(tea_embed_assets PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
  set(TEA_EMBED_EXE $<TARGET_FILE:tea_embed_assets>)
  set(TEA_EMBED_DEP tea_embed_assets)
endif()

set(TEA_WEB_ASSETS_CPP ${TEA_GEN_DIR}/web_assets.cpp)
add_custom_command(
  OUTPUT ${TEA_WEB_ASSETS_CPP} ${TEA_GEN_DIR}/web_assets.h
  COMMAND ${TEA_EMBED_EXE} ${TEA_GEN_DIR} ${TEA_ASSET_ROOT} ${TEA_ASSET_SPECS}
  DEPENDS ${TEA_EMBED_DEP} ${TEA_ASSET_FILES}
  COMMENT "Embedding web assets into web_assets.cpp"
  VERBATIM
)

# ---------------------------------------------------------------------------
# The sidecar's own web assets: the terminal page
# ---------------------------------------------------------------------------
# The tunnel can carry a terminal (src/tunnel_term.cpp). Its page is served by
# the *sidecar*, not by the agent, so it cannot live in the agent's asset
# table: that table also carries the whole chat UI, and the sidecar has no use
# for megabytes of it. A second table, in a directory of its own, keeps the
# sidecar small - and the two binaries never see the same web_assets.h.
set(TEA_TUNNEL_GEN_DIR ${CMAKE_BINARY_DIR}/generated-tunnel)
file(MAKE_DIRECTORY ${TEA_TUNNEL_GEN_DIR})
set(TEA_TUNNEL_ASSET_SPECS
    tunnel_terminal.html=web/tunnel_terminal.html
    term.js=web/term.js
    tunnel_terminal.js=web/tunnel_terminal.js
    tunnel_desktop.html=web/tunnel_desktop.html
    tunnel_desktop.js=web/tunnel_desktop.js)
set(TEA_TUNNEL_ASSET_FILES "")
foreach(_spec ${TEA_TUNNEL_ASSET_SPECS})
  string(REPLACE "=" ";" _pair ${_spec})
  list(GET _pair 1 _rel)
  list(APPEND TEA_TUNNEL_ASSET_FILES ${TEA_ASSET_ROOT}/${_rel})
endforeach()
set(TEA_TUNNEL_ASSETS_CPP ${TEA_TUNNEL_GEN_DIR}/web_assets.cpp)
set(TEA_TUNNEL_ASSETS_H ${TEA_TUNNEL_GEN_DIR}/web_assets.h)
add_custom_command(
  OUTPUT ${TEA_TUNNEL_ASSETS_CPP} ${TEA_TUNNEL_ASSETS_H}
  COMMAND ${TEA_EMBED_EXE} ${TEA_TUNNEL_GEN_DIR} ${TEA_ASSET_ROOT} ${TEA_TUNNEL_ASSET_SPECS}
  DEPENDS ${TEA_EMBED_DEP} ${TEA_TUNNEL_ASSET_FILES}
  COMMENT "Embedding the tunnel terminal page into the sidecar"
  VERBATIM
)

# ---------------------------------------------------------------------------
# tea_agent
# ---------------------------------------------------------------------------
# The build information (which commit this came from): build metadata, written
# next to the binary as tea_agent.buildinfo. It used to be written back into
# src/version.cpp, which left the working tree dirty after every build and made
# two build trees fight over one file. Now the binary itself carries no
# build-specific data at all, so it stays byte-for-byte reproducible.
set(TEA_BUILD_INFO ${TEA_GEN_DIR}/tea_agent.buildinfo)
file(MAKE_DIRECTORY ${TEA_GEN_DIR})
find_package(Git QUIET)
if(GIT_FOUND)
  execute_process(
    COMMAND ${CMAKE_COMMAND}
            -DREPO_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -DOUTPUT=${TEA_BUILD_INFO}
            -DTEA_AGENT_VERSION=${TEA_AGENT_VERSION}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/version_git_hash.cmake
    RESULT_VARIABLE _tea_git_sync_rc
    OUTPUT_VARIABLE _tea_git_sync_out
    ERROR_VARIABLE _tea_git_sync_err)
  if(NOT _tea_git_sync_out STREQUAL "")
    string(STRIP "${_tea_git_sync_out}" _tea_git_sync_out)
    # The script prints with message(STATUS ...), which already prefixes "-- ".
    string(REGEX REPLACE "^--[ 	]+" "" _tea_git_sync_out "${_tea_git_sync_out}")
    message(STATUS "${_tea_git_sync_out}")
  endif()
  if(NOT _tea_git_sync_rc EQUAL 0)
    message(WARNING "could not generate the git hash: ${_tea_git_sync_err}")
  endif()

  # Watch the refs: HEAD plus the branch it points at (or packed-refs, when the
  # branch is packed). A commit touches one of them, which re-runs CMake - and
  # therefore regenerates the hash - before the next build compiles anything.
  execute_process(
    COMMAND ${GIT_EXECUTABLE} rev-parse --absolute-git-dir
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE _tea_git_dir
    ERROR_QUIET
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(_tea_git_dir)
    set(_tea_git_watch "${_tea_git_dir}/HEAD")
    execute_process(
      COMMAND ${GIT_EXECUTABLE} symbolic-ref HEAD
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
      OUTPUT_VARIABLE _tea_git_ref
      ERROR_QUIET
      OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(_tea_git_ref AND EXISTS "${_tea_git_dir}/${_tea_git_ref}")
      list(APPEND _tea_git_watch "${_tea_git_dir}/${_tea_git_ref}")
    elseif(EXISTS "${_tea_git_dir}/packed-refs")
      list(APPEND _tea_git_watch "${_tea_git_dir}/packed-refs")
    endif()
    foreach(_f IN LISTS _tea_git_watch)
      if(EXISTS "${_f}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_f}")
      endif()
    endforeach()
  endif()
else()
  # No git (a release tarball): still produce the file, with "unknown".
  execute_process(
    COMMAND ${CMAKE_COMMAND}
            -DREPO_DIR=${CMAKE_CURRENT_SOURCE_DIR}
            -DOUTPUT=${TEA_BUILD_INFO}
            -DTEA_AGENT_VERSION=${TEA_AGENT_VERSION}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/version_git_hash.cmake
    RESULT_VARIABLE _tea_git_sync_rc
    OUTPUT_VARIABLE _tea_git_sync_out
    ERROR_VARIABLE _tea_git_sync_err)
endif()

set(TEA_SOURCES
  src/main.cpp
  src/util.cpp
  src/platform_fs.cpp
  src/env.cpp
  src/output_filter.cpp
  src/log.cpp
  src/config.cpp
  src/asr.cpp
  src/usage.cpp
  src/message.cpp
  src/http.cpp
  src/http_socket.cpp
  src/tls.cpp
  src/command.cpp
  src/archive.cpp
  src/gzip.cpp
  src/gzip_stream.cpp
  src/http_gzip.cpp
  src/history_gc.cpp
  src/mcp.cpp
  src/mqtt_client.cpp
  src/mqtt_tunnel.cpp
  src/tools.cpp
  src/tool_diag.cpp
  src/tool_schema.cpp
  src/tools_exec.cpp
  src/tools_files.cpp
  src/tools_search.cpp
  src/tools_memory.cpp
  src/tools_todo.cpp
  src/tools_task.cpp
  src/tools_image.cpp
  src/tools_web.cpp
  src/tools_remote.cpp
  src/subagent.cpp
  src/workspace_core.cpp
  src/workspace_sessions.cpp
  src/workspace_search.cpp
  src/workspace_memory.cpp
  src/workspace_bundle.cpp
  src/role.cpp
  src/role_builtin.cpp
  src/llm.cpp
  src/trajectory.cpp
  src/recovery.cpp
  src/agent.cpp
  src/approval.cpp
  src/agent_prompt.cpp
  src/agent_context.cpp
  src/agent_turn.cpp
  src/agent_turn_loop.cpp
  src/agent_turn_run.cpp
  src/agent_turn_util.cpp
  src/html_export.cpp
  src/model_discovery.cpp
  src/provider_yaml.cpp
  src/server.cpp
  src/server_routes_meta.cpp
  src/server_routes_config.cpp
  src/server_routes_workspace.cpp
  src/server_routes_session.cpp
  src/server_routes_memory.cpp
  src/server_routes_chat.cpp
  src/server_routes_shell.cpp
  src/server_routes_dirs.cpp
  src/errors.cpp
  src/idempotency.cpp
  src/sha256.cpp
  src/shell.cpp
  src/version.cpp
  ${TEA_WEB_ASSETS_CPP}
)

if(WIN32)
  list(APPEND TEA_SOURCES src/http_winhttp.cpp)
  # The interactive shell runs on a ConPTY (a pseudo console) here.
  list(APPEND TEA_SOURCES src/shell_win32.cpp)
  # The same lines also go into the Windows event log ("Application" group of
  # the Event Viewer).  The other platforms have their own logging and
  # nothing to write into.
  list(APPEND TEA_SOURCES src/log_event_win32.cpp)
  # A Windows application carries its icon in a resource, not in the source: the
  # teacup (web/icon.svg -> web/favicon.ico, the same artwork as the tray host and
  # the APK) plus a version block, so Properties -> Details on a binary that came
  # off the netdisk says which version it is. The .rc is generated because the
  # version lives in src/version.cpp.
  enable_language(RC)
  set(TEA_RC_ICON "${CMAKE_CURRENT_SOURCE_DIR}/web/favicon.ico")
  set(TEA_RC_VERSION
      "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
  configure_file(resources/tea_agent.rc.in ${TEA_GEN_DIR}/tea_agent.rc @ONLY)
  list(APPEND TEA_SOURCES ${TEA_GEN_DIR}/tea_agent.rc)
else()
  # ... and on a pty everywhere else.
  list(APPEND TEA_SOURCES src/shell_posix.cpp)
  list(APPEND TEA_SOURCES src/log_event_posix.cpp)
endif()

if(TEA_AGENT_EMBED_TUNNEL)
  # The a2_tunnel sidecar is part of this executable too (tea_a2 tunnel ...).
  # Its platform code is picked here, the same way the standalone project
  # does it.
  list(APPEND TEA_SOURCES
    src/tunnel_sidecar.cpp
    src/tunnel_term.cpp
    src/tunnel_video.cpp
    src/tunnel_desktop.cpp
    src/tunnel_png.cpp
    src/tunnel_screen.cpp
    src/tunnel_desktop_service.cpp
    src/tunnel_control_service.cpp)
  if(WIN32)
    list(APPEND TEA_SOURCES src/tunnel_desktop_win.cpp)
  else()
    list(APPEND TEA_SOURCES src/tunnel_desktop_linux.cpp)
  endif()
endif()

# The Windows build is a **Windows application**, not a console program: on a
# machine that runs the agent as a service, starting it (a shortcut, the
# autostart entry, a double-click) must not leave a black console window behind.
# It still talks to a terminal - tea_agent_main() attaches to the console of
# whoever started it, and a redirected stdout/stderr (a pipe, a log file, the
# test runner) is left alone (src/main.cpp).
if(WIN32)
  add_executable(tea_agent WIN32 ${TEA_SOURCES})
else()
  add_executable(tea_agent ${TEA_SOURCES})
endif()

# NOTE: src/ is deliberately NOT on the include path. It would make the
# compiler resolve system headers such as <process.h> (pulled in by <thread>)
# to our own src/process.h. All intra-project includes are quoted and resolve
# relative to the including file, which is exactly what we want.
# src/ is needed by the generated translation units (web_assets.cpp includes
# web_assets.h); the hand-written sources find their headers next to themselves.
target_include_directories(tea_agent PRIVATE ${TEA_GEN_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(tea_agent PRIVATE tea_3rd)

if(TEA_AGENT_EMBED_TUNNEL)
  target_compile_definitions(tea_agent PRIVATE
    TEA_AGENT_WITH_TUNNEL=1
    TEA_TUNNEL_VERSION="${_tea_version_raw}")
  target_include_directories(tea_agent PRIVATE ${TEA_3RD}/libdatachannel/include)
  target_link_libraries(tea_agent PRIVATE
    datachannel-static MbedTLS::MbedTLS x264 tea_sqlite3)
  if(WIN32)
    # The desktop role: GDI, SendInput, GDI+ and the Media Foundation H.264
    # codecs are in Windows itself. wtsapi32 reads the session lock state.
    target_link_libraries(tea_agent PRIVATE
      gdi32 user32 ole32 uuid gdiplus mfplat mf mfreadwrite mfuuid wtsapi32 bcrypt)
  endif()
endif()

if(WIN32)
  target_compile_definitions(tea_agent PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
  # winhttp: https via schannel; ws2_32: sockets; advapi32: mbedTLS entropy;
  # iphlpapi: GetAdaptersAddresses (the MAC in the MQTT registration name)
  target_link_libraries(tea_agent PRIVATE winhttp ws2_32 advapi32 iphlpapi)
endif()

if(MINGW)
  # Produce a self-contained .exe: without this the binary needs
  # libstdc++-6.dll / libgcc_s_seh-1.dll / libwinpthread-1.dll on PATH.
  target_link_options(tea_agent PRIVATE -static-libgcc -static-libstdc++ -static)
  # Reproducible builds: by default the linker stamps the build time into the PE
  # header, so two builds of the same commit differ. Nothing build-specific is
  # compiled in any more (the commit lives in tea_agent.buildinfo next to the
  # binary), so with this flag two builds produce the very same bytes.
  target_link_options(tea_agent PRIVATE -Wl,--no-insert-timestamp)
  # The entry point of the Windows application is the **wide** one (wWinMain):
  # the command line carries paths with Chinese in them. Without -municode the
  # mingw CRT looks for the ANSI WinMain and the link fails with
  # "undefined reference to `WinMain'".
  target_link_options(tea_agent PRIVATE -municode)
endif()

find_package(Threads REQUIRED)
target_link_libraries(tea_agent PRIVATE Threads::Threads)

# --- the Android library (liba2.so) -------------------------------------------
# The phone build is the same agent, compiled for bionic and loaded by the APK
# through JNI. There is no executable on Android: Android 10+ refuses to exec
# files out of an app's own data directory (W^X), so the agent has to live
# inside the app process.
#
#   cmake -S . -B build-android \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/android-ndk.cmake \
#     -DTEA_ANDROID_NDK=$HOME/work/android-sdk/ndk/27.3.13750724 \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 \
#     -DTEA_AGENT_ANDROID_LIB=ON -DTEA_AGENT_BUILD_TUNNEL=OFF
if(TEA_AGENT_ANDROID_LIB)
  add_library(a2 SHARED ${TEA_SOURCES} src/android_jni.cpp src/phone_tool.cpp)
  # TEA_AGENT_NO_MAIN: the APK calls tea_agent_main() through JNI.
  target_compile_definitions(a2 PRIVATE TEA_AGENT_NO_MAIN TEA_AGENT_ANDROID=1)
  target_include_directories(a2 PRIVATE ${TEA_GEN_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(a2 PRIVATE tea_3rd)
  find_package(Threads REQUIRED)
  target_link_libraries(a2 PRIVATE Threads::Threads)
  if(ANDROID)
    # __android_log_write() for the JNI layer.
    target_link_libraries(a2 PRIVATE log)
  endif()
  set_target_properties(a2 PROPERTIES
    OUTPUT_NAME "a2"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
endif()

# --- self-contained runtime -------------------------------------------------
# Single-file deployment: the C++ runtime is linked statically so the binary does
# not need libstdc++.so.6 / libgcc_s.so.1 on the target device. MinGW already
# gets -static-libgcc -static-libstdc++ -static above (a MinGW build then needs
# only Windows' own DLLs: KERNEL32/ADVAPI32/SHELL32/WINHTTP/WS2_32 plus the UCRT).
#
# On macOS a static libc++ does not exist, so the option only applies to ELF
# targets built with GCC or Clang.
option(TEA_AGENT_STATIC_RUNTIME
       "Link the C++ runtime statically so the binary is self-contained" OFF)
# Fully static (also libc). On by default: the binary is meant to be copied to
# devices that may run an older glibc than the build host, and a dynamically
# linked binary then dies with "version `GLIBC_2.xx' not found" before it can
# print anything useful.
#
# The cost is glibc's NSS: a static binary cannot dlopen libnss_*.so modules,
# and on hosts whose /etc/nsswitch.conf lists systemd-resolved (`resolve`) or
# mDNS, getaddrinfo segfaults. http_socket.cpp therefore pins the hosts
# database to "files dns" (the two implementations compiled into libc) when
# TEA_STATIC_LIBC is defined, so DNS keeps working and mDNS/systemd-resolved's
# NSS front end is bypassed. musl has no NSS modules at all and needs none of
# this. Set to OFF for a dynamic binary when the target matches the build host.
option(TEA_AGENT_STATIC_LIBC "Link libc statically so the binary runs on older systems" OFF)

if(TEA_AGENT_STATIC_RUNTIME AND NOT WIN32 AND NOT APPLE AND
   CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_link_options(tea_agent PRIVATE -static-libstdc++ -static-libgcc)
  if(TEA_AGENT_STATIC_LIBC)
    # -no-pie: a fully static executable cannot be a PIE on glibc; the default
    # toolchain here produces PIE, and `-static` alone then fails to link.
    target_link_options(tea_agent PRIVATE -static -no-pie)
    target_compile_options(tea_agent PRIVATE -fno-pie)
    # Tells http_socket.cpp to keep NSS to the built-in "files dns" lookups;
    # without it a static binary crashes inside libnss_resolve.so on
    # systemd-resolved hosts.
    target_compile_definitions(tea_agent PRIVATE TEA_STATIC_LIBC=1)
    message(STATUS "tea_agent: fully static binary (-static -no-pie)")
  endif()
endif()

# Put the binary in a predictable place and copy the web sources next to it so
# that --web-dir can be used for live UI editing.
set_target_properties(tea_agent PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)

# ---------------------------------------------------------------------------
# The tunnel binaries: a2_broker (the public rendezvous) and a2_tunnel (the
# sidecar next to an a2).
#
# They are built by a **nested CMake project** (tunnel/): libdatachannel brings
# its own build system and would clash with the agent's mbedTLS targets (both
# define targets called "mbedtls" - one project cannot hold both). The nested
# project gets the same toolchain, so the Windows cross build works the same
# way as the agent's, and it uses the same 3rd/mbedtls tree.
# ---------------------------------------------------------------------------
option(TEA_AGENT_BUILD_TUNNEL "Build the tunnel binaries (a2_broker, a2_tunnel)" ON)

if(TEA_AGENT_BUILD_TUNNEL)
  set(TEA_TUNNEL_DIR ${CMAKE_BINARY_DIR}/tunnel)
  set(TEA_TUNNEL_SUFFIX "")
  if(WIN32)
    set(TEA_TUNNEL_SUFFIX ".exe")
  endif()
  set(TEA_TUNNEL_BINARIES
      ${TEA_TUNNEL_DIR}/bin/a2_broker${TEA_TUNNEL_SUFFIX}
      ${TEA_TUNNEL_DIR}/bin/a2_tunnel${TEA_TUNNEL_SUFFIX})
  # The nested project has to be configured with the same toolchain file, or
  # a cross build would silently produce host binaries.
  set(TEA_TUNNEL_CMAKE_ARGS "")
  if(CMAKE_TOOLCHAIN_FILE)
    list(APPEND TEA_TUNNEL_CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE})
  endif()
  # The nested project tracks its own dependencies (it knows every header it
  # includes), so the outer project does NOT try to mirror that list here:
  # a header missing from such a list means "I changed it and the binary did
  # not change" - which is what happened with the tea_a2 patch in libjuice,
  # and again with the cpp-httplib patch for Windows 7.
  #
  # So the nested build is simply *always* run.  It is incremental, so that
  # costs a second or two when nothing changed, and it can never be stale.
  # The assets (the terminal page that goes into the sidecar) are generated
  # first - they are a dependency of this target.
  add_custom_target(tea_tunnel_binaries ALL
    COMMAND ${CMAKE_COMMAND}
            -S ${CMAKE_CURRENT_SOURCE_DIR}/tunnel
            -B ${TEA_TUNNEL_DIR}
            -DCMAKE_BUILD_TYPE=Release
            -DTEA_TUNNEL_ASSETS_DIR=${TEA_TUNNEL_GEN_DIR}
            ${TEA_TUNNEL_CMAKE_ARGS}
    COMMAND ${CMAKE_COMMAND} --build ${TEA_TUNNEL_DIR} --config Release
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${TEA_TUNNEL_DIR}/bin/a2_broker${TEA_TUNNEL_SUFFIX} ${CMAKE_BINARY_DIR}/bin/
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${TEA_TUNNEL_DIR}/bin/a2_tunnel${TEA_TUNNEL_SUFFIX} ${CMAKE_BINARY_DIR}/bin/
    DEPENDS ${TEA_TUNNEL_ASSETS_CPP} ${TEA_TUNNEL_ASSETS_H}
    COMMENT "Building the tunnel binaries (a2_broker, a2_tunnel)"
    VERBATIM)
endif()

# --- the Windows tray companion (Windows only) --------------------------------
# appstub puts an icon into the notification area and keeps the agent and the
# task queue running. It is a Windows-only program: on Linux the same job is
# done by systemd --user units. Build it with the tree (-DTEA_BUILD_APPSTUB=OFF
# to leave it out) or on its own (cmake -S tools/appstub -B build-appstub).
if(WIN32)
  set(TEA_APPSTUB_DEFAULT ON)
else()
  set(TEA_APPSTUB_DEFAULT OFF)
endif()
option(TEA_BUILD_APPSTUB
       "Build the Windows tray companion (appstub, Windows only)"
       ${TEA_APPSTUB_DEFAULT})
if(TEA_BUILD_APPSTUB)
  add_subdirectory(tools/appstub)
endif()

# --- rebuild while the previous build is still running -----------------------
# Windows will not let the linker overwrite a running .exe (LNK1104 /
# "Permission denied"), which would turn every "edit, build, look at the UI"
# cycle into "stop the agent, build, start the agent". The image only protects its
# *contents*, not its name, so PRE_LINK moves the old binary aside and POST_BUILD
# deletes the copy once the link has succeeded; see cmake/free-running-exe.cmake.
#
# PRE_LINK only runs when the target really links, so a no-op build does not
# rename anything. On POSIX the whole step is a no-op: a running image can be
# overwritten there.
if(WIN32)
  foreach(_tea_exe_target tea_agent tea_embed_assets)
    if(TARGET ${_tea_exe_target})
      add_custom_command(TARGET ${_tea_exe_target} PRE_LINK
        COMMAND ${CMAKE_COMMAND}
                -DEXE=$<TARGET_FILE:${_tea_exe_target}>
                -DMODE=prepare
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/free-running-exe.cmake
        COMMENT "Freeing ${_tea_exe_target}.exe for relinking"
        VERBATIM)
      add_custom_command(TARGET ${_tea_exe_target} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
                -DEXE=$<TARGET_FILE:${_tea_exe_target}>
                -DMODE=clean
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/free-running-exe.cmake
        VERBATIM)
    endif()
  endforeach()
endif()

add_custom_command(TARGET tea_agent POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${TEA_WEB_DIR} ${CMAKE_BINARY_DIR}/bin/web
)

# The build information travels with the binary: the file is written at
# configure time (a new commit re-runs CMake) and copied next to the executable
# on every build, so it is never stale. The binary reads it at startup.
#
# The copy is its own always-run target, not a POST_BUILD step of the link:
# a commit that touches no source leaves the binary untouched (no relink, so
# no POST_BUILD), and the file next to the executable would then still name the
# previous commit - /api/health would report a commit this binary is not from.
add_custom_target(tea_build_info ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:tea_agent>
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${TEA_BUILD_INFO} $<TARGET_FILE_DIR:tea_agent>/tea_agent.buildinfo
  COMMENT "build info next to the binary"
  VERBATIM
)

message(STATUS "tea_agent ${PROJECT_VERSION} (from src/version.cpp): compiler=${CMAKE_CXX_COMPILER_ID} std=${CMAKE_CXX_STANDARD}")
