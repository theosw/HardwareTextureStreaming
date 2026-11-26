set(STT_DETOURS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.dependencies/detours" CACHE PATH
    "Nukem9/Detours source checkout")

if(NOT EXISTS "${STT_DETOURS_DIR}/detours/HideStaticLibSymbols.c")
    message(FATAL_ERROR "Detours source missing at '${STT_DETOURS_DIR}'. Set STT_DETOURS_DIR or TRP_DEPENDENCY_ROOT.")
endif()

add_library(STTDetours STATIC
    "${STT_DETOURS_DIR}/detours/Detours.cpp"
    "${STT_DETOURS_DIR}/detours/Detours64.cpp"
    "${STT_DETOURS_DIR}/detours/HideStaticLibSymbols.c"
)
target_compile_features(STTDetours PRIVATE cxx_std_17)
target_include_directories(STTDetours
    PUBLIC "${STT_DETOURS_DIR}"
    PRIVATE
        "${STT_DETOURS_DIR}/detours/zydis/msvc"
        "${STT_DETOURS_DIR}/detours/zydis/src"
        "${STT_DETOURS_DIR}/detours/zydis/include"
        "${STT_DETOURS_DIR}/detours/zydis/dependencies/zycore/include"
)
target_compile_definitions(STTDetours PRIVATE ZYDIS_STATIC_DEFINE WIN32 _LIB)
set_target_properties(STTDetours PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF)
if(MSVC)
    target_compile_options(STTDetours PRIVATE /W3 /Z7)
endif()
