if(ANYPS5_GPU_BACKEND STREQUAL "unified")
    foreach(mode reference expand drawn)
        add_test(NAME agc_driver_unified_depth_${mode} COMMAND agc_driver_depth_expand_out_of_place_tests unified-${mode})
        set_tests_properties(agc_driver_unified_depth_${mode} PROPERTIES
            TIMEOUT 90 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1")
        if(WIN32)
            set_tests_properties(agc_driver_unified_depth_${mode} PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
        endif()
    endforeach()
endif()
