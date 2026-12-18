cmake_minimum_required(VERSION 3.26)

# Keep compiler detection and compilation in the same diagnostic language.
set(ENV{VSLANG} 1033)
unset(CMAKE_CL_SHOWINCLUDES_PREFIX CACHE)

project(FastVRRT LANGUAGES CXX)
set(FASTVRRT_SDK "$ENV{FASTVRRT_SDK}" CACHE PATH "FastVRRT dependency root (see docs/Dependencies.md)")
if(NOT EXISTS "${FASTVRRT_SDK}/third_party/dxc/bin/dxcompiler.dll")
    message(FATAL_ERROR "Set FASTVRRT_SDK to the dependency directory. See docs/Dependencies.md.")
endif()
set(THIRD "${FASTVRRT_SDK}/third_party")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "This project requires Windows + MSVC")
endif()

set(BUILD_TESTING OFF CACHE BOOL "Build dependency tests" FORCE)
set(DXHEADERS_BUILD_TEST OFF CACHE BOOL "Build DirectX header tests" FORCE)
set(DXHEADERS_BUILD_GOOGLE_TEST OFF CACHE BOOL "Build DirectX Google tests" FORCE)

# Configure offline using the pinned DirectX headers, DirectXMath and DXC in third_party.

add_subdirectory("${THIRD}/directx-headers" directx-headers EXCLUDE_FROM_ALL)


set(DIRECTXMATH_INCLUDE_DIR "${THIRD}/directxmath/Inc")
if(NOT EXISTS "${DIRECTXMATH_INCLUDE_DIR}/DirectXMath.h")
    message(FATAL_ERROR "DirectXMath not found at ${DIRECTXMATH_INCLUDE_DIR}")
endif()

# Shaders compile at runtime.
set(DXC_DIR "${THIRD}/dxc")
if(NOT EXISTS "${DXC_DIR}/bin/dxcompiler.dll")
    message(FATAL_ERROR "DXC not found at ${DXC_DIR}")
endif()

# Unmodified, separately licensed official SHARC headers used only by CachedPT.
# Keep the source layout in runtime packages: shaders/radiance_cache.hlsli uses
# ../external/SHARC/include/SharcCommon.h, with no absolute checkout fallback.
set(SHARC_DIR "${FASTVRRT_SDK}/external/SHARC")
file(GLOB SHARC_HEADERS CONFIGURE_DEPENDS "${SHARC_DIR}/include/*.h")
foreach(SHARC_REQUIRED include/SharcCommon.h include/SharcTypes.h include/HashGridCommon.h
                       include/HashGridTypes.h include/SharcGlslHelpers.h License.md PROVENANCE.md)
    if(NOT EXISTS "${SHARC_DIR}/${SHARC_REQUIRED}")
        message(FATAL_ERROR "Missing vendored SHARC dependency: ${SHARC_DIR}/${SHARC_REQUIRED}")
    endif()
endforeach()
add_custom_target(renderer_sharc_runtime
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/external/SHARC/include"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${SHARC_HEADERS}
        "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/external/SHARC/include"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SHARC_DIR}/License.md" "${SHARC_DIR}/PROVENANCE.md"
        "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/external/SHARC"
    DEPENDS ${SHARC_HEADERS} "${SHARC_DIR}/License.md" "${SHARC_DIR}/PROVENANCE.md"
    VERBATIM)

# Keep the console subsystem so diagnostics reach the launching terminal.
add_library(renderer_runtime STATIC
    src/renderer/resources/GpuResources.cpp
    src/renderer/pipeline/Pipeline.cpp
    src/renderer/core/Renderer.cpp
    src/renderer/diagnostics/GaussianVerification.cpp
    src/renderer/loaders/AssetLoaders.cpp
    src/renderer/scene/Light.cpp
    src/renderer/scene/LightGpuData.cpp
    src/renderer/scene/environment/EnvironmentResources.cpp
)
add_dependencies(renderer_runtime renderer_sharc_runtime)

target_include_directories(renderer_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${DXC_DIR}/include"
    "${DIRECTXMATH_INCLUDE_DIR}"
    "${THIRD}/directx-headers/include/directx"
)

target_link_libraries(renderer_runtime PUBLIC
    Microsoft::DirectX-Headers
    Microsoft::DirectX-Guids
    d3d12
    dxgi
    dxguid
    bcrypt
    shell32     # DragAcceptFiles / DragQueryFileW / DragFinish
)

target_compile_options(renderer_runtime PUBLIC /W4 /permissive- /Zc:__cplusplus /utf-8)
target_compile_definitions(renderer_runtime PUBLIC UNICODE _UNICODE)

include(cmake/FastVrrtShaders.cmake)
include(cmake/FastVrrtNrd.cmake)

set(AGILITY_SDK_NATIVE_DIR "${FASTVRRT_SDK}/Agility" CACHE PATH
    "DirectX Agility SDK native directory")
