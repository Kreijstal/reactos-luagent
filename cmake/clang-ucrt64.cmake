# Cross-compile to x86_64-w64-mingw32 (UCRT) using system clang + lld and
# headers/import-libs from a quasi-msys2 UCRT64 root.
#
# Usage:
#   cmake -S . -B build-wine -DCMAKE_TOOLCHAIN_FILE=cmake/clang-ucrt64.cmake
#   cmake --build build-wine
#
# Override paths via -DUCRT64_ROOT=... -DMINGW_SYSROOT=... -DGCC_LIB_DIR=... if
# they live elsewhere on your machine.

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(NOT DEFINED UCRT64_ROOT)
    set(UCRT64_ROOT "$ENV{HOME}/git/quasi-msys2/root/ucrt64")
endif()
if(NOT DEFINED MINGW_SYSROOT)
    set(MINGW_SYSROOT /usr/x86_64-w64-mingw32)
endif()
if(NOT DEFINED GCC_LIB_DIR)
    file(GLOB _gcc_dirs LIST_DIRECTORIES true /usr/lib/gcc/x86_64-w64-mingw32/*)
    list(GET _gcc_dirs 0 GCC_LIB_DIR)
endif()

# Distributions often ship the LLVM tools only under versioned names
# (Ubuntu: clang-18, llvm-ar-18, ld.lld-18) or only in /usr/lib/llvm-N/bin.
file(GLOB _llvm_bin_dirs LIST_DIRECTORIES true /usr/lib/llvm-*/bin)
list(SORT _llvm_bin_dirs ORDER DESCENDING)
set(_llvm_versions 21 20 19 18 17 16 15)
macro(_luagent_find_llvm var tool)
    set(_names ${tool})
    foreach(_v ${_llvm_versions})
        list(APPEND _names ${tool}-${_v})
    endforeach()
    find_program(${var} NAMES ${_names} HINTS ${_llvm_bin_dirs} ${ARGN})
endmacro()

_luagent_find_llvm(LUAGENT_CLANG clang REQUIRED)
_luagent_find_llvm(LUAGENT_LLVM_AR llvm-ar REQUIRED)
_luagent_find_llvm(LUAGENT_LLVM_RANLIB llvm-ranlib REQUIRED)
_luagent_find_llvm(LUAGENT_LLD ld.lld)

set(CMAKE_C_COMPILER ${LUAGENT_CLANG})
set(CMAKE_C_COMPILER_TARGET x86_64-w64-mingw32)

# Prefer lld; without it, let clang drive the mingw-w64 GNU linker
# (x86_64-w64-mingw32-ld), which links the same import libraries.
if(LUAGENT_LLD)
    set(_fuse_ld "-fuse-ld=${LUAGENT_LLD}")
else()
    find_program(LUAGENT_MINGW_LD x86_64-w64-mingw32-ld REQUIRED)
    set(_fuse_ld "-fuse-ld=${LUAGENT_MINGW_LD}")
endif()

set(_xflags "--target=x86_64-w64-mingw32 --sysroot=${MINGW_SYSROOT} -isystem ${MINGW_SYSROOT}/include -isystem ${UCRT64_ROOT}/include")
set(_lflags "-L${UCRT64_ROOT}/lib -L${MINGW_SYSROOT}/lib -L${GCC_LIB_DIR} ${_fuse_ld}")
set(CMAKE_C_FLAGS_INIT "${_xflags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_xflags} ${_lflags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_xflags} ${_lflags}")

set(CMAKE_AR ${LUAGENT_LLVM_AR} CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB ${LUAGENT_LLVM_RANLIB} CACHE FILEPATH "" FORCE)

# Run the tests under wine. The UCRT64 DLLs luagent imports (libuv, lua,
# winpthread) are found through WINEPATH -- see CMakeLists.txt.
find_program(LUAGENT_WINE wine)
if(LUAGENT_WINE)
    set(CMAKE_CROSSCOMPILING_EMULATOR ${LUAGENT_WINE})
endif()
set(LUAGENT_RUNTIME_DLL_DIR "${UCRT64_ROOT}/bin" CACHE PATH "")

set(CMAKE_FIND_ROOT_PATH ${UCRT64_ROOT} ${MINGW_SYSROOT})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)

set(LIBUV_INCLUDE_DIR "${UCRT64_ROOT}/include" CACHE PATH "")
set(LIBUV_LIBRARY "${UCRT64_ROOT}/lib/libuv.dll.a" CACHE FILEPATH "")
set(LUA_INCLUDE_DIR "${UCRT64_ROOT}/include" CACHE PATH "")
set(LUA_LIBRARY "${UCRT64_ROOT}/lib/liblua.dll.a" CACHE FILEPATH "")
