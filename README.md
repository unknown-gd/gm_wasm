# gm_wasm

Native `WebAssembly` backend for Garry’s Mod servers and clients ([WAMR](https://github.com/bytecodealliance/wasm-micro-runtime)), used by Dreamwork's `std.WebAssembly`.

- **Runtime:** WAMR fast interpreter, plus trusted `.aot` modules on Linux (see [AOT](#aot)).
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

Linux builds accept precompiled `.aot` modules (`GM_WASM_AOT`, on by default there, `features().aot`). An instance loads one only with `allow_aot`. AOT code ran 15 to 20 times faster than the interpreter.

Compile modules with the flake's `wamrc` (`nix build .#wamrc`) and these flags:

```sh
wamrc --target=x86_64 --opt-level=3 --bounds-checks=1 --stack-bounds-checks=1 --enable-multi-thread -o module.aot module.wasm
```

- **Use the patched `wamrc`.** Stock `wamrc` emits the terminate checks only for modules with shared memory, which this runtime doesn't support, so its code ignores deadlines and `close` or shutdown waits forever on a runaway loop. `patches/wamrc-host.patch` emits them for every module (`--enable-multi-thread`), and lets exported memory grow from the host like the runtime's loader does. The flake builds it from the pinned WAMR, because AOT code depends on the runtime's exact version. It also calls every import through the runtime: stock `wamrc` calls the WASI functions of its own libc directly, which crashes here.
- **Load trusted files only.** `.aot` files are native code, and the runtime can't verify how they were compiled. Without `--bounds-checks=1`, out-of-bounds accesses corrupt the game process instead of trapping. Without `--stack-bounds-checks=1`, runaway recursion overflows the native stack.
- **One file per architecture.** Use `--target=i386` for `linux32`. Mismatched files fail to load.
- **No Windows.** WAMR's AOT loader doesn't compile under MSVC with the DLL runtime (C2099).

With `-DGM_WASM_TESTS=ON` and that `wamrc` on `PATH`, the tests also build `.aot` fixtures. They check deadlines, `terminate`, out-of-bounds and stack overflow traps.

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

`options_json` accepts `allow_aot` (default `false`; only meaningful in a `GM_WASM_AOT` build), `wasi` (default `true`) and `stack_size` (default 256 KiB).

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
