if(NOT ANYPS5_GPU_BACKEND STREQUAL "unified" OR NOT BUILD_TESTING)
    return()
endif()

function(agc_unified_test_mode name target)
    cmake_parse_arguments(PARSE_ARGV 2 mode "SKIPS" "TIMEOUT" "ARGS;ENVIRONMENT")
    if(NOT TARGET ${target})
        return()
    endif()
    add_test(NAME ${name} COMMAND ${target} ${mode_ARGS})
    set_tests_properties(${name} PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(mode_ENVIRONMENT)
        set_property(TEST ${name} PROPERTY ENVIRONMENT ${mode_ENVIRONMENT})
    endif()
    if(mode_TIMEOUT)
        set_tests_properties(${name} PROPERTIES TIMEOUT ${mode_TIMEOUT})
    endif()
    if(mode_SKIPS)
        set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    if(WIN32)
        set_property(TEST ${name} APPEND PROPERTY ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endfunction()

set(agcUnifiedRouted APS5_RECODE_ROUTE=1 ANYPS5_REQUIRE_VULKAN=1 ANYPS5_NO_SHADER_CACHE=1)

agc_unified_test_mode(agc_driver_unified_idle_labels_inline agc_driver_finisher_label_order_tests TIMEOUT 45 ARGS --inline
        ENVIRONMENT ${agcUnifiedRouted} APS5_RECODE_HOST_COPY_THREAD=0)
agc_unified_test_mode(agc_driver_unified_idle_labels_threaded agc_driver_finisher_label_order_tests TIMEOUT 45 ARGS --threaded
        ENVIRONMENT ${agcUnifiedRouted} APS5_RECODE_HOST_COPY_THREAD=1)
agc_unified_test_mode(agc_driver_unified_point_sample_texels agc_driver_trunc_coord_host_sampler_tests SKIPS TIMEOUT 120 ENVIRONMENT ${agcUnifiedRouted})
agc_unified_test_mode(agc_driver_recode_gds_copy_order agc_driver_gds_dma_fill_tests SKIPS TIMEOUT 30
        ENVIRONMENT ANYPS5_NO_SHADER_CACHE=1 APS5_RECODE_ROUTE=1 APS5_PROTECT_TRACKING=1 APS5_RECODE_MIRROR_WRITES=1 APS5_TEST_RECODE_GDS_COPY=1)
agc_unified_test_mode(agc_pm4_timestamps agc_driver_pm4_tests ARGS timestamps)
agc_unified_test_mode(agc_pipeline_heap_layout agc_driver_graphics_tests TIMEOUT 30 ARGS --pipeline-heap-layout)
target_compile_definitions(agc_driver_graphics_tests PRIVATE APS5_TEST_UNIFIED_RECTANGLES=1)
agc_unified_test_mode(agc_driver_unified_rectangles agc_driver_graphics_tests TIMEOUT 30 ARGS --unified-rectangles)
agc_unified_test_mode(agc_driver_unified_barycentric_stages agc_driver_graphics_tests TIMEOUT 30 ARGS --unified-barycentric-stages)
agc_unified_test_mode(agc_driver_guest_memory_lifetime_import_lease agc_driver_guest_memory_lifetime_tests TIMEOUT 120 ARGS import_lease
        ENVIRONMENT ${agcUnifiedRouted} APS5_PROTECT_TRACKING=1)
agc_unified_test_mode(agc_guest_timestamps agc_driver_recorder_tests SKIPS TIMEOUT 15 ARGS --guest-timestamps-only)
agc_unified_test_mode(agc_driver_border_color_table_positive agc_driver_border_color_table_registers_tests SKIPS ARGS --positive
        ENVIRONMENT ANYPS5_NO_SHADER_CACHE=1)
agc_unified_test_mode(agc_driver_unified_cancel_readback agc_driver_unified_aba_readback_tests SKIPS ARGS --cancel
        ENVIRONMENT ANYPS5_NO_SHADER_CACHE=1)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    foreach(mode IN ITEMS triangle rect7 rect17 indirect_triangle indirect_rect17 timed_triangle)
        agc_unified_test_mode(agc_driver_unified_coverage_${mode} agc_driver_rect_list_indirect_tests TIMEOUT 60 ARGS --${mode}
                ENVIRONMENT ${agcUnifiedRouted})
    endforeach()
    if(TEST agc_driver_unified_coverage_timed_triangle)
        set_tests_properties(agc_driver_unified_coverage_timed_triangle PROPERTIES
                FAIL_REGULAR_EXPRESSION "SYNC-HAZARD-|VUID-|was not found but was requested by env var VK_INSTANCE_LAYERS")
    endif()
endif()

foreach(agcOverlayTest IN ITEMS Canvas Readers)
    string(TOLOWER "agc_overlay_${agcOverlayTest}" agcOverlayTestName)
    add_test_executable(${agcOverlayTestName}_tests Unified/tests/Overlay${agcOverlayTest}.cpp)
    target_include_directories(${agcOverlayTestName}_tests PRIVATE ${LIBS_INCLUDE_DIR})
    target_link_libraries(${agcOverlayTestName}_tests PRIVATE libSceAgcDriver libc)
    set_target_properties(${agcOverlayTestName}_tests PROPERTIES CXX_EXTENSIONS OFF)
    configure_windows_unwind(${agcOverlayTestName}_tests)
    agc_unified_test_mode(${agcOverlayTestName} ${agcOverlayTestName}_tests)
endforeach()

target_include_directories(agc_pipeline_cache_allocation_tests PRIVATE ${CMAKE_SOURCE_DIR}/3rdparty/zstd/lib)
target_link_libraries(agc_pipeline_cache_allocation_tests PRIVATE libzstd_static)
agc_unified_test_mode(agc_pipeline_cache_allocation_driver-update agc_pipeline_cache_allocation_tests TIMEOUT 25 ARGS driver-update
        ENVIRONMENT APS5_PIPELINE_CACHE_SAVE_INTERVAL_S=0)

set_property(SOURCE Unified/src/RecordLoop.cpp APPEND PROPERTY COMPILE_DEFINITIONS AGC_LABEL_SEQUENCE_TEST)
target_compile_definitions(agc_recorder_kept_bytes_tests PRIVATE AGC_LABEL_SEQUENCE_TEST)
foreach(thread IN ITEMS 0 1)
    agc_unified_test_mode(agc_unified_feedback_release_${thread} agc_recorder_kept_bytes_tests TIMEOUT 30 ARGS --feedback-release
            ENVIRONMENT APS5_RECODE_HOST_COPY_THREAD=${thread})
    agc_unified_test_mode(agc_unified_label_sequence_${thread} agc_recorder_kept_bytes_tests TIMEOUT 30 ARGS --label-sequence
            ENVIRONMENT APS5_RECODE_HOST_COPY_THREAD=${thread})
endforeach()

target_sources(agc_guest_memory_test_objects PRIVATE Unified/src/FastLock.cpp Unified/src/Waits.cpp Unified/src/TickClock.cpp Unified/tests/UnroutedMemory.cpp)
target_sources(agc_shader_memory_tests PRIVATE Unified/src/FastLock.cpp Unified/src/TickClock.cpp Unified/src/Waits.cpp Unified/src/SlotRequests.cpp Unified/src/SlotPatch.cpp Unified/tests/UnroutedMemory.cpp)
agc_unified_test_mode(agc_shader_table_patches agc_shader_memory_tests ARGS --table-patches)
agc_unified_test_mode(agc_shader_table_page_compare agc_shader_memory_tests ARGS --table-page-compare)
agc_unified_test_mode(agc_shader_gpu_image_tables agc_shader_memory_tests ARGS --gpu-image-tables ENVIRONMENT ANYPS5_NO_SHADER_CACHE=1)
agc_unified_test_mode(agc_shader_result_templates agc_shader_memory_tests ARGS --result-templates ENVIRONMENT ANYPS5_NO_SHADER_CACHE=1)
