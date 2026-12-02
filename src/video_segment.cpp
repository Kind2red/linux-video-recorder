#include "recording_index.hpp"
#include <algorithm>
#include <thread>
#include <iomanip>
#include <sstream>

// 每个对象只负责一段：建流、写头、写包、收尾、发布。
// pending_先声明，析构时output_先关闭，再删除临时文件。
class SegmentFile {
    fs::path destination_;
    unique_ptr<PendingFile> pending_;
    unique_ptr<AVFormatContext, OutputCloser> output_;
    vector<int> mapping_;
    int64_t origin_us_;
    size_t packets_ = 0;
    string started_utc_;
    RecordingIndex& index_;
public:
    SegmentFile(AVFormatContext* input, int video, const fs::path& path, int64_t origin, const string& started, RecordingIndex& index)
        : destination_(path), mapping_(input->nb_streams, -1), origin_us_(origin), started_utc_(started), index_(index)
    {
        AVFormatContext* raw = nullptr;
        const int result = avformat_alloc_output_context2(&raw, nullptr, "mp4", nullptr);
        output_.reset(raw);
        check(result, "Allocate segment");
        if (!output_) throw runtime_error("Cannot allocate segment");
        for (unsigned i = 0; i < input->nb_streams; ++i) {
            const AVStream* source = input->streams[i];
            // 当前只保留首选视频和全部音频，避免其他视频未对齐关键帧。
            if (static_cast<int>(i) != video && source->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
                continue;
            AVStream* target = avformat_new_stream(output_.get(), nullptr);
            if (!target) throw runtime_error("Cannot allocate segment stream");
            mapping_[i] = target->index;
            check(avcodec_parameters_copy(target->codecpar, source->codecpar), "Copy segment codec");
            target->codecpar->codec_tag = 0;
            target->time_base = source->time_base;
        }
        pending_ = make_unique<PendingFile>(destination_);
        check(avio_open(&output_->pb, pending_->path(), AVIO_FLAG_WRITE), "Open segment");
        check(avformat_write_header(output_.get(), nullptr), "Write segment header");
    }

    void write(AVFormatContext* input, AVPacket* packet)
    {
        const int index = packet->stream_index;
        const int mapped = mapping_.at(index);
        if (mapped < 0) { av_packet_unref(packet); return; }
        const AVRational base = input->streams[index]->time_base;
        const int64_t time = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
        // 跨流交错可能让少量旧音频晚到；丢弃早于本段起点的包。
        if (time == AV_NOPTS_VALUE) throw runtime_error("Segment packets need timestamps");
        if (av_rescale_q(time, base, AV_TIME_BASE_Q) < origin_us_) {
            av_packet_unref(packet);
            return;
        }
        // 所有流减去同一个起点，保持音视频的相对时间，不能各自归零。
        const int64_t offset = av_rescale_q(origin_us_, AV_TIME_BASE_Q, base);
        if (packet->pts != AV_NOPTS_VALUE) packet->pts -= offset;
        if (packet->dts != AV_NOPTS_VALUE) packet->dts -= offset;
        av_packet_rescale_ts(packet, base, output_->streams[mapped]->time_base);
        packet->stream_index = mapped;
        packet->pos = -1;
        check(av_interleaved_write_frame(output_.get(), packet), "Write segment packet");
        ++packets_;
    }

    void finish()
    {
        if (!packets_) throw runtime_error("Empty segment");
        check(av_write_trailer(output_.get()), "Finish segment");
        check(avio_closep(&output_->pb), "Close segment");
        // 关闭后重新读取本段容器时长，索引记录真实媒体时长，而非目标分段秒数。
        AVFormatContext* raw = nullptr;
        check(avformat_open_input(&raw, pending_->path(), nullptr, nullptr), "Inspect finished segment");
        unique_ptr<AVFormatContext, InputCloser> recorded(raw);
        check(avformat_find_stream_info(recorded.get(), nullptr), "Inspect segment duration");
        const int64_t duration = recorded->duration;
        if (duration == AV_NOPTS_VALUE || duration <= 0) throw runtime_error("Unknown segment duration");
        recorded.reset();
        const auto bytes = fs::file_size(pending_->path());
        pending_->publish(destination_);
        // 文件已保存后才入表；索引失败时保留视频，并让程序明确报错。
        try {
            index_.add({destination_.filename().string(), started_utc_, duration, bytes, packets_});
        } catch (const exception& error) {
            throw runtime_error("Video saved but index update failed: " + destination_.string() + ": " + error.what());
        }
        cout << "Saved: " << destination_.string() << " (" << packets_ << " packets)" << endl;
    }
};

double parse_seconds(const char* text)
{
    size_t used = 0;
    const double value = stod(text, &used);
    if (used != string(text).size() || !isfinite(value) || value <= 0 || value > 86400)
        throw runtime_error("Seconds must be in (0, 86400]");
    return value;
}

// 只对输入连接/读取失败重试。写盘、容器、索引等错误保持致命，不能伪装成网络故障。
class InputFailure : public runtime_error {
public:
    using runtime_error::runtime_error;
};

void check_input(int result, const char* operation)
{
    try { check(result, operation); }
    catch (const runtime_error& error) { throw InputFailure(error.what()); }
}

void begin_read(ReadControl& control, double timeout)
{
    control.timed_out = false;
    control.operation_deadline = ReadControl::Clock::now() +
        chrono::duration_cast<ReadControl::Clock::duration>(chrono::duration<double>(timeout));
}

// 一次连接使用自己的输入、流映射、时间起点和当前段；重连后全部重建。
// saved/index由外层持有，连接换了也不会清空已完成的历史。
void record_connection(const string& url, const fs::path& directory, double total, int64_t interval,
                       bool reconnect, double read_timeout, ReadControl& control,
                       RecordingIndex& index, size_t& saved)
{
    begin_read(control, read_timeout);
    AVFormatContext* raw = avformat_alloc_context();
    if (!raw) throw runtime_error("Cannot allocate input");
    raw->interrupt_callback = {ReadControl::interrupt, &control};
    AVDictionary* options = nullptr;
    if (url.rfind("rtsp://", 0) == 0) av_dict_set(&options, "rtsp_transport", "tcp", 0);
    const int opened = avformat_open_input(&raw, url.c_str(), nullptr, &options);
    av_dict_free(&options);
    unique_ptr<AVFormatContext, InputCloser> input(raw);
    check_input(opened, "Open segment input");
    begin_read(control, read_timeout);
    check_input(avformat_find_stream_info(input.get(), nullptr), "Read segment stream information");
    const int video = av_find_best_stream(input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    check(video, "Find primary video");
    unique_ptr<AVPacket, PacketCloser> packet(av_packet_alloc());
    if (!packet) throw runtime_error("Cannot allocate packet");
    unique_ptr<SegmentFile> segment;
    int64_t start_us = 0;
    int64_t previous_video_us = AV_NOPTS_VALUE;
    if (control.recording_deadline == ReadControl::Clock::time_point::max()) {
        // 不开重连时，继续保持旧命令“探测后开始计算总时长”的行为。
        control.recording_deadline = ReadControl::Clock::now() +
            chrono::duration_cast<ReadControl::Clock::duration>(chrono::duration<double>(total));
    }
    bool stopped = false;
    bool reported_recording = false;
    while (true) {
        begin_read(control, read_timeout);
        if (ReadControl::interrupt(&control)) {
            stopped = stop_requested || control.duration_reached;
            if (stopped) break;
            throw InputFailure("Network read timed out");
        }
        const int result = av_read_frame(input.get(), packet.get());
        if (stop_requested || control.duration_reached) { stopped = true; break; }
        if (control.timed_out) throw InputFailure("Network read timed out");
        if (result == AVERROR_EOF) {
            if (reconnect) throw InputFailure("Video source ended unexpectedly");
            break;
        }
        check_input(result, "Read segment packet");
        const int stream = packet->stream_index;
        if (stream < 0 || static_cast<unsigned>(stream) >= input->nb_streams)
            throw runtime_error("Invalid packet stream index");
        if (stream == video) {
            const int64_t time = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
            if (time == AV_NOPTS_VALUE) {
                // RTSP刚加入时可能先收到一个没有PTS/DTS的非关键帧。
                // 首段尚未建立时丢弃它，仍等待带时间戳的关键帧，不猜测时间。
                // 建段后缺失时间戳仍报错，避免隐藏中途损坏的输入。
                if (!segment) { av_packet_unref(packet.get()); continue; }
                throw runtime_error("Video timestamps required");
            }
            const int64_t now_us = av_rescale_q(time, input->streams[video]->time_base, AV_TIME_BASE_Q);
            if (previous_video_us != AV_NOPTS_VALUE && now_us < previous_video_us)
                throw runtime_error("Video timestamp moved backwards; discontinuities unsupported");
            previous_video_us = now_us;
            const bool key = packet->flags & AV_PKT_FLAG_KEY;
            if (key && (!segment || now_us - start_us >= interval)) {
                if (segment) { segment->finish(); ++saved; segment.reset(); }
                const string started = utc_now();
                string stamp;
                for (const char ch : started) {
                    if (ch >= '0' && ch <= '9') stamp += ch;
                    else if (ch == 'T') stamp += '_';
                }
                ostringstream name;
                name << stamp << '_' << setw(4) << setfill('0') << saved + 1 << ".mp4";
                start_us = now_us;
                segment = make_unique<SegmentFile>(input.get(), video, directory / name.str(), start_us, started, index);
            }
        }
        if (segment) {
            segment->write(input.get(), packet.get());
            if (!reported_recording) {
                cout << "RecorderState: recording" << endl;
                reported_recording = true;
            }
        } else av_packet_unref(packet.get());
    }
    if (input->pb && !stopped) check_input(input->pb->error, "Read segment input");
    if (segment) { segment->finish(); ++saved; }
    else if (!saved && !stop_requested && !control.duration_reached)
        throw runtime_error("No video keyframe recorded");
    // 若上面的输入检查抛出异常，局部segment析构会清理未完成段；不发布坏文件。
}

int main(int argc, char* argv[])
{
    if (argc < 5) {
        cerr << "Usage: video_segment <url> <new_output_directory> <total_seconds> <segment_seconds>"
             << " [--retries N] [--retry-delay seconds] [--read-timeout seconds]\n";
        return 1;
    }
    try {
        const string url(argv[1]);
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0 && url.rfind("rtsp://", 0) != 0)
            throw runtime_error("Expected network URL");
        const double total = parse_seconds(argv[3]);
        const int64_t interval = static_cast<int64_t>(parse_seconds(argv[4]) * AV_TIME_BASE);
        if (interval < 1) throw runtime_error("Segment duration is too small");
        unsigned max_retries = 0;
        double delay = 2, read_timeout = 10;
        vector<string> seen;
        for (int i = 5; i < argc; i += 2) {
            const string option(argv[i]);
            if (i + 1 >= argc || find(seen.begin(), seen.end(), option) != seen.end())
                throw runtime_error("Missing or duplicate retry option");
            seen.push_back(option);
            if (option == "--retries") {
                const string text(argv[i + 1]);
                if (text.empty() || text.find_first_not_of("0123456789") != string::npos)
                    throw runtime_error("Retries must be an integer in [0, 100]");
                const auto count = stoul(text);
                if (count > 100) throw runtime_error("Retries must be in [0, 100]");
                max_retries = static_cast<unsigned>(count);
            } else if (option == "--retry-delay") delay = parse_seconds(argv[i + 1]);
            else if (option == "--read-timeout") read_timeout = parse_seconds(argv[i + 1]);
            else throw runtime_error("Unknown option: " + option);
        }
        const fs::path directory(argv[2]);
        if (fs::exists(fs::symlink_status(directory))) throw runtime_error("Output directory must not exist");
        if (!fs::create_directory(directory)) throw runtime_error("Cannot create output directory");
        signal(SIGINT, request_stop);
        signal(SIGTERM, request_stop);
        RecordingIndex index(directory);
        ReadControl control;
        if (max_retries) {
            // 开启重连后，总预算包含首次连接、探测及所有等待，不能每次重连重新计时。
            control.recording_deadline = ReadControl::Clock::now() +
                chrono::duration_cast<ReadControl::Clock::duration>(chrono::duration<double>(total));
        }
        size_t saved = 0;
        unsigned retries = 0;
        cout << "RecorderState: starting" << endl;
        while (true) {
            try {
                record_connection(url, directory, total, interval, max_retries > 0,
                                  read_timeout, control, index, saved);
                break;
            } catch (const InputFailure& error) {
                if (stop_requested || control.duration_reached || ReadControl::Clock::now() >= control.recording_deadline)
                    break;
                if (retries >= max_retries)
                    throw runtime_error("Input failed; retry budget exhausted: " + string(error.what()));
                ++retries;
                cout << "RecorderState: reconnecting" << endl;
                cerr << "Input disconnected: " << error.what() << "\nRetry " << retries << '/' << max_retries
                     << " after " << delay << " seconds; completed recordings kept, unfinished segment discarded.\n" << flush;
                const auto wake = ReadControl::Clock::now() +
                    chrono::duration_cast<ReadControl::Clock::duration>(chrono::duration<double>(delay));
                while (!stop_requested && ReadControl::Clock::now() < wake &&
                       ReadControl::Clock::now() < control.recording_deadline)
                    this_thread::sleep_for(chrono::milliseconds(50));
                if (stop_requested || ReadControl::Clock::now() >= control.recording_deadline) break;
            }
        }
        if (!saved && !stop_requested) throw runtime_error("No completed video segment recorded");
        cout << "Segments saved: " << saved << "\nRetries used: " << retries << endl;
        return 0;
    } catch (const exception& error) {
        cerr << "Segment recording failed: " << error.what() << '\n';
        return 1;
    }
}
