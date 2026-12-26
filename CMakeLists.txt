cmake_minimum_required(VERSION 3.15)
project(rtstart81 C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "rtstart81 targets x64 explorer.exe - configure with -A x64")
endif()

# static CRT: no Visual C++ redistributable needed on the target machine
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(minhook STATIC
    third_party/minhook/src/buffer.c
    third_party/minhook/src/hook.c
    third_party/minhook/src/trampoline.c
    third_party/minhook/src/hde/hde32.c
    third_party/minhook/src/hde/hde64.c)
target_include_directories(minhook PUBLIC third_party/minhook/include)

add_library(rtstart81 SHARED
    src/dllmain.cpp
    src/log.cpp
    src/settings.cpp
    src/startmenu.cpp
    src/input.cpp
    src/trace.cpp
    src/resources.cpp
    src/propsheet.cpp
    src/usertile.cpp src/launcher.cpp src/pin.cpp src/diag.cpp src/tiles.cpp)
target_compile_definitions(rtstart81 PRIVATE UNICODE _UNICODE)
target_compile_options(rtstart81 PRIVATE /W3 /EHsc /std:c++17)
target_link_libraries(rtstart81 PRIVATE minhook dwmapi psapi shlwapi user32 ole32 advapi32 shell32 comctl32)

add_executable(rtstart81_exe src/injector.cpp)
set_target_properties(rtstart81_exe PROPERTIES OUTPUT_NAME rtstart81 WIN32_EXECUTABLE TRUE)
# GUI subsystem (no console window for the --watch autostart), entry point is still wmain
target_link_options(rtstart81_exe PRIVATE /ENTRY:wmainCRTStartup)
target_compile_definitions(rtstart81_exe PRIVATE UNICODE _UNICODE)
target_link_libraries(rtstart81_exe PRIVATE shlwapi user32 advapi32)
