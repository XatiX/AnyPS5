if(ANYPS5_GPU_BACKEND STREQUAL "unified" AND (NOT ANYPS5_AGC_EXECUTION_TESTS OR "DepthCopyDraw" IN_LIST ANYPS5_AGC_EXECUTION_TESTS))
    add_test(NAME agc_driver_unified_depth_copy_decode COMMAND agc_driver_depth_copy_draw_tests decode)
    set_tests_properties(agc_driver_unified_depth_copy_decode PROPERTIES TIMEOUT 30
        ENVIRONMENT "APS5_RECODE_ROUTE=1" WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        foreach(mode IN ITEMS control copy)
            add_test(NAME agc_driver_unified_depth_copy_${mode} COMMAND agc_driver_depth_copy_draw_tests ${mode})
            set_tests_properties(agc_driver_unified_depth_copy_${mode} PROPERTIES TIMEOUT 60
                ENVIRONMENT "APS5_RECODE_ROUTE=1;ANYPS5_NO_SHADER_CACHE=1;ANYPS5_REQUIRE_VULKAN=1" WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
        endforeach()
    endif()
    if(WIN32)
        set_tests_properties(agc_driver_unified_depth_copy_decode PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
