#include <iostream>
#include <memory>

using namespace std;

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/codec_id.h>
#include <libavutil/error.h>
}

// FFmpeg owns nested streams and codec parameters; close the input as a whole.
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

int main(int argc, char* argv[])
{
    if (argc != 2) {
        cerr << "Usage: video_info <video_file>\n";
        return 1;
    }

    AVFormatContext* raw_input = nullptr;
    int result = avformat_open_input(&raw_input, argv[1], nullptr, nullptr);
    if (result < 0) {
        print_error("Cannot open input", result);
        return 1;
    }

    // Release the file and FFmpeg allocations on every subsequent exit path.
    const unique_ptr<AVFormatContext, InputCloser> input(raw_input);
    result = avformat_find_stream_info(input.get(), nullptr);
    if (result < 0) {
        print_error("Cannot read stream information", result);
        return 1;
    }

    const int video_index = av_find_best_stream(
        input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_index < 0) {
        print_error("No usable video stream", video_index);
        return 1;
    }

    const AVCodecParameters* codec = input->streams[video_index]->codecpar;
    cout << "Codec: " << avcodec_get_name(codec->codec_id) << '\n';
    cout << "Resolution: " << codec->width << " x " << codec->height << '\n';

    if (input->duration != AV_NOPTS_VALUE) {
        cout << "Duration: "
                  << static_cast<double>(input->duration) / AV_TIME_BASE
                  << " seconds\n";
    } else {
        cout << "Duration: unknown\n";
    }
    return 0;
}
