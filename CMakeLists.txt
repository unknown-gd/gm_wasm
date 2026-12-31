cmake_minimum_required(VERSION 3.20)
project(gmsv_wasm LANGUAGES C CXX ASM)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

include(FetchContent)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(WIN32)
    set(platform win)
else()
    set(platform linux)
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(bits 64)
else()
    set(bits 32)
endif()

set(target "${platform}${bits}")

if(DEFINED GM_WASM_TARGET AND NOT GM_WASM_TARGET STREQUAL target)
    message(FATAL_ERROR "Preset requests ${GM_WASM_TARGET}, but the toolchain builds ${target}")
endif()

set(suffix "${target}")

if(target STREQUAL linux32)
    set(suffix linux)
endif()

FetchContent_Declare(wamr
    URL https://codeload.github.com/bytecodealliance/wasm-micro-runtime/tar.gz/0fa421193212b3fb45c7f59ec53662cc2851fcc7
    URL_HASH SHA256=b88e781ec4b27fc568de0f758a87dd1be13e8b275efaa32bcf9d5046493dc9e7
    SOURCE_SUBDIR unused)

FetchContent_Declare(json
    URL https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0
    URL_HASH SHA256=4b92eb0c06d10683f7447ce9406cb97cd4b453be18d7279320f7b2f025c10187
    SOURCE_SUBDIR unused)

# WAMR's simde.cmake declares a git checkout of the same tag; the first declaration wins.
FetchContent_Declare(simde
    URL https://codeload.github.com/simd-everywhere/simde/tar.gz/refs/tags/v0.8.2
    URL_HASH SHA256=ed2a3268658f2f2a9b5367628a85ccd4cf9516460ed8604eed369653d49b25fb)

FetchContent_MakeAvailable(wamr json)

# Trusted `.aot` modules (Linux only): compile them with the flake's patched `wamrc`, see README.
if(WIN32)
    set(aot_default OFF)
else()
    set(aot_default ON)
endif()

option(GM_WASM_AOT "Accept trusted .aot modules from the patched wamrc (Linux only, see README)" ${aot_default})
add_subdirectory(src/engine)

option(GM_WASM_TESTS "Build the Lua-free core tests (needs wat2wasm)" OFF)

# Lua-free core: loading, calls with deadlines, memory, globals, WASI shim.
add_library(wasm_core STATIC src/core/engine.cpp)

target_compile_features(wasm_core PUBLIC cxx_std_17)
target_include_directories(wasm_core PUBLIC src/core)
target_link_libraries(wasm_core PUBLIC wamr_vm ${CMAKE_DL_LIBS})

set_target_properties(wasm_core PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

add_library(wasm_objects OBJECT src/wasm.cpp)

target_include_directories(wasm_objects PRIVATE "${json_SOURCE_DIR}/single_include")
target_link_libraries(wasm_objects PUBLIC wasm_core)

set_target_properties(wasm_objects PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

if(GM_WASM_TESTS)
    find_program(WAT2WASM wat2wasm REQUIRED)
    file(GLOB fixtures CONFIGURE_DEPENDS tests/core/fixtures/*.wat)

    set(fixture_outputs)

    foreach(wat IN LISTS fixtures)
        get_filename_component(stem "${wat}" NAME_WE)
        set(out "${CMAKE_CURRENT_BINARY_DIR}/fixtures/${stem}.wasm")

        add_custom_command(OUTPUT "${out}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/fixtures"
            COMMAND "${WAT2WASM}" --enable-tail-call "${wat}" -o "${out}"
            DEPENDS "${wat}")

        list(APPEND fixture_outputs "${out}")
    endforeach()

    # Optional AOT fixtures: wamrc must match the pinned WAMR (AOT format version).
    find_program(WAMRC wamrc)

    if(GM_WASM_AOT AND WAMRC AND NOT WIN32)
        if(CMAKE_SIZEOF_VOID_P EQUAL 4)
            set(aot_target --target=i386)
        else()
            set(aot_target --target=x86_64)
        endif()

        foreach(stem basic imports wasi)
            set(wasm "${CMAKE_CURRENT_BINARY_DIR}/fixtures/${stem}.wasm")
            set(out "${CMAKE_CURRENT_BINARY_DIR}/fixtures/${stem}.aot")

            add_custom_command(OUTPUT "${out}"
                COMMAND "${WAMRC}" ${aot_target} --bounds-checks=1 --stack-bounds-checks=1 --enable-multi-thread -o "${out}" "${wasm}"
                DEPENDS "${wasm}")

            list(APPEND fixture_outputs "${out}")
        endforeach()

        set(aot_fixtures 1)
    else()
        set(aot_fixtures 0)
    endif()

    add_custom_target(wasm_fixtures DEPENDS ${fixture_outputs})
    file(GLOB test_sources CONFIGURE_DEPENDS tests/core/*.cpp)

    add_executable(wasm_core_tests ${test_sources})
    add_dependencies(wasm_core_tests wasm_fixtures)

    target_compile_definitions(wasm_core_tests PRIVATE
        GM_WASM_FIXTURE_DIR="${CMAKE_CURRENT_BINARY_DIR}/fixtures"
        GM_WASM_AOT_FIXTURES=${aot_fixtures})

    target_link_libraries(wasm_core_tests PRIVATE wasm_core)
    enable_testing()

    add_test(NAME wasm_core COMMAND wasm_core_tests)
endif()

function(add_wasm_module module prefix)
    add_library(${module} MODULE src/lua_api.cpp)

    target_compile_definitions(${module} PRIVATE GM_WASM_TARGET_${target}
        GMOD_CLIENT_MODULE=$<STREQUAL:${prefix},gmcl>)

    target_link_libraries(${module} PRIVATE wasm_objects)

    set_target_properties(${module} PROPERTIES PREFIX "" OUTPUT_NAME "${prefix}_wasm_${suffix}" SUFFIX ".dll"
        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

    if(UNIX)
        target_link_options(${module} PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:-z,noexecstack")
    endif()

    install(TARGETS ${module} DESTINATION lib)
endfunction()

add_wasm_module(wasm gmsv)
add_wasm_module(wasm_client gmcl)
