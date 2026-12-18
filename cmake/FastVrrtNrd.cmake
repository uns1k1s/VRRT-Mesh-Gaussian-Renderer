include_guard(GLOBAL)
include(FetchContent)

# This is the NRD 4.18.0 revision used by the FastVRRT REBLUR extensions.
set(FASTVRRT_NRD_REVISION 8f12a22fc90e6a3c7f5da4c9c3103633c842963a)
set(FASTVRRT_NRD_PROVIDER AUTO CACHE STRING "NRD provider (AUTO, PREBUILT, FETCH)")
set_property(CACHE FASTVRRT_NRD_PROVIDER PROPERTY STRINGS AUTO PREBUILT FETCH)

set(NRD_ROOT "${FASTVRRT_SDK}/external/NRD" CACHE PATH "Prebuilt NRD source tree")
set(NRI_ROOT "${FASTVRRT_SDK}/NRI" CACHE PATH "Prebuilt NRI source tree")
set(NRD_LIBRARY_DIR "${FASTVRRT_SDK}/lib" CACHE PATH "Prebuilt NRD and NRI libraries")
set(FASTVRRT_REBLUR_DIR "${FASTVRRT_SDK}/denoiser/minimal")
set(nrd_libraries NRD NRI NRI_D3D12 NRI_Shared NRI_Validation ShaderMakeBlob)

function(fastvrrt_import_nrd)
    foreach(lib IN LISTS nrd_libraries)
        add_library(${lib}_external STATIC IMPORTED)
        set_target_properties(${lib}_external PROPERTIES
            IMPORTED_LOCATION "${NRD_LIBRARY_DIR}/Release/${lib}.lib"
            IMPORTED_LOCATION_DEBUG "${NRD_LIBRARY_DIR}/Debug/${lib}.lib")
        target_link_libraries(renderer_runtime PRIVATE ${lib}_external)
    endforeach()
    target_include_directories(renderer_runtime PRIVATE "${NRI_ROOT}/Include")
endfunction()

function(fastvrrt_fetch_nrd)
    find_package(Git REQUIRED)
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    if(NOT EXISTS "${DXC_DIR}/bin/dxc.exe")
        message(FATAL_ERROR "NRD FETCH requires ${DXC_DIR}/bin/dxc.exe")
    endif()

    set(NRD_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
    set(NRD_NRI ON CACHE BOOL "" FORCE)
    set(NRD_EMBEDS_DXIL_SHADERS ON CACHE BOOL "" FORCE)
    set(NRD_EMBEDS_DXBC_SHADERS OFF CACHE BOOL "" FORCE)
    set(NRD_EMBEDS_SPIRV_SHADERS OFF CACHE BOOL "" FORCE)
    set(NRD_NORMAL_ENCODING 2 CACHE STRING "" FORCE)
    set(NRD_ROUGHNESS_ENCODING 1 CACHE STRING "" FORCE)
    set(NRI_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
    set(NRI_ENABLE_D3D12_SUPPORT ON CACHE BOOL "" FORCE)
    set(NRI_ENABLE_D3D11_SUPPORT OFF CACHE BOOL "" FORCE)
    set(NRI_ENABLE_VK_SUPPORT OFF CACHE BOOL "" FORCE)
    set(NRI_ENABLE_VALIDATION_SUPPORT ON CACHE BOOL "" FORCE)
    set(SHADERMAKE_FIND_DXC OFF CACHE BOOL "" FORCE)
    set(SHADERMAKE_DXC_PATH "${DXC_DIR}/bin/dxc.exe" CACHE FILEPATH "" FORCE)

    # The bootstrap verifies the exact source archives before FetchContent configures them.
    foreach(dep IN ITEMS nri mathlib nvtx amdags nvapi d3d12ma agilitysdk shadermake)
        string(TOUPPER "${dep}" upper)
        set(path "${FASTVRRT_SDK}/sources/${dep}")
        if(dep STREQUAL "shadermake")
            set(path "${FASTVRRT_SDK}/sources/nrd_shadermake")
        endif()
        if(IS_DIRECTORY "${path}")
            set(FETCHCONTENT_SOURCE_DIR_${upper} "${path}" CACHE PATH "Pinned ${dep}" FORCE)
        endif()
    endforeach()
    set(NRD_SHADERS_PATH "${CMAKE_CURRENT_BINARY_DIR}/vrrt-sdk/stock" CACHE PATH "" FORCE)
    FetchContent_Declare(nrd
        GIT_REPOSITORY "https://github.com/NVIDIA-RTX/NRD.git"
        GIT_TAG ${FASTVRRT_NRD_REVISION}
        GIT_SUBMODULES ""
        PATCH_COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/EmbedNrdSymbols.cmake"
        GIT_CONFIG core.autocrlf=false)
    FetchContent_MakeAvailable(nrd)
    foreach(lib IN LISTS nrd_libraries)
        if(NOT TARGET ${lib})
            message(FATAL_ERROR "The pinned NRD build did not provide ${lib}")
        endif()
    endforeach()
    get_target_property(math_root MathLib SOURCE_DIR)
    FetchContent_GetProperties(nri SOURCE_DIR nri_root)
    if(NOT EXISTS "${nri_root}/Include/NRI.h")
        message(FATAL_ERROR "Missing NRI headers from the NRD dependency build")
    endif()
    target_include_directories(renderer_runtime PRIVATE "${nri_root}/Include")
    # Keep NRI compiler policy local to its targets, as in PREBUILT.
    foreach(lib IN LISTS nrd_libraries)
        target_link_libraries(renderer_runtime PRIVATE "$<LINK_ONLY:${lib}>")
    endforeach()

    # The generated C++ lookup table needs the compiled permutation hashes at configure time.
    set(output "${CMAKE_CURRENT_BINARY_DIR}/vrrt-sdk/minimal")
    set(builder "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools/vrrt/build_minimal_reblur.py")
    file(GLOB_RECURSE math_headers CONFIGURE_DEPENDS "${math_root}/*.hlsli" "${math_root}/Guts/*")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${builder}" "${FASTVRRT_REBLUR_PATCH}" ${math_headers}
        "${DXC_DIR}/bin/dxc.exe" "${DXC_DIR}/bin/dxcompiler.dll" "${DXC_DIR}/bin/dxil.dll")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${builder}" --sdk "${FASTVRRT_SDK}"
                --nrd "${nrd_SOURCE_DIR}" --mathlib "${math_root}" --output "${output}"
                --patch "${FASTVRRT_REBLUR_PATCH}" --git "${GIT_EXECUTABLE}"
                --revision "${FASTVRRT_NRD_REVISION}"
        COMMAND_ERROR_IS_FATAL ANY)
    set(NRD_ROOT "${nrd_SOURCE_DIR}" PARENT_SCOPE)
    set(FASTVRRT_REBLUR_DIR "${output}" PARENT_SCOPE)
