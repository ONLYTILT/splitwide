cmake_minimum_required(VERSION 3.20)
project(Splitwide CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# GUI subsystem (no console window at logon); wmain kept as entry, console attached for CLI use
add_executable(splitwide WIN32 main.cpp)
target_compile_definitions(splitwide PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(splitwide PRIVATE /EHsc /permissive- /W4 /utf-8 /bigobj)
# uiAccess: the overlay goes above Task View / Start. Windows only starts such an exe when it is
# signed by a trusted certificate and lives in a secure folder (Program Files) - see install.ps1.
# -DSPLITWIDE_UIACCESS=OFF builds a test exe that runs from anywhere (overlay stays below Task View).
option(SPLITWIDE_UIACCESS "uiAccess manifest (needs signing + Program Files)" ON)
if(SPLITWIDE_UIACCESS)
  target_link_options(splitwide PRIVATE /ENTRY:wmainCRTStartup /MANIFEST:EMBED "/MANIFESTUAC:level='asInvoker' uiAccess='true'")
else()
  target_link_options(splitwide PRIVATE /ENTRY:wmainCRTStartup /MANIFEST:EMBED "/MANIFESTUAC:level='asInvoker' uiAccess='false'")
endif()
target_link_libraries(splitwide PRIVATE d3d11 dxgi dwmapi windowsapp user32 shell32 advapi32 gdi32 setupapi)
