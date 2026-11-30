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
void check(int result, const char* operation)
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

// 网络版和本地版共用逐包封装实现，避免维护两份相同代码。
#ifdef NETWORK_RECORDER
constexpr bool network_mode = true;
#else
constexpr bool network_mode = false;
#endif
volatile sig_atomic_t stop_requested = 0;
void request_stop(int) { stop_requested = 1; }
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

int main(int argc, char* argv[])
{
    if (argc != (network_mode ? 4 : 3)) {
        cerr << (network_mode ? "Usage: video_record <rtsp/http/https_url> <output_file> <seconds>\n" : "Usage: video_copy <input_file> <output_file>\n");
        return 1;
    }

    try {
        // 1. 本地版检查输入文件，网络版稍后检查URL。两者都拒绝覆盖。
        const fs::path source(argv[1]);
        const fs::path destination(argv[2]);
        if (!network_mode && !fs::is_regular_file(source))
            throw runtime_error("Input must be an existing local regular file");
        if (fs::exists(fs::symlink_status(destination)))
            throw runtime_error("Output already exists; refusing to overwrite");

        // 2. 打开输入并分析流信息。unique_ptr保证异常或return时释放资源。
        double seconds = 0;
        ReadControl control;
        if (network_mode) {
            const string url(argv[1]);
            if (url.rfind("rtsp://", 0) != 0 && url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0)
                throw runtime_error("Expected rtsp://, http:// or https:// URL");
            size_t consumed = 0;
            seconds = stod(argv[3], &consumed);
            if (consumed != string(argv[3]).size() || !isfinite(seconds) || seconds <= 0 || seconds > 86400)
                throw runtime_error("Seconds must be in (0, 86400]");
            signal(SIGINT, request_stop);
            signal(SIGTERM, request_stop);
        }
        // control比input活得久。打开、探测、每次读包的阻塞等待上限为10秒。
        AVFormatContext* raw_input = avformat_alloc_context();
        if (!raw_input) throw runtime_error("Cannot allocate input context");
        if (network_mode) {
            control.begin_operation();
            raw_input->interrupt_callback = {ReadControl::interrupt, &control};
        }
        AVDictionary* options = nullptr;
        if (network_mode && string(argv[1]).rfind("rtsp://", 0) == 0)
            av_dict_set(&options, "rtsp_transport", "tcp", 0);
        const int opened = avformat_open_input(&raw_input, argv[1], nullptr, &options);
        av_dict_free(&options);
        unique_ptr<AVFormatContext, InputCloser> input(raw_input);
        check(opened, "Open input");
        if (network_mode) control.begin_operation();
        check(avformat_find_stream_info(input.get(), nullptr), "Read stream information");
        bool has_video = false;
        for (unsigned i = 0; i < input->nb_streams; ++i)
            has_video |= input->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
        if (!has_video) throw runtime_error("Input has no video stream");

        // 3. 根据最终文件扩展名选择容器，例如.mp4；临时名字不用于判断格式。
        AVFormatContext* raw_output = nullptr;
        const int allocation = avformat_alloc_output_context2(
            &raw_output, nullptr, nullptr, argv[2]);
        unique_ptr<AVFormatContext, OutputCloser> output(raw_output);
        check(allocation, "Select output container from file extension");
        if (!output) throw runtime_error("Cannot allocate output context");
        if (output->oformat->flags & AVFMT_NOFILE)
            throw runtime_error("Only single local output files are supported");
        const string format = output->oformat->name;
        if (format != "mp4" && format != "mov" && format != "matroska" && format != "mpegts")
            throw runtime_error("Supported outputs: .mp4, .mov, .mkv, .ts");

        // 4. 建立输入流到输出流的编号映射，只保留音频和视频。
        // 例如输入0是字幕、1是视频，跳过字幕后，输入1对应输出0。
        // -1表示这条流不输出。codecpar复制编码参数，不复制整个视频内容。
        vector<int> stream_map(input->nb_streams, -1);
        for (unsigned i = 0; i < input->nb_streams; ++i) {
            const AVStream* in_stream = input->streams[i];
            const AVMediaType type = in_stream->codecpar->codec_type;
            if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) continue;
            AVStream* out_stream = avformat_new_stream(output.get(), nullptr);
            if (!out_stream) throw runtime_error("Cannot allocate output stream");
            stream_map[i] = out_stream->index;
            check(avcodec_parameters_copy(out_stream->codecpar, in_stream->codecpar),
                  "Copy codec parameters");
            // 原容器的编码标签可能不适合新容器，让输出容器重新决定。
            out_stream->codecpar->codec_tag = 0;
            out_stream->time_base = in_stream->time_base;
            check(av_dict_copy(&out_stream->metadata, in_stream->metadata, 0),
                  "Copy stream metadata");
            out_stream->disposition = in_stream->disposition;
        }

        // 5. 打开临时文件并写容器头，建立后续写入数据包所需的信息。
        PendingFile pending(destination);
        check(avio_open(&output->pb, pending.path(), AVIO_FLAG_WRITE), "Open output");
        check(avformat_write_header(output.get(), nullptr), "Write container header");
        unique_ptr<AVPacket, PacketCloser> packet(av_packet_alloc());
        if (!packet) throw runtime_error("Cannot allocate packet");
        size_t packet_count = 0;

        // 6. 逐包读取、转换时间单位并写入，不把整段媒体装进内存。
        // AVPacket装的是编码后的数据，不等于一张已解码图像。
        if (network_mode) {
            // 从读包阶段开始计算实际时间；有限HTTP文件可能提前读完。
            control.recording_deadline = ReadControl::Clock::now() +
                chrono::duration_cast<ReadControl::Clock::duration>(chrono::duration<double>(seconds));
        }
        bool stopped = false;
        while (true) {
            if (network_mode) {
                control.begin_operation();
                if (ReadControl::interrupt(&control)) {
                    stopped = stop_requested || control.duration_reached;
                    if (stopped) break;
                    throw runtime_error("Network read timed out");
                }
            }
            const int result = av_read_frame(input.get(), packet.get());
            // 只有EOF算正常读完，其他负数必须作为读取错误处理。
            if (network_mode && (stop_requested || control.duration_reached)) {
                av_packet_unref(packet.get());
                stopped = true;
                break;
            }
            if (network_mode && control.timed_out) throw runtime_error("Network read timed out");
            if (result == AVERROR_EOF) break;
            check(result, "Read input packet");
            const int index = packet->stream_index;
            if (index < 0 || static_cast<size_t>(index) >= stream_map.size())
                throw runtime_error("Input packet has invalid stream index");
            if (stream_map[index] < 0) {
                av_packet_unref(packet.get());
                continue;
            }
            AVStream* out_stream = output->streams[stream_map[index]];
            // PTS是展示时间，DTS是解码时间；time_base决定数字的时间单位。
            // 输出容器可能在写头时改变time_base，因此必须用写头后的值换算。
            av_packet_rescale_ts(packet.get(), input->streams[index]->time_base,
                                 out_stream->time_base);
            packet->stream_index = stream_map[index];
            packet->pos = -1; // 输入文件中的字节位置对新文件没有意义。
            // 按音视频时序交错写入。此函数接管包内数据并清空packet，供下轮复用。
            check(av_interleaved_write_frame(output.get(), packet.get()), "Write packet");
            ++packet_count;
        }

        if (input->pb && !stopped) check(input->pb->error, "Read input");
        if (packet_count == 0) throw runtime_error("Input contained no audio/video packets");
        // 7. 写文件尾和索引、关闭文件；全部成功后发布最终名字。
        // MP4等容器未正常收尾时，可能无法播放，因此这里也要检查返回值。
        check(av_write_trailer(output.get()), "Write container trailer");
        check(avio_closep(&output->pb), "Close output");
        pending.publish(destination);
        cout << "Saved: " << destination.string() << '\n'
             << "Packets copied: " << packet_count << '\n';
        return 0;
    } catch (const exception& error) {
        cerr << "Copy failed: " << error.what() << '\n';
        return 1;
    }
}
