cmake_minimum_required(VERSION 3.25)

set(root "${WORK}/root")
set(pipeline "${root}/graphics/host_gpu/renderer/pipeline")
set(translator "${root}/graphics/shader/recompiler")
set(list_file "${WORK}/sources.txt")
set(failures 0)

function(write_tree cache_code translator_include)
    file(REMOVE_RECURSE "${root}")
    file(WRITE "${pipeline}/pipelineStoreFormat.h" "#pragma once\n")
    file(WRITE "${pipeline}/pipelineStoreTypes.h" "#pragma once\n")
    file(WRITE "${pipeline}/pipelineCache.cpp" "${cache_code}\n")
    file(WRITE "${translator}/Emitter.cpp"
         "#include \"common/assert.h\"\n#include \"graphics/host_gpu/regionDefinitions.h\"\n${translator_include}\n")
    file(WRITE "${list_file}" "${pipeline}/pipelineStoreFormat.h\n${pipeline}/pipelineStoreTypes.h\n${translator}/Emitter.cpp\n")
endfunction()

function(expect name cache_code translator_include message)
    write_tree("${cache_code}" "${translator_include}")
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DLIST_FILE=${list_file}" "-DROOT=${root}" -P "${CHECK}"
                    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    string(REGEX REPLACE "[ \t\r\n]+" " " output "${output}")
    if(message STREQUAL "")
        set(passed FALSE)
        if(result EQUAL 0)
            set(passed TRUE)
        endif()
    else()
        string(FIND "${output}" "${message}" found)
        set(passed FALSE)
        if(NOT result EQUAL 0 AND NOT found EQUAL -1)
            set(passed TRUE)
        endif()
    endif()
    if(NOT passed)
        message(SEND_ERROR "${name}: expected '${message}', got result ${result}: ${output}")
        math(EXPR count "${failures} + 1")
        set(failures ${count} PARENT_SCOPE)
    endif()
endfunction()

function(expect_serialization name serialization_code message)
    write_tree("" "")
    file(WRITE "${pipeline}/pipelineSerialization.cpp" "${serialization_code}\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DLIST_FILE=${list_file}" "-DROOT=${root}" -P "${CHECK}"
                    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE output)
    string(REGEX REPLACE "[ \t\r\n]+" " " output "${output}")
    if(message STREQUAL "")
        set(passed FALSE)
        if(result EQUAL 0)
            set(passed TRUE)
        endif()
    else()
        string(FIND "${output}" "${message}" found)
        set(passed FALSE)
        if(NOT result EQUAL 0 AND NOT found EQUAL -1)
            set(passed TRUE)
        endif()
    endif()
    if(NOT passed)
        message(SEND_ERROR "${name}: expected '${message}', got result ${result}: ${output}")
        math(EXPR count "${failures} + 1")
        set(failures ${count} PARENT_SCOPE)
    endif()
endfunction()

set(written "Shader program key written in an unstamped pipeline source")
set(input "Shader translation input written in an unstamped pipeline source")
set(included "The shader translator includes graphics/host_gpu/renderer/cache/textureCache.h")
set(serialization "Shader store serialization in an unstamped pipeline source")
set(layout "Shader store layout accessed in an unstamped pipeline source")

expect(clean "void F(Key& key) { SetShaderLookupKey(key, params, input, false, switches); }" "" "")
expect(compared "bool F(const Key& a, const Key& b) { return a.static_state == b.static_state; }" "" "")
expect(read "uint32_t F(const Key& key) { return key.static_state.back(); }" "" "")
expect(pushed "void F(Key& key) { key.static_state.push_back(1u); }" "" "${written}")
expect(popped "void F(Key& key) { m_lookup_key.static_state.pop_back(); }" "" "${written}")
expect(assigned "void F(Key& key, const Key& other) { key.static_state = other.static_state; }" "" "${written}")
expect(element "void F(Key& key) { key.static_state[0] = 1u; }" "" "${written}")
expect(option "void F(Options& options) { options.rt_emulation = true; }" "" "${input}")
expect(pinned "" "#include \"graphics/host_gpu/renderer/cache/bufferCache.h\"" "")
expect(unpinned "" "#include \"graphics/host_gpu/renderer/cache/textureCache.h\"" "${included}")

