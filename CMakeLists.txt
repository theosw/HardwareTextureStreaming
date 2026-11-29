cmake_minimum_required(VERSION 3.21)

project(
    SkyrimTiledTextures
    VERSION 0.1.0
    LANGUAGES C CXX
)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

option(STT_BUILD_TESTS "Build Catch2 unit and D3D11 GPU integration tests" ON)
option(STT_BUILD_PLUGIN "Build the SKSE plugin DLL" ON)

find_package(spdlog CONFIG REQUIRED)
find_path(STT_SIMPLEINI_INCLUDE_DIR SimpleIni.h REQUIRED)
find_package(directxmath CONFIG REQUIRED)

# ---------------------------------------------------------------------------
# Pure + D3D11.2 core library (no Skyrim dependency; fully unit & GPU tested)
# ---------------------------------------------------------------------------
add_library(SkyrimTiledTexturesCore STATIC
    src/core/BsaIndex.h
    src/core/BsaIndex.cpp
    src/core/Config.h
    src/core/Config.cpp
    src/core/DDSParser.h
    src/core/DDSParser.cpp
    src/core/DDSReader.h
    src/core/DDSReader.cpp
    src/core/GpuMemory.h
    src/core/LoadPathCache.h
    src/core/LoadPathCache.cpp
    src/core/TexelDensity.h
    src/core/TexelDensity.cpp
    src/core/TilePool.h
    src/core/TilePool.cpp
    src/core/TiledTextureManager.h
    src/core/TiledTextureManager.cpp
)

target_include_directories(SkyrimTiledTexturesCore
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${STT_SIMPLEINI_INCLUDE_DIR}"
)

target_compile_definitions(SkyrimTiledTexturesCore
    PUBLIC
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
)

target_link_libraries(SkyrimTiledTexturesCore
    PUBLIC
        spdlog::spdlog
        Microsoft::DirectXMath
        d3d11
        dxgi
        dxguid
)

if(MSVC)
    target_compile_options(SkyrimTiledTexturesCore PRIVATE /MP /W4 /permissive- /Zc:__cplusplus /utf-8)
endif()

# ---------------------------------------------------------------------------
# SKSE plugin DLL (Skyrim SE 1.5.97 + AE 1.6.x via CommonLibSSE-NG)
# ---------------------------------------------------------------------------
if(STT_BUILD_PLUGIN)
    add_compile_definitions(SKYRIM)
    set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SKSE_SUPPORT_XBYAK ON CACHE BOOL "" FORCE)

    set(STT_COMMONLIBSSE_NG_DIR
        "${CMAKE_CURRENT_SOURCE_DIR}/.dependencies/CommonLibSSE-NG"
        CACHE PATH
        "Path to CommonLibSSE-NG checkout"
    )
    if(NOT EXISTS "${STT_COMMONLIBSSE_NG_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "CommonLibSSE-NG not found at '${STT_COMMONLIBSSE_NG_DIR}'. Set STT_COMMONLIBSSE_NG_DIR or TRP_DEPENDENCY_ROOT.")
    endif()

    include(cmake/Detours.cmake)
    add_subdirectory("${STT_COMMONLIBSSE_NG_DIR}" CommonLibSSE EXCLUDE_FROM_ALL)

    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/Plugin.h.in"
        "${CMAKE_CURRENT_BINARY_DIR}/cmake/Plugin.h"
        @ONLY
    )

    add_library(SkyrimTiledTextures SHARED
        src/skse/BSResourceHooks.h
        src/skse/BSResourceHooks.cpp
        src/skse/D3D11Hooks.h
        src/skse/D3D11Hooks.cpp
        src/skse/MenuIntegration.h
        src/skse/MenuIntegration.cpp
        src/skse/SceneScanner.h
        src/skse/SceneScanner.cpp
        src/skse/SkyrimDDSReader.h
        src/skse/SkyrimDDSReader.cpp
        src/skse/Plugin.cpp
        "${CMAKE_CURRENT_BINARY_DIR}/cmake/Plugin.h"
    )

    target_precompile_headers(SkyrimTiledTextures PRIVATE include/PCH.h)

    target_include_directories(SkyrimTiledTextures
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_BINARY_DIR}/cmake"
    )

    target_link_libraries(SkyrimTiledTextures
        PRIVATE
            SkyrimTiledTexturesCore
            CommonLibSSE::CommonLibSSE
            STTDetours
            spdlog::spdlog
            d3d11
            dxgi
    )

    if(MSVC)
        target_compile_options(SkyrimTiledTextures PRIVATE /MP /W4 /permissive- /Zc:__cplusplus /utf-8 /arch:AVX)
        target_link_options(SkyrimTiledTextures PRIVATE
            "$<$<CONFIG:DEBUG>:/INCREMENTAL;/OPT:NOREF;/OPT:NOICF>"
            "$<$<CONFIG:RELEASE>:/LTCG;/INCREMENTAL:NO;/OPT:REF;/OPT:ICF;/DEBUG:FULL>")
    endif()

    set_target_properties(SkyrimTiledTextures PROPERTIES
        INTERPROCEDURAL_OPTIMIZATION ON
        INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF
    )

    add_custom_command(TARGET SkyrimTiledTextures POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/stage/SKSE/Plugins"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:SkyrimTiledTextures>"
            "${CMAKE_BINARY_DIR}/stage/SKSE/Plugins/$<TARGET_FILE_NAME:SkyrimTiledTextures>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/SkyrimTiledTextures.ini"
            "${CMAKE_BINARY_DIR}/stage/SKSE/Plugins/SkyrimTiledTextures.ini"
        COMMENT "Staging SkyrimTiledTextures SKSE plugin package"
    )
endif()

# ---------------------------------------------------------------------------
# Catch2 unit tests + real D3D11.2 GPU tiled-resource integration tests
# ---------------------------------------------------------------------------
if(STT_BUILD_TESTS)
    enable_testing()
    find_package(Catch2 3 CONFIG REQUIRED)

    add_executable(SkyrimTiledTexturesTests
        tests/DDSParserTests.cpp
        tests/LoadPathCacheTests.cpp
        tests/TexelDensityTests.cpp
        tests/TilePoolTests.cpp
        tests/ConfigTests.cpp
        tests/D3D11TiledIntegrationTests.cpp
    )

    target_link_libraries(SkyrimTiledTexturesTests
        PRIVATE
            SkyrimTiledTexturesCore
            Catch2::Catch2WithMain
            d3dcompiler
    )

    if(MSVC)
        target_compile_options(SkyrimTiledTexturesTests PRIVATE /MP /W4 /permissive- /Zc:__cplusplus /utf-8)
    endif()

    add_test(NAME SkyrimTiledTexturesTests COMMAND SkyrimTiledTexturesTests)
endif()
