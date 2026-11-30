#include "recording_index.hpp"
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

int main(int argc, char* argv[])
{
    if (argc != 5) {
        cerr << "Usage: video_segment <rtsp/http/https_url> <new_output_directory> <total_seconds> <segment_seconds>\n";
        return 1;
    }
    try {
        const string url(argv[1]);
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0 && url.rfind("rtsp://", 0) != 0)
            throw runtime_error("Expected network URL");
        const double total = parse_seconds(argv[3]);
        const int64_t interval = static_cast<int64_t>(parse_seconds(argv[4]) * AV_TIME_BASE);
        if (interval < 1) throw runtime_error("Segment duration is too small");
        const fs::path directory(argv[2]);
        // 每次运行使用新目录；拒绝复用旧目录，避免混入上次录像。
        if (fs::exists(fs::symlink_status(directory))) throw runtime_error("Output directory must not exist");
        signal(SIGINT, request_stop);
        signal(SIGTERM, request_stop);
        ReadControl control;
        control.begin_operation();
        AVFormatContext* raw = avformat_alloc_context();
        if (!raw) throw runtime_error("Cannot allocate input");
        raw->interrupt_callback = {ReadControl::interrupt, &control};
        AVDictionary* options = nullptr;
        if (url.rfind("rtsp://", 0) == 0) av_dict_set(&options, "rtsp_transport", "tcp", 0);
        const int opened = avformat_open_input(&raw, url.c_str(), nullptr, &options);
        av_dict_free(&options);
        unique_ptr<AVFormatContext, InputCloser> input(raw);
        check(opened, "Open segment input");
        control.begin_operation();
        check(avformat_find_stream_info(input.get(), nullptr), "Read segment stream information");
        const int video = av_find_best_stream(input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        check(video, "Find primary video");
        if (!fs::create_directory(directory)) throw runtime_error("Cannot create output directory");
        unique_ptr<AVPacket, PacketCloser> packet(av_packet_alloc());
        if (!packet) throw runtime_error("Cannot allocate packet");
        RecordingIndex recording_index(directory);
        unique_ptr<SegmentFile> segment;
        size_t number = 0;
        int64_t start_us = 0;
        int64_t previous_video_us = AV_NOPTS_VALUE;
        control.recording_deadline = ReadControl::Clock::now() +
            chrono::duration_cast<ReadControl::Clock::duration>(chrono::duration<double>(total));
        bool stopped = false;
        while (true) {
            control.begin_operation();
            if (ReadControl::interrupt(&control)) {
                stopped = stop_requested || control.duration_reached;
                if (stopped) break;
                throw runtime_error("Network read timed out");
            }
            const int result = av_read_frame(input.get(), packet.get());
            if (stop_requested || control.duration_reached) { stopped = true; break; }
            if (control.timed_out) throw runtime_error("Network read timed out");
            if (result == AVERROR_EOF) break;
            check(result, "Read segment packet");
            const int index = packet->stream_index;
            if (index < 0 || static_cast<unsigned>(index) >= input->nb_streams)
                throw runtime_error("Invalid packet stream index");
            if (index == video) {
                const int64_t time = packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts;
                if (time == AV_NOPTS_VALUE) throw runtime_error("Video timestamps required");
                const int64_t now_us = av_rescale_q(time, input->streams[video]->time_base, AV_TIME_BASE_Q);
                if (previous_video_us != AV_NOPTS_VALUE && now_us < previous_video_us)
                    throw runtime_error("Video timestamp moved backwards; discontinuities unsupported");
                previous_video_us = now_us;
                const bool key = packet->flags & AV_PKT_FLAG_KEY;
                // 必须等关键帧再开段；到时间后的第一个关键帧归入新段。
                // 分段按媒体时间计算，总录像上限按实际经过时间计算。
                if (key && (!segment || now_us - start_us >= interval)) {
                    if (segment) { segment->finish(); segment.reset(); }
                    ostringstream name;
                    // 记录本机接收到新段首个关键帧的UTC时间，不冒充摄像头拍摄时间。
                    const string started = utc_now();
                    string stamp;
                    for (const char ch : started) {
                        if (ch >= '0' && ch <= '9') stamp += ch;
                        else if (ch == 'T') stamp += '_';
                    }
                    name << stamp << '_' << setw(4) << setfill('0') << ++number << ".mp4";
                    start_us = now_us;
                    segment = make_unique<SegmentFile>(input.get(), video, directory / name.str(), start_us, started, recording_index);
                }
            }
            if (segment) segment->write(input.get(), packet.get());
            else av_packet_unref(packet.get()); // 等首个关键帧，之前的数据不保存。
        }
        if (input->pb && !stopped) check(input->pb->error, "Read segment input");
        if (!segment) throw runtime_error("No video keyframe recorded");
        segment->finish();
        cout << "Segments saved: " << number << endl;
        return 0;
    } catch (const exception& error) {
        cerr << "Segment recording failed: " << error.what() << '\n';
        return 1;
    }
}
