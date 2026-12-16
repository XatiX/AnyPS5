if(BUILD_TESTING)
    add_test(NAME agc_driver_rect_list_nan_register COMMAND agc_driver_rect_list_indirect_tests --nan-register)
    set_tests_properties(agc_driver_rect_list_nan_register PROPERTIES
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_DRAW_PIPELINE=1;APS5_PIPELINED_DRAWS=32"
            SKIP_RETURN_CODE 77 TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(WIN32)
        set_tests_properties(agc_driver_rect_list_nan_register PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()

if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ANYPS5_GPU_BACKEND STREQUAL "unified"
        AND (NOT ANYPS5_AGC_EXECUTION_TESTS OR "RectListIndirect" IN_LIST ANYPS5_AGC_EXECUTION_TESTS))
    foreach(mode IN ITEMS triangle rect7 rect17 indirect_triangle indirect_rect17 timed_triangle)
        add_test(NAME agc_driver_unified_coverage_${mode} COMMAND agc_driver_rect_list_indirect_tests --${mode})
        set_tests_properties(agc_driver_unified_coverage_${mode} PROPERTIES TIMEOUT 60
                ENVIRONMENT "APS5_RECODE_ROUTE=1;ANYPS5_NO_SHADER_CACHE=1;ANYPS5_REQUIRE_VULKAN=1" WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    endforeach()
    set_tests_properties(agc_driver_unified_coverage_timed_triangle PROPERTIES
            FAIL_REGULAR_EXPRESSION "SYNC-HAZARD-|VUID-|was not found but was requested by env var VK_INSTANCE_LAYERS")
endif()
