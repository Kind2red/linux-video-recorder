#include <iostream>
#include <memory>

using namespace std;

// FFmpeg提供C接口；告诉C++编译器按C链接规则查找这些函数。
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/codec_id.h>
#include <libavutil/error.h>
}

// 输入对象拥有其内部的流和编码参数，关闭输入时由FFmpeg统一释放。
struct InputCloser {
    void operator()(AVFormatContext* input) const
    {
        avformat_close_input(&input);
    }
};

void print_error(const char* message, int error_code)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(error_code, buffer, sizeof(buffer));
    cerr << message << ": " << buffer << '\n';
}

// argc是命令行参数数量；argv[1]是用户传入的媒体文件路径。
int main(int argc, char* argv[])
{
    if (argc != 2) {
        cerr << "Usage: video_info <video_file>\n";
        return 1;
    }

    // AVFormatContext保存容器和媒体流信息。打开成功后由FFmpeg填写指针。
    AVFormatContext* raw_input = nullptr;
    int result = avformat_open_input(&raw_input, argv[1], nullptr, nullptr);
    if (result < 0) {
        print_error("Cannot open input", result);
        return 1;
    }

    // RAII：把输入交给智能指针，正常结束或提前return都会自动关闭。
    const unique_ptr<AVFormatContext, InputCloser> input(raw_input);
    // 分析必要的数据，补充文件内音频流、视频流的描述信息；不进行逐帧播放。
    result = avformat_find_stream_info(input.get(), nullptr);
    if (result < 0) {
        print_error("Cannot read stream information", result);
        return 1;
    }

    // 一个容器可有多条流。返回选中的视频流下标，负数表示失败。
    const int video_index = av_find_best_stream(
        input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_index < 0) {
        print_error("No usable video stream", video_index);
        return 1;
    }

    // codecpar描述编码格式、宽高等参数，并不是已经解码的图像。
    const AVCodecParameters* codec = input->streams[video_index]->codecpar;
    cout << "Codec: " << avcodec_get_name(codec->codec_id) << '\n';
    cout << "Resolution: " << codec->width << " x " << codec->height << '\n';

    // 容器时长可能未知；已知时从AV_TIME_BASE单位换算成秒。
    if (input->duration != AV_NOPTS_VALUE) {
        cout << "Duration: "
                  << static_cast<double>(input->duration) / AV_TIME_BASE
                  << " seconds\n";
    } else {
        cout << "Duration: unknown\n";
    }
    return 0;
}
