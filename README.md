# reactos-luagent

Minimal remote agent for ReactOS using C, libuv, and embedded Lua.

The first target is Wine for fast iteration. The deployment target is ReactOS.
The design avoids shell dependencies and browser-era tooling. v1 is a small,
custom framed protocol for deterministic built-in operations, file transfer,
heartbeat, and optional process spawning.

## Status

This repository currently contains:

- protocol and architecture docs for v1
- a buildable C skeleton with explicit module boundaries
- Lua bootstrap and a sample `list` operation
- a tiny host-side client stub for protocol bring-up
- the earlier `hello.c` prototype kept as a reference artifact

## Scope

Included in v1:

- TCP server
- binary frame header
- request ids
- HELLO / ACK / PING / PONG
- Lua-dispatched built-in ops
- file operations and chunked transfers
- absolute and idle timeouts
- optional process launch with streamed stdio

Excluded from v1:

- SSH compatibility
- authentication and crypto
- PTY emulation
- shell parsing
- port forwarding
- compression

## Build

Dependencies:

- CMake 3.16+
- libuv
- Lua 5.3 or later

Native (host) build:

```bash
cmake -S . -B build
cmake --build build
```

Cross to x86_64 Windows (UCRT) for ReactOS, using a quasi-msys2 UCRT64 root
plus system clang + lld + mingw-w64 winapi headers:

```bash
cmake -S . -B build-wine -DCMAKE_TOOLCHAIN_FILE=cmake/clang-ucrt64.cmake
cmake --build build-wine
```

`cmake/clang-ucrt64.cmake` accepts `-DUCRT64_ROOT=...`, `-DMINGW_SYSROOT=...`,
`-DGCC_LIB_DIR=...` overrides for non-default paths.

### The ReactOS "compat" build (this is what actually ships)

The binary deployed to the ReactOS test machine as `system32\luagent.exe` is
**not** the CMake `luagent` target. It is built from `compat_luagent.c`, a
standalone Winsock + GDI implementation of the RXSH wire protocol with no libuv
and no Lua, because the ReactOS builds we deploy to have an `IPHLPAPI.DLL` that
is too old for the packaged libuv DLL. It serves `HELLO`, `PING`, and the
`debug.stats`, `list`, `frame.hash`, and `frame.pulse` ops.

```bash
./build-compat.sh              # writes ./luagent.exe
./build-compat.sh /tmp/out.exe # or an explicit path
```

### No console window

Both the CMake target and the compat build are linked as PE **Subsystem 2
(WINDOWS_GUI)**, not 3 (WINDOWS_CUI). The agent is started from an
`HKLM\...\Run` value at logon on a machine whose screen is one of only two
channels we can observe it through, and a console-subsystem image put a
terminal window on that screen. Defining `main()` keeps `argv` working:
mingw-w64 only pulls its `WinMain`-forwarding `crt0_w.o` when the program does
not define `main()` itself, so `argv[1]` (the listen port) still arrives.

The Run value must also name the `.exe` directly. Pointing it at a `.cmd`
made `CreateProcess` fail with `STATUS_INVALID_IMAGE_NOT_MZ`, and ReactOS's
kernel32 then re-launched it as `cmd /c ...`, which allocates a console of its
own regardless of the subsystem. Both sources have to go.

Because a GUI-subsystem process has no `stdout`/`stderr`:

- `compat_luagent.c` never wrote to either. All of its diagnostics go through
  `OutputDebugStringA`, delivered to the kernel debugger. Nothing is lost.
- The CMake target's `diag_log` did write to `stderr`. On Windows it now
  defaults `LUAGENT_LOG_FILE` to `luagent.log` next to the exe — the same file
  `early_log()` uses — so the diagnostics land in a file instead of vanishing.
  Setting `LUAGENT_LOG_FILE` explicitly still wins; setting it to the empty
  string turns file logging off.

## Docs

- [docs/protocol.md](/home/kreijstal/git/reactos-luagent/docs/protocol.md)
- [docs/architecture.md](/home/kreijstal/git/reactos-luagent/docs/architecture.md)
- [docs/test-plan.md](/home/kreijstal/git/reactos-luagent/docs/test-plan.md)
- [docs/usage.md](/home/kreijstal/git/reactos-luagent/docs/usage.md)
- [docs/debugging.md](/home/kreijstal/git/reactos-luagent/docs/debugging.md)

## Linux Client Daemon

For shell-friendly Linux use, there is a Python client daemon at
[tools/client_daemon.py](/home/kreijstal/git/reactos-luagent/tools/client_daemon.py).
It keeps a persistent TCP connection to the agent and exposes a local Unix
socket control interface through simple subcommands.

Example:

```bash
python3 tools/client_daemon.py start --agent-host 127.0.0.1 --agent-port 7000 --daemonize
python3 tools/client_daemon.py status
python3 tools/client_daemon.py op list path=.
python3 tools/client_daemon.py op tool.run path=/usr/bin/python3 argv0=/usr/bin/python3 argv1=-c "argv2=print('hello')"
python3 tools/client_daemon.py put ./local.bin C:\\temp\\remote.bin
python3 tools/client_daemon.py get C:\\temp\\remote.bin ./copy.bin
```

See [docs/usage.md](/home/kreijstal/git/reactos-luagent/docs/usage.md) for the
practical operator workflow, including `tool.run`, debug ops, and port relay
usage.

## GitHub Run Monitor

For long CI or release jobs, there is a small watcher at
[tools/gh_run_monitor.py](/home/kreijstal/git/reactos-luagent/tools/gh_run_monitor.py).
It uses the GitHub CLI and only prints changes in run, job, and step state.

Example:

```bash
python3 tools/gh_run_monitor.py --run-id 24341452506 --fail-on-unsuccessful
python3 tools/gh_run_monitor.py --workflow Release --event workflow_dispatch
```
