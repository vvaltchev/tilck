# SPDX-License-Identifier: BSD-2-Clause
cmake_minimum_required(VERSION 3.22)

# A step of the build, see CMakeLists.txt in this directory: it fails if FILE,
# the bootloader, takes more than MAX_SIZE_KB.
#
# The bootloader is at the beginning of the disk image, and the first stage
# reads all the sectors before the boot partition, whatever is in them. With a
# file that does not fit there, the boot partition would be written over its end
# and nothing would say so, until the machine does not boot.

file(SIZE "${FILE}" size)
math(EXPR max_size "${MAX_SIZE_KB} * 1024")

if (size GREATER max_size)
    message(FATAL_ERROR
        "The legacy bootloader is too big: it takes ${size} bytes, and before "
        "the boot partition there is space for ${max_size}. Make it smaller, "
        "or increase MAX_BOOTLOADER_BIN_SZ_KB in the main CMakeLists.txt.")
endif()
