# Linux C++网络视频录像与回放服务

当前阶段：视频信息读取与本地媒体不转码保存。已新增网络输入、定时停止和信号停止；尚未实现断线重连、分段保存或回放服务。

## 当前功能

命令行接收一个媒体文件路径，输出首选视频流的编码名称、分辨率和容器时长。时长未知时输出unknown；参数错误、文件打不开或没有可用视频流时返回非零状态。使用RAII关闭输入并释放资源。

## 环境与构建

Ubuntu、C++17编译器、CMake、pkg-config和FFmpeg开发库。

```bash
sudo apt update
sudo apt install -y g++ cmake pkgconf ffmpeg libavformat-dev libavcodec-dev libavutil-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

## 生成测试文件并运行

```bash
mkdir -p samples
ffmpeg -f lavfi -i testsrc=size=640x360:rate=25 -t 5 -c:v mpeg4 -pix_fmt yuv420p samples/test.mp4
./build/video_info samples/test.mp4
```

预期：mpeg4，640 x 360，约5秒。样例为生成数据，不是实拍素材。

## 学习检查

能解释打开输入、读取流信息、定位视频流、读取codecpar及释放输入五个步骤。理解容器与编码的区别、时间单位换算、unique_ptr自定义删除器。运行成功不等于已经理解上述内容。

## 不转码保存 video_copy

```bash
./build/video_copy samples/test.mp4 samples/copy.mp4
```

支持本地普通文件作为输入，保留所有音频和视频流，跳过字幕、附件及数据流。按目标扩展名选择容器，当前限定.mp4、.mov、.mkv、.ts；编码必须受目标容器支持，否则报错，不自动转码。重新封装不保证字节级文件一致、所有元数据或字幕保留。

实现流编号映射、PTS/DTS及包时长的时间基准换算，并检查读包、写包、收尾和关闭错误。已有输出一律拒绝覆盖；先写同目录临时文件，正常完成后发布目标文件。普通异常时清理临时文件；强制杀进程仍可能留下临时文件，不承诺掉电一致性。输出目录必须已存在，且文件系统需支持硬链接。

## 自动化检查

需要Python 3、ffmpeg和ffprobe。测试在build中生成临时素材，不使用私人媒体：

```bash
python3 tests/test_remux.py
```

覆盖纯视频、含B帧且音频排在前面的文件、字幕跳过后的流映射、目标已存在及输入输出同路径、错误路径和格式、纯音频输入、真实输出I/O失败。比较编码、音视频参数、包内容SHA-256、时间戳及容器时长，并实际解码输出确认没有解码错误。写入失败通过限制子进程输出文件大小模拟，不会填满磁盘。

参考FFmpeg官方重新封装示例：https://ffmpeg.org/doxygen/trunk/remuxing_8c-example.html
源码中文注释解释资源管理、流映射、数据包所有权及时间戳转换。


## 网络录像（video_record）

场景：从摄像头或视频服务提供的网络地址读取编码后的音视频，保存为本地文件，不进行转码。
`video_copy`继续只处理本地文件；两个程序共用`src/video_copy.cpp`的封装代码，由CMake编译定义区分。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
./build/video_record 'rtsp://摄像头地址/视频流' samples/record.mp4 30
```

- 参数：网络URL、尚不存在的输出路径、录像秒数（大于0，最多86400）。
- 接入RTSP（TCP传输）和HTTP/HTTPS；具体编码必须受输出容器支持。
- 秒数是流信息探测完成后、读包阶段的实际时间上限，不保证输出媒体时长精确等于这个值。
- 有限HTTP文件可能提前读完。打开、探测和每次读包各有10秒等待上限，由FFmpeg中断回调检查。
- Ctrl+C或SIGTERM请求正常停止，有数据时写文件尾再发布文件；尚无数据、连接失败或读写错误则报错并清理临时文件。
- 不覆盖旧文件；强制杀进程或掉电仍可能留下临时文件。
- 当前没有断线重连、分段、时间戳修复、后台服务或硬件驱动功能。

本机验证（不需要摄像头）：

```bash
# 先准备索引位于文件头的HTTP测试素材（已存在则复用）
ffmpeg -v error -n -i samples/test.mp4 -c copy -movflags +faststart samples/test-http.mp4
# 终端一，从项目目录提供一个HTTP媒体地址
python3 -m http.server 8000 --bind 127.0.0.1 --directory samples
# 终端二
./build/video_record http://127.0.0.1:8000/test-http.mp4 samples/http-record.mp4 30
ffmpeg -v error -xerror -i samples/http-record.mp4 -f null -
```

这个演示会尽快读取有限文件，不会强制等待30秒。持续视频流和异常情形由以下测试覆盖：

```bash
python3 tests/test_remux.py
python3 tests/test_network.py
```

已通过本机HTTP文件、持续HTTP MPEG-TS、定时停止、SIGINT停止、阻塞超时测试；RTSP/HTTPS接入路径已实现，尚未进行真实摄像头/HTTPS服务联调。
中断机制参考：[FFmpeg AVIOInterruptCB官方说明](https://ffmpeg.org/doxygen/trunk/structAVIOInterruptCB.html)。


## 问题排查记录

见 [Bug 排查与修复记录](docs/BUG_LOG.md)。后续修复继续追加到该文件，记录现象、原因、处理和验证结果。
