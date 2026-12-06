# gm_wasm

Native `WebAssembly` backend for Garry’s Mod servers and clients.

## Build

On x86_64 Linux, `nix build` puts the server and client DLLs for both Linux architectures in `result/lib/`. Select an architecture with `nix build .#linux64` or `nix build .#linux32`.

For a source build, use CMake 3.20 or newer and Ninja. The presets are `linux64`, `linux32`, `win64`, and `win32`. Use a matching MSVC developer shell on Windows or an x86 multilib toolchain for `linux32`.

```sh
cmake --preset linux64
cmake --build --preset linux64
```
