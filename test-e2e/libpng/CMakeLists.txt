cmake_minimum_required(VERSION 3.14)
project(libpng_e2e LANGUAGES C)

set(PNG_STATIC ON CACHE BOOL "")
set(PNG_SHARED OFF CACHE BOOL "")
set(PNG_TESTS OFF CACHE BOOL "")
set(PNG_TOOLS OFF CACHE BOOL "")
add_subdirectory("${LIBPNG_SOURCE_DIR}" libpng EXCLUDE_FROM_ALL)

add_executable(pngtest "${LIBPNG_SOURCE_DIR}/pngtest.c")
target_link_libraries(pngtest PRIVATE png_static)
