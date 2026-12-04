cmake_minimum_required(VERSION 3.5)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
endif()
project(vwmkdir C)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

# Build identity, embedded in the module and returned by vwMkdirGetStats(). Not cached: a
# reconfigure always picks up the current commit and dirty state.
execute_process(COMMAND git -C ${CMAKE_CURRENT_SOURCE_DIR} rev-parse --short=12 HEAD
                OUTPUT_VARIABLE VWMKDIR_GIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
execute_process(COMMAND git -c core.autocrlf=input -C ${CMAKE_CURRENT_SOURCE_DIR} status --porcelain --untracked-files=no
                OUTPUT_VARIABLE VWMKDIR_STATUS ERROR_QUIET)
if(NOT VWMKDIR_GIT)
  set(VWMKDIR_GIT "unknown")
endif()
if(VWMKDIR_STATUS)
  set(VWMKDIR_DIRTY 1)
else()
  set(VWMKDIR_DIRTY 0)
endif()
message(STATUS "vwmkdir source ${VWMKDIR_GIT} dirty=${VWMKDIR_DIRTY}")

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q -Wall -Werror -std=gnu11 -O2 -nostdlib -fno-optimize-sibling-calls")
add_executable(vwmkdir main.c vwmkdir_core.c)
target_compile_definitions(vwmkdir PRIVATE VWMKDIR_GIT="${VWMKDIR_GIT}" VWMKDIR_DIRTY=${VWMKDIR_DIRTY})
target_link_libraries(vwmkdir taihenForKernel_stub taihenModuleUtils_stub SceSysclibForDriver_stub SceSysmemForDriver_stub
  SceThreadmgrForDriver_stub SceIofilemgrForDriver_stub gcc)
vita_create_self(vwmkdir.skprx vwmkdir CONFIG exports.yml UNSAFE)
# Stub libraries for callers of vwMkdirGetStats / ksceVwMkdirGetStats (stubs/lib*.a)
vita_create_stubs(stubs vwmkdir ${CMAKE_CURRENT_SOURCE_DIR}/exports.yml KERNEL)
