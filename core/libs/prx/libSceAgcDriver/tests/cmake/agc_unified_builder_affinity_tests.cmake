if(NOT BUILD_TESTING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT ANYPS5_GPU_BACKEND STREQUAL "unified")
    return()
endif()
add_test_executable(agc_unified_builder_affinity_tests EXCLUDE_FROM_ALL tests/UnifiedBuilderAffinity.cpp)
target_include_directories(agc_unified_builder_affinity_tests PRIVATE ${LIBS_INCLUDE_DIR} ${ANYPS5_VULKAN_HEADERS_INCLUDE_DIR})
target_link_libraries(agc_unified_builder_affinity_tests PRIVATE libSceAgc libSceAgcDriver libc libkernel)
set_target_properties(agc_unified_builder_affinity_tests PROPERTIES CXX_EXTENSIONS OFF)
foreach(mode inherited broad explicit empty reserved)
    add_test(NAME agc_unified_builder_affinity_${mode} COMMAND agc_unified_builder_affinity_tests ${mode})
    set_tests_properties(agc_unified_builder_affinity_${mode} PROPERTIES
        TIMEOUT 30 SKIP_RETURN_CODE 77
        ENVIRONMENT "APS5_RECODE_CPU_CACHE_OPT=1;APS5_RECODE_STAGE_PIN=1;APS5_HELPER_AFFINITY_MASK=")
endforeach()
