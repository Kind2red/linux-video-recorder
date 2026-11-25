# Linux C++网络视频录像与回放服务

当前阶段：视频信息读取工具。尚未实现网络接入、录像控制、分段保存或回放服务。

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
