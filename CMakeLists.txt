cmake_minimum_required(VERSION 3.21)
project(AsyncShaderStartup VERSION 1.0.1 LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "AsyncShaderStartup requires 64-bit x86-64 (AMD64) builds.")
endif()

option(ASS_BUILD_TESTS "Build automated C++ unit and D3D11 WARP GPU tests" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    # Static CRT (/MT) keeps the SKSE DLL self-contained with zero VC++ redistributable surprises.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

function(ass_apply_compiler_flags target)
    if(MSVC)
        target_compile_options(${target} PRIVATE
            /W4 /WX /permissive- /Zc:preprocessor /Zi
            $<$<CONFIG:Release>:/O2>
        )
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        target_link_options(${target} PRIVATE
            /DEBUG
            /PDBALTPATH:%_PDB%
            $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>
        )
    endif()
endfunction()

# ---- Reusable static core libraries (also linked directly by tests) ----
add_library(ass_async_ps_core STATIC
    src/async_pixel_shader/async_pixel_shader.cpp
)
target_include_directories(ass_async_ps_core PUBLIC src)
target_link_libraries(ass_async_ps_core PUBLIC ole32 shell32)
ass_apply_compiler_flags(ass_async_ps_core)

add_library(ass_nvapi_drs_core STATIC
    src/nvapi_drs_pool/drs_pool_core.cpp
    src/nvapi_drs_pool/nvapi_drs_pool.cpp
)
target_include_directories(ass_nvapi_drs_core PUBLIC src)
target_link_libraries(ass_nvapi_drs_core PUBLIC ole32 shell32)
ass_apply_compiler_flags(ass_nvapi_drs_core)

add_library(ass_compiler_cache_core STATIC
    src/d3d_compiler_cache/blob_disk_cache.cpp
    src/d3d_compiler_cache/d3d_compiler_cache.cpp
)
target_include_directories(ass_compiler_cache_core PUBLIC src)
target_link_libraries(ass_compiler_cache_core PUBLIC bcrypt ole32 shell32)
ass_apply_compiler_flags(ass_compiler_cache_core)

# ---- Main SKSE DLL: AsyncShaderStartup.dll ----
add_library(AsyncShaderStartup SHARED
    src/entry.cpp
)
target_link_libraries(AsyncShaderStartup PRIVATE
    ass_async_ps_core
    ass_nvapi_drs_core
    ass_compiler_cache_core
    bcrypt
    ole32
    shell32
)
ass_apply_compiler_flags(AsyncShaderStartup)

# ---- Automated CTest + real D3D11 WARP GPU test suite ----
if(ASS_BUILD_TESTS)
    enable_testing()

    add_executable(test_async_pixel_shader_warp tests/test_async_pixel_shader_warp.cpp)
    target_link_libraries(test_async_pixel_shader_warp PRIVATE ass_async_ps_core d3d11 d3dcompiler)
    ass_apply_compiler_flags(test_async_pixel_shader_warp)
    add_test(NAME test_async_pixel_shader_warp COMMAND test_async_pixel_shader_warp)

    add_executable(test_nvapi_drs_pool tests/test_nvapi_drs_pool.cpp)
    target_link_libraries(test_nvapi_drs_pool PRIVATE ass_nvapi_drs_core)
    ass_apply_compiler_flags(test_nvapi_drs_pool)
    add_test(NAME test_nvapi_drs_pool COMMAND test_nvapi_drs_pool)

    add_executable(test_d3d_compiler_cache tests/test_d3d_compiler_cache.cpp)
    target_link_libraries(test_d3d_compiler_cache PRIVATE ass_compiler_cache_core d3dcompiler bcrypt)
    ass_apply_compiler_flags(test_d3d_compiler_cache)
    add_test(NAME test_d3d_compiler_cache COMMAND test_d3d_compiler_cache)
endif()
