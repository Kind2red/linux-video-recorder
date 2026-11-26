cmake_minimum_required(VERSION 3.16)
project(video_recorder LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavformat libavcodec libavutil)

add_executable(video_info src/video_info.cpp)
target_link_libraries(video_info PRIVATE PkgConfig::FFMPEG)
target_compile_options(video_info PRIVATE -Wall -Wextra -Wpedantic)

add_executable(video_copy src/video_copy.cpp)
target_link_libraries(video_copy PRIVATE PkgConfig::FFMPEG)
target_compile_options(video_copy PRIVATE -Wall -Wextra -Wpedantic)
