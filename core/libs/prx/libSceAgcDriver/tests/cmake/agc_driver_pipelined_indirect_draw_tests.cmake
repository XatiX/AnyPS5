if(BUILD_TESTING AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND ANYPS5_GPU_BACKEND STREQUAL "unified"
        AND (NOT ANYPS5_AGC_EXECUTION_TESTS OR "PipelinedIndirectDraw" IN_LIST ANYPS5_AGC_EXECUTION_TESTS))
    target_compile_definitions(agc_driver_pipelined_indirect_draw_tests PRIVATE AGC_TRIANGLE_VISIBILITY=1)
    target_link_libraries(agc_driver_pipelined_indirect_draw_tests PRIVATE libkernel)
    foreach(mode IN ITEMS arena static direct)
        add_test(NAME agc_driver_unified_triangle_visibility_${mode} COMMAND agc_driver_pipelined_indirect_draw_tests --${mode})
        set_tests_properties(agc_driver_unified_triangle_visibility_${mode} PROPERTIES TIMEOUT 60
                ENVIRONMENT "APS5_RECODE_ROUTE=1;ANYPS5_NO_SHADER_CACHE=1;ANYPS5_REQUIRE_VULKAN=1" WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    endforeach()
endif()
