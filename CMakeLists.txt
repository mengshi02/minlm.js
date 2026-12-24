cmake_minimum_required(VERSION 3.24)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_CURRENT_BINARY_DIR)
  message(FATAL_ERROR "Use cmake -S . -B build to keep the executable separate from minlm.js source.")
endif()
project(minlm.js VERSION 1.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Threads REQUIRED)
set(deps "${CMAKE_CURRENT_BINARY_DIR}/_deps")
function(fetch_file path url hash)
  get_filename_component(dir "${path}" DIRECTORY)
  file(MAKE_DIRECTORY "${dir}")
  file(DOWNLOAD "${url}" "${path}" EXPECTED_HASH "SHA256=${hash}"
       TLS_VERIFY ON TIMEOUT 120 SHOW_PROGRESS)
endfunction()

set(MINLM_SOURCE_DIR "" CACHE PATH "Optional local minlm.cpp v1.1.0 checkout")
if(MINLM_SOURCE_DIR)
  file(REAL_PATH "${MINLM_SOURCE_DIR}" engine)
  if(NOT EXISTS "${engine}/minlm.cpp" OR engine STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    message(FATAL_ERROR "Set MINLM_SOURCE_DIR to an upstream minlm.cpp v1.1.0 checkout")
  endif()
else()
  set(engine "${deps}/minlm-1.1.0")
  set(upstream "https://raw.githubusercontent.com/mengshi02/minlm.cpp/fd87a33de3aa645465b17a187d3bd20208866ac7")
  fetch_file("${engine}/minlm.cpp" "${upstream}/minlm.cpp"
    a3ba4f48ec67b7b613fa8f308a4a35c345c59f9e4b00a603c964f6f7e8606fba)
  fetch_file("${engine}/LICENSE" "${upstream}/LICENSE"
    85ae2f3b6bfcd6b733fc303710830ad6f538e84bdcdaada7cfab26d6d27f137d)
endif()

set(http "${deps}/cpp-httplib-0.20.1")
set(upstream "https://raw.githubusercontent.com/yhirose/cpp-httplib/v0.20.1")
fetch_file("${http}/httplib.h" "${upstream}/httplib.h"
  7d3f813d05dad23b9c66eb6d9c1ff3d66f6acfaf6e5900ce960f7990e78079ea)
fetch_file("${http}/LICENSE" "${upstream}/LICENSE"
  4b45cbe16d7b71b89ae6127e26e0d90a029198ca5e958ad8e3d0b8bbed364d8b)

include(FetchContent)
FetchContent_Declare(qjs URL https://bellard.org/quickjs/quickjs-2025-09-13-2.tar.xz
  TLS_VERIFY ON URL_HASH SHA256=996c6b5018fc955ad4d06426d0e9cb713685a00c825aa5c0418bd53f7df8b0b4)
FetchContent_MakeAvailable(qjs)
set(q "${qjs_SOURCE_DIR}")
add_library(js STATIC ${q}/quickjs.c ${q}/dtoa.c ${q}/libregexp.c ${q}/libunicode.c ${q}/cutils.c)
target_compile_definitions(js PRIVATE CONFIG_VERSION="2025-09-13" _GNU_SOURCE)
add_executable(minlm.js minlm.cpp "${engine}/minlm.cpp")
target_compile_definitions(minlm.js PRIVATE MINLM_NO_MAIN)
target_include_directories(minlm.js PRIVATE "${http}" "${deps}/include" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(minlm.js PRIVATE js Threads::Threads)
if(WIN32)
  target_link_libraries(minlm.js PRIVATE ws2_32)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS minlm.js)
file(READ minlm.js SOURCE)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/app.h" "static const char app[] = R\"MINLM(${SOURCE})MINLM\";\n")
# Keep QuickJS VERSION from shadowing C++ <version> on case-insensitive volumes.
configure_file("${q}/quickjs.h" "${deps}/include/quickjs.h" COPYONLY)

set(md "${deps}/markdown-it-14.1.1")
set(md_url "https://cdn.jsdelivr.net/npm/markdown-it@14.1.1")
fetch_file("${md}/markdown-it.min.js" "${md_url}/dist/markdown-it.min.js"
  c833317a56b17b17cc1910f3b7004447573487cd1fed4c1bcef90afbcbf5c234)
fetch_file("${md}/LICENSE" "${md_url}/LICENSE"
  792c48c5a849a15fdf9e37e8bcf9e6d1dd13b32b46c642a748a0a46a9919d473)
file(READ "${md}/markdown-it.min.js" MD_JS)
file(APPEND "${CMAKE_CURRENT_BINARY_DIR}/app.h" "static const char markdown[] = R\"MDJS(${MD_JS})MDJS\";
")
