# Linux C++网络视频录像与回放服务

当前阶段：视频信息读取与本地媒体不转码保存。已新增网络输入、定时停止和信号停止；已支持独立的分段录像程序；尚未实现断线重连或回放服务。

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


## 分段录像 video_segment

用于持续视频流：每到目标时长，等待下一个首选视频关键帧，关闭上一段，再把该关键帧写入新段。不会调用外部ffmpeg完成录像；C++程序直接使用libavformat读写。以下Python演示仅负责生成测试输入。

### 实时体验

终端一（先启动，保持运行；需要FFmpeg带libx264编码器）：

```bash
cd /home/asus/Projects/video-recorder
python3 tools/serve_test_stream.py
```

终端二：

```bash
cd /home/asus/Projects/video-recorder
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
./build/video_segment http://127.0.0.1:8001/live.ts samples/segments-demo 20 5
```

参数依次为URL、新输出目录、总录像秒数、每段目标秒数。输出目录由程序创建，父目录必须存在；每次运行换一个目录名。视频探测可能先花几秒，总时长从进入读包阶段开始计时。

```text
samples/segments-demo/
  record_0001.mp4
  record_0002.mp4
  record_0003.mp4
  ...
```

每完成一段立即打印Saved，当前段先写临时文件。按Ctrl+C会收尾并保存当前段；普通错误只清理未完成段，已经发布的完整段保留。强制杀进程或掉电仍可能残留临时文件。

### 源码位置

- `src/video_segment.cpp`：独立入口，关键帧分段、公共时间起点和逐段收尾。
- `src/media_support.hpp`：从原程序提取的共享资源管理、临时文件、超时与信号处理。
- `src/video_copy.cpp`：原本地复制和单文件网络保存入口，命令不变。
- `tools/serve_test_stream.py`：实时生成测试画面及声音的HTTP服务，默认8001端口，不影响8000静态服务。

### 边界与限制

- 当前输出固定MP4，只保留首选的一条视频流及全部音频，跳过其他视频、字幕和附件；编码需被MP4支持。
- 分段使用视频解码时间戳（缺失时用展示时间戳），总时长使用实际经过时间。有限文件会读完即停，文件分段仍按媒体时间划分。
- 只在关键帧切换，时长可能超过设定值；源流需提供可独立解码的关键帧（例如闭合GOP/IDR）。仅有关键帧标志不能保证任意开放GOP编码都可独立播放。
- 等首个关键帧时丢弃之前的包；跨流交错导致早于新段起点的音频晚到时会丢弃这些包，边界不承诺音频无缝。
- 各流减去共同时间起点，保持相对时间；不支持缺失时间戳、时间戳倒退、流动态变化、自动重连或磁盘空间自动清理。
- 本机实时HTTP、H.264闭合GOP含B帧及AAC已测试；RTSP摄像头和HTTPS仍待真实联调。

### 验证

```bash
python3 tests/test_segments.py
```

覆盖编号、2秒目标分段、关键帧开头、独立解码、音视频流、单调DTS、视频包哈希保留、拒绝旧目录、参数错误、写盘失败清理，以及实时输入的定时/SIGINT收尾。
关键帧切分原则参考[FFmpeg分段文档](https://ffmpeg.org/ffmpeg-formats.html#segment_002c-stream_005fsegment_002c-ssegment)；此项目自行管理每段文件，没有使用FFmpeg segment muxer。
