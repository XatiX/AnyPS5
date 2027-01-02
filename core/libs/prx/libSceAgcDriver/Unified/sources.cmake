if(ANYPS5_GPU_BACKEND STREQUAL "unified")
    file(GLOB agcUnifiedSources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Unified/src/*.cpp)
    list(APPEND agcDriverSources ${agcUnifiedSources})
    file(GLOB agcUnifiedExecutionTests CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Unified/tests/execution/*.cpp)
    file(GLOB agcUnifiedTestFragments CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Unified/tests/cmake/*.cmake)
    list(SORT agcUnifiedTestFragments)
    set(agcUnifiedBranch unknown)
    if(GIT_EXECUTABLE)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_SOURCE_DIR}" rev-parse --abbrev-ref HEAD
                OUTPUT_VARIABLE agcUnifiedBranch OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    set_property(SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/Unified/src/PerformanceOverlay.cpp APPEND PROPERTY COMPILE_DEFINITIONS
            "APS5_BUILD_INFO=\"${agcUnifiedBranch} ${CMAKE_BUILD_TYPE} ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}\"")
    set(agcUnifiedShaderDir ${CMAKE_CURRENT_BINARY_DIR}/generated/prx/libSceAgcDriver/Unified/shaders)
    set(agcUnifiedShaders
        "DccClear.comp|DccClear|DCC_CLEAR_SPV"
        "DccClearVolume.comp|DccClearVolume|DCC_CLEAR_VOLUME_SPV"
        "DccScan.comp|DccScan|DCC_SCAN_SPV"
        "DccSingleExpand.comp|DccSingleExpand|DCC_SINGLE_EXPAND_SPV"
        "DccColorClear.vert|DccColorClearVert|DCC_COLOR_CLEAR_VERT_SPV"
        "DccColorClearFloat.frag|DccColorClearFloatFrag|DCC_COLOR_CLEAR_FLOAT_FRAG_SPV"
        "DccColorClearUint.frag|DccColorClearUintFrag|DCC_COLOR_CLEAR_UINT_FRAG_SPV"
        "DccColorClearSint.frag|DccColorClearSintFrag|DCC_COLOR_CLEAR_SINT_FRAG_SPV"
        "CmaskColorClear.vert|CmaskColorClearVert|CMASK_COLOR_CLEAR_VERT_SPV"
        "CmaskColorClearFloat.frag|CmaskColorClearFloatFrag|CMASK_COLOR_CLEAR_FLOAT_FRAG_SPV"
        "CmaskColorClearUint.frag|CmaskColorClearUintFrag|CMASK_COLOR_CLEAR_UINT_FRAG_SPV"
        "CmaskColorClearSint.frag|CmaskColorClearSintFrag|CMASK_COLOR_CLEAR_SINT_FRAG_SPV"
        "HtileScan.comp|HtileScan|HTILE_SCAN_SPV"
        "HtileClear.vert|HtileClearVert|HTILE_CLEAR_VERT_SPV"
        "SampleFold.comp|SampleFold|SAMPLE_FOLD_SPV"
        "UploadScatter.comp|UploadScatter|UPLOAD_SCATTER_SPV"
        "DispatchArguments.comp|DispatchArguments|DISPATCH_ARGUMENTS_SPV"
        "TextureDetile.comp|TextureDetile|TEXTURE_DETILE_SPV"
        "TextureDetile.comp|TextureDetileImage|TEXTURE_DETILE_IMAGE_SPV|LINEAR_IMAGE"
        "TextureDetile.comp|TextureDetileImageArray|TEXTURE_DETILE_IMAGE_ARRAY_SPV|LINEAR_IMAGE|LINEAR_IMAGE_ARRAY"
        "TextureDetile.comp|TextureDetileWords|TEXTURE_DETILE_WORDS_SPV|WHOLE_WORDS"
        "TextureDetile.comp|TextureDetileImageWords|TEXTURE_DETILE_IMAGE_WORDS_SPV|LINEAR_IMAGE|WHOLE_WORDS"
        "TextureDetile.comp|TextureDetileImageArrayWords|TEXTURE_DETILE_IMAGE_ARRAY_WORDS_SPV|LINEAR_IMAGE|LINEAR_IMAGE_ARRAY|WHOLE_WORDS"
        "DrawArguments.comp|DrawArguments|DRAW_ARGUMENTS_SPV"
        "DrawArgumentsBatch.comp|DrawArgumentsBatch|DRAW_ARGUMENTS_BATCH_SPV"
        "MeshRestart.comp|MeshRestart|MESH_RESTART_SPV"
        "OverlayShapes.vert|OverlayShapesVert|OVERLAY_SHAPES_VERT_SPV"
        "OverlayShapes.frag|OverlayShapesFrag|OVERLAY_SHAPES_FRAG_SPV")
    foreach(agcUnifiedShader IN LISTS agcUnifiedShaders)
        string(REPLACE "|" ";" agcUnifiedShaderParts "${agcUnifiedShader}")
        list(GET agcUnifiedShaderParts 0 agcUnifiedShaderFile)
        list(GET agcUnifiedShaderParts 1 agcUnifiedShaderName)
        list(GET agcUnifiedShaderParts 2 agcUnifiedShaderSymbol)
        set(agcUnifiedShaderDefines)
        list(LENGTH agcUnifiedShaderParts agcUnifiedShaderPartCount)
        if(agcUnifiedShaderPartCount GREATER 3)
            list(SUBLIST agcUnifiedShaderParts 3 -1 agcUnifiedShaderDefines)
            list(TRANSFORM agcUnifiedShaderDefines REPLACE "(.+)" "-D\\1=1")
        endif()
        set(agcUnifiedShaderSource ${CMAKE_CURRENT_SOURCE_DIR}/Unified/shaders/${agcUnifiedShaderFile})
        set(agcUnifiedShaderSpv ${agcUnifiedShaderDir}/${agcUnifiedShaderName}.spv)
        set(agcUnifiedShaderHeader ${agcUnifiedShaderDir}/${agcUnifiedShaderName}_spv.h)
        add_custom_command(
                OUTPUT "${agcUnifiedShaderHeader}"
                COMMAND ${CMAKE_COMMAND} -E make_directory "${agcUnifiedShaderDir}"
                COMMAND "$<TARGET_FILE:glslang-standalone>" -V --target-env vulkan1.1 ${agcUnifiedShaderDefines} -o "${agcUnifiedShaderSpv}" "${agcUnifiedShaderSource}"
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
