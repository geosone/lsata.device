# lsata.device (the SATA / AHCI variant in the lide.device tree), built with m68k-amigaos-gcc through CMake.
#
#   cmake -S . -B build-cmake && cmake --build build-cmake
#
# Cache variables:
#   M68K_BIN     directory with m68k-amigaos-gcc, -as, -ld (default /opt/amiga/bin)
#   LSATA_OUT    where lsata.device goes (default <build directory>/out)
#   OPENPCI_DIR  source tree of openpci.library, for its headers (default ../openpci.library)
#   LSATA_CPU    processor option the driver is built with (default -m68020-60: a PCI bus needs at least a
#                68020, and this option keeps the compiler from the instructions a 68060 does not have -
#                with -mcpu=68020 it uses the 64 bit multiply, which traps there before any 68060.library
#                runs; the Makefile builds for 68000)
#
# Same compiler flags (apart from the processor), object order and linker script as the Makefile's "build/lsata.device" target. The
# Makefile stays for the lide.device targets, the boot ROMs and the tools. No CMake toolchain file is needed;
# can be used with add_subdirectory().
cmake_minimum_required(VERSION 3.16)
project(lsata.device NONE)

set(M68K_BIN "/opt/amiga/bin" CACHE PATH "Directory with the m68k-amigaos GCC")
set(LSATA_OUT "${CMAKE_CURRENT_BINARY_DIR}/out" CACHE PATH "Directory for lsata.device")
set(OPENPCI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../openpci.library" CACHE PATH "Source tree of openpci.library")
set(LSATA_CPU "-m68020-60" CACHE STRING "Processor option the driver is built with")

set(S "${CMAKE_CURRENT_SOURCE_DIR}")
set(O "${CMAKE_CURRENT_BINARY_DIR}/obj")
find_program(LSATA_CC m68k-amigaos-gcc HINTS "${M68K_BIN}")
find_program(LSATA_AS m68k-amigaos-as HINTS "${M68K_BIN}")
find_program(LSATA_LD m68k-amigaos-ld HINTS "${M68K_BIN}")
if(NOT LSATA_CC OR NOT LSATA_AS OR NOT LSATA_LD)
    message(FATAL_ERROR "m68k-amigaos-gcc / -as / -ld not found (set M68K_BIN)")
endif()
if(NOT EXISTS "${OPENPCI_DIR}/libraries/openpci.h")
    message(FATAL_ERROR "openpci.library sources not found (set OPENPCI_DIR)")
endif()
set(LSATA_ENV ${CMAKE_COMMAND} -E env "PATH=${M68K_BIN}:$ENV{PATH}")

# version, as the Makefile takes it: from the last tag, "Release-40.12-..." gives 40 and 12
execute_process(COMMAND git describe --tags --dirty WORKING_DIRECTORY "${S}"
                OUTPUT_VARIABLE describe OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(describe MATCHES "^[A-Za-z0-9]+-([0-9]+)\\.([0-9]+)")
    set(LSATA_VERSION ${CMAKE_MATCH_1})
    set(LSATA_REVISION ${CMAKE_MATCH_2})
else()
    set(LSATA_VERSION 40)
    set(LSATA_REVISION 0)
endif()
execute_process(COMMAND git branch --show-current WORKING_DIRECTORY "${S}"
                OUTPUT_VARIABLE branch OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY "${S}"
                OUTPUT_VARIABLE commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
string(TIMESTAMP build_date "%d.%m.%Y")

set(LSATA_CFLAGS ${LSATA_CPU} -Wall -Wno-multichar -Wno-pointer-sign -g -Os -fomit-frame-pointer -DCDBOOT=1
    -DNO_RDBLAST=1 "-DGIT_REF=${branch}-${commit}" "-DBUILD_DATE=${build_date}"
    -DDEVICE_VERSION=${LSATA_VERSION} -DDEVICE_REVISION=${LSATA_REVISION}
    -DAHCI=1 "-I${OPENPCI_DIR}/gcc-include" "-I${OPENPCI_DIR}")
set(LSATA_SOURCES device.c atapi.c scsi.c iotask.c lide_alib.c 3rdparty/mounter/mounter.c debug.c ahci.c
    ahci_openpci.c)
file(GLOB LSATA_HEADERS "${S}/*.h" "${S}/3rdparty/mounter/*.h" "${OPENPCI_DIR}/libraries/openpci.h"
     "${OPENPCI_DIR}/gcc-include/*/*.h")

set(LSATA_OBJECTS)
foreach(src ${LSATA_SOURCES})
    get_filename_component(name "${src}" NAME_WE)
    add_custom_command(
        OUTPUT "${O}/${name}.o"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${O}"
        COMMAND ${LSATA_ENV} "${LSATA_CC}" -o "${O}/${name}.o" -c "${S}/${src}" ${LSATA_CFLAGS}
        WORKING_DIRECTORY "${S}"
        DEPENDS "${S}/${src}" ${LSATA_HEADERS}
        COMMENT "lsata.device: ${src}"
        VERBATIM)
    list(APPEND LSATA_OBJECTS "${O}/${name}.o")
endforeach()
foreach(name endskip bootblock)
    add_custom_command(
        OUTPUT "${O}/${name}.o"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${O}"
        COMMAND ${LSATA_ENV} "${LSATA_AS}" -o "${O}/${name}.o" "${S}/${name}.S"
        DEPENDS "${S}/${name}.S"
        VERBATIM)
endforeach()
# the linker script refuses data and BSS: the driver must be able to run from a ROM
add_custom_command(
    OUTPUT "${LSATA_OUT}/lsata.device"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${LSATA_OUT}"
    COMMAND ${LSATA_ENV} "${LSATA_LD}" -s -o "${LSATA_OUT}/lsata.device" ${LSATA_OBJECTS} -lc lide.ld -s
            "${O}/endskip.o" "${O}/bootblock.o"
    WORKING_DIRECTORY "${S}"
    DEPENDS ${LSATA_OBJECTS} "${O}/endskip.o" "${O}/bootblock.o" "${S}/lide.ld"
    COMMENT "lsata.device ${LSATA_VERSION}.${LSATA_REVISION}"
    VERBATIM)
add_custom_target(lsata ALL DEPENDS "${LSATA_OUT}/lsata.device")
