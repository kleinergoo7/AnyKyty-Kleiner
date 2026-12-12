include_guard(GLOBAL)

function(add_patched_runtime_targets target)
    add_custom_target(${target})
    set(index 0)
    foreach(output IN LISTS ARGN)
        set(driver ${target}_output_${index})
        add_custom_target(${driver} DEPENDS "${output}")
        add_dependencies(${target} ${driver})
        get_filename_component(module "${output}" NAME_WLE)
        set(alias ${target}_${module})
        if(TARGET ${alias})
            message(FATAL_ERROR "add_patched_runtime_targets: ${output} would reuse the target name ${alias}")
        endif()
        add_custom_target(${alias})
        add_dependencies(${alias} ${driver})
        math(EXPR index "${index} + 1")
    endforeach()
endfunction()

# Dev-fast convenience aggregate: depends only on the per-module
# ${aggregate_target}_<module> aliases for the modules named after
# aggregate_target, so building it never pulls in the full aggregate.
# This is a development subset, not a production-complete library set;
# the full aggregate keeps its original semantics.
function(add_patched_runtime_fast_target fast_target aggregate_target)
    add_custom_target(${fast_target})
    foreach(module IN LISTS ARGN)
        set(alias ${aggregate_target}_${module})
        if(NOT TARGET ${alias})
            message(FATAL_ERROR "add_patched_runtime_fast_target: no per-module target ${alias} for module ${module}")
        endif()
        add_dependencies(${fast_target} ${alias})
    endforeach()
endfunction()
