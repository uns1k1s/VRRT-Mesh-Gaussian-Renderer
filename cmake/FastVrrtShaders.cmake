# Bind generated inputs to the configured SDK. A stale local copy must never shadow them.
set(fastvrrt_shader_root "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(fastvrrt_local_root "${FASTVRRT_SDK}/local-shaders")
set(fastvrrt_runtime_inputs
    fast_taa.hlsl cached_bsdf.hlsli cached_emitter_bvh.hlsli glass_transport.hlsl
    radiance_cache_transport.hlsli radiance_history_confidence.hlsl ray_footprint.hlsli
    vrrt/path_sampling.hlsli vrrt/path_sampling_math.hlsli vrrt/stbn.u8 vrrt/STBN-LICENSE.txt)

set(fastvrrt_missing)
set(fastvrrt_external_shaders)
foreach(input IN LISTS fastvrrt_runtime_inputs)
    if(NOT input MATCHES "^(fast_taa[.]hlsl|vrrt/(stbn[.]u8|STBN-LICENSE[.]txt))$" AND
       EXISTS "${fastvrrt_shader_root}/${input}")
        continue()
    endif()
    if(EXISTS "${fastvrrt_local_root}/${input}")
        list(APPEND fastvrrt_external_shaders "${fastvrrt_local_root}/${input}")
    else()
        list(APPEND fastvrrt_missing "${input}")
    endif()
endforeach()
if(fastvrrt_missing)
    list(JOIN fastvrrt_missing "\n  " files)
    message(FATAL_ERROR "Missing FastVRRT inputs in shaders/ or ${fastvrrt_local_root}/\n  ${files}\n"
        "See docs/Notices.md. These files are separate from the official NRD SDK.")
endif()

set(FASTVRRT_REBLUR_PATCH "${fastvrrt_shader_root}/vrrt/nrd/minimal/changes.json")
if(NOT EXISTS "${FASTVRRT_REBLUR_PATCH}")
    set(FASTVRRT_REBLUR_PATCH "${fastvrrt_local_root}/vrrt/nrd/minimal/changes.json")
endif()

file(STRINGS "${fastvrrt_local_root}/fast_taa.hlsl" splat_taa REGEX "uint gRasterNrdMotion, gSplatHistory")
if(NOT splat_taa)
    message(FATAL_ERROR "Refresh the TAA shader with python tools/prepare.py for this SDK.")
endif()

# Stage only runtime inputs. Keep the patch and SDK build files out of the shader directory.
file(GLOB_RECURSE fastvrrt_shaders CONFIGURE_DEPENDS "${fastvrrt_shader_root}/*")
list(FILTER fastvrrt_shaders EXCLUDE REGEX "/fast_taa[.]hlsl$|/vrrt/(stbn[.]u8|STBN-LICENSE[.]txt)$|[.]patch$|/vrrt/nrd/minimal/(manifest|changes)[.]json$")
set(fastvrrt_stage "${CMAKE_CURRENT_BINARY_DIR}/vrrt-sdk/shaders")
foreach(shader IN LISTS fastvrrt_shaders fastvrrt_external_shaders)
    cmake_path(IS_PREFIX fastvrrt_shader_root "${shader}" NORMALIZE in_tree)
    if(in_tree)
        file(RELATIVE_PATH path "${fastvrrt_shader_root}" "${shader}")
    else()
        file(RELATIVE_PATH path "${fastvrrt_local_root}" "${shader}")
    endif()
    configure_file("${shader}" "${fastvrrt_stage}/${path}" COPYONLY)
endforeach()
