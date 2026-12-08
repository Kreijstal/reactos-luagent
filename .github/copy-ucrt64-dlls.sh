#!/bin/sh
# copy-ucrt64-dlls.sh DEST BINARY...
#
# Copy every DLL from /ucrt64/bin that the given binaries import, directly or
# through another copied DLL, into DEST. DLL names change with package
# versions (lua54.dll became lua55.dll when MSYS2 moved to Lua 5.5), so read
# them from the import tables instead of listing them by hand.
set -eu
dest=$1
shift
queue="$*"
while [ -n "$queue" ]; do
    next=
    for bin in $queue; do
        for dll in $(objdump -p "$bin" | sed -n 's/^[[:space:]]*DLL Name: //p'); do
            src=/ucrt64/bin/$dll
            if [ -f "$src" ] && [ ! -f "$dest/$dll" ]; then
                cp "$src" "$dest/"
                echo "copied $dll"
                next="$next $dest/$dll"
            fi
        done
    done
    queue=$next
done
