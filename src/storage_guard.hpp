#pragma once
// 复用统计、目录索引和逐条删除。策略只控制本服务启动的录像进程。
struct StoragePolicy {
    uint64_t max_bytes = 10ULL * 1024 * 1024 * 1024;
    uint64_t min_free_bytes = 1024ULL * 1024 * 1024;
    bool auto_delete = false;
};

inline string storage_violation(const StorageStats& usage, const StoragePolicy& policy)
{
    if (usage.skipped_files) return "空间统计不完整，无法确认录制安全";
    if (policy.max_bytes && usage.video_bytes + usage.temporary_bytes >= policy.max_bytes)
        return "录像总容量已达到上限";
    if (policy.min_free_bytes && usage.filesystem_available_bytes < policy.min_free_bytes)
        return "所在文件系统可用空间低于保留值";
    return "";
}

class StorageGuard {
    fs::path root_;
    RecorderController& recorder_;
    mutex mutex_;
    condition_variable changed_;
    thread watcher_;
    bool closing_ = false;
    StoragePolicy policy_;
    string message_ = "存储保护已启用，循环删除默认关闭";
    uint64_t deleted_count_ = 0;

    pair<bool, string> enforce(bool starting = false)
    {
        lock_guard<mutex> lock(mutex_);
        auto usage = storage_stats(root_);
        string reason = storage_violation(usage, policy_);
        if (reason.empty()) {
            message_ = policy_.auto_delete ? "空间符合策略，循环清理已开启" : "空间符合策略，循环清理关闭（达到限制将停止录像）";
            return {true, ""};
        }
        // 扫描不完整时绝不尝试删除；无法验证空间则停止。
        if (policy_.auto_delete && !usage.skipped_files && !stop_requested) {
            const auto candidates = catalog(root_); // 按索引中的开始时间从早到晚排序。
            size_t attempted = 0;
            for (const auto& movie : candidates) {
                if (stop_requested || closing_ || attempted >= 100) break;
                if (!starting && !recorder_.status().active) return {true, ""};
                if (!movie.available || !movie.deletable) continue;
                ++attempted;
                try {
                    delete_recording(root_, movie.relative, movie.version);
                    ++deleted_count_;
                } catch (const exception& error) {
                    message_ = "循环清理失败，已阻止继续录像：" + string(error.what());
                    return {false, message_};
                }
                usage = storage_stats(root_);
                reason = storage_violation(usage, policy_);
                if (reason.empty()) {
                    message_ = "已按时间清理旧录像，空间已恢复；本次服务累计清理 " + to_string(deleted_count_) + " 项";
                    return {true, ""};
                }
                if (usage.skipped_files) break;
            }
        }
        message_ = reason + (policy_.auto_delete ? "；没有足够的可清理完整录像，已阻止继续录像" : "；循环删除未开启，已阻止继续录像");
        return {false, message_};
    }

    void watch()
    {
        while (true) {
            {
                unique_lock<mutex> lock(mutex_);
                if (changed_.wait_for(lock, chrono::seconds(1), [this] { return closing_; })) return;
            }
            if (!recorder_.status().active) continue;
            try {
                const auto result = enforce();
                if (!result.first) recorder_.stop_for_storage(result.second);
            } catch (const exception& error) {
                const string reason = "存储保护检查失败，已停止录像：" + string(error.what());
                { lock_guard<mutex> lock(mutex_); message_ = reason; }
                recorder_.stop_for_storage(reason);
            }
        }
    }

public:
    StorageGuard(fs::path root, RecorderController& recorder) : root_(move(root)), recorder_(recorder)
    {
        const fs::path path = root_ / ".storage-policy.tsv";
        if (fs::exists(fs::symlink_status(path))) {
            if (!fs::is_regular_file(fs::symlink_status(path))) throw runtime_error("Unsafe storage policy file");
            ifstream input(path);
            string version, extra;
            int auto_delete;
            if (!(input >> version >> policy_.max_bytes >> policy_.min_free_bytes >> auto_delete) ||
                version != "v1" || (auto_delete != 0 && auto_delete != 1) || (input >> extra) ||
                policy_.max_bytes > (1ULL << 44) || policy_.min_free_bytes > (1ULL << 44))
                throw runtime_error("Invalid saved storage policy");
            policy_.auto_delete = auto_delete == 1;
            if (policy_.min_free_bytes >= fs::space(root_).capacity ||
                (policy_.auto_delete && !policy_.max_bytes && !policy_.min_free_bytes))
                throw runtime_error("Invalid saved storage thresholds");
            message_ = policy_.auto_delete ? "已加载循环清理策略；启动录像前或录制中生效" : "已加载容量保护策略；达到限制只停止录像";
        }
        watcher_ = thread([this] { watch(); });
    }

    void before_start()
    {
        const auto result = enforce(true);
        if (!result.first) throw RecorderConflict(result.second);
    }

    void save(StoragePolicy policy, bool confirmed)
    {
        if (policy.max_bytes > (1ULL << 44) || policy.min_free_bytes > (1ULL << 44))
            throw runtime_error("Storage thresholds may not exceed 16 TiB");
        if (policy.min_free_bytes >= fs::space(root_).capacity)
            throw runtime_error("Minimum free space must be below filesystem capacity");
        if (policy.auto_delete && (!confirmed || (!policy.max_bytes && !policy.min_free_bytes)))
            throw runtime_error("Automatic cleanup requires explicit confirmation and an active threshold");
        lock_guard<mutex> lock(mutex_);
        const fs::path destination = root_ / ".storage-policy.tsv";
        PendingFile pending(destination);
        ofstream output(pending.path(), ios::binary | ios::trunc);
        output.exceptions(ios::badbit | ios::failbit);
        output << "v1\t" << policy.max_bytes << '\t' << policy.min_free_bytes << '\t' << (policy.auto_delete ? 1 : 0) << '\n';
        output.close();
        fs::rename(pending.path(), destination);
        policy_ = policy;
        message_ = policy.auto_delete ? "循环删除已明确开启；仅在启动录像前或录像期间执行" : "策略已保存，达到限制时停止录像，不自动删除";
    }

    string json()
    {
        lock_guard<mutex> lock(mutex_);
        return "{\"max_bytes\":" + to_string(policy_.max_bytes) + ",\"min_free_bytes\":" + to_string(policy_.min_free_bytes) +
            ",\"auto_delete\":" + (policy_.auto_delete ? "true" : "false") +
            ",\"deleted_count\":" + to_string(deleted_count_) + ",\"message\":" + json_string(message_) + "}";
    }

    ~StorageGuard()
    {
        { lock_guard<mutex> lock(mutex_); closing_ = true; }
        changed_.notify_all();
        if (watcher_.joinable()) watcher_.join();
    }
};