expect_serialization(serialization_io_clean
    "void PipelineCache::StoreModule() { std::vector<uint8_t> record; if (EncodeModuleRecord(key, record)) { m_store.Append(std::move(record)); } }\nvoid PipelineCache::StoreTableModule() { std::vector<uint8_t> record; if (EncodeTableModuleRecord(key, record)) { m_store.Append(std::move(record)); } }\nvoid PipelineCache::StorePipeline() { std::vector<uint8_t> record; if (EncodePipelineRecord(key, false, record)) { m_store.Append(std::move(record)); } }\nvoid PipelineCache::StoreLayout(uint64_t key, const ShaderTessellationInputInfo& layout) { std::vector<uint8_t> record; if (EncodeLayoutRecord(key, layout, record)) { m_store.Append(std::move(record)); } }\nbool PipelineCache::AddRecord() { m_tess_layouts.try_emplace(record.layout_key, record.layout); return true; }\nvoid Reset() { m_tess_layouts.clear(); }"
    "")
expect_serialization(serialization_raw_append
    "void F() { std::vector<uint8_t> bytes; m_store.Append(std::move(bytes)); }"
    "${serialization}")
expect_serialization(serialization_format_leak
    "void F() { using namespace ShaderStoreFormat; }"
    "${serialization}")
expect_serialization(serialization_plan_leak
    "void F() { LoadResourcePlan(plan, out); }"
    "${serialization}")
expect_serialization(serialization_tess_write
    "void F() { m_tess_layouts[key] = layout; }"
    "${layout}")
expect(cache_append_blocked
    "void F() { std::vector<uint8_t> record; if (EncodePipelineRecord(key, false, record)) { m_store.Append(std::move(record)); } }"
    "" "${serialization}")

cmake_path(GET CHECK PARENT_PATH cmake_dir)
set(stamp_script "${cmake_dir}/shader_store_stamp.cmake")
write_tree("" "")
file(WRITE "${pipeline}/pipelineSerialization.cpp" "int io_v1() { return 1; }\n")
file(WRITE "${pipeline}/pipelineStoreRecord.cpp" "int rec_v1() { return 1; }\n")
file(APPEND "${list_file}" "${pipeline}/pipelineStoreRecord.cpp\n")
execute_process(COMMAND "${CMAKE_COMMAND}" "-DLIST_FILE=${list_file}" "-DROOT=${root}"
                        "-DOUTPUT=${WORK}/stamp1.h" -P "${stamp_script}")
file(WRITE "${pipeline}/pipelineSerialization.cpp" "int io_v2() { return 2; }\n")
execute_process(COMMAND "${CMAKE_COMMAND}" "-DLIST_FILE=${list_file}" "-DROOT=${root}"
                        "-DOUTPUT=${WORK}/stamp2.h" -P "${stamp_script}")
file(WRITE "${pipeline}/pipelineStoreRecord.cpp" "int rec_v2() { return 2; }\n")
execute_process(COMMAND "${CMAKE_COMMAND}" "-DLIST_FILE=${list_file}" "-DROOT=${root}"
                        "-DOUTPUT=${WORK}/stamp3.h" -P "${stamp_script}")
file(READ "${WORK}/stamp1.h" stamp1)
file(READ "${WORK}/stamp2.h" stamp2)
file(READ "${WORK}/stamp3.h" stamp3)
if(NOT stamp1 STREQUAL stamp2)
    message(SEND_ERROR "unstamped pipelineSerialization.cpp edit changed KYTY_SHADER_STORE_STAMP")
    math(EXPR failures "${failures} + 1")
endif()
if(stamp1 STREQUAL stamp3)
    message(SEND_ERROR "stamped pipelineStoreRecord.cpp edit did not change KYTY_SHADER_STORE_STAMP")
    math(EXPR failures "${failures} + 1")
endif()

if(failures GREATER 0)
    message(FATAL_ERROR "${failures} shader store source checks failed")
endif()
message(STATUS "kyty_shim_shader_store_sources: ok")
