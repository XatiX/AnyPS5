if(NOT BUILD_TESTING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT ANYPS5_GPU_BACKEND STREQUAL "unified")
    return()
endif()
add_test_executable(agc_unified_deferred_bind_tests EXCLUDE_FROM_ALL tests/UnifiedDeferredBind.cpp)
target_include_directories(agc_unified_deferred_bind_tests PRIVATE
    ${LIBS_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/core/shader/recompiler ${ANYPS5_VULKAN_HEADERS_INCLUDE_DIR})
target_link_libraries(agc_unified_deferred_bind_tests PRIVATE libSceAgc libSceAgcDriver libc libkernel)
set_target_properties(agc_unified_deferred_bind_tests PROPERTIES CXX_EXTENSIONS OFF)
foreach(mode idle success create reject wait lost wait_lost prerequisite fence fence_lost uncertain recover terminal open_idle open_request)
    add_test(NAME agc_unified_deferred_bind_${mode} COMMAND agc_unified_deferred_bind_tests ${mode})
    set_tests_properties(agc_unified_deferred_bind_${mode} PROPERTIES
        TIMEOUT 30 ENVIRONMENT "APS5_RECODE_MEMORY=draws;APS5_RECODE_ONE_RECORD_THREAD=1;APS5_NO_PROC_TABLE=1"
        ENVIRONMENT_MODIFICATION "APS5_RECODE_NO_RESIDENCY=unset:")
endforeach()
add_test(NAME agc_unified_deferred_bind_per_queue COMMAND agc_unified_deferred_bind_tests open_request)
set_tests_properties(agc_unified_deferred_bind_per_queue PROPERTIES
    TIMEOUT 30 ENVIRONMENT "APS5_RECODE_MEMORY=draws;APS5_RECODE_ONE_RECORD_THREAD=0;APS5_NO_PROC_TABLE=1"
    ENVIRONMENT_MODIFICATION "APS5_RECODE_NO_RESIDENCY=unset:")
