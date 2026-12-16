if(TARGET agc_driver_unified_draw_offsets_tests)
    set_property(TEST agc_driver_unified_draw_offsets APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1")
    set_tests_properties(agc_driver_unified_draw_offsets PROPERTIES TIMEOUT 90)
endif()
if(TARGET agc_driver_unified_draw_offsets_tests)
    add_test(NAME agc_driver_unified_draw_offsets_pair_first COMMAND agc_driver_unified_draw_offsets_tests)
    set_tests_properties(agc_driver_unified_draw_offsets_pair_first PROPERTIES
        TIMEOUT 90 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_TEST_PAIR_FIRST=1")
    if(WIN32)
        set_tests_properties(agc_driver_unified_draw_offsets_pair_first PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
