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

# 网络版复用封装代码，启用URL、超时与停止控制。
add_executable(video_record src/video_copy.cpp)
target_compile_definitions(video_record PRIVATE NETWORK_RECORDER)
target_link_libraries(video_record PRIVATE PkgConfig::FFMPEG)
target_compile_options(video_record PRIVATE -Wall -Wextra -Wpedantic)

add_executable(video_segment src/video_segment.cpp)
target_link_libraries(video_segment PRIVATE PkgConfig::FFMPEG)
target_compile_options(video_segment PRIVATE -Wall -Wextra -Wpedantic)

add_executable(video_history src/video_history.cpp)
target_link_libraries(video_history PRIVATE PkgConfig::FFMPEG)
target_compile_options(video_history PRIVATE -Wall -Wextra -Wpedantic)

find_package(Threads REQUIRED)
add_executable(video_serve src/video_serve.cpp)
target_link_libraries(video_serve PRIVATE PkgConfig::FFMPEG Threads::Threads)
target_compile_options(video_serve PRIVATE -Wall -Wextra -Wpedantic)

# Web control launches the sibling recorder executable.
add_dependencies(video_serve video_segment)
