# 16ch IR Renderer - Windows build
#
# Configure / build (Developer PowerShell not required):
#   cmake -S windows -B build/windows -G "Visual Studio 17 2022" -A x64
#   cmake --build build/windows --config Release
#   build/windows/Release/ir-renderer-tests.exe
#
# Targets:
#   ir16_core           static lib  - DSP, WAV/JSON I/O, session extraction, head-tracking math
#   ir16_platform       static lib  - WASAPI devices / engine, Winsock2 OSC receiver
#   ir16_appcontroller  static lib  - UI-independent application controller
#   ir-renderer-16ch    WIN32 GUI   - the application
#   ir-renderer-tests   console     - automated verification suite

cmake_minimum_required(VERSION 3.20)

# Static CRT (/MT, /MTd) so the portable package has no VC++ redistributable dependency.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

project(ir_renderer_16ch_windows LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

if(NOT MSVC)
    message(WARNING "This project is designed for MSVC (Visual Studio 2022). Other compilers are untested.")
endif()

set(IR16_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# ---------------------------------------------------------------------------
# Common compile settings
# ---------------------------------------------------------------------------
add_library(ir16_options INTERFACE)
target_include_directories(ir16_options INTERFACE ${IR16_ROOT}/include)
target_compile_definitions(ir16_options INTERFACE
    UNICODE _UNICODE NOMINMAX
    _CRT_SECURE_NO_WARNINGS _USE_MATH_DEFINES
    _WIN32_WINNT=0x0A00 WINVER=0x0A00)
if(MSVC)
    target_compile_options(ir16_options INTERFACE
        /utf-8 /W3 /permissive- /Zc:__cplusplus /EHsc /MP
        $<$<CONFIG:Release>:/O2 /fp:precise>)
endif()

set(IR16_SYSTEM_LIBS
    ole32 uuid avrt mmdevapi ws2_32 d2d1 dwrite windowscodecs
    comctl32 comdlg32 shell32 user32 gdi32 dwmapi)

# ---------------------------------------------------------------------------
# Core (opus-core)
# ---------------------------------------------------------------------------
add_library(ir16_core STATIC
    src/core/RealtimeDSP.cpp
    src/core/DspOffline.cpp
    src/core/WaveFileIo.cpp
    src/core/VirtualAsioBridge.cpp
    include/CoreTypes.h
    include/RealtimeDSP.h
    include/DspOffline.h
    include/WaveFileIo.h
    include/VirtualAsioBridge.h)
target_link_libraries(ir16_core PUBLIC ir16_options shell32 ole32 uuid)

# ---------------------------------------------------------------------------
# Platform audio + OSC (sonnet-audio)
# ---------------------------------------------------------------------------
add_library(ir16_platform STATIC
    src/platform/WasapiDeviceCatalog.cpp
    src/platform/RealtimeAudioEngine.cpp
    src/platform/OscReceiver.cpp
    include/WasapiDeviceCatalog.h
    include/RealtimeAudioEngine.h
    include/OscReceiver.h)
target_link_libraries(ir16_platform PUBLIC ir16_core ole32 uuid avrt mmdevapi ws2_32 user32)

# ---------------------------------------------------------------------------
# Application controller (sonnet-ui), UI-toolkit independent
# ---------------------------------------------------------------------------
add_library(ir16_appcontroller STATIC
    src/ui/AppController.cpp
    include/AppController.h)
target_link_libraries(ir16_appcontroller PUBLIC ir16_platform ir16_core ${IR16_SYSTEM_LIBS})

# ---------------------------------------------------------------------------
# GUI application
# ---------------------------------------------------------------------------
set(IR16_APP_MANIFEST ${CMAKE_CURRENT_BINARY_DIR}/ir-renderer-16ch.manifest)
file(WRITE ${IR16_APP_MANIFEST} [=[<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity type="win32" name="IR16.Renderer.App" version="1.0.0.0" processorArchitecture="*"/>
  <description>16ch IR Renderer</description>
  <dependency>
    <dependentAssembly>
      <assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls" version="6.0.0.0"
                        processorArchitecture="*" publicKeyToken="6595b64144ccf1df" language="*"/>
    </dependentAssembly>
  </dependency>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
    </application>
  </compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2</dpiAwareness>
      <activeCodePage xmlns="http://schemas.microsoft.com/SMI/2019/WindowsSettings">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
</assembly>
]=])

add_executable(ir-renderer-16ch WIN32
    src/main.cpp
    src/ui/MainWindow.cpp
    include/MainWindow.h
    ${IR16_APP_MANIFEST})
target_link_libraries(ir-renderer-16ch PRIVATE ir16_appcontroller ir16_platform ir16_core ${IR16_SYSTEM_LIBS})

# ---------------------------------------------------------------------------
# User-mode 16ch Virtual ASIO Driver COM DLL (for Dolby Atmos Renderer / DAWs)
# ---------------------------------------------------------------------------
add_library(ir16_virtual_asio SHARED
    src/asio/VirtualAsioDriver.cpp
    src/asio/VirtualAsioDriver.def
    src/core/VirtualAsioBridge.cpp
    include/AsioAbi.h
    include/VirtualAsioBridge.h)
set_target_properties(ir16_virtual_asio PROPERTIES
    OUTPUT_NAME "ir16_virtual_asio"
    PREFIX "")
target_link_libraries(ir16_virtual_asio PRIVATE ir16_options ole32 uuid avrt winmm advapi32 user32)

# ---------------------------------------------------------------------------
# Quest 3 / Virtual Desktop OpenXR -> OSC UDP bridge
# ---------------------------------------------------------------------------
add_executable(quest-osc-bridge
    src/tools/quest_osc_bridge.cpp)
target_include_directories(quest-osc-bridge PRIVATE
    ${IR16_ROOT}/third_party)
target_link_libraries(quest-osc-bridge PRIVATE
    ir16_options
    d3d11
    dxgi
    user32
    gdi32
    ws2_32
    advapi32
    winmm)

# ---------------------------------------------------------------------------
# Verification tests
# ---------------------------------------------------------------------------
add_executable(ir-renderer-tests
    tests/VerificationTests.cpp)
add_dependencies(ir-renderer-tests ir16_virtual_asio)
target_link_libraries(ir-renderer-tests PRIVATE ir16_appcontroller ir16_platform ir16_core ${IR16_SYSTEM_LIBS})
target_compile_definitions(ir-renderer-tests PRIVATE
    IR16_TEST_TEMP_ROOT="${CMAKE_CURRENT_BINARY_DIR}/test-temp")

enable_testing()
add_test(NAME verification COMMAND ir-renderer-tests)

# Place the built-in IR placeholder folders next to the built exe so the app finds
# Resources/BuiltInIR/<Preset>/ when run from the build tree.
set(IR16_BUILTIN_IR_SRC ${IR16_ROOT}/../Sources/Resources/BuiltInIR)
if(EXISTS ${IR16_BUILTIN_IR_SRC})
    add_custom_command(TARGET ir-renderer-16ch POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                ${IR16_BUILTIN_IR_SRC}
                $<TARGET_FILE_DIR:ir-renderer-16ch>/Resources/BuiltInIR
        COMMENT "Copying BuiltInIR placeholders next to ir-renderer-16ch.exe")
endif()
