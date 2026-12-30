# cmake/core/CMakeLists.txt - the opt-in LAN adapter has its own C++23 toolchain.
cmake_minimum_required(VERSION 3.24)
project(hotaru_core LANGUAGES C CXX)

set(CHIAKI_CORE_SOURCE "" CACHE PATH "Local checkout of chiaki-ng-core")
if(NOT EXISTS "${CHIAKI_CORE_SOURCE}/cmake/ChiakiNg.cmake")
    message(FATAL_ERROR "Set CHIAKI_CORE_SOURCE to a chiaki-ng-core checkout")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
add_compile_options(-ffunction-sections -fdata-sections)

set(LIBCHIAKING_BUILD_TESTS OFF)
set(LIBCHIAKING_CLOUD OFF)
set(LIBCHIAKING_KAKUSAN OFF)
set(LIBCHIAKING_MINIUPNPC OFF)
set(LIBCHIAKING_LIBDATACHANNEL OFF)
set(LIBCHIAKING_MEDIA_OPUS OFF)
set(LIBCHIAKING_DTLS_MBEDTLS OFF)
set(LIBCHIAKING_CRYPTO_OPENSSL ON)
set(LIBCHIAKING_CURL ON)
set(OPENSSL_USE_STATIC_LIBS TRUE)
set(CURL_USE_STATIC_LIBS TRUE)
if(CMAKE_CROSSCOMPILING)
    # Zig disables libc++'s aligned allocator on glibc 2.12. We supply the
    # operators in webos/runtime.cpp. Let *all* C++ sources, including Core's
    # cache-line-aligned queues, use them via std::allocator.
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:-U_LIBCPP_HAS_LIBRARY_ALIGNED_ALLOCATION>")
    set(CHIAKI_LIB_STAGING "" CACHE PATH "Static dependencies from chiaki-lib-build-webos.sh")
    if(NOT EXISTS "${CHIAKI_LIB_STAGING}/lib/libcrypto.a" OR NOT EXISTS "${CHIAKI_LIB_STAGING}/lib/libssl.a")
        message(FATAL_ERROR "The webOS build needs the static OpenSSL archives in CHIAKI_LIB_STAGING")
    endif()
    set(OPENSSL_INCLUDE_DIR "${CHIAKI_LIB_STAGING}/include")
    set(OPENSSL_CRYPTO_LIBRARY "${CHIAKI_LIB_STAGING}/lib/libcrypto.a")
    set(OPENSSL_SSL_LIBRARY "${CHIAKI_LIB_STAGING}/lib/libssl.a")
    list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/webos")
endif()
find_package(OpenSSL REQUIRED COMPONENTS Crypto SSL)
add_subdirectory("${CHIAKI_CORE_SOURCE}" chiaki-ng-core EXCLUDE_FROM_ALL)

get_filename_component(hotaru "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
if(APPLE)
    # Keep the loader's file name for the adapter and the two host fixtures.
    set(CMAKE_SHARED_LIBRARY_SUFFIX ".so")
endif()
add_library(hotaru-core SHARED "${hotaru}/src/chiaki/core_bridge.cpp")
target_include_directories(hotaru-core PRIVATE "${hotaru}/src")
target_compile_options(hotaru-core PRIVATE -Wall -Wextra)
target_link_libraries(hotaru-core PRIVATE libchiaking::chiaki_ng)
set_target_properties(hotaru-core PROPERTIES SKIP_BUILD_RPATH ON)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(exports "${CMAKE_CURRENT_SOURCE_DIR}/exports.map")
    target_link_options(hotaru-core PRIVATE "LINKER:--version-script,${exports}"
                        "LINKER:--gc-sections,-z,defs,-z,relro,-z,now")
    set_property(TARGET hotaru-core APPEND PROPERTY LINK_DEPENDS "${exports}")
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_link_options(hotaru-core PRIVATE -static-libstdc++ -static-libgcc)
    endif()
endif()

if(CMAKE_CROSSCOMPILING)
    set(WEBOS_SYSROOT "" CACHE PATH "webOS SDK sysroot with lib/libc.so.6")
    if(NOT EXISTS "${WEBOS_SYSROOT}/lib/libc.so.6" OR NOT CMAKE_READELF)
        message(FATAL_ERROR "Cross builds require WEBOS_SYSROOT and CMAKE_READELF")
    endif()
    target_sources(hotaru-core PRIVATE webos/runtime.cpp)
    target_link_options(hotaru-core PRIVATE "LINKER:-s")
    add_custom_command(TARGET hotaru-core POST_BUILD
        COMMAND "${CMAKE_COMMAND}" "-DREADELF=${CMAKE_READELF}"
            "-DLIBRARY=$<TARGET_FILE:hotaru-core>" "-DWEBOS_SYSROOT=${WEBOS_SYSROOT}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/check-webos.cmake"
        VERBATIM)
endif()

if(NOT CMAKE_CROSSCOMPILING OR BUILD_TESTING)
    include(CTest)
    if(BUILD_TESTING)
        # The test includes core_bridge.cpp to cover the private conversion helpers.
        add_executable(hotaru-core-test "${hotaru}/tests/core/bridge_test.cpp")
        if(CMAKE_CROSSCOMPILING)
            target_sources(hotaru-core-test PRIVATE webos/runtime.cpp)
        endif()
        target_include_directories(hotaru-core-test PRIVATE "${hotaru}/src")
        target_compile_options(hotaru-core-test PRIVATE -Wall -Wextra -UNDEBUG)
        target_link_libraries(hotaru-core-test PRIVATE libchiaking::chiaki_ng)
        add_test(NAME core-bridge COMMAND hotaru-core-test)
    endif()
endif()

install(TARGETS hotaru-core LIBRARY DESTINATION lib)
include(licenses.cmake)
