if(TARGET agc_driver_unified_sample_location_grid_tests)
    set_property(TEST agc_driver_unified_sample_location_grid APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1")
    set_tests_properties(agc_driver_unified_sample_location_grid PROPERTIES TIMEOUT 90)
endif()
