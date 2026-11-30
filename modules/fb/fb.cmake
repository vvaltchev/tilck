# SPDX-License-Identifier: BSD-2-Clause
cmake_minimum_required(VERSION 3.22)

set(HAVE_ALT_FONTS 0)

if (EXISTS ${PROJ_ROOT}/other/alt_fonts/font16x32.psf)
    if (EXISTS ${PROJ_ROOT}/other/alt_fonts/font8x16.psf)
        set(HAVE_ALT_FONTS 1)
    endif()
endif()

if (${HAVE_ALT_FONTS} AND ${KRN_FB_CONSOLE_USE_ALT_FONTS})

    file(
        GLOB
        font_files
        ${GLOB_CONF_DEP}
        "${PROJ_ROOT}/other/alt_fonts/*.psf"
    )

else()

    file(
        GLOB
        font_files
        ${GLOB_CONF_DEP}
        "${PROJ_ROOT}/modules/fb/*.psf"
    )

endif()


# B2O = Binary to Object file [options]
list(APPEND B2O -O ${ARCH_ELF_NAME} -B ${ARCH_BFD} -I binary)

# Add the empty ".note.GNU-stack" to the object file in order to avoid
# an ugly warning in recent versions of LD about potentially executable
# stack. We clearly don't have an executable stack here, but LD doesn't know
# that.
list(APPEND B2O --add-section .note.GNU-stack=/dev/null)
list(APPEND B2O --set-section-flags .note.GNU-stack=contents,readonly)

message(STATUS "font_files: ${font_files}")

foreach(font_file ${font_files})

    get_filename_component(font_name ${font_file} NAME_WE)
    get_filename_component(font_dir ${font_file} DIRECTORY)
    set(obj_file ${CMAKE_CURRENT_BINARY_DIR}/${font_name}.o)

    add_custom_command(

        OUTPUT
            ${obj_file}
        COMMAND
            ${CMAKE_OBJCOPY} ${B2O} ${font_name}.psf ${obj_file}
        WORKING_DIRECTORY
            ${font_dir}
        DEPENDS
            ${font_file}
        COMMENT
            "Copy into ELF object file: ${font_name}.psf"
    )

    list(APPEND FONT_OBJ_FILES_LIST ${obj_file})

endforeach()


add_custom_target(

    fonts${TARGET_VARIANT}

    DEPENDS
        ${FONT_OBJ_FILES_LIST}
)

add_dependencies(${TARGET_NAME} fonts${TARGET_VARIANT})
target_link_libraries(${TARGET_NAME} ${CMAKE_CURRENT_BINARY_DIR}/font8x16.o)
target_link_libraries(${TARGET_NAME} ${CMAKE_CURRENT_BINARY_DIR}/font16x32.o)

build_and_link_module(${TARGET_NAME} "fb" ${TARGET_VARIANT})
