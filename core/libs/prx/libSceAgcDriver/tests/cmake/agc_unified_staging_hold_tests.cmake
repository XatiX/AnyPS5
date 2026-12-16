if(NOT BUILD_TESTING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT ANYPS5_GPU_BACKEND STREQUAL "unified")
    return()
endif()
add_test_executable(agc_unified_staging_hold_tests EXCLUDE_FROM_ALL tests/UnifiedStagingHold.cpp)
target_include_directories(agc_unified_staging_hold_tests PRIVATE
    ${LIBS_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/core/shader/recompiler ${ANYPS5_VULKAN_HEADERS_INCLUDE_DIR})
target_link_libraries(agc_unified_staging_hold_tests PRIVATE libSceAgc libSceAgcDriver libc libkernel)
set_target_properties(agc_unified_staging_hold_tests PROPERTIES CXX_EXTENSIONS OFF)
foreach(mode recycled distinct burst_recycled burst_distinct)
    add_test(NAME agc_unified_staging_hold_${mode} COMMAND agc_unified_staging_hold_tests ${mode})
    set_tests_properties(agc_unified_staging_hold_${mode} PROPERTIES
        TIMEOUT 30 ENVIRONMENT "APS5_RECODE_MEMORY=draws"
        ENVIRONMENT_MODIFICATION "APS5_RECODE_NO_RESIDENCY=unset:")
endforeach()
