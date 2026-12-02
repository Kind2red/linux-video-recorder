#pragma once
// 本模块由video_serve在文件校验/单条删除工具之后引入，复用同一套权限与版本约束。
#include <cstdio>
#include <set>
#include <sys/random.h>

struct BulkSelection { string file, version; };

inline vector<BulkSelection> parse_selection(const string& body)
{
    vector<BulkSelection> selected;
    set<string> names;
    string pending;
    istringstream pairs(body);
    string pair;
    while (getline(pairs, pair, '&')) {
        const size_t equal = pair.find('=');
        if (equal == string::npos) throw runtime_error("Invalid selection body");
        const string key = pair.substr(0, equal);
        string value = pair.substr(equal + 1);
        replace(value.begin(), value.end(), '+', ' ');
        value = url_decode(value);
        if (key == "file" && pending.empty() && !value.empty()) pending = value;
        else if (key == "version" && !pending.empty() && !value.empty()) {
            if (!names.insert(pending).second) throw runtime_error("Duplicate selected file");
            selected.push_back({pending, value});
            pending.clear();
            if (selected.size() > 100) throw runtime_error("Select at most 100 recordings per operation");
        } else throw runtime_error("Expected alternating file and version parameters");
    }
    if (!pending.empty() || selected.empty()) throw runtime_error("Select at least one complete recording entry");
    return selected;
}

struct OpenRecording {
    string name;
    Descriptor file;
    uint64_t size;
};

