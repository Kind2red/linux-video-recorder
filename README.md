# Linux C++网络视频录像与回放服务

当前阶段：已实现网络分段录像、断线重连、历史索引与网页回放、录像控制、来源配置、批量管理及存储保护。HTTP、HTTPS本机输入及RTSP/TCP模拟源已完成联调；真实RTSP摄像头、公网HTTPS兼容性及HTTPS证书安全校验仍待验证。

项目背景、STAR讲解与后续面试反馈见 [项目背景与 STAR 面试思路](docs/PROJECT_STORY.md)。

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
  20261130_105000_0001.mp4
  20261130_105005_0002.mp4
  20261130_105010_0003.mp4
  index.tsv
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


## 录像索引与历史查询 video_history

每段MP4成功收尾并保存后，程序更新本次录像目录的`index.tsv`。文件名包含UTC时间和编号，例如`20261130_105000_0001.mp4`。旧录像文件不会被重命名，也不会自动补录索引。

索引包含：文件名、开始时间（UTC，精确到秒）、实际媒体时长（微秒）、文件大小（字节）和写入包数。时长通过重新打开完成的媒体文件获取，不使用目标分段时长代替。开始时间表示本机收到该段首个关键帧时的系统时间，不是摄像头原始拍摄时间。有限文件快速下载时，多段开始时间可能相同。

```bash
# 一次录像：使用新目录（实时测试服务需另开终端运行）
./build/video_segment http://127.0.0.1:8001/live.ts samples/history-demo 20 5
# 查询这次录像
./build/video_history samples/history-demo
# 扫描samples下各次录像目录，按开始时间排序
./build/video_history samples
# 按每段开始时间筛选；两端均包含，不是时间区间重叠查询
./build/video_history samples --from 2026-11-30T00:00:00Z --to 2026-11-30T23:59:59Z
```

注意：`Z`表示UTC，北京时间=UTC+8小时。例如北京时间18:00应填写10:00Z。查询显示开始时间、秒数、字节数、available/missing状态和绝对文件路径；复制路径到播放器即可播放，不包含网页播放器。零条匹配仅输出表头，属于成功查询。

实现文件：`src/recording_index.hpp`负责索引读写、UTC格式与校验；`src/video_history.cpp`负责目录扫描、筛选、排序和显示。索引采用TSV，避免增加数据库依赖；每段完成后整体写临时表再原子替换，适合当前单次录像、小规模历史管理。

异常处理：

- 未完成/写入失败的段不入表，临时文件自动清理。
- 视频保存与索引更新不是跨文件事务。如果视频已发布但索引更新失败，程序明确报错并保留视频；该视频尚未入表，需人工核对，当前没有自动重建索引功能。
- 查询时文件已被删除会显示missing，不改写历史索引。
- 无索引目录、损坏行、非法日期及起止时间颠倒均报错，不悄悄返回空历史。
- 索引原子替换避免普通并发查询读到半表；强制终止或掉电仍可能留下未入表文件/临时文件，不承诺断电持久化。
- 之前生成的`segments-demo`没有索引，直接查询会提示无索引。请录制到新目录体验本功能。

```bash
python3 tests/test_history.py
python3 tests/test_segments.py
```

测试覆盖查询时间边界、排序、跨目录查询、缺失文件、损坏索引，及真实分段媒体与索引的时长/大小一致性、定时与信号停止入表、索引更新失败时保留完整视频。


## 浏览器录像回放 video_serve

C++ HTTP服务提供历史列表和已保存MP4的播放/下载。当前是历史录像回放，不是/live.ts直播预览；只展示有index.tsv的完整录像，旧的无索引文件不会自动出现。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
# 默认仅在WSL本机监听，端口8080
./build/video_serve samples
```

在同一个网络环境访问`http://127.0.0.1:8080/`。如果Windows无法连接WSL本机端口，停止上面的服务，改为：

```bash
./build/video_serve samples 8080 0.0.0.0
# 另开WSL终端查询实际IP
hostname -I
```

Windows浏览器使用`http://<上面查到的WSL-IP>:8080/`，例如本次验证地址为`http://172.31.235.77:8080/`。WSL重启后IP可能改变。0.0.0.0是监听地址，不是浏览器访问地址；服务终端必须保持运行。此模式用于本机开发联调，服务没有登录认证，不用于公网部署。

页面提供录像列表、UTC开始时间筛选、播放按钮和下载入口。新录像完成后点“查询 / 刷新”。浏览器需支持源编码；已验证H.264/AAC录像，其他编码可下载后由系统播放器打开。视频不会为适配浏览器而自动转码。

### HTTP接口