if(EXISTS "${AGILITY_SDK_NATIVE_DIR}/bin/x64/D3D12Core.dll")
    file(STRINGS "${AGILITY_SDK_NATIVE_DIR}/include/d3d12.h" sdk_version_line
        REGEX "^#define[ \t]+D3D12_SDK_VERSION[ \t]+")
    string(REGEX MATCH "[0-9]+[ \t]*\\)" sdk_version_value "${sdk_version_line}")
    string(REGEX MATCH "^[0-9]+" sdk_version "${sdk_version_value}")
    if(NOT sdk_version)
        message(FATAL_ERROR "Cannot read Agility SDK version from ${AGILITY_SDK_NATIVE_DIR}")
    endif()
    target_compile_definitions(renderer_runtime PRIVATE APP_AGILITY_VERSION=${sdk_version})
    add_custom_target(renderer_agility_runtime
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/D3D12"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${AGILITY_SDK_NATIVE_DIR}/bin/x64/D3D12Core.dll"
            "${AGILITY_SDK_NATIVE_DIR}/bin/x64/d3d12SDKLayers.dll"
            "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/D3D12" VERBATIM)
    add_dependencies(renderer_runtime renderer_agility_runtime)
endif()

add_library(renderer_imgui STATIC
    "${THIRD}/ImGuizmo/ImGuizmo.cpp"
    "${THIRD}/imgui/imgui.cpp"
    "${THIRD}/imgui/imgui_draw.cpp"
    "${THIRD}/imgui/imgui_tables.cpp"
    "${THIRD}/imgui/imgui_widgets.cpp"
    "${THIRD}/imgui/backends/imgui_impl_win32.cpp"
    "${THIRD}/imgui/backends/imgui_impl_dx12.cpp")
target_include_directories(renderer_imgui PUBLIC "${THIRD}/imgui" "${THIRD}/ImGuizmo")
target_sources(renderer_runtime PRIVATE src/app/RenderPanel.cpp src/app/SceneEditor.cpp src/app/SceneEditorObjects.cpp
    src/app/SceneImport.cpp src/renderer/loaders/HybridAsset.cpp src/renderer/loaders/HybridPly.cpp)
target_link_libraries(renderer_runtime PRIVATE renderer_imgui comdlg32)


set(OMM "${FASTVRRT_SDK}/OMM")
target_sources(renderer_runtime PRIVATE src/renderer/raytracing/OpacityMicromaps.cpp)
target_compile_definitions(renderer_runtime PUBLIC VRRT_WITH_OMM)
set_source_files_properties(src/renderer/raytracing/OpacityMicromaps.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${AGILITY_SDK_NATIVE_DIR}/include;${OMM}/include" COMPILE_DEFINITIONS NOMINMAX)
target_link_libraries(renderer_runtime PUBLIC "${OMM}/libraries/omm-lib/Release/omm-lib.lib" delayimp)
target_link_options(renderer_runtime PUBLIC /DELAYLOAD:omm-lib.dll)

add_executable(fast_vrrt src/main.cpp src/app/Replay.cpp)
set_target_properties(fast_vrrt PROPERTIES OUTPUT_NAME FastVRRT)
target_link_libraries(fast_vrrt PRIVATE renderer_runtime)
set_property(TARGET fast_vrrt PROPERTY VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:fast_vrrt>")
set(run "${CMAKE_BINARY_DIR}/$<CONFIG>")
add_custom_target(runtime_files
    COMMAND ${CMAKE_COMMAND} -E make_directory "${run}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${DXC_DIR}/bin/dxcompiler.dll" "${DXC_DIR}/bin/dxil.dll"
        "${OMM}/bin/Release/omm-lib.dll" "${run}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${fastvrrt_stage}" "${run}/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${FASTVRRT_REBLUR_DIR}" "${run}/shaders/vrrt/nrd/minimal"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${NRD_ROOT}/Shaders" "${run}/external/NRD/Shaders"
    VERBATIM)
add_dependencies(fast_vrrt runtime_files)
option(FASTVRRT_TESTS "Build registration and editor tests" OFF)
if(FASTVRRT_TESTS)
    enable_testing()
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    add_test(NAME interfaces COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_interfaces.py")
    add_executable(reblur_files tests/ReblurFiles.cpp)
    target_include_directories(reblur_files PRIVATE "${NRD_ROOT}/Include" "${CMAKE_BINARY_DIR}/vrrt-sdk")
    add_dependencies(reblur_files runtime_files)
    add_test(NAME reblur_files COMMAND reblur_files WORKING_DIRECTORY "${run}")
    add_executable(editor_gpu EXCLUDE_FROM_ALL tests/EditorGpu.cpp)
    target_link_libraries(editor_gpu PRIVATE renderer_runtime renderer_imgui)
    add_dependencies(editor_gpu runtime_files)
    add_executable(editor_delete tests/EditorDelete.cpp)
    target_link_libraries(editor_delete PRIVATE renderer_runtime renderer_imgui)
    add_test(NAME editor_delete COMMAND editor_delete)
    add_executable(registration tests/Registration.cpp)
    target_link_libraries(registration PRIVATE renderer_runtime)
    add_test(NAME registration COMMAND registration)
endif()

file(GLOB_RECURSE shader_inputs CONFIGURE_DEPENDS "${SHARC_DIR}/include/*" "${NRD_ROOT}/Shaders/*")
list(APPEND shader_inputs ${fastvrrt_shaders} ${fastvrrt_external_shaders})
list(APPEND shader_inputs "${DXC_DIR}/bin/dxcompiler.dll" "${DXC_DIR}/bin/dxil.dll")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${shader_inputs})
foreach(source IN LISTS shader_inputs)
    file(SHA256 "${source}" hash)
    string(APPEND hashes "${hash}")
endforeach()
string(SHA256 shader_id "${hashes}")
target_compile_definitions(renderer_runtime PUBLIC FASTVRRT_SHADER_ID="${shader_id}")
