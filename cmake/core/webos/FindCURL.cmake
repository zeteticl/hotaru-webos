# cmake/core/webos/FindCURL.cmake - Hotaru's static curl has no installed curl-config.
# Check the actual handlers compiled into the archive from chiaki-ng's pinned curl.
set(CURL_INCLUDE_DIR "${CHIAKI_LIB_STAGING}/include")
set(CURL_LIBRARY "${CHIAKI_LIB_STAGING}/lib/libcurl.a")
file(STRINGS "${CURL_INCLUDE_DIR}/curl/curlver.h" version REGEX "^#define LIBCURL_VERSION ")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" CURL_VERSION "${version}")
execute_process(COMMAND "${CMAKE_NM}" --defined-only "${CURL_LIBRARY}"
                OUTPUT_VARIABLE symbols COMMAND_ERROR_IS_FATAL ANY)
foreach(component IN LISTS CURL_FIND_COMPONENTS)
    string(TOLOWER "${component}" protocol)
    if(symbols MATCHES " Curl_handler_${protocol}[\r\n]")
        set(CURL_${component}_FOUND TRUE)
    endif()
endforeach()
include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(CURL REQUIRED_VARS CURL_LIBRARY CURL_INCLUDE_DIR
                                VERSION_VAR CURL_VERSION HANDLE_COMPONENTS)
add_library(CURL::libcurl STATIC IMPORTED)
set_target_properties(CURL::libcurl PROPERTIES IMPORTED_LOCATION "${CURL_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${CURL_INCLUDE_DIR}" INTERFACE_LINK_LIBRARIES "OpenSSL::SSL")