- `GET /`：回放页面。
- `GET /api/recordings`：JSON录像列表，包含时间、时长、大小、可用状态及播放URL。
- `GET /api/recordings?from=2026-11-30T00:00:00Z&to=2026-11-30T23:59:59Z`：按录像开始时间筛选，两端包含。
- `GET /media/<URL编码的相对文件路径>`：只允许访问索引中的MP4。
- 媒体支持HEAD和单区间Range，例如`Range: bytes=0-1023`返回206；越界/不支持的多区间请求返回416。播放器可以读取文件尾索引、按需跳转。

### 实现与验证

`src/video_serve.cpp`负责Linux socket、请求解析、目录查询及分块发送；`src/playback_page.hpp`提供简单页面。固定4个工作线程、最多32个排队连接，读写设有超时；Ctrl+C停止服务。实现本项目需要的GET/HEAD、受限的录像控制POST和单区间Range，不是通用HTTP服务器。

```bash
python3 tests/test_playback.py
```

验证页面与JSON、UTC筛选、Unicode路径、文件缺失、完整文件与字节区间内容、后缀区间、HEAD、416、并发请求、索引刷新、非法路径以及真实FFmpeg网络读取/跳转。另已在Windows Edge打开实际5段录像，验证点击播放、画面时间前进、跳到第3秒及无媒体错误。

