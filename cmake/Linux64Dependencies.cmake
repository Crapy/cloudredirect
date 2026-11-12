# Dependencies are prepared by scripts/build-linux64.sh. Downloads happen in
# that script, never implicitly during CMake configuration.
set(CR_NATIVE_DEPS_PREFIX "${CMAKE_SOURCE_DIR}/deps/install64" CACHE PATH
    "Prefix containing the pinned static curl and OpenSSL Linux64 libraries")
set(CR_FRIDA_GUM_ROOT "${CMAKE_SOURCE_DIR}/deps/frida-gum-17.26.2-linux-x86_64" CACHE PATH
    "Extracted Frida Gum 17.26.2 Linux x86_64 C devkit")

foreach(required_file
        "${CR_NATIVE_DEPS_PREFIX}/include/curl/curl.h"
        "${CR_NATIVE_DEPS_PREFIX}/lib/libcurl.a"
        "${CR_NATIVE_DEPS_PREFIX}/lib/libssl.a"
        "${CR_NATIVE_DEPS_PREFIX}/lib/libcrypto.a"
        "${CR_FRIDA_GUM_ROOT}/frida-gum.h"
        "${CR_FRIDA_GUM_ROOT}/libfrida-gum.a")
    if(NOT EXISTS "${required_file}")
        message(FATAL_ERROR "Missing Linux64 dependency: ${required_file}. Run bash scripts/build-linux64.sh, or set CR_NATIVE_DEPS_PREFIX and CR_FRIDA_GUM_ROOT.")
    endif()
endforeach()

find_package(Threads REQUIRED)
add_library(cloudredirect_native_http INTERFACE)
add_library(CloudRedirect::NativeHttp ALIAS cloudredirect_native_http)
target_include_directories(cloudredirect_native_http SYSTEM INTERFACE
    "${CR_NATIVE_DEPS_PREFIX}/include")
target_link_libraries(cloudredirect_native_http INTERFACE
    "${CR_NATIVE_DEPS_PREFIX}/lib/libcurl.a"
    "${CR_NATIVE_DEPS_PREFIX}/lib/libssl.a"
    "${CR_NATIVE_DEPS_PREFIX}/lib/libcrypto.a"
    Threads::Threads ${CMAKE_DL_LIBS})

add_library(Frida::Gum STATIC IMPORTED)
set_target_properties(Frida::Gum PROPERTIES
    IMPORTED_LOCATION "${CR_FRIDA_GUM_ROOT}/libfrida-gum.a"
    INTERFACE_INCLUDE_DIRECTORIES "${CR_FRIDA_GUM_ROOT}"
    INTERFACE_LINK_LIBRARIES "m;resolv;atomic;${CMAKE_DL_LIBS};rt;Threads::Threads")
