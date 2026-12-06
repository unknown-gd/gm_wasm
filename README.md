# gmsv_wasm

Native `std.WebAssembly` backend for Dreamwork on Garry’s Mod servers and clients. The C++ module embeds WAMR to run WebAssembly and Dreamwork worklets in-process. It works independently of Chromium and Node.js.

## Install

1. Install a Dreamwork revision that loads the native Wasm backend in your realm.
2. Copy the DLL for your realm and process architecture into `garrysmod/lua/bin/`.

| Process | Server | Client |
| --- | --- | --- |
| Linux x86 | `gmsv_wasm_linux.dll` | `gmcl_wasm_linux.dll` |
| Linux x64 | `gmsv_wasm_linux64.dll` | `gmcl_wasm_linux64.dll` |
| Windows x86 | `gmsv_wasm_win32.dll` | `gmcl_wasm_win32.dll` |
| Windows x64 | `gmsv_wasm_win64.dll` | `gmcl_wasm_win64.dll` |

Dreamwork dispatches Wasm completions on game frames. Set `sv_hibernate_think 1` for jobs that need to progress on an empty server.

## Run WebAssembly

Run this example in a Dreamwork coroutine with an `add.wasm` that exports a two-argument `add` function in the game’s DATA directory.

```lua
local wasm = dreamwork.std.WebAssembly( assert( file.Read( "add.wasm", "DATA" ) ) )
wasm:await()
print( wasm.exports.add( 20, 22 ) )
wasm:close()
```

Use `dreamwork.worklets.get( "lightcompiler" )` to obtain a registered worklet. The worklet’s Dreamwork definition supplies its binary, imports, and interface.

Dreamwork prefers the native runtime when it loads. Clients without a working native module use Garry’s Mod’s browser through `std.WebClient`. JavaScript imports and Emscripten glue also use that browser path on the client and require `gmsv_webclient` from the separate `gm_webclient` project on the server. Native imports support asynchronous Lua notifications and functions that return a numeric constant.

## Build and test

On x86_64 Linux, `nix build` puts the server and client DLLs for both Linux architectures in `result/lib/`. Select an architecture with `nix build .#linux64` or `nix build .#linux32`.

For a source build, use CMake 3.20 or newer and Ninja. The presets are `linux64`, `linux32`, `win64`, and `win32`. Use a matching MSVC developer shell on Windows or an x86 multilib toolchain for `linux32`.

```sh
cmake --preset linux64
cmake --build --preset linux64
```

The DLLs appear in `build/linux64/`. GitHub Actions builds both DLLs for all four targets and attaches the DLLs to build releases. Run `tests/dreamwork_wasm.lua` in a Dreamwork client or server coroutine to test native backend selection and execution. Run `tests/dreamwork_worklets.lua` on a server with the required worklet binaries.
