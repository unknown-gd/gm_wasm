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
FetchContent_MakeAvailable(wamr json)
add_subdirectory(src/engine)

add_library(wasm_objects OBJECT src/wasm.cpp)
target_compile_features(wasm_objects PUBLIC cxx_std_17)
target_include_directories(wasm_objects PRIVATE "${json_SOURCE_DIR}/single_include")
target_link_libraries(wasm_objects PUBLIC wamr_vm ${CMAKE_DL_LIBS})
set_target_properties(wasm_objects PROPERTIES
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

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
