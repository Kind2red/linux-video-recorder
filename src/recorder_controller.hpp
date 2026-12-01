#pragma once
#include "recording_index.hpp"
#include <cctype>
#include <condition_variable>
#include <fcntl.h>
#include <mutex>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>

extern char** environ;

class RecorderConflict : public runtime_error {
public:
    using runtime_error::runtime_error;
};

struct RecorderStatus {
    bool enabled = false;
    bool active = false;
    string state = "idle";
    string directory;
    int exit_code = -1;
    string stop_reason;
};

// 服务只管理自己启动的一个录像子进程，不会停止用户在别的终端启动的录像。
class RecorderController {
    fs::path root_, binary_;
    string source_;
    bool probing_ = false;
    mutex mutex_;
    condition_variable finished_;
    thread monitor_;
    pid_t pid_ = -1;
    uint64_t sequence_ = 0;
    RecorderStatus status_;

    void monitor(int fd, pid_t child)
    {
        string line;
        char buffer[4096];
        while (true) {
            const ssize_t count = read(fd, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            for (ssize_t i = 0; i < count; ++i) {
                if (buffer[i] == '\n') {
                    if (line.rfind("RecorderState: ", 0) == 0) {
                        const string state = line.substr(15);
                        lock_guard<mutex> lock(mutex_);
                        if (status_.state != "stopping" &&
                            (state == "starting" || state == "recording" || state == "reconnecting"))
                            status_.state = state;
                    }
                    line.clear();
                } else if (line.size() < 16384) line += buffer[i];
            }
        }
        close(fd);
        int result = 0;
        pid_t waited;
        do { waited = waitpid(child, &result, 0); } while (waited < 0 && errno == EINTR);
        lock_guard<mutex> lock(mutex_);
        status_.exit_code = waited < 0 ? -1 : WIFEXITED(result) ? WEXITSTATUS(result) : 128 + WTERMSIG(result);
        status_.state = !status_.stop_reason.empty() ? "storage_stopped" : status_.exit_code == 0 ? "stopped" : "error";
        status_.active = false;
        pid_ = -1;
        finished_.notify_all();
    }

public:
    RecorderController(fs::path root, fs::path binary, string source)
        : root_(move(root)), binary_(move(binary)), source_(move(source))
    {
        // 显式命令行地址优先；未传--source时读取网页上次保存的来源。
        if (source_.empty()) {
            const auto path = root_ / ".camera-source";
            if (fs::exists(fs::symlink_status(path))) {
                if (!fs::is_regular_file(fs::symlink_status(path)) || fs::file_size(path) > 2048)
                    throw runtime_error("Invalid saved camera source");
                ifstream input(path); getline(input, source_);
                if (!input || input.peek() != EOF) throw runtime_error("Invalid saved camera source");
            }
        }
        if (!source_.empty()) validate_source(source_);
        status_.enabled = !source_.empty();
    }

    static void validate_source(const string& source)
    {
        size_t begin = source.rfind("https://", 0) == 0 ? 8 :
                       (source.rfind("http://", 0) == 0 || source.rfind("rtsp://", 0) == 0) ? 7 : 0;
        if (!begin || source.size() > 2048) throw runtime_error("Use an HTTP/HTTPS/RTSP URL (maximum 2048 bytes)");
        const string authority = source.substr(begin, source.find_first_of("/?#", begin) - begin);
        if (authority.empty() || authority.back() == '@') throw runtime_error("Camera URL requires a host");
        for (unsigned char ch : source)
            if (ch <= 32 || ch == 127 || ch == '\\') throw runtime_error("Camera URL contains invalid characters");
    }

    string source()
    {
        lock_guard<mutex> lock(mutex_);
        return source_;
    }

    void save_source(const string& source)
    {
        validate_source(source);
        lock_guard<mutex> lock(mutex_);
        if (status_.active || probing_) throw RecorderConflict("Stop recording or wait for connection test before switching source");
        if (!fs::is_regular_file(binary_) || access(binary_.c_str(), X_OK) < 0)
            throw runtime_error("Build video_segment before configuring recording");
        const auto destination = root_ / ".camera-source";
        PendingFile temporary(destination);
        // 摄像头URL可能含密码，只允许当前用户读写保存文件。
        ofstream output(temporary.path(), ios::binary | ios::trunc);
        output.exceptions(ios::badbit | ios::failbit);
        output << source << '\n'; output.close();
        fs::rename(temporary.path(), destination);
        source_ = source;
        status_.enabled = true;
    }

    struct ProbeResult { string codec; int width; int height; };
    ProbeResult probe(const string& source)
    {
        validate_source(source);
        {
            lock_guard<mutex> lock(mutex_);
            if (status_.active || probing_) throw RecorderConflict("Stop recording or wait for the current connection test");
            probing_ = true;
        }
        // 不持有互斥锁等待网络；状态查询仍能响应，同时禁止开始或切换来源。
        struct Reset { RecorderController& owner; ~Reset() { lock_guard<mutex> lock(owner.mutex_); owner.probing_ = false; } } reset{*this};
        struct Deadline {
            chrono::steady_clock::time_point end = chrono::steady_clock::now() + chrono::seconds(8);
            static int interrupt(void* opaque) {
                return stop_requested || chrono::steady_clock::now() >= static_cast<Deadline*>(opaque)->end;
            }
        } deadline;
        AVFormatContext* raw = avformat_alloc_context();
        if (!raw) throw runtime_error("Cannot allocate probe input");
        raw->interrupt_callback = {Deadline::interrupt, &deadline};
        AVDictionary* options = nullptr;
        av_dict_set(&options, "protocol_whitelist", "http,https,tcp,tls,rtsp,rtp,udp,crypto", 0);
        av_dict_set(&options, "rw_timeout", "8000000", 0);
        av_dict_set(&options, "probesize", "2000000", 0);
        av_dict_set(&options, "analyzeduration", "3000000", 0);
        if (source.rfind("rtsp://", 0) == 0) av_dict_set(&options, "rtsp_transport", "tcp", 0);
        const int opened = avformat_open_input(&raw, source.c_str(), nullptr, &options);
        av_dict_free(&options);
        unique_ptr<AVFormatContext, InputCloser> input(raw);
        check(opened, "Cannot connect to camera");
        check(avformat_find_stream_info(input.get(), nullptr), "Cannot read camera stream information");
        const int index = av_find_best_stream(input.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        check(index, "No usable video stream");
        const auto* codec = input->streams[index]->codecpar;
        if (codec->width <= 0 || codec->height <= 0) throw runtime_error("Video resolution unavailable");
        return {avcodec_get_name(codec->codec_id), codec->width, codec->height};
    }

    RecorderStatus status()
    {
        lock_guard<mutex> lock(mutex_);
        return status_;
    }

    void start(const string& total, const string& interval, const string& retries)
    {
        lock_guard<mutex> lock(mutex_);
        if (!status_.enabled) throw RecorderConflict("Recorder control disabled; start server with --source URL");
        if (pid_ > 0) throw RecorderConflict("A recording is already active");
        if (probing_) throw RecorderConflict("Wait for the camera connection test");
        if (!fs::is_regular_file(binary_) || access(binary_.c_str(), X_OK) < 0)
            throw runtime_error("Cannot execute video_segment; build it first");
        if (monitor_.joinable()) monitor_.join();
        string stamp;
        for (char ch : utc_now()) if (isalnum(static_cast<unsigned char>(ch))) stamp += ch;
        fs::path directory;
        do { directory = root_ / ("web-" + stamp + '-' + to_string(++sequence_)); }
        while (fs::exists(fs::symlink_status(directory)));
        vector<string> arguments{binary_.string(), source_, directory.string(), total, interval,
                                 "--retries", retries, "--retry-delay", "2"};
        vector<char*> argv;
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        int descriptors[2];
        if (pipe2(descriptors, O_CLOEXEC) < 0) throw runtime_error("Cannot create recorder status pipe");
        posix_spawn_file_actions_t actions;
        int error = posix_spawn_file_actions_init(&actions);
        if (error) { close(descriptors[0]); close(descriptors[1]); throw runtime_error("Cannot initialize recorder spawn"); }
        // 多线程HTTP服务使用posix_spawn，不在fork后的子进程执行复杂C++逻辑。
        error = posix_spawn_file_actions_adddup2(&actions, descriptors[1], STDOUT_FILENO);
        if (!error) error = posix_spawn_file_actions_adddup2(&actions, descriptors[1], STDERR_FILENO);
        if (!error) error = posix_spawn_file_actions_addclose(&actions, descriptors[0]);
        if (!error) error = posix_spawn_file_actions_addclose(&actions, descriptors[1]);
        pid_t child = -1;
        if (!error) error = posix_spawn(&child, binary_.c_str(), &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        close(descriptors[1]);
        if (error) { close(descriptors[0]); throw runtime_error("Cannot launch recorder"); }
        pid_ = child;
        status_.active = true;
        status_.state = "starting";
        status_.directory = directory.string();
        status_.exit_code = -1;
        status_.stop_reason.clear();
        try { monitor_ = thread([this, fd = descriptors[0], child] { monitor(fd, child); }); }
        catch (...) {
            kill(child, SIGKILL);
            while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
            close(descriptors[0]); pid_ = -1; status_.active = false; status_.state = "error";
            throw;
        }
    }

    void stop()
    {
        lock_guard<mutex> lock(mutex_);
        if (pid_ <= 0) return; // 重复停止是幂等操作。
        status_.state = "stopping";
        kill(pid_, SIGINT); // 让录像程序写文件尾和索引，不直接强制终止。
    }

    void stop_for_storage(const string& reason)
    {
        lock_guard<mutex> lock(mutex_);
        if (pid_ <= 0) return;
        status_.stop_reason = reason;
        status_.state = "stopping";
        kill(pid_, SIGINT);
    }

    ~RecorderController()
    {
        stop();
        {
            unique_lock<mutex> lock(mutex_);
            if (!finished_.wait_for(lock, chrono::seconds(5), [this] { return pid_ <= 0; }))
                kill(pid_, SIGKILL); // 异常卡住时有界退出，临时段可能无法保留。
        }
        if (monitor_.joinable()) monitor_.join();
    }
};
