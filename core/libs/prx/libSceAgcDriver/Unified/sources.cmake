if(ANYPS5_GPU_BACKEND STREQUAL "unified")
    add_compile_definitions(ANYPS5_UNIFIED=1)
    file(GLOB agcUnifiedSources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Unified/src/*.cpp)
    list(APPEND agcDriverSources ${agcUnifiedSources})
    set(agcUnifiedShaderDir ${CMAKE_CURRENT_BINARY_DIR}/generated/prx/libSceAgcDriver/Unified/shaders)
    set(agcUnifiedShaders
        "DccClear.comp|DccClear|DCC_CLEAR_SPV"
        "DccClearVolume.comp|DccClearVolume|DCC_CLEAR_VOLUME_SPV"
        "DccScan.comp|DccScan|DCC_SCAN_SPV"
        "DccColorClear.vert|DccColorClearVert|DCC_COLOR_CLEAR_VERT_SPV"
        "DccColorClearFloat.frag|DccColorClearFloatFrag|DCC_COLOR_CLEAR_FLOAT_FRAG_SPV"
        "DccColorClearUint.frag|DccColorClearUintFrag|DCC_COLOR_CLEAR_UINT_FRAG_SPV"
        "DccColorClearSint.frag|DccColorClearSintFrag|DCC_COLOR_CLEAR_SINT_FRAG_SPV"
        "CmaskColorClear.vert|CmaskColorClearVert|CMASK_COLOR_CLEAR_VERT_SPV"
        "CmaskColorClearFloat.frag|CmaskColorClearFloatFrag|CMASK_COLOR_CLEAR_FLOAT_FRAG_SPV"
        "CmaskColorClearUint.frag|CmaskColorClearUintFrag|CMASK_COLOR_CLEAR_UINT_FRAG_SPV"
        "CmaskColorClearSint.frag|CmaskColorClearSintFrag|CMASK_COLOR_CLEAR_SINT_FRAG_SPV"
        "HtileScan.comp|HtileScan|HTILE_SCAN_SPV"
        "HtileClear.vert|HtileClearVert|HTILE_CLEAR_VERT_SPV")
    foreach(agcUnifiedShader IN LISTS agcUnifiedShaders)
        string(REPLACE "|" ";" agcUnifiedShaderParts "${agcUnifiedShader}")
        list(GET agcUnifiedShaderParts 0 agcUnifiedShaderFile)
        list(GET agcUnifiedShaderParts 1 agcUnifiedShaderName)
        list(GET agcUnifiedShaderParts 2 agcUnifiedShaderSymbol)
        set(agcUnifiedShaderSource ${CMAKE_CURRENT_SOURCE_DIR}/Unified/shaders/${agcUnifiedShaderFile})
        set(agcUnifiedShaderSpv ${agcUnifiedShaderDir}/${agcUnifiedShaderName}.spv)
        set(agcUnifiedShaderHeader ${agcUnifiedShaderDir}/${agcUnifiedShaderName}_spv.h)
        add_custom_command(
                OUTPUT "${agcUnifiedShaderHeader}"
                COMMAND ${CMAKE_COMMAND} -E make_directory "${agcUnifiedShaderDir}"
                COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.1 -o "${agcUnifiedShaderSpv}" "${agcUnifiedShaderSource}"
                COMMAND ${CMAKE_COMMAND} -DINPUT=${agcUnifiedShaderSpv} -DOUTPUT=${agcUnifiedShaderHeader}
                -DSYMBOL=${agcUnifiedShaderSymbol} -P "${CMAKE_CURRENT_SOURCE_DIR}/embed_spirv.cmake"
                DEPENDS "${agcUnifiedShaderSource}" glslang-standalone
                VERBATIM
        )
        list(APPEND agcDriverSources ${agcUnifiedShaderHeader})
    endforeach()
    function(agc_unified_route_existing_driver_tests)
        if(NOT BUILD_TESTING)
            return()
        endif()
        get_property(agcUnifiedTests DIRECTORY PROPERTY TESTS)
        foreach(agcUnifiedTest IN LISTS agcUnifiedTests)
            get_test_property(${agcUnifiedTest} ENVIRONMENT agcUnifiedTestEnvironment)
            if(agcUnifiedTest MATCHES "recode|unified" OR "${agcUnifiedTestEnvironment}" MATCHES "APS5_RECODE_")
                continue()
            endif()
            set_property(TEST ${agcUnifiedTest} APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=0")
        endforeach()
    endfunction()
    cmake_language(DEFER CALL agc_unified_route_existing_driver_tests)
endif()
