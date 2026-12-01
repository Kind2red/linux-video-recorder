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
        status_.enabled = !source_.empty();
        if (!status_.enabled) return;
        if (source_.rfind("http://", 0) != 0 && source_.rfind("https://", 0) != 0 && source_.rfind("rtsp://", 0) != 0)
            throw runtime_error("Recorder source must be an HTTP/HTTPS/RTSP URL");
        if (!fs::is_regular_file(binary_) || access(binary_.c_str(), X_OK) < 0)
            throw runtime_error("Cannot execute sibling video_segment; build it first");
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
