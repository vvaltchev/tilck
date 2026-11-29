# SPDX-License-Identifier: BSD-2-Clause

function(f var)

    if (NOT DEFINED ${var})
        set(${var} "x" PARENT_SCOPE)
    endif()

    string(CONCAT msg "a "
                      "b")

    add_custom_command(
        OUTPUT
            foo
        COMMAND
            bar
    )

    set(text [[
   not touched
]])

endfunction()