endfunction()

string(TOUPPER "${FASTVRRT_NRD_PROVIDER}" provider)
if(NOT provider MATCHES "^(AUTO|PREBUILT|FETCH)$")
    message(FATAL_ERROR "FASTVRRT_NRD_PROVIDER must be AUTO, PREBUILT or FETCH")
endif()
if(provider STREQUAL "AUTO")
    if(EXISTS "${NRD_ROOT}/Include/NRD.h" OR EXISTS "${NRD_LIBRARY_DIR}/Release/NRD.lib")
        set(provider PREBUILT)
    else()
        set(provider FETCH)
    endif()
endif()

message(STATUS "FastVRRT NRD 4.18.0 provider: ${provider}")
if(provider STREQUAL "FETCH")
    if(NOT EXISTS "${FASTVRRT_REBLUR_PATCH}")
        message(FATAL_ERROR "FETCH requires the FastVRRT REBLUR edits. See docs/Notices.md.")
    endif()
    fastvrrt_fetch_nrd()
else()
    set(required "${NRD_ROOT}/Include/NRD.h" "${NRD_ROOT}/Shaders/NRDConfig.hlsli"
        "${NRD_ROOT}/Integration/NRDIntegration.hpp" "${NRI_ROOT}/Include/NRI.h"
        "${FASTVRRT_REBLUR_DIR}/manifest.json")
    foreach(lib IN LISTS nrd_libraries)
        list(APPEND required "${NRD_LIBRARY_DIR}/Release/${lib}.lib" "${NRD_LIBRARY_DIR}/Debug/${lib}.lib")
    endforeach()
    foreach(path IN LISTS required)
        if(NOT EXISTS "${path}")
            message(FATAL_ERROR "Incomplete prebuilt NRD SDK. Missing ${path}. To rebuild use -DFASTVRRT_NRD_PROVIDER=FETCH.")
        endif()
    endforeach()
    fastvrrt_import_nrd()
endif()

set(nrd_integration_source "${NRD_ROOT}/Integration/NRDIntegration.hpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${nrd_integration_source}")
file(READ "${nrd_integration_source}" nrd_integration)
include("${CMAKE_CURRENT_LIST_DIR}/../tools/vrrt/NativeReblurIntegration.cmake")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/vrrt-sdk/VrrtNrdIntegration.hpp"
    CONTENT "${nrd_integration}" @ONLY)
target_sources(renderer_runtime PRIVATE src/renderer/denoising/NrdBridge.cpp)
target_include_directories(renderer_runtime PRIVATE "${NRD_ROOT}/Include" "${NRD_ROOT}/Integration"
    "${CMAKE_CURRENT_BINARY_DIR}/vrrt-sdk")
target_compile_definitions(renderer_runtime PRIVATE NRD_STATIC_LIBRARY=1 NRI_STATIC_LIBRARY=1)
target_compile_definitions(renderer_runtime PUBLIC ENABLE_NRD=1 NRD_SHADER_INCLUDE_DIR="external/NRD/Shaders")

