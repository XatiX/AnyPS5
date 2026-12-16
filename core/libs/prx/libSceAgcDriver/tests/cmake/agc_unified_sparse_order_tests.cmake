if(NOT BUILD_TESTING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT ANYPS5_GPU_BACKEND STREQUAL "unified")
    return()
endif()
add_test_executable(agc_unified_sparse_order_tests EXCLUDE_FROM_ALL tests/UnifiedSparseOrder.cpp)
target_include_directories(agc_unified_sparse_order_tests PRIVATE
    ${LIBS_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/core/shader/recompiler ${ANYPS5_VULKAN_HEADERS_INCLUDE_DIR})
target_link_libraries(agc_unified_sparse_order_tests PRIVATE libSceAgc libSceAgcDriver libc libkernel)
set_target_properties(agc_unified_sparse_order_tests PROPERTIES CXX_EXTENSIONS OFF)
foreach(mode prepare release flush dedicated owner)
    add_test(NAME agc_unified_sparse_order_${mode} COMMAND agc_unified_sparse_order_tests ${mode})
    set_tests_properties(agc_unified_sparse_order_${mode} PROPERTIES
        TIMEOUT 30 ENVIRONMENT "APS5_RECODE_MEMORY=draws"
        ENVIRONMENT_MODIFICATION "APS5_RECODE_NO_RESIDENCY=unset:")
endforeach()
