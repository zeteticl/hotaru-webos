# cmake/core/check-webos.cmake - compare a staged adapter with the app's SDK.
# The app SDK ships CMake 3.22. This standalone ELF check only uses 3.22 commands.
cmake_minimum_required(VERSION 3.22)

function(read_elf path out)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env LC_ALL=C "${READELF}" -W -h -d -V "${path}"
                    OUTPUT_VARIABLE elf COMMAND_ERROR_IS_FATAL ANY)
    if(NOT elf MATCHES "Class: +ELF32" OR NOT elf MATCHES "Machine: +ARM"
       OR NOT elf MATCHES "little endian" OR NOT elf MATCHES "soft-float ABI")
        message(FATAL_ERROR "${path} is not a little-endian webOS ARM32 soft-float ELF")
    endif()
    set(${out} "${elf}" PARENT_SCOPE)
endfunction()

read_elf("${WEBOS_SYSROOT}/lib/libc.so.6" sdk)
read_elf("${LIBRARY}" adapter)
if(NOT adapter MATCHES "SONAME[^\n]*\\[libhotaru-core\\.so\\]")
    message(FATAL_ERROR "Wrong adapter SONAME in ${LIBRARY}")
endif()

# Only the platform C libraries may be resolved from the TV.
string(REGEX MATCHALL "NEEDED[^\n]*" imports "${adapter}")
foreach(entry IN LISTS imports)
    if(NOT entry MATCHES "\\[(libc\\.so\\.6|libm\\.so\\.6|libpthread\\.so\\.0|libdl\\.so\\.2|librt\\.so\\.1|ld-linux\\.so\\.3)\\]")
        message(FATAL_ERROR "Unexpected webOS adapter dependency: ${entry}")
    endif()
endforeach()

string(REGEX MATCHALL "GLIBC_[0-9.]+" versions "${sdk}")
if(NOT versions)
    message(FATAL_ERROR "Could not read the SDK's glibc versions")
endif()
list(SORT versions COMPARE NATURAL ORDER DESCENDING)
list(GET versions 0 latest)
string(REPLACE "GLIBC_" "" maximum "${latest}")
string(REGEX MATCHALL "GLIBC_[0-9A-Za-z_.]+" needed "${adapter}")
foreach(version IN LISTS needed)
    string(REPLACE "GLIBC_" "" required "${version}")
    if(NOT required MATCHES "^[0-9.]+$" OR required VERSION_GREATER maximum)
        message(FATAL_ERROR "Adapter requires ${version}, webOS SDK provides up to ${latest}")
    endif()
endforeach()
message(STATUS "Verified ARM32 soft-float adapter against SDK up to ${latest}")
