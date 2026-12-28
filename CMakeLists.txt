cmake_minimum_required(VERSION 3.20)
project(DeskZones VERSION 0.4.3 LANGUAGES CXX RC)
configure_file(src/version.h.in generated/version.h @ONLY)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE MinSizeRel)
endif()
# 별도 런타임 설치가 필요 없도록 정적으로 링크한다.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(DeskZones WIN32 src/main.cpp src/zone.cpp src/drop.cpp src/remote.cpp src/sftp.cpp src/config.cpp src/app.rc)
target_include_directories(DeskZones PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_compile_definitions(DeskZones PRIVATE UNICODE _UNICODE NOMINMAX
  _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A000006)
target_link_libraries(DeskZones PRIVATE ole32 shell32 shlwapi dwmapi comctl32 comdlg32 gdi32 user32 advapi32 uuid)
if(MSVC)
  target_compile_options(DeskZones PRIVATE /W4 /utf-8)
  target_link_options(DeskZones PRIVATE /MANIFEST:NO) # app.rc 의 매니페스트 사용
else()
  target_compile_options(DeskZones PRIVATE -Wall -Wextra)
  target_link_options(DeskZones PRIVATE -municode -static -s)
endif()
