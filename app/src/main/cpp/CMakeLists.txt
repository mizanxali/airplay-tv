cmake_minimum_required(VERSION 3.22)
project(airtv LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

get_filename_component(TP ${CMAKE_SOURCE_DIR}/../../../../third_party ABSOLUTE)
if(NOT EXISTS ${TP}/openssl/lib/libcrypto.a)
  message(FATAL_ERROR "Run ./fetch-deps.sh first")
endif()

add_library(crypto STATIC IMPORTED)
set_target_properties(crypto PROPERTIES
  IMPORTED_LOCATION ${TP}/openssl/lib/libcrypto.a
  INTERFACE_INCLUDE_DIRECTORIES ${TP}/openssl/include)

# libplist (C part only)
file(GLOB PLIST_SRC ${TP}/libplist/src/*.c)
add_library(plist STATIC ${PLIST_SRC} ${TP}/libplist/libcnary/node.c ${TP}/libplist/libcnary/node_list.c)
target_include_directories(plist PUBLIC ${TP}/libplist/include
  PRIVATE ${TP}/libplist/src ${TP}/libplist/libcnary/include)
target_compile_definitions(plist PRIVATE HAVE_STRNDUP HAVE_ASPRINTF HAVE_VASPRINTF HAVE_STPCPY HAVE_STPNCPY
  HAVE_GMTIME_R HAVE_LOCALTIME_R HAVE_TIMEGM HAVE_STRPTIME HAVE_TM_TM_GMTOFF HAVE_TM_TM_ZONE
  PACKAGE_VERSION="2.9.0")
target_compile_options(plist PRIVATE -w)
target_link_libraries(plist PRIVATE m)

# UxPlay's protocol library, unmodified, with its own mDNS responder
set(UX ${TP}/uxplay/lib)
file(GLOB UX_SRC ${UX}/*.c ${UX}/mdnsd/*.c ${UX}/fairplay_v2/*.c ${UX}/playfair/*.c ${UX}/llhttp/*.c)
add_library(uxplay STATIC ${UX_SRC})
target_include_directories(uxplay PUBLIC ${UX}
  PRIVATE ${UX}/mdnsd ${UX}/fairplay_v2 ${UX}/playfair ${UX}/llhttp)
target_compile_definitions(uxplay PRIVATE STANDALONE __STDC_CONSTANT_MACROS __STDC_LIMIT_MACROS TARGET_POSIX _LINUX
  _REENTRANT _LARGEFILE64_SOURCE _FILE_OFFSET_BITS=64 NOHOLD PLIST_210 PLIST_230
  OPENSSL_API_COMPAT=0x10101000L)
target_compile_options(uxplay PRIVATE -O2 -w)
target_link_libraries(uxplay PUBLIC plist crypto)
# Android's gethostname() is always "localhost", which would be advertised as localhost.local.
set_source_files_properties(${UX}/mdnsd/dnssd_mdnsd.c PROPERTIES
  COMPILE_DEFINITIONS "gethostname=airtv_gethostname")

add_library(airtv SHARED airtv.cpp video.cpp audio.cpp)
target_compile_options(airtv PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(airtv PRIVATE uxplay mediandk aaudio android log)
target_link_options(airtv PRIVATE -Wl,--gc-sections -Wl,--exclude-libs,ALL)
