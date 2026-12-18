# Apply to a generated copy. The original SDK checkout stays pinned.
include("${CMAKE_CURRENT_LIST_DIR}/NativeReblurManifest.cmake")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FASTVRRT_REBLUR_DIR}/manifest.json")
write_native_reblur_manifest("${FASTVRRT_REBLUR_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/vrrt-sdk/MinimalReblurManifest.inc")
function(native_nrd_replace before after)
    string(FIND "${nrd_integration}" "${before}" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Native REBLUR requires pinned NRDIntegration.hpp: ${before}")
    endif()
    string(REPLACE "${before}" "${after}" updated "${nrd_integration}")
    set(nrd_integration "${updated}" PARENT_SCOPE)
endfunction()
# All unrecognized stages retain the original SDK bytecode and bindings.
native_nrd_replace("pipelineDesc.shader = computeShader;" [=[
        pipelineDesc.shader = computeShader;
        std::vector<char> reblurShader;
        if (::NativeReblur::IsEnabled(m_Desc.name)) {
            reblurShader = ::NativeReblur::Load(nrdPipelineDesc.shaderIdentifier);
            if (!reblurShader.empty()) {
                pipelineDesc.shader.bytecode = reblurShader.data();
                pipelineDesc.shader.size = reblurShader.size();
            }
        }
        ::dxil_debug::Check(pipelineDesc.shader.bytecode, pipelineDesc.shader.size, nrdPipelineDesc.shaderIdentifier);]=])

# The largest extension needs two input or two output descriptors.
foreach(pool perSetTexturesMaxNum perSetStorageTexturesMaxNum)
    native_nrd_replace("descriptorNum = instanceDesc.descriptorPoolDesc.${pool};"
        "descriptorNum = instanceDesc.descriptorPoolDesc.${pool} + (::NativeReblur::IsEnabled(m_Desc.name) ? 2 : 0);")
endforeach()

native_nrd_replace("const DispatchDesc& dispatchDesc, ResourceSnapshot& resourceSnapshot) {"
    "const DispatchDesc& originalDispatch, ResourceSnapshot& resourceSnapshot) {")
native_nrd_replace("const PipelineDesc& pipelineDesc = instanceDesc.pipelines[dispatchDesc.pipelineIndex];" [=[
    const PipelineDesc& originalLayout = instanceDesc.pipelines[originalDispatch.pipelineIndex];
    const auto* extension = ::NativeReblur::IsEnabled(m_Desc.name) ? ::NativeReblur::Find(originalLayout.shaderIdentifier) : nullptr;
    ::NativeReblur::ExtraBindings extra;
    if (extension)
        extra.Extend(*extension, originalDispatch, originalLayout);
    const DispatchDesc& dispatchDesc = extension ? extra.dispatch : originalDispatch;
    const PipelineDesc& pipelineDesc = extension ? extra.pipeline : originalLayout;]=])
