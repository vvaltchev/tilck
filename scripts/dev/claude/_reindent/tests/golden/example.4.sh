#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause

f() {
    local x="$1"

    if [ -n "$x" ]; then
        echo "$x" |
            tr a-z A-Z
    fi

    for a in "$@"; do
        case "$a" in
            -a)      echo a
                     echo b ;;
            *)       echo c ;;
        esac
    done

    cmake                   \
        -DA=1               \
        "$@"

    cat <<EOF2
   kept as it is
EOF2

    python3 -c '
for i in range(2):
    print(i)
'
}
