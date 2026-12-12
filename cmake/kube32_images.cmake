# Keep each board's firmware tables in its own build directory. A shared
# source file lets one target silently pick up another target's modules.
function(kube32_images root python)
    set(script "${root}/tools/embed_assets.py")
    set(profile_args)
    if(DEFINED KUBE32_EMBED_IMAGES)
        list(APPEND profile_args "--images=${KUBE32_EMBED_IMAGES}")
    endif()
    execute_process(
        COMMAND "${python}" "${script}" --host-out "${CMAKE_BINARY_DIR}/generated" ${profile_args}
        WORKING_DIRECTORY "${root}" RESULT_VARIABLE result)
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Failed to generate the embedded Wasm image registry")
    endif()
    file(GLOB modules CONFIGURE_DEPENDS "${root}/images/*.wasm")
    file(GLOB_RECURSE assets CONFIGURE_DEPENDS "${root}/images/web/*")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${script}" ${modules} ${assets})
endfunction()
