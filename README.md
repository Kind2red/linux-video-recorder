# Linux C++网络视频录像与回放服务

当前阶段：视频信息读取与本地媒体不转码保存。尚未实现网络接入、录像控制、分段保存或回放服务。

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
