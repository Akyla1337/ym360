# ym360: a Yandex Music client for the Xbox 360, built with xsdk. Build with:
#   cmake -S . -B bld -G Ninja -DCMAKE_TOOLCHAIN_FILE=<xsdk>/cmake/xsdk.cmake \
#     -DXSDK_TOOLCHAIN=$HOME/xsdk-gcc -DCMAKE_BUILD_TYPE=RelWithDebInfo
#   cmake --build bld
# The dir is 'bld' not 'build' on purpose: snapshot rules drop dirs named 'build'.
# Beside the .xex the user also copies cacert.pem (the build puts it in bld/).
cmake_minimum_required(VERSION 3.25)
project(ymusic C)

set(MBEDTLS_XENON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../mbedtls-xenon" CACHE PATH "mbedtls-xenon's checkout")
set(CURL_XENON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../curl-xenon" CACHE PATH "curl-xenon's checkout")

# mbedtls-xenon, as curl-xenon's docs/README-xsdk.md lays it out.
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
add_subdirectory("${MBEDTLS_XENON_DIR}" mbedtls)

# curl takes mbedtls-xenon's own targets, which carry the configuration Mbed TLS was built with.
set(MBEDTLS_INCLUDE_DIR "${MBEDTLS_XENON_DIR}/include" CACHE STRING "")
set(MBEDTLS_LIBRARY mbedtls CACHE STRING "")
set(MBEDX509_LIBRARY mbedx509 CACHE STRING "")
set(MBEDCRYPTO_LIBRARY mbedcrypto CACHE STRING "")
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
# tests/ and docs/examples are dropped from the checkout to fit the snapshot limits: build neither.
set(CURL_BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory("${CURL_XENON_DIR}" curl)

add_executable(ymusic
	main.c
	src/ym_http.c
	src/ym_api.c
	src/player.c
	src/ui.c
	src/ui_assets.c
	src/mp3_impl.c
	src/img_impl.c
	vendor/cJSON.c
)
set_source_files_properties(src/mp3_impl.c src/img_impl.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
target_include_directories(ymusic PRIVATE src vendor)
target_link_libraries(ymusic PRIVATE CURL::libcurl mbedtls mbedx509 mbedcrypto)
target_compile_options(ymusic PRIVATE -Wall -Wextra -Werror)
set_target_properties(ymusic PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)

# The UI's vertex and fragment shaders, through glslang and xost into ymusic_shaders.h.
xsdk_add_shaders(ymusic ui.vert ui.frag)
xsdk_add_xex(ymusic
	TITLE_ID 0x594D0360
	NAME "Yandex Music (ym360)"
	VERSION 0.1.12.8
)

# Mozilla's roots, beside the .xex: curl's CURLOPT_CAINFO points at this name.
configure_file("${MBEDTLS_XENON_DIR}/programs/xsdk/cacert.pem" cacert.pem COPYONLY)
