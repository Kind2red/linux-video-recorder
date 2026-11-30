# Bug 排查与修复记录

记录项目实际遇到的问题、处理依据和验证结果。后续每次修复在本文件末尾追加一条，使用连续编号；状态统一为「未开始、进行中、已完成、受阻」。尚未验证的猜测写在排查过程，不写成根因。

## BUG-001 HTTP 读取 MP4 时无法取得分辨率

- 日期：2026-11-30
- 状态：已完成
- 影响功能：video_record 读取本机 HTTP 视频并保存
- 修复类型：测试素材与演示步骤修正，未修改录像程序源码

### 现象

HTTP 服务已启动，curl 返回 200 OK，但运行以下命令失败：

```bash
cd /home/asus/Projects/video-recorder
./build/video_record http://127.0.0.1:8000/test.mp4 samples/http-record.mp4 30
```

主要错误：

```text
stream 0, offset 0x2c: partial file
Could not find codec parameters ... unspecified size
[mp4 ...] dimensions not set
Copy failed: Write container header: Invalid argument
```

### 排查依据

1. 本地 ffprobe 能读出 test.mp4 的 MPEG-4 编码、640×360 分辨率，说明不是简单的源文件损坏。
2. 使用相同 HTTP 地址复现了上述错误，说明连接成功不等于媒体读取成功。
3. 对服务发送 Range 请求，仍返回 200 和完整文件长度，而非所请求的字节区间；本次使用的 Python SimpleHTTP 服务没有提供所需的范围读取。
4. 将同一个 MP4 的索引移到文件头后，同一服务、同一录像程序可以正常完成读取和保存。

### 原因

原 MP4 的索引信息位于文件尾。FFmpeg 读到索引后需要回到前面的媒体数据，但当前 HTTP 服务无法满足这个跳转读取请求，导致流信息探测不完整，最终缺少分辨率，写输出文件头失败。

直观理解：书的目录放在最后，读完目录却不能往前翻；把目录移到开头，就能顺着读下去。这是输入文件结构与服务读取能力的组合问题，不是所有 MP4 或所有 HTTP 服务都有这个问题。

### 处理方法

保留原文件，生成一个适合顺序读取的新测试文件：

```bash
cd /home/asus/Projects/video-recorder
ffmpeg -v error -n -i samples/test.mp4 -c copy -movflags +faststart samples/test-http.mp4
```

`-c copy` 不重新编码；`+faststart` 将 MP4 索引移到文件头；`-n` 防止覆盖已有文件。新文件已存在时可直接复用，不必重新生成。

保持 HTTP 服务运行，改用新地址：

```bash
./build/video_record http://127.0.0.1:8000/test-http.mp4 samples/http-record.mp4 30
ffmpeg -v error -xerror -i samples/http-record.mp4 -f null -
```

输出文件必须尚不存在，重复测试请换名字。

### 验证结果

- 助手复现原失败后，使用新素材录制成功，输出125个数据包；完整解码无错误。
- 用户随后运行相同流程，显示 Saved 和 Packets copied: 125；FFmpeg解码检查无错误并正常返回命令行。
- 此次确认的是有限 HTTP 文件读取与保存，不代表真实摄像头 RTSP 联调已经完成。

### 防止再次发生

- README 的 HTTP 演示统一使用 test-http.mp4，并提供生成步骤。
- 现有 tests/test_network.py 的 HTTP 文件素材已使用 +faststart；此前未覆盖用户已有的尾部索引素材，不能据此推断任意 MP4 都适配简单 HTTP 服务。
- 新增媒体样本时，分别验证本地读取、HTTP读取和输出解码。
- 本次没有增加通用下载缓存或HTTP跳转兼容功能；遇到同类输入仍需选择支持范围读取的服务，或先调整素材结构。

## 后续记录模板

复制以下模板到末尾并替换编号；没有完成验证前保持「进行中」。

```text
## BUG-002 问题简述
- 日期：YYYY-MM-DD
- 状态：进行中
- 影响功能：
- 修复类型：源码 / 配置 / 环境 / 素材 / 文档

### 现象
触发条件、完整运行命令、关键错误（隐藏密码和令牌）。
### 排查依据
实际检查了什么，各自说明什么；将猜测与证据分开。
### 原因
已验证的根因，附一句易懂解释。
### 处理方法
修改文件、具体处理步骤；未改源码也要注明。
### 验证结果
复现方式、修复前后结果、相关回归检查与剩余限制。
### 防止再次发生
测试、文档或使用流程的改进。
```
