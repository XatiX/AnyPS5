if(BUILD_TESTING AND ANYPS5_GPU_BACKEND STREQUAL "unified")
    add_test_executable(agc_unified_ordered_wait_tests tests/UnifiedOrderedWait.cpp)
    target_include_directories(agc_unified_ordered_wait_tests PRIVATE
            ${LIBS_INCLUDE_DIR}
            $<TARGET_PROPERTY:shader_recompiler_agc_driver,INTERFACE_INCLUDE_DIRECTORIES>
            ${ANYPS5_VULKAN_HEADERS_INCLUDE_DIR})
    target_link_libraries(agc_unified_ordered_wait_tests PRIVATE libSceAgcDriver libc)
    set_target_properties(agc_unified_ordered_wait_tests PROPERTIES CXX_EXTENSIONS OFF)
    configure_windows_unwind(agc_unified_ordered_wait_tests)
    foreach(mode boundary visibility)
        set(wait_case agc_unified_ordered_wait_${mode})
        add_test(NAME ${wait_case} COMMAND agc_unified_ordered_wait_tests ${mode})
        set_tests_properties(${wait_case} PROPERTIES TIMEOUT 20
                ENVIRONMENT "APS5_RECODE_ONE_RECORD_THREAD=1;APS5_RECODE_LOOP_PRESENT=1;ANYPS5_NO_SHADER_CACHE=1")
        if(WIN32)
            set_tests_properties(${wait_case} PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
        endif()
    endforeach()
endif()
