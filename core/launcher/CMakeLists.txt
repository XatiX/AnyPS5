set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL_RENDER ON CACHE BOOL "" FORCE)
set(SDL_JOYSTICK OFF CACHE BOOL "" FORCE)
set(SDL_HAPTIC OFF CACHE BOOL "" FORCE)
set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
set(SDL_SENSOR OFF CACHE BOOL "" FORCE)
set(SDL_VULKAN OFF CACHE BOOL "" FORCE)
enable_language(C)
add_subdirectory(${CMAKE_SOURCE_DIR}/3rdparty/SDL2 ${CMAKE_BINARY_DIR}/3rdparty/SDL2 EXCLUDE_FROM_ALL)

set(launcherImgui ${CMAKE_SOURCE_DIR}/3rdparty/imgui)
add_library(launcher_imgui STATIC EXCLUDE_FROM_ALL
    ${launcherImgui}/imgui.cpp
    ${launcherImgui}/imgui_draw.cpp
    ${launcherImgui}/imgui_tables.cpp
    ${launcherImgui}/imgui_widgets.cpp
    ${launcherImgui}/backends/imgui_impl_sdl2.cpp
    ${launcherImgui}/backends/imgui_impl_sdlrenderer2.cpp)
target_include_directories(launcher_imgui SYSTEM PUBLIC ${launcherImgui})
target_compile_definitions(launcher_imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS IMGUI_DISABLE_DEMO_WINDOWS)
target_link_libraries(launcher_imgui PUBLIC SDL2-static)

add_library(launcher_core STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/Banner.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/GameInfo.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/GameProcess.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/LauncherSettings.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/RunHistory.cpp)
target_include_directories(launcher_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/../libs)
target_include_directories(launcher_core SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/3rdparty/stb)
target_compile_definitions(launcher_core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(launcher_core PRIVATE -Wall -Wextra)
set_target_properties(launcher_core PROPERTIES CXX_EXTENSIONS OFF)

add_executable(anyps5_launcher WIN32
    ${CMAKE_CURRENT_SOURCE_DIR}/src/LauncherWindow.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp)
target_link_libraries(anyps5_launcher PRIVATE launcher_core launcher_imgui)
target_compile_options(anyps5_launcher PRIVATE -Wall -Wextra -municode)
target_link_options(anyps5_launcher PRIVATE -municode -s)
set_target_properties(anyps5_launcher PROPERTIES
    CXX_EXTENSIONS OFF
    OUTPUT_NAME anyps5-launcher
    RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/core/relinker>")

if(BUILD_TESTING)
    add_test_executable(launcher_core_tests ${CMAKE_CURRENT_SOURCE_DIR}/tests/LauncherCoreTests.cpp)
    target_link_libraries(launcher_core_tests PRIVATE launcher_core)
    add_test(NAME launcher_core COMMAND launcher_core_tests)
    set_tests_properties(launcher_core PROPERTIES TIMEOUT 30)
    add_test(NAME launcher_output COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/LauncherOutput.py
        $<TARGET_FILE:relinker> $<TARGET_FILE:anyps5_launcher>)
    set_tests_properties(launcher_output PROPERTIES TIMEOUT 60)
endif()
