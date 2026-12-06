if(WIN32)
    set(WAMR_BUILD_PLATFORM windows)
else()
    set(WAMR_BUILD_PLATFORM linux)
endif()

set(WAMR_ROOT_DIR "${wamr_SOURCE_DIR}")
set(WAMR_BUILD_INTERP 1)
set(WAMR_BUILD_FAST_INTERP 1)
set(WAMR_BUILD_BULK_MEMORY 1)
set(WAMR_BUILD_REF_TYPES 1)
set(WAMR_DISABLE_HW_BOUND_CHECK 1)
set(WAMR_BUILD_INSTRUCTION_METERING 1)

include("${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake")

# WAMR folds memory into a single fixed-size page if the guest contains no
# memory.grow instruction. Exported memory can also grow through Dreamwork.
set(loader "${IWASM_DIR}/interpreter/wasm_loader.c")
file(READ "${loader}" loader_source)

string(REPLACE "if (!module->possible_memory_grow) {"
    "if (!module->possible_memory_grow && !module->export_count) {"
    loader_source "${loader_source}")

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/host_memory_loader.c" "${loader_source}")
list(FILTER WAMR_RUNTIME_LIB_SOURCE EXCLUDE REGEX "/wasm_loader\\.c$")
list(APPEND WAMR_RUNTIME_LIB_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/host_memory_loader.c")

include_directories("${IWASM_DIR}/interpreter")
add_library(wamr_vm STATIC ${WAMR_RUNTIME_LIB_SOURCE})
target_include_directories(wamr_vm INTERFACE "${WAMR_ROOT_DIR}/core/iwasm/include")

if(WIN32)
    # WAMR's Windows headers default to DLL annotations. Both GMod modules
    # embed this static library, so compile its sources and callers without them.
    target_compile_definitions(wamr_vm PUBLIC WASM_RUNTIME_API_EXTERN= WASM_API_EXTERN=)
    target_link_libraries(wamr_vm PRIVATE ws2_32 ntdll)
else()
    target_link_libraries(wamr_vm PRIVATE m pthread)
endif()
