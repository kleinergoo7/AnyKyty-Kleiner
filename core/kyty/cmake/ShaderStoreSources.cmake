function(kyty_shader_store_sources result kyty_dir)
    set(pipeline "${kyty_dir}/graphics/host_gpu/renderer/pipeline")
    set(pipeline_sources
        pipelineCache.cpp
        pipelineLinkedStore.h
        pipelineManifest.cpp
        pipelineProgramHash.cpp
        pipelineSerialization.cpp
        pipelineShaderModule.cpp
        pipelineShaderOptions.h
        pipelineStoreFormat.h
        pipelineStoreRecord.cpp
        pipelineStoreTypes.h)
    list(TRANSFORM pipeline_sources PREPEND "${pipeline}/")
    if(CMAKE_SCRIPT_MODE_FILE)
        file(GLOB_RECURSE sources
            "${kyty_dir}/graphics/shader/*.cpp" "${kyty_dir}/graphics/shader/*.h" "${kyty_dir}/graphics/shader/*.inc")
    else()
        file(GLOB_RECURSE sources CONFIGURE_DEPENDS
            "${kyty_dir}/graphics/shader/*.cpp" "${kyty_dir}/graphics/shader/*.h" "${kyty_dir}/graphics/shader/*.inc")
    endif()
    list(APPEND sources ${pipeline_sources}
        "${kyty_dir}/graphics/host_gpu/renderer/renderTargetLimits.h")
    list(SORT sources)
    set(${result} "${sources}" PARENT_SCOPE)
endfunction()
