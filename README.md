# gm_wasm

Native `WebAssembly` backend for Garry’s Mod servers and clients ([WAMR](https://github.com/bytecodealliance/wasm-micro-runtime)), used by Dreamwork's `std.WebAssembly`.

- **Runtime:** WAMR fast interpreter, plus trusted `.aot` modules at near-native speed (experimental, see [AOT](#aot)).
- **Wasm features:** SIMD128 (not on Windows, where WAMR's SIMDe backend is unsupported), tail calls, bulk memory, reference types and multi-value.
- **WASI preview 1:** a sandboxed shim. It has no files and no environment; stdout and stderr are forwarded to Lua, clocks and random are real, and unknown calls return `ENOSYS`.
- **Synchronous calls:** they run on the calling thread under a deadline, with no frame of latency.
- **Asynchronous calls:** each instance has its own worker thread, so a long job never blocks other instances.
- **Lua imports return values:** directly during synchronous calls, and through `poll` + `resolve` for worker calls.
- **Termination:** deadlines and `close` terminate running guest code (WAMR thread manager), so shutdown never waits on a runaway loop.

## Build

On x86_64 Linux, `nix build` puts the server and client DLLs for both Linux architectures in `result/lib/`. Select an architecture with `nix build .#linux64` or `nix build .#linux32`.

For a source build, use CMake 3.20 or newer and Ninja. The presets are `linux64`, `linux32`, `win64`, and `win32`. Use a matching MSVC developer shell on Windows or an x86 multilib toolchain for `linux32`.

```sh
cmake --preset linux64
cmake --build --preset linux64
```

### AOT

AOT is **experimental**: the loader is built in but no `.aot` module has been tested yet. AOT files are native code, so load them only from trusted sources (`allow_aot`).

This runtime keeps the host's signal handlers (`WAMR_DISABLE_HW_BOUND_CHECK`), so compile every module with both of these flags:

```sh
wamrc --bounds-checks=1 --enable-multi-thread -o module.aot module.wasm                  # x86_64
wamrc --bounds-checks=1 --enable-multi-thread --target=i386 -o module.aot module.wasm    # 32-bit
```

- Without `--bounds-checks=1`, 64-bit `wamrc` relies on hardware traps this runtime doesn't install, so out-of-bounds accesses corrupt the game process instead of trapping.
- Without `--enable-multi-thread`, the code never checks the suspend flags, so deadlines and `close` can't stop it.

### Tests

The Lua-free core (`src/core`) has its own tests with `.wat` fixtures (needs `wat2wasm` from wabt):

```sh
cmake -S . -B build/dev -G Ninja -DGM_WASM_TESTS=ON
cmake --build build/dev --target wasm_core_tests
./build/dev/wasm_core_tests            # or: ./build/dev/wasm_core_tests <test name>
```

## Lua protocol

`require "wasm"` sets the global `wasm`. Instances are integer ids. i64 values travel as decimal strings in both directions. Other numbers are Lua numbers.

| Function                                     | Result                                                                                            |
| -------------------------------------------- | ------------------------------------------------------------------------------------------------- |
| `version`                                    | `2`                                                                                               |
| `features()`                                 | `{ mode, aot, simd, wasi, tail_calls, exceptions, sync }`                                         |
| `load( bytes, imports_json, options_json )`  | `id`. Completes through `poll` with `"load", id, ok, info_json \| error`.                         |
| `call( id, export_index, deadline_ms, ... )` | `true, ...results`, `false, error`, or nothing when busy.                                         |
| `run( id, op, ... )`                         | Same as `call`, for memory and global operations.                                                 |
| `busy( id )`                                 | `true` while loading or while worker operations are queued (`call` / `run` would return nothing). |
| `submit( id, request, op, ... )`             | Queues `op` on the worker. Completes through `poll` with `"reply", id, request, ok, ...`.         |
| `poll()`                                     | The next message, or nothing.                                                                     |
| `resolve( token, ok, value \| error )`       | Answers a blocking `"import"` message.                                                            |
| `dispatcher( fn )`                           | `fn( id, import_index, ...args ) -> result` serves Lua imports during synchronous calls.          |
| `close( id )`                                | Terminates running code and frees the instance.                                                   |

`imports_json` has the shape `{ "module": { "name": "lua" | <number> } }`. `"lua"` marks a Lua function; a number is a constant result.

`options_json` accepts `allow_aot` (default `false`; AOT files are native code, so allow them only for trusted sources), `wasi` (default `true`) and `stack_size` (default 256 KiB).

The `info_json` from a load has the shape `{ "exports": [{ name, kind, params?, results? }], "imports": [{ module, name, params, results }] }`. Export and import indices are positions in these arrays, starting at 0.

Operations are written as `op, ...` after the id:

- `"call", export_index, deadline_ms, ...args`
- `"read", memory?, offset, length`
- `"write", memory?, offset, data`
- `"size", memory?`
- `"grow", memory?, pages`
- `"get", global`
- `"set", global, value`

The messages `poll` returns:

- `"load", id, ok, info | error`
- `"reply", id, request, ok, ...values | data | error`
- `"import", id, token, import_index, ...args`. Token `0` is a notification for an import without results, so there's nothing to resolve.
- `"output", id, fd, text`

Lua imports called on a worker thread block that worker until Lua answers from `poll`. Imports called while a module's start function runs can't reach Lua, because the module isn't described yet.
