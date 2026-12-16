if(NOT ANYPS5_GPU_BACKEND STREQUAL "unified")
    return()
endif()
add_test_executable(agc_unified_gpu_images_tests EXCLUDE_FROM_ALL tests/UnifiedGpuImages.cpp)
target_include_directories(agc_unified_gpu_images_tests PRIVATE ${LIBS_INCLUDE_DIR} ${ANYPS5_VULKAN_HEADERS_INCLUDE_DIR})
target_link_libraries(agc_unified_gpu_images_tests PRIVATE libSceAgc libSceAgcDriver libc libkernel)
set_target_properties(agc_unified_gpu_images_tests PROPERTIES CXX_EXTENSIONS OFF)
configure_windows_unwind(agc_unified_gpu_images_tests)

if(BUILD_TESTING)
    agc_add_default_test(agc_unified_gpu_images_tests)
    add_test(NAME agc_unified_atomic_formats COMMAND agc_unified_gpu_images_tests atomic-formats)
    set_tests_properties(agc_unified_atomic_formats PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME agc_unified_direct_storage COMMAND agc_unified_gpu_images_tests direct-storage)
    set_tests_properties(agc_unified_direct_storage PROPERTIES
        ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1"
        ENVIRONMENT_MODIFICATION "APS5_RECODE_IMAGE_OWNERS=unset:;APS5_RECODE_STORAGE_RECORDS=unset:;APS5_RECODE_STORAGE_SHAPE_RECORDS=unset:"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(WIN32)
        set_property(TEST agc_unified_direct_storage agc_unified_atomic_formats APPEND PROPERTY ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