inline OpenRecording open_selection(const fs::path& root, const BulkSelection& selected, bool allow_missing)
{
    const fs::path relative(selected.file);
    if (relative.empty() || relative.is_absolute() || relative.extension() != ".mp4" ||
        relative.lexically_normal().generic_string() != selected.file || selected.file.find_first_of("\\:") != string::npos)
        throw runtime_error("Only indexed relative MP4 files are supported");
    vector<string> parts;
    for (const auto& part : relative) {
        const string name = part.string();
        if (name.empty() || name == "." || name == ".." || name == deletion_directory)
            throw runtime_error("Invalid selected path");
        parts.push_back(name);
    }
    Descriptor directory(open(root.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.value < 0) throw runtime_error("Cannot open recording root");
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        const int next = openat(directory.value, parts[i].c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) throw runtime_error("Selected parent directory is missing or unsafe");
        close(directory.value); directory.value = next;
    }
    Descriptor index(openat(directory.value, "index.tsv", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (index.value < 0 || fstat(index.value, &info) < 0 || !S_ISREG(info.st_mode))
        throw runtime_error("Selected recording index is missing or unsafe");
    const auto rows = read_index(fs::path("/proc/self/fd") / to_string(index.value));
    if (none_of(rows.begin(), rows.end(), [&](const RecordingEntry& row) { return row.file == parts.back(); }))
        throw runtime_error("Selected file is not an indexed recording");
    if (!allow_missing && recording_deleted(fs::path("/proc/self/fd") / to_string(directory.value) / "index.tsv", parts.back()))
        throw RecorderConflict("A selected recording was deleted; refresh the list");
    const int fd = openat(directory.value, parts.back().c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    Descriptor file(fd);
    if (fd < 0) {
        if (allow_missing && errno == ENOENT) return {selected.file, Descriptor(-1), 0};
        throw RecorderConflict("A selected file is missing or unsafe; refresh the list");
    }
    if (fstat(fd, &info) < 0 || !S_ISREG(info.st_mode) || file_version(info) != selected.version)
        throw RecorderConflict("A selected recording changed; refresh the list");
    return {selected.file, move(file), static_cast<uint64_t>(info.st_size)};
}

inline string delete_batch(const fs::path& root, const vector<BulkSelection>& selected)
{
    Descriptor lock(open((root / ".recording-delete.lock").c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (lock.value < 0 || flock(lock.value, LOCK_EX) < 0) throw runtime_error("Cannot lock batch deletion");
    // 整批先校验，输入错误或版本冲突时一条也不删。操作期的I/O错误逐项报告。
    for (const auto& item : selected) open_selection(root, item, true);
    string results = "[";
    size_t deleted = 0;
    for (const auto& item : selected) {
        if (results.size() > 1) results += ',';
        results += "{\"file\":" + json_string(item.file);
        try {
            delete_recording(root, item.file, item.version, true);
            ++deleted;
            results += ",\"deleted\":true}";
        } catch (const exception& error) {
            results += ",\"deleted\":false,\"error\":" + json_string(error.what()) + "}";
        }
    }
    return "{\"deleted_count\":" + to_string(deleted) + ",\"failed_count\":" +
        to_string(selected.size() - deleted) + ",\"results\":" + results + "]}";
}

struct ZipArchive {
    FILE* file = nullptr;
    uint64_t size = 0;
    ~ZipArchive() { if (file) fclose(file); }
};

inline shared_ptr<ZipArchive> make_zip(const vector<BulkSelection>& selected, const fs::path& root)
{
    vector<OpenRecording> files;
    uint64_t total = 0;
    for (const auto& item : selected) {
        files.push_back(open_selection(root, item, false));
        total += files.back().size;
        if (total > 1024ULL * 1024 * 1024) throw runtime_error("A download batch may contain at most 1 GiB");
    }
    auto archive = make_shared<ZipArchive>();
    archive->file = tmpfile(); // 匿名临时文件，关闭即清理，不混入录像目录。
    if (!archive->file) throw runtime_error("Cannot create ZIP temporary file");
    if (fcntl(fileno(archive->file), F_SETFD, FD_CLOEXEC) < 0) throw runtime_error("Cannot isolate ZIP temporary descriptor");
    auto bytes = [&](const void* data, size_t size) {
        if (size && fwrite(data, 1, size, archive->file) != size) throw runtime_error("ZIP temporary write failed");
        archive->size += size;
    };
    auto word = [&](uint32_t value, int count) {
        unsigned char data[4];
        for (int i = 0; i < count; ++i) data[i] = static_cast<unsigned char>(value >> (8 * i));
        bytes(data, static_cast<size_t>(count));
    };
    static const auto crc_table = [] {
        array<uint32_t, 256> table{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t crc = i;
            for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
            table[i] = crc;
        }
        return table;
    }();
    struct Entry { string name; uint32_t crc, size, offset; };
    vector<Entry> entries;
    array<unsigned char, 65536> buffer{};
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& input = files[i];
        if (input.name.size() > 65535) throw runtime_error("ZIP filename too long");
        const auto offset = static_cast<uint32_t>(archive->size);
        // ZIP store模式不重复压缩MP4；UTF-8名称与数据描述符标志。
        word(0x04034b50, 4); word(20, 2); word(0x0808, 2); word(0, 2);
        word(0, 2); word(33, 2); word(0, 4); word(0, 4); word(0, 4);
        word(static_cast<uint32_t>(input.name.size()), 2); word(0, 2);
        bytes(input.name.data(), input.name.size());
        uint32_t crc = 0xffffffffU;
        uint64_t position = 0;
        while (position < input.size) {
            if (stop_requested) throw runtime_error("ZIP preparation interrupted");
            const ssize_t count = pread(input.file.value, buffer.data(), min<uint64_t>(buffer.size(), input.size - position),
                                        static_cast<off_t>(position));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw runtime_error("Selected recording changed while packing");
            for (ssize_t j = 0; j < count; ++j) crc = crc_table[(crc ^ buffer[j]) & 255] ^ (crc >> 8);
            bytes(buffer.data(), static_cast<size_t>(count));
            position += static_cast<uint64_t>(count);
        }
        struct stat current{};
        if (fstat(input.file.value, &current) < 0 || file_version(current) != selected[i].version)
            throw RecorderConflict("Selected recording changed while packing; retry after refreshing");
        crc ^= 0xffffffffU;
        word(0x08074b50, 4); word(crc, 4); word(static_cast<uint32_t>(input.size), 4); word(static_cast<uint32_t>(input.size), 4);
        entries.push_back({input.name, crc, static_cast<uint32_t>(input.size), offset});
    }
    const auto central_offset = static_cast<uint32_t>(archive->size);
    for (const auto& entry : entries) {
        word(0x02014b50, 4); word(20, 2); word(20, 2); word(0x0808, 2); word(0, 2); word(0, 2); word(33, 2);
        word(entry.crc, 4); word(entry.size, 4); word(entry.size, 4); word(static_cast<uint32_t>(entry.name.size()), 2);
        word(0, 2); word(0, 2); word(0, 2); word(0, 2); word(0, 4); word(entry.offset, 4);
        bytes(entry.name.data(), entry.name.size());
    }
    const auto central_size = static_cast<uint32_t>(archive->size) - central_offset;
    word(0x06054b50, 4); word(0, 2); word(0, 2); word(static_cast<uint32_t>(entries.size()), 2);
    word(static_cast<uint32_t>(entries.size()), 2); word(central_size, 4); word(central_offset, 4); word(0, 2);
    if (fflush(archive->file) != 0) throw runtime_error("ZIP temporary flush failed");
    return archive;
}

class DownloadStore {
    using Clock = chrono::steady_clock;
    struct Ticket { shared_ptr<ZipArchive> archive; Clock::time_point expires, accessed; bool used = false; };
    mutex mutex_;
    map<string, Ticket> tickets_;
    vector<weak_ptr<ZipArchive>> live_; // 过期但仍被下载连接使用的包也计入容量。
    size_t building_ = 0;
    chrono::seconds lifetime_;
    function<Clock::time_point()> now_;
    void prune_locked()
    {
        const auto now = now_();
        for (auto item = tickets_.begin(); item != tickets_.end(); )
            if (item->second.expires <= now) item = tickets_.erase(item);
            else ++item;
        live_.erase(remove_if(live_.begin(), live_.end(), [](const auto& item) { return item.expired(); }), live_.end());
    }
public:
    // 时钟可在测试中替换，不必等待15分钟；生产固定使用单调时钟。
    explicit DownloadStore(chrono::seconds lifetime = chrono::minutes(15),
                           function<Clock::time_point()> now = [] { return Clock::now(); })
        : lifetime_(lifetime), now_(move(now)) {}
    void prune() { lock_guard<mutex> lock(mutex_); prune_locked(); }
    pair<string, uint64_t> prepare(const vector<BulkSelection>& selected, const fs::path& root)
    {
        {
            lock_guard<mutex> lock(mutex_); prune_locked();
            if (live_.size() + building_ >= 2) {
                // 新批次可替换最久未访问的已使用缓存；绝不移除正在发送的包。
                auto oldest = tickets_.end();
                for (auto item = tickets_.begin(); item != tickets_.end(); ++item)
                    if (item->second.used && item->second.archive.use_count() == 1 &&
                        (oldest == tickets_.end() || item->second.accessed < oldest->second.accessed)) oldest = item;
                if (oldest != tickets_.end()) { tickets_.erase(oldest); prune_locked(); }
            }
            if (live_.size() + building_ >= 2) throw RecorderConflict("Two download batches are pending or active; try again later");
            ++building_;
        }
        try {
            auto archive = make_zip(selected, root);
            array<unsigned char, 16> random{};
            size_t used = 0;
            while (used < random.size()) {
                const ssize_t count = getrandom(random.data() + used, random.size() - used, 0);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) throw runtime_error("Cannot create download ticket");
                used += static_cast<size_t>(count);
            }
            string token;
            for (unsigned char byte : random) { token += "0123456789abcdef"[byte >> 4]; token += "0123456789abcdef"[byte & 15]; }
            auto result = make_pair("/api/downloads/" + token, archive->size);
            lock_guard<mutex> lock(mutex_);
            live_.push_back(archive);
            const auto now = now_();
            tickets_.emplace(token, Ticket{archive, now + lifetime_, now, false});
            --building_;
            return result;
        } catch (...) { lock_guard<mutex> lock(mutex_); --building_; throw; }
    }
    shared_ptr<ZipArchive> get(const string& token, bool used = true)
    {
        lock_guard<mutex> lock(mutex_); prune_locked();
        const auto item = tickets_.find(token);
        if (item == tickets_.end()) return {};
        item->second.used = item->second.used || used;
        item->second.accessed = now_();
        return item->second.archive; // 请求共享只读文件，pread保证并发分段不互相改变偏移。
    }
};

inline DownloadStore downloads;
