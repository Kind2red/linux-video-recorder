#pragma once
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

// FFmpeg是C语言库，使用C链接规则，避免C++函数名修饰导致链接失败。
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
}

using namespace std;
namespace fs = filesystem;

// 重新封装：搬运已经编码的数据包，不调用解码器或编码器。
// 调用流程参考FFmpeg官方示例，资源通过C++对象管理。
// Reference: https://ffmpeg.org/doxygen/trunk/remuxing_8c-example.html
inline void check(int result, const char* operation)
{
    // FFmpeg通常用负数表示错误，转换为可读文本，再由main统一报告失败。
    if (result >= 0) return;
    char message[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(result, message, sizeof(message));
    throw runtime_error(string(operation) + ": " + message);
}

struct InputCloser {
    void operator()(AVFormatContext* input) const { avformat_close_input(&input); }
};

struct OutputCloser {
    void operator()(AVFormatContext* output) const
    {
        // pb是输出文件的读写上下文；释放容器对象前，先关闭它。
        if (output->pb) avio_closep(&output->pb);
        avformat_free_context(output);
    }
};

struct PacketCloser {
    void operator()(AVPacket* packet) const { av_packet_free(&packet); }
};

// 输出先写入同目录临时文件，写完文件尾并关闭后，才发布为最终文件。
// 这样一般的读写失败不会留下一个被误认为成功的目标文件。
// Linux的link()不会覆盖已有目标；即使运行期间别人创建了目标，也会拒绝发布。
// 这不是掉电持久性保证：强制终止进程仍可能留下临时文件。
class PendingFile {
public:
    explicit PendingFile(const fs::path& destination)
    {
        string pattern = destination.string() + ".part-XXXXXX";
        vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        // mkstemp把XXXXXX替换为随机字符并独占创建，避免临时文件重名。
        const int fd = mkstemp(buffer.data());
        if (fd < 0) check(AVERROR(errno), "Create temporary output");
        path_ = buffer.data();
        if (close(fd) < 0) {
            const int error = errno;
            unlink(path_.c_str());
            check(AVERROR(error), "Close temporary output");
        }
    }

    // 删除临时名字。发布成功后，最终名字仍指向完整文件，不受这里影响。
    ~PendingFile() { unlink(path_.c_str()); }
    PendingFile(const PendingFile&) = delete;
    PendingFile& operator=(const PendingFile&) = delete;
    const char* path() const { return path_.c_str(); }

    void publish(const fs::path& destination)
    {
        if (link(path_.c_str(), destination.c_str()) < 0)
            check(AVERROR(errno), "Publish output (destination must not exist)");
    }

private:
    string path_;
};

inline volatile sig_atomic_t stop_requested = 0;
inline void request_stop(int) { stop_requested = 1; }
struct ReadControl {
    using Clock = chrono::steady_clock;
    Clock::time_point operation_deadline;
    Clock::time_point recording_deadline = Clock::time_point::max();
    bool timed_out = false;
    bool duration_reached = false;
    void begin_operation() { operation_deadline = Clock::now() + chrono::seconds(10); }
    static int interrupt(void* opaque) {
        auto& control = *static_cast<ReadControl*>(opaque);
        // 信号处理器只设置标志；收尾工作在main中完成。
        if (stop_requested) return 1;
        const auto now = Clock::now();
        if (now >= control.recording_deadline) { control.duration_reached = true; return 1; }
        if (now >= control.operation_deadline) { control.timed_out = true; return 1; }
        return 0;
    }
};

