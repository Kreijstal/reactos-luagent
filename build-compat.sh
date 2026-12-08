#!/usr/bin/env bash
# Build the ReactOS "compat" luagent -- the binary that actually ships to the
# ASUS test machine as system32\luagent.exe.
#
# This is NOT the CMake `luagent` target.  compat_luagent.c is a standalone
# Winsock + GDI implementation of the RXSH wire protocol with no libuv and no
# Lua, because the ReactOS builds we deploy to have an IPHLPAPI.DLL that is too
# old for the packaged libuv DLL.  It was previously built by an undocumented
# command line; this script captures it so the recipe cannot drift again.
#
# The only functional change from the historical recipe is -mwindows, which
# links the image as PE Subsystem 2 (WINDOWS_GUI) instead of 3 (WINDOWS_CUI).
# On the target that is what stops the loader allocating a console window at
# logon.  main() and argv are unaffected: mingw-w64 only pulls its
# WinMain-forwarding crt0_w.o when the program does not define main() itself,
# so argv[1] (the listen port) still arrives normally.
#
# Nothing is lost by dropping the console: compat_luagent.c writes no stdout or
# stderr at all.  Every diagnostic goes through OutputDebugStringA, which is
# delivered to the kernel debugger (KDNET on the ASUS) and is entirely
# independent of the subsystem.
set -euo pipefail

CC="${CC:-x86_64-w64-mingw32-gcc}"
SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/compat_luagent.c"
OUT="${1:-$(dirname "$SRC")/luagent.exe}"

"$CC" -O2 -mwindows -o "$OUT" "$SRC" -lws2_32 -lgdi32 -luser32

# Fail loudly rather than shipping a console binary by accident.
python3 - "$OUT" <<'PY'
import struct, sys
d = open(sys.argv[1], "rb").read()
e = struct.unpack_from("<I", d, 0x3C)[0]
assert d[e:e+4] == b"PE\0\0", "bad PE signature"
s = struct.unpack_from("<H", d, e + 0x5C)[0]
assert s == 2, f"PE Subsystem={s}, expected 2 (WINDOWS_GUI)"
print(f"{sys.argv[1]}: PE Subsystem={s} (WINDOWS_GUI) -- no console will be allocated")
PY