范围请求语义参考[RFC 9110](https://www.rfc-editor.org/rfc/rfc9110.html#name-range-requests)。


## 笔记本内置摄像头输入

`tools/serve_windows_camera.py`在Windows使用FFmpeg DirectShow采集摄像头，编码为H.264/MPEG-TS后通过HTTP提供给WSL程序。Linux端仍使用原来的video_segment、索引和回放逻辑。这是Windows现成驱动上的应用采集桥接，不是自行编写摄像头驱动或Linux V4L2采集。

### 启动

先关闭Windows相机、视频会议等可能占用摄像头的应用。在 **Windows PowerShell**（不是WSL终端）运行：

```powershell
python "\\wsl.localhost\Ubuntu\home\asus\Projects\video-recorder\tools\serve_windows_camera.py" --list-devices
python "\\wsl.localhost\Ubuntu\home\asus\Projects\video-recorder\tools\serve_windows_camera.py" --device "USB2.0 HD UVC WebCam"
```

脚本会显示实际输入URL，例如`http://172.31.224.1:18002/camera.ts`。这是Windows的WSL虚拟网卡地址，和浏览器回放时使用的WSL地址不同；重启后可能变化，使用本次启动打印的地址。

然后在 **WSL终端** 运行（URL换成上面打印的实际值，录像目录必须尚不存在）：

```bash
cd /home/asus/Projects/video-recorder
./build/video_segment http://172.31.224.1:18002/camera.ts samples/camera-demo 20 5
./build/video_history samples/camera-demo
```

在VS Code展开samples/camera-demo播放，或通过video_serve回放页刷新后播放。`/camera.ts`是供录像程序读取的输入地址，不是摄像头网页直播播放器。

### 设备与依赖

- 需要Windows Python 3.11+和带DirectShow、libx264的Windows版FFmpeg。WSL里的Linux ffmpeg不能直接代替。
- 本机已准备`.tools/ffmpeg.exe`，不提交GitHub。脚本优先使用`--ffmpeg`、FFMPEG_BINARY或PATH，最后查找项目内便携文件。
- 从GitHub重新克隆时，需自行准备Windows FFmpeg，可使用[FFmpeg官网列出的Windows构建](https://ffmpeg.org/download.html#build-windows)，放到`.tools/ffmpeg.exe`，或传`--ffmpeg C:\path\ffmpeg.exe`。
- 当工具在WSL共享路径时，脚本将exe缓存到Windows临时目录后运行，避免直接使用共享路径执行采集工具。
- 默认自动选择Windows的WSL虚拟网卡；可用`--bind`、`--port`覆盖。默认18002，避开本机Windows保留的7995—8094端口范围；不修改系统端口保留或防火墙。
- `--list-options --device "设备名"`查看支持的采集参数；可选`--size 640x480 --fps 30`，必须是设备支持的组合。未指定时让设备使用默认模式。

### 行为与验证

只有客户端请求/camera.ts才开启采集。默认不录音，同时仅允许一个视频采集客户端；第二个返回409。录像端结束或断开后自动停止编码进程并释放摄像头。启动不能产出画面时返回503，Windows终端打印具体错误；检查设备是否被其他应用占用、隐私权限和采集参数。按Ctrl+C停止输入服务。

```powershell
# 无摄像头模拟模式，不开启真实摄像头
python "\\wsl.localhost\Ubuntu\home\asus\Projects\video-recorder\tools\serve_windows_camera.py" --test-source
```

```bash
# 无硬件自动测试
python3 tests/test_camera_bridge.py
```

Windows和WSL的模拟测试覆盖MPEG-TS数据、单客户端限制、断开清理、重新连接及启动失败503。真实摄像头已验证：2026-11-30首次短时采集并分段；2026-12-01使用最终启动入口再次采集，生成3段可解码MP4，历史索引可查询。因关键帧间隔和输入缓冲，分段媒体时长不必精确等于目标值，停止时可能产生很短的最后一段。

测试录像位于本机samples/camera-demo-20261201，未上传GitHub。设备采集参数参考[FFmpeg DirectShow文档](https://ffmpeg.org/ffmpeg-devices.html#dshow)。


## 断线自动重连

在video_segment原命令后增加可选参数即可开启；旧命令不加参数时保持“有限文件读完就结束”的行为。

```bash
# 先保持摄像头输入服务运行；URL使用它打印的实际值
./build/video_segment http://172.31.224.1:18002/camera.ts samples/reconnect-demo 30 5 --retries 5 --retry-delay 2
```

- `--retries N`：本次运行最多额外连接N次，范围0—100，默认0（不重连）；是总重试次数，不是每次恢复后重新获得N次。
- `--retry-delay 秒`：每次重连前固定等待，默认2秒，大于0。
- `--read-timeout 秒`：每次打开、流探测和读包的等待上限，默认10秒，大于0。
- 开启重连时，总录像时间从第一次连接前开始计时，包含连接、探测和重试等待，不会重连一次就重置计时。未开启重连时，继续从初次探测完成后开始计时。
- 开启重连会把EOF视为直播源中断，因此不要对有限HTTP文件开启，否则可能重复录制同一文件。

### 中断后的数据处理

输入打开/探测/读包失败、等待超时、直播EOF会进入重试。已发布的完整MP4和索引保持不变；断开时当前未完成段直接清理，不把潜在损坏数据发布为完整录像。恢复后重新探测输入、选择视频流、建立新时间基准，等关键帧后另开一段；允许新连接的时间戳重新从零开始，文件编号沿用已完成段的下一个编号，不覆盖旧录像。

这意味着故障期间及被丢弃的未完成段会有画面缺失，不保证无缝录像。正常达到总时间或按Ctrl+C时，仍尝试收尾保存当前段。等待重连时也能用Ctrl+C立即停止。

输出写盘失败、容器不支持、索引失败、缺少视频或同一次连接内时间戳倒退等错误不进入网络重试，避免反复占用摄像头或把磁盘问题掩盖成网络问题。重试次数耗尽报错并非零退出；到达总时长且至少保存一段则正常结束。

### 验证

```bash
python3 tests/test_reconnect.py
python3 tests/test_segments.py
```

测试主动制造EOF、HTTP503和无响应输入，确认重连恢复、完整段/索引/编号保留、每段解码、次数上限、等待中SIGINT以及写盘故障不重试。使用本机HTTP模拟源完成，真实RTSP摄像头的故障恢复仍待设备联调。

手动体验：录制期间停止输入服务，再在重试耗尽前重新启动同一地址的服务；终端应先显示Retry，之后继续Saved。输出目录需使用新名字。该功能实现位于`src/video_segment.cpp`的`record_connection`及外层重试循环。


## 网页开始停止录像与状态

启动Windows摄像头输入服务并保持运行；在 **自己的WSL终端** 启动下面的服务，方便以后用Ctrl+C停止：

```bash
cd /home/asus/Projects/video-recorder
./build/video_serve samples 8080 0.0.0.0 --source http://172.31.224.1:18002/camera.ts
```

输入URL使用摄像头服务打印的实际地址。Windows浏览器打开`http://<WSL-IP>:8080/`，WSL-IP通过`hostname -I`查看。端口8080已被旧回放服务占用时，应先在旧服务终端Ctrl+C停止；也可换用8081并同时更换浏览器地址。

页面新增总时长、分段时长、重试次数，以及“开始录像”“停止录像”。每秒查询状态；录像过程中自动禁用重复开始，停止后自动刷新列表。每次开始创建新的`web-时间-编号`目录，不要求手动输入目录。第一次点击开始之前不会自动采集。

### 状态含义

- 未开始（idle）：尚未通过本服务启动录像。
- 正在连接视频源（starting）：录像进程已启动，正在连接和探测。
- 录像中（recording）：已经收到首个可写入视频段的数据。
- 断线，正在重连（reconnecting）：输入失败，正在等待或尝试重连。
- 正在停止并保存（stopping）：已发送SIGINT，等待录像程序收尾。
- 已停止（stopped）：录像进程正常退出，可以再次开始。
- 录像异常退出（error）：进程非零退出，页面显示退出码；检查输入服务、磁盘及目录。

源地址可由`--source`指定，也可通过网页保存HTTP/HTTPS/RTSP地址（见摄像头来源配置）。两处都未配置时仍可回放，但开始按钮禁用。网页不接受程序或命令。控制仅针对本服务启动的一个录像进程，不会控制其他终端手动运行的录像，也不会自动启动/停止Windows摄像头输入服务。摄像头输入只允许一个采集客户端，所以不要同时用终端和网页录制同一输入。

### 实现

`src/recorder_controller.hpp`负责posix_spawn启动同目录的video_segment、状态管道、互斥保护、SIGINT停止和waitpid回收。没有调用shell执行网页参数。video_segment通过RecorderState行报告真实的连接/录制/重连状态；监视线程持续读取管道，避免子进程输出堵塞。服务退出时会停止自己的录像进程并等待，异常卡住超过5秒才强制终止，强制终止不保证当前临时段可保留。

HTTP接口：

- `GET /api/recorder/status`：enabled、active、state、directory和exit_code。
- `POST /api/recorder/start`：form-urlencoded参数total_seconds、segment_seconds、retries，默认60、5、5；返回202，重复开始返回409。
- `POST /api/recorder/stop`：空请求体，停止是幂等操作；返回200代表已接受停止请求，需继续查询状态确认收尾完成。

控制POST要求`X-Recorder-Control: 1`；浏览器Origin如存在须与Host匹配。禁止跨站表单误触发；服务仍无用户登录认证，仅用于本机开发环境，不是公网控制平台。

### 验证

```bash
python3 tests/test_playback.py
python3 tests/test_recorder_control.py
```

覆盖四个并发开始请求仅一个成功、输入参数和请求来源校验、正常录像、重连恢复、停止收尾、重复停止、再次开始和新目录、总时长自动停止、异常状态、服务退出后无遗留录像进程。原回放、Range、默认只回放服务的行为通过回归验证。另用Windows Edge真实点击开始和停止，确认按钮状态、完成后列表刷新、新生成录像可播放；该浏览器验证使用模拟画面，不开启真实摄像头。


## 录像占用与剩余空间

页面顶部新增空间统计，每5秒刷新，点“查询 / 刷新”也会更新：

- 视频文件总大小与数量：扫描启动时指定的录像根目录及子目录，包含.mp4、.mkv、.mov、.ts（不区分大小写），包括旧录像、无索引视频和测试素材。不受列表时间筛选影响。
- 录像临时文件：统计上述视频格式的.part-*文件，包含正在写入和异常中断遗留的文件。
- 录像目录实际占用：该目录内全部普通文件（包括索引、音频和其他文件）的Linux已分配磁盘块总和；不包含目录元数据。
- 所在文件系统可用：录像目录所在Linux文件系统的available值。WSL虚拟磁盘的可用值不等于Windows宿主盘的剩余空间，不应据此推断C盘空间。

普通文件大小按字节数统计，实际占用按st_blocks×512统计；稀疏文件、块分配等会导致两者不同。硬链接按设备号+inode去重，符号链接不计入。扫描期间文件可能增长、发布或删除，所以这是近似实时快照，不能作为完全一致的事务数据；有文件读取失败时页面显示统计不完整提示。

HTTP接口：`GET /api/storage`，支持HEAD。返回video_count、video_bytes、temporary_count、temporary_bytes、directory_bytes、directory_allocated_bytes、filesystem_available_bytes、filesystem_capacity_bytes和skipped_files。

源码：`src/storage_stats.hpp`负责扫描与去重，`src/video_serve.cpp`提供接口，`src/playback_page.hpp`显示统计。修改后需重启网页服务并刷新浏览器；无需重启Windows摄像头输入。统计接口本身只统计；容量保护与可选循环清理见后文。

```bash
python3 tests/test_storage.py
```

测试覆盖无索引视频、旧视频、大写扩展名、临时文件增长、发布时硬链接去重、符号链接排除、文件删除后的更新、稀疏文件的逻辑大小与已分配空间、HEAD及页面字段；原回放测试通过。


## 录像管理与逐条删除

页面“录像管理”列表显示文件名、UTC开始时间、时长、大小，以及播放/下载/删除操作。删除先弹出所选相对路径和文件大小，取消不做任何操作，确认后永久删除该文件。删除成功自动刷新列表和空间统计；若正在本页面播放所删文件，会停止播放器并清空当前选择。

- 只允许删除录像根目录内、已记录在index.tsv中的完整MP4；不提供删除目录、无索引测试素材或临时文件的接口；批量操作见下节。
- 已经丢失的文件提供“移除记录”，只清理列表中的记录，不删除其他文件。
- 默认不重写原始index.tsv。成功删除后在该次录像目录的`.recording-deletions/文件名`写入D标记，回放列表和video_history均过滤这些记录；原始索引用作审计保留。
- 独立删除标记不受录像进程重写索引影响，所以边录像边删除已完成段，不会让旧记录重新出现。正在写入的段没有进入索引，不可删除。
- API使用文件版本（设备号、inode、大小、ctime）核对列表快照，发生变化返回409要求刷新；并发/重复删除同一文件是幂等的。
- 操作基于目录文件描述符逐层openat，拒绝绝对路径、../、目录符号链接和非普通文件；使用flock串行化删除操作，不调用shell或递归删除命令。

接口：`POST /api/recordings/delete`，form-urlencoded参数file为列表返回的相对路径，version为该行版本。要求`X-Recorder-Control: 1`及浏览器同源；GET不会删除文件。该服务仍是无登录认证的本机开发服务，不适合公网开放。

删除标记先创建为空以确认可写，视频unlink成功后写D提交；普通删除失败会回滚新空标记。异常中断留下的空标记不会隐藏仍存在的视频，再次删除可继续完成。如果文件已删除但标记提交失败，服务明确报错，列表可能暂显示缺失，可用“移除记录”完成处理。删除与标记不构成跨文件事务，不承诺掉电一致性。已有播放/下载连接可能短暂持有已删除文件，连接释放后磁盘空间才会完全回收。

改动后先停止页面正在进行的录像，重启WSL网页服务并刷新页面。无需重启Windows输入服务。源码涉及`src/video_serve.cpp`、`src/recording_deletions.hpp`及页面；历史查询共用删除标记过滤，空间统计排除标记文件的视频计数。

```bash
python3 tests/test_delete.py
```

所有删除测试使用build内独立临时测试目录，未删除用户真实录像。覆盖实际文件移除、列表/CLI/媒体不可再访问、大小下降、重复并发删除、请求保护、版本不符、路径越界、目录符号链接、未索引文件及临时文件拒绝、缺失记录清理、未提交标记恢复，以及真实录像进程继续写索引后记录不复活。另在Windows Edge对生成的测试视频验证取消保留、确认删除、列表清空和大小刷新至0 B。


## 多选批量删除与ZIP下载

录像管理表新增逐行勾选、“全选当前列表”、“删除所选”和“打包下载所选”，显示已选数量和视频总大小。全选只作用于当前时间筛选后的列表，最多100项；筛选隐藏的项目会取消选择。自动刷新保留仍可见且文件版本未变化的选择，不自动选择新出现的录像。

### 批量删除

点击后显示所选数量、总大小及最多10个路径供确认；取消不操作，确认后才请求删除。批量接口先校验整批路径、索引归属和版本，校验失败不删除任何录像。执行阶段可能遇到权限或I/O错误，接口逐项返回成功/失败，页面显示数量和失败原因，失败项目可重新选择后重试。不是跨文件事务，不承诺整批回滚。已丢失的记录可批量移除；当前正在写入的临时文件不能选择。

### 打包下载

仅能下载所选且仍存在的已索引MP4。每批最多100项、原始视频合计最多1 GiB。服务使用ZIP store模式打包，不重复压缩已经编码的视频；保留相对目录结构，跨目录同名视频不会互相覆盖，支持UTF-8中文文件名。

ZIP先写入匿名临时文件，完成后返回随机下载地址，页面自动开始下载。浏览器直接接收文件流，不在页面内将整个ZIP读成Blob。同一地址最长有效15分钟，期间允许重复GET、HEAD查询及单区间Range续传，兼容浏览器先请求后下载器接管的流程；不再因首次请求立即删除。过期包在后续HTTP请求或服务退出时清理，已经取得文件引用的活跃下载可继续发送。

为限制临时磁盘占用，正在准备、缓存及仍被活跃连接持有的归档合计最多2个，每批原始视频最多1GiB。准备新批次时，可替换最久未访问、已被GET访问过且当前无活跃连接的旧包，因此旧链接可能在15分钟内提前失效；两份都尚未使用或正在传输时返回409，不能无限堆积。一个包的多个连接共享同一文件，使用pread独立偏移。打包会暂时额外占用磁盘空间，不会把ZIP留在录像目录或上传外部。服务重启后链接失效，需要从网页重新打包。

原录像内容不修改。打包过程中发现源文件变化会报错，避免把变化中的数据当成完整下载。准备失败时不开始下载，页面显示错误。

### 接口与验证

- `POST /api/recordings/delete-batch`：批量删除，返回deleted_count、failed_count和逐项results。
- `POST /api/recordings/download-batch`：准备ZIP，返回url、bytes和filename。
- `GET/HEAD /api/downloads/<随机令牌>`：重复下载/查询ZIP，Content-Disposition为attachment；支持单区间Range、Accept-Ranges、206、416及稳定ETag。If-Range匹配时续传，不匹配返回完整200；HEAD始终返回完整文件大小。

两个批量POST均使用form-urlencoded，按file、version、file、version顺序传递选择项，最多64 KiB，并沿用自定义请求头及浏览器同源检查。源码：`src/recording_bulk.hpp`和`src/playback_page.hpp`。服务依然仅用于本机开发，不含账号权限系统。

```bash
python3 tests/test_bulk.py
```

全部测试仅使用临时生成文件。覆盖ZIP CRC/逐字节内容、UTF-8名称、同名文件目录隔离、重复请求/HEAD、并发Range拼接与续传、ETag、过期及活跃引用回收、归档数量限制、1GiB/100项边界、无效/重复/过期版本选择整批拒绝、特殊文件不阻塞、删除执行中的部分失败、重试及缺失记录移除。原单条删除、回放、占用统计测试通过。Windows Edge实际验证全选、刷新保留选择、ZIP下载后校验两段文件、批量删除取消与确认、列表清空和空间刷新，未操作用户真实录像。

更新后先停止网页录像，重启WSL网页服务并刷新浏览器，即可看到多选工具栏。

## 容量保护与可选循环清理

网页新增“存储保护”面板：默认录像上限10 GiB，最低剩余空间1 GiB，循环删除关闭。达到任一限制时拒绝开始或停止正在进行的网页录像，并显示停止原因。停止后不会自行恢复，请调整策略或释放空间后重新开始。

只有勾选循环删除、保存并确认后，才允许自动删除旧录像。清理按索引中的开始时间从早到晚，只删除已完成且已索引的MP4；正在写入的临时段、无索引素材不会删除。每轮最多尝试100项，清理不足或出现错误时停止录像。空闲时保存策略不会清理；下一次开始录像前可能先清理，因此即使后续输入连接失败，已经确认开启的清理仍可能发生。

策略保存到录像根目录`.storage-policy.tsv`，服务重启后继续使用；累计清理数量只统计本次服务。每个阈值设0表示关闭该项限制，两项都关闭时不能开启循环删除。页面使用GiB（1024³字节）。

保护在开始前及录制中每秒检查，不依赖浏览器保持打开，只管理本网页服务启动的子进程，不管理其他终端手动运行的录像。容量计算包含根目录内全部视频和临时视频，含旧素材与无索引视频；这些文件占用可能导致无法通过清理恢复空间。检查间隔及停止收尾仍可能产生额外数据，因此不是严格的字节上限，也不保证磁盘绝不写满。最低剩余空间来自WSL文件系统，不代表Windows宿主盘剩余空间。

接口：GET/HEAD `/api/storage/policy`；POST同地址保存form-urlencoded的`max_bytes`、`min_free_bytes`、`auto_delete`（0或1）。开启清理须另传`confirm_cleanup=1`，沿用控制请求头及同源校验。录像状态增加`storage_stopped`及`stop_reason`。服务仍用于本机开发，不含用户认证。

更新后先停止网页录像，再重启WSL网页服务并刷新浏览器；无需重启Windows摄像头输入服务。

```bash
python3 tests/test_storage_guard.py
```

测试仅使用临时生成数据，覆盖默认不删、阈值与确认校验、超限拒绝、录制中容量/低剩余空间停止、收尾解码、最早完整录像优先清理、临时与无索引文件保护、策略重启持久化及空闲不清理。未实际填满磁盘。原录像控制、空间统计、回放、批量及逐条删除回归通过。Windows Edge使用隔离测试目录验证保存、取消/确认开启、开始前清理、继续录像、手动停止和刷新后的策略显示；未删除用户真实录像。

## 网页摄像头来源配置

网页新增“摄像头来源”：填写HTTP、HTTPS或RTSP地址，点击“测试连接”读取视频编码和分辨率，点击“保存来源”切换下次录像输入。测试不保存、不录像；保存不自动开始录像，也不强制要求连接测试成功，允许先配置当前离线设备。正在录像（含启动、重连、停止收尾）时禁止测试和切换；测试期间也禁止另一次测试、保存和开始录像。其他客户端并发操作同样由后台检查，不仅依靠按钮禁用。

测试由C++直接调用FFmpeg打开网络输入、分析流并选择视频流，完成后RAII关闭连接。RTSP优先TCP。网络读写设置8秒超时并使用总探测期限中断回调，限制分析大小；系统DNS解析等底层阻塞不保证被回调立即打断。失败显示可读原因，不修改已保存地址。测试会短暂占用摄像头输入连接；单客户端设备需等测试释放后再录像。

保存到录像根目录`.camera-source`，通过同目录临时文件+rename替换，文件权限0600。未指定`--source`时，重启读取此文件；显式命令行`--source`在该次启动优先于保存文件。为长期使用网页配置，重启时去掉命令行地址：

```bash
cd /home/asus/Projects/video-recorder
./build/video_serve samples 8080 0.0.0.0
```

首次没有保存来源时，在网页填写Windows桥接服务打印的完整地址，例如`http://172.31.224.1:18002/camera.ts`（以实际输出为准）。以后换网络摄像头可填写其RTSP地址。浏览器不用直接访问摄像头，由WSL后台连接；因此填写的地址必须能从WSL访问。Windows桥接或设备输入服务仍需运行。本功能不增加网页直播播放器。

地址默认遮盖，勾选才显示，避免密码直接露出；配置文件仍是明文，服务接口会向页面返回当前地址。本项目无登录认证，当前实现用于本机开发，不应向不受信任网络暴露含摄像头凭据的控制服务。

接口：GET/HEAD `/api/source`返回url；POST同地址保存；POST `/api/source/test`返回codec、width、height。两个POST只接受一个form-urlencoded的url参数，并使用现有控制请求头及同源校验。只接受HTTP/HTTPS/RTSP，拒绝本地文件URL、空地址、控制字符与超长参数。探测协议白名单不允许读取本地文件。

源码位于`src/recorder_controller.hpp`（配置、锁与FFmpeg探测）、`src/video_serve.cpp`（接口）及`src/playback_page.hpp`（面板）。

```bash
python3 tests/test_sources.py
```

生成彩条测试通过：探测编码/分辨率、探测不保存、配置权限、实际录像解码、录像期间拒绝切换、重启恢复、命令行优先、失败保持原配置、无响应超时和并发互斥恢复。Windows Edge实际按钮测试通过，包含保存、探测、开始停止、来源锁定/解锁和刷新保留。原控制、容量保护及回放测试通过。所有测试使用隔离生成数据，未开启真实摄像头；真实RTSP/HTTPS设备仍待联调。

## 无摄像头的RTSP测试源

依赖官方[MediaMTX](https://github.com/bluenviron/mediamtx/releases/tag/v1.22.0) v1.22.0提供RTSP服务，FFmpeg生成320×240、25fps的H.264彩条，无音频。项目C++程序负责读取、分段、索引和重连，不用外部工具代替录像。当前安装脚本支持x86_64 Ubuntu/WSL，下载官方归档并核对固定SHA256；可执行文件位于被Git忽略的`.tools/mediamtx`，不安装系统服务。发布方式参考[MediaMTX FFmpeg说明](https://mediamtx.org/docs/publish/ffmpeg)。

在WSL项目目录，首次安装一次：

```bash
python3 tools/install_rtsp_demo.py
```

如WSL下载GitHub较慢，可自行下载同版本`mediamtx_v1.22.0_linux_amd64.tar.gz`后传`--archive /path/to/archive.tar.gz`，同样检查SHA256。本机本次已安装，无需重复下载。

终端一启动测试源，保持运行：

```bash
python3 tools/serve_rtsp_demo.py
```

默认仅监听127.0.0.1:8554，提供`rtsp://127.0.0.1:8554/demo`，不供其他电脑访问。用`--port 18554`可换端口；不抢占或停止已存在服务。终端二进行录像，每次使用新的输出目录：

```bash
./build/video_segment rtsp://127.0.0.1:8554/demo samples/rtsp-demo-01 60 5 --retries 20 --retry-delay 1 --read-timeout 3
```

也可以在网页来源中填写此RTSP地址，测试、保存后开始录像。WSL后台访问本机地址，不需要Windows摄像头桥接服务。RTSP地址不是浏览器网页播放器。

在终端一输入`p`并回车暂停推流；观察录像端出现reconnecting/Retry。输入`r`并回车恢复，录像端应重新出现recording/Saved。`q`或Ctrl+C退出测试源并回收自己启动的两个子进程。总录像时间与重试预算不会因恢复而重新计时，暂停过久可能耗尽；重复实验请使用新目录。录像端Ctrl+C可提前正常收尾。

验证命令：

```bash
python3 tests/test_rtsp.py
```

自动测试只使用临时生成数据，验证网页C++接口探测RTSP编码/分辨率、实际分段、断流重连、旧文件不变、SIGINT收尾、全部片段解码与时间戳、索引/历史一致、无遗留临时段。首次联调发现刚接入的首包可能没有PTS/DTS，现只在首段建立前跳过，仍等待有效关键帧，不伪造时间戳。建段后缺失或倒退的时间戳仍报错。详见BUG-007。此验证表示真实RTSP/TCP协议通路通过，不代表已经使用物理网络摄像头；UDP、摄像头鉴权、真实设备及HTTPS输入仍未验证。

## HTTP与HTTPS输入验证（2026-12-02）

```bash
python3 tests/test_network.py
python3 tests/test_https.py
```

两组均只启动本机回环、系统分配端口的临时服务，使用生成的视频，不改用户来源设置或录像目录。覆盖：输入视频包内容保留与完整解码、同协议302跳转、404失败不留目标文件、video_segment分段及关键帧/时间戳/索引/历史一致、网页C++来源探测、持续输入定时停止、SIGINT收尾、无响应读取超时、无效参数和临时文件清理。HTTP与HTTPS自动测试均通过。

HTTPS测试使用OpenSSL在本次临时目录生成证书和私钥，Python服务通过TLS传输；独立Python客户端使用仅本次进程信任的测试证书验证真实TLS握手，不改系统CA库。项目C++输入未加入关闭证书校验的选项，测试沿用现有FFmpeg配置。本机`ffmpeg -h protocol=tls`显示tls_verify默认0，当前C++程序没有显式配置它，因此不能把本次HTTPS通过当作证书链/主机名验证通过。FFmpeg版本和TLS后端默认值可能不同；公网部署前需要明确验证策略、CA来源与证书负面测试，不能依赖默认值。参考[FFmpeg协议说明](https://ffmpeg.org/ffmpeg-protocols.html)。

本次只验证本机HTTPS源，未验证公网视频服务、登录鉴权、跨协议跳转、过期/错误域名证书拒绝或HTTPS专属断流恢复。HTTP断流恢复见原重连测试。没有修改实际录像逻辑，只扩展并执行测试。

### IDM兼容性修复（2026-12-02）

浏览器先GET、IDM再请求时，旧实现首次GET消费令牌，第二次返回404；原HEAD也返回405。现改为有期限的可复用缓存并增加ZIP单Range支持。自动测试按下载器模式先GET再HEAD、4个连接同时取不同区间并拼接，比对完整ZIP字节与CRC，另测中断重试、后缀/开放区间、无效区间416、If-Range以及新批次缓存淘汰。通过可注入单调时钟验证过期清理、活跃下载不中断及缓存数量限制，不实际等待15分钟。所有测试使用隔离生成文件，未下载或删除用户真实录像；未直接操作IDM客户端，实际接管效果待用户验证。原回放/单条删除回归通过。

更新后先在网页停止录像，再在运行video_serve的终端Ctrl+C并按原命令启动，刷新网页后重新点击“打包下载所选”；旧失败任务的地址不会恢复。模拟摄像头输入服务无需重启。

## 网页录像序号与重命名（2026-12-02）

列表新增序号列，按当前时间筛选结果从1递增；刷新、筛选或删除后重新编号，这是浏览顺序，不是永久录像ID。

每条可管理的完整录像新增“重命名”。输入新文件名后保存，页面未填`.mp4`时自动补齐。修改实际文件名及所在目录的index.tsv文件名列，保留录制开始时间、时长、字节数与包数，不移动目录、不转码。列表、回放、下载、ZIP及历史CLI随后使用新名称，旧URL失效；已缓存ZIP保持生成时的快照，重新打包才包含新名称。正在本页播放的录像改名后，播放器切换新地址并尝试恢复进度。

- 支持中文和空格；限制200字节，保留小写.mp4扩展名。拒绝目录分隔符、控制字符、隐藏名称和Windows常见非法字符。
- 不覆盖同名实际文件，也不重复使用索引内其他名称或已有删除标记名称。文件缺失、版本过期、已删除、临时或无索引文件不能改名。
- 录像进程通过RecordingIndex持有该次目录的`.recording-session.lock`共享锁；重命名尝试独占锁，仍在写入则409，提示先停止该次录像。同一服务正在录其他目录时，可以修改已经结束的旧目录。
- 改名与删除共用根目录锁；通过目录描述符逐层openat防止符号链接越界，renameat2(RENAME_NOREPLACE)拒绝覆盖。先准备完整临时索引，改文件名后原子替换索引；普通索引提交异常尝试回滚名字。文件名和索引不是跨文件掉电事务，强制结束/掉电可能需要人工核对，不保证崩溃一致性。
- 重命名成功取消该条旧选择，其他有效选择保留；旧客户端请求须刷新版本。同目录历史缺失/已删除行仍保留在原索引中。

接口：POST `/api/recordings/rename`，form-urlencoded的file（相对路径）、version、name（新文件名），沿用控制头及同源校验。

```bash
python3 tests/test_rename.py
```

自动测试验证实际改名、中文/空格、字节不变、索引/历史/播放/ZIP/后续删除、拒绝覆盖/非法名称/过期版本、并发改名，以及真实录像进程活跃时拒绝、停止后允许。Windows Edge验证序号及筛选重排、取消不改名、保存自动补后缀、播放器名称更新、旧选择清除、刷新后持久化。原分段、回放、批量下载及删除回归通过，所有操作仅使用生成测试文件，未改动用户真实录像。

更新后停止网页录像，重启WSL网页服务并刷新页面。已有旧版CLI录像进程应先正常退出再使用重命名，确保目录会话锁已生效。模拟摄像头输入服务无需重启。
