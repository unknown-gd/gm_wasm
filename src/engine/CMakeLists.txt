if(WIN32)
    set(WAMR_BUILD_PLATFORM windows)
else()
    set(WAMR_BUILD_PLATFORM linux)
endif()

set(WAMR_ROOT_DIR "${wamr_SOURCE_DIR}")
set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_FAST_INTERP 1)

# Trusted `.aot` modules (wamrc output, GM_WASM_AOT), accepted only with `allow_aot`:
# - stock wamrc only emits the terminate checks for modules with shared memory, so deadlines and
#   `close` cannot stop its AOT code (aot_emit_control.c, check_suspend_flags): use the flake's
#   `wamrc`, patched by patches/wamrc-host.patch;
# - `.aot` files are unverifiable native code (bounds checks are a compile-time choice).
# Not on Windows: WAMR's AOT symbol table takes the addresses of CRT math functions in a static
# initializer, which MSVC rejects in C with the DLL runtime (/MD, `__declspec(dllimport)`): C2099.
if(GM_WASM_AOT AND NOT WIN32)
    set(WAMR_BUILD_AOT 1)
else()
    set(WAMR_BUILD_AOT 0)
endif()

set(WAMR_BUILD_BULK_MEMORY 1)
set(WAMR_BUILD_REF_TYPES 1)
set(WAMR_BUILD_TAIL_CALL 1)

# The thread manager carries the suspend flags `wasm_runtime_terminate` needs to stop a running
# call (deadlines, shutdown). Without it a guest loop can only be stopped by instruction metering.
set(WAMR_BUILD_THREAD_MGR 1)

# WASI is served by the core shim (no files, no environment), the same on every platform.
set(WAMR_BUILD_LIBC_WASI 0)
set(WAMR_BUILD_LIBC_BUILTIN 0)

# Keep the host's signal handlers: GMod / srcds install their own.
set(WAMR_DISABLE_HW_BOUND_CHECK 1)

# SIMD in the fast interpreter is implemented with SIMDe, which WAMR does not support on Windows.
if(WIN32)
    set(WAMR_BUILD_SIMD 0)
else()
    set(WAMR_BUILD_SIMD 1)
    set(WAMR_BUILD_LIB_SIMDE 1)
endif()

include("${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")

# WAMR folds memory into a single fixed-size page if the guest contains no
# memory.grow instruction. Exported memory can also grow through Dreamwork.
set(loader "${IWASM_DIR}/interpreter/wasm_loader.c")
file(READ "${loader}" loader_source)
set(grow_check "if (!module->possible_memory_grow) {")
string(FIND "${loader_source}" "${grow_check}" grow_check_at)

if(grow_check_at EQUAL -1)
    message(FATAL_ERROR "wasm_loader.c no longer contains '${grow_check}', update the exported memory patch")
endif()

string(REPLACE "${grow_check}"
    "if (!module->possible_memory_grow && !module->export_count) {"
    loader_source "${loader_source}")

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/host_memory_loader.c" "${loader_source}")
list(FILTER WAMR_RUNTIME_LIB_SOURCE EXCLUDE REGEX "/wasm_loader\\.c$")
list(APPEND WAMR_RUNTIME_LIB_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/host_memory_loader.c")

include_directories("${IWASM_DIR}/interpreter")
add_library(wamr_vm STATIC ${WAMR_RUNTIME_LIB_SOURCE})
target_include_directories(wamr_vm INTERFACE "${WAMR_ROOT_DIR}/core/iwasm/include")

# What the core reports through `features()`.
target_compile_definitions(wamr_vm INTERFACE
    GM_WASM_AOT=${WAMR_BUILD_AOT}
    GM_WASM_SIMD=${WAMR_BUILD_SIMD}
    GM_WASM_TAIL_CALL=${WAMR_BUILD_TAIL_CALL})

if(WIN32)
    # WAMR's Windows headers default to DLL annotations. Both GMod modules
    # embed this static library, so compile its sources and callers without them.
    target_compile_definitions(wamr_vm PUBLIC WASM_RUNTIME_API_EXTERN= WASM_API_EXTERN=)
    target_link_libraries(wamr_vm PRIVATE ws2_32 ntdll)
else()
    target_link_libraries(wamr_vm PRIVATE m pthread)
endif()
