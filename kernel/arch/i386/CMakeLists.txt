# SPDX-License-Identifier: BSD-2-Clause
cmake_minimum_required(VERSION 3.22)

# Remove -rdynamic
set(CMAKE_SHARED_LIBRARY_LINK_C_FLAGS)

include_directories(${GNUEFI_DIR}/inc)

# Options that will be used only when building the actual kernel, not when
# building kernel's code for unit testing.

set(ACTUAL_KERNEL_ONLY_FLAGS_LIST "")

list(
    APPEND ACTUAL_KERNEL_ONLY_FLAGS_LIST

    -D__ACTUAL_TILCK_KERNEL_BINARY__
    -fno-pic

    ${LOWLEVEL_BINARIES_FLAGS_LIST}
    ${DISABLE_FPU_FLAGS_LIST}
)

if (KERNEL_GCOV)
    list(APPEND ACTUAL_KERNEL_ONLY_FLAGS_LIST -fprofile-arcs -ftest-coverage)
endif()

JOIN("${ACTUAL_KERNEL_ONLY_FLAGS_LIST}" ${SPACE} ACTUAL_KERNEL_ONLY_FLAGS)

set(ARCH_START_FILE "start.S")
set(ARCH_SOURCES_GLOB "*.S" "*.c")

file(GLOB ARCH_SOURCES ${GLOB_CONF_DEP} ${ARCH_SOURCES_GLOB})

file(
    GLOB
    ARCH_FAMILY_SOURCES
    ${GLOB_CONF_DEP}

    "${PROJ_ROOT}/kernel/arch/${ARCH_FAMILY}/*.c"
    "${PROJ_ROOT}/kernel/arch/${ARCH_FAMILY}/*/*.c"
    "${PROJ_ROOT}/common/arch/${ARCH_FAMILY}/*.c"
)

# Override CMake's default executable output directory
set(EXECUTABLE_OUTPUT_PATH ${BUILD_DIR})

add_executable(

    tilck_unstripped

    ${ARCH_START_FILE}
    ${ARCH_SOURCES}
    ${ARCH_FAMILY_SOURCES}
    ${KERNEL_NOARCH_SOURCES}
)

set(
    KERNEL_LINK_FLAGS_LIST

    -nostdlib
    -static

    -Wl,--build-id=none
    -Wl,--script=${KERNEL_SCRIPT}
)

if (${KERNEL_SYSCC} AND NOT CMAKE_C_COMPILER_ID STREQUAL "GNU")
    #
    # Under KERNEL_SYSCC + clang, the host clang invokes its
    # default linker (Apple `ld` on darwin, `ld` on Linux), which
    # may not handle the GNU-style options the kernel link needs
    # (--hash-style, --eh-frame-hdr, --build-id, --script). The
    # cross-toolchain ships an ELF-target `i686-linux-ld`; point
    # clang at it via --gcc-toolchain so it ALSO picks up the
    # toolchain's libgcc search paths -- otherwise the link fails
    # on `cannot find -lgcc`.
    #
    list(APPEND KERNEL_LINK_FLAGS_LIST
        --gcc-toolchain=${GCC_TC_ROOT}
        -fuse-ld=${GCC_TOOLCHAIN}/${ARCH_GCC_TC}-linux-ld)
endif()

# Because of the properties way the Tilck kernel is linked, in its ELF
# binary it looks like that it has an executable stack, while that's
# clearly not the case, because it's not a userspace application and the
# kernel stack has nothing to do with the LOAD segments in the ELF binary.
# Simply, the GCC toolchain doesn't know that and prints a warning. It's
# totally safe to disable this warning, in this case.

if (${KERNEL_SYSCC})

    if (CMAKE_C_COMPILER_ID STREQUAL "GNU")
        if (${CMAKE_C_COMPILER_VERSION} VERSION_GREATER_EQUAL "12.0.0")
            list(APPEND KERNEL_LINK_FLAGS_LIST "-Wl,--no-warn-rwx")
        endif()
    endif()

else()

    # Default case (using the GCC from the pre-built toolchain)
    if (${GCC_TC_VER} VERSION_GREATER_EQUAL "12.0.0")
        list(APPEND KERNEL_LINK_FLAGS_LIST "-Wl,--no-warn-rwx")
    endif()

endif()

JOIN("${KERNEL_LINK_FLAGS_LIST}" ${SPACE} KERNEL_LINK_FLAGS)

set_target_properties(

    tilck_unstripped

    PROPERTIES
        COMPILE_FLAGS "${KERNEL_FLAGS} ${ACTUAL_KERNEL_ONLY_FLAGS}"
        LINK_FLAGS "${KERNEL_LINK_FLAGS}"
        LINK_DEPENDS ${KERNEL_SCRIPT}
)

build_all_modules(tilck_unstripped)

# -lgcc is necessary for things like 64 bit integers in 32 bit mode.
target_link_libraries(tilck_unstripped gcc)

if (KRN_SYMBOLS)

    add_custom_command(
        OUTPUT
            ${KERNEL_FILE}
        COMMAND
            ${BUILD_SCRIPTS}/tilck_set_commit_hash
                ${ELFHACK} ${KERNEL_UNSTRIPPED}
        COMMAND
            ${CMAKE_STRIP} --strip-debug ${KERNEL_UNSTRIPPED} -o ${KERNEL_FILE}
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --copy .symtab .Symtab
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --copy .strtab .Strtab
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --link .Symtab .Strtab
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --rename .symtab osymtab
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --rename .strtab ostrtab
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --rename .Symtab .symtab
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --rename .Strtab .strtab
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --move-metadata
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --drop-last-section
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --drop-last-section
        COMMAND
            ${CMAKE_COMMAND} -E env python3
                ${BUILD_SCRIPTS}/flat_image.py --check ${KERNEL_FILE}
        DEPENDS
            ${ELFHACK} tilck_unstripped
        WORKING_DIRECTORY
            ${PROJ_ROOT}
        COMMENT
            "Preparing kernel's stripped binary"
    )

else()

    add_custom_command(
        OUTPUT
            ${KERNEL_FILE}
        COMMAND
            ${BUILD_SCRIPTS}/tilck_set_commit_hash
                ${ELFHACK} ${KERNEL_UNSTRIPPED}
        COMMAND
            ${CMAKE_STRIP} --strip-debug ${KERNEL_UNSTRIPPED} -o ${KERNEL_FILE}
        COMMAND
            ${ELFHACK} ${KERNEL_FILE} --move-metadata
        COMMAND
            ${CMAKE_COMMAND} -E env python3
                ${BUILD_SCRIPTS}/flat_image.py --check ${KERNEL_FILE}
        DEPENDS
            ${ELFHACK} tilck_unstripped
        WORKING_DIRECTORY
            ${PROJ_ROOT}
        COMMENT
            "Preparing kernel's stripped binary"
    )
endif()

add_custom_target(

    kernel ALL

    DEPENDS
        ${KERNEL_FILE}
)
