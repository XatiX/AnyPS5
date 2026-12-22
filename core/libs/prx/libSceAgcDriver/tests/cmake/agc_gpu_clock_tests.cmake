add_test_executable(agc_gpu_clock_tests EXCLUDE_FROM_ALL tests/GpuClock.cpp Graphics/src/GpuClock.cpp)
target_include_directories(agc_gpu_clock_tests PRIVATE ${LIBS_INCLUDE_DIR})
target_link_libraries(agc_gpu_clock_tests PRIVATE libc)
set_target_properties(agc_gpu_clock_tests PROPERTIES CXX_EXTENSIONS OFF)
configure_windows_unwind(agc_gpu_clock_tests)

if(BUILD_TESTING)
    agc_add_default_test(agc_gpu_clock_tests)
endif()
