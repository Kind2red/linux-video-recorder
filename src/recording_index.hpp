#pragma once
#include "media_support.hpp"
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <fcntl.h>
#include <sys/file.h>

// UTC用于持久化，避免时区和夏令时改变后，同一段录像查到不同时间。
inline string utc_now()
{
    const time_t now = chrono::system_clock::to_time_t(chrono::system_clock::now());
    tm value{};
    if (!gmtime_r(&now, &value)) throw runtime_error("Cannot format UTC time");
    ostringstream text;
    text << put_time(&value, "%Y-%m-%dT%H:%M:%SZ");
    return text.str();
}

inline void validate_utc(const string& text)
{
    if (text.size() != 20) throw runtime_error("Expected UTC time YYYY-MM-DDTHH:MM:SSZ");
    tm value{};
    istringstream input(text);
    input >> get_time(&value, "%Y-%m-%dT%H:%M:%SZ");
    if (input.fail()) throw runtime_error("Invalid UTC time: " + text);
    // timegm会把2月30日等非法日期归一化；再转回来比较，拒绝这种输入。
    const time_t seconds = timegm(&value);
    tm normalized{};
    if (!gmtime_r(&seconds, &normalized)) throw runtime_error("Invalid UTC time");
    ostringstream output;
    output << put_time(&normalized, "%Y-%m-%dT%H:%M:%SZ");
    if (output.str() != text) throw runtime_error("Invalid UTC time: " + text);
}

struct RecordingEntry {
    string file;
    string started_utc;
    int64_t duration_us;
    uintmax_t bytes;
    size_t packets;
};

inline constexpr const char* index_header = "file\tstarted_utc\tduration_us\tbytes\tpackets";

// 每完成一段才加入索引。先完整写临时表，再原子替换旧表，查询不会看到半行。
// 这保证普通运行时的完整可见性，不承诺断电持久化。
class RecordingIndex {
    fs::path path_;
    vector<RecordingEntry> entries_;
    int session_lock_ = -1;
public:
    explicit RecordingIndex(const fs::path& directory) : path_(directory / "index.tsv")
    {
        // 持有到整次录像结束。重命名必须取得独占锁，防止内存旧索引随后覆盖改名。
        session_lock_ = open((directory / ".recording-session.lock").c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (session_lock_ < 0 || flock(session_lock_, LOCK_SH | LOCK_NB) < 0) {
            if (session_lock_ >= 0) close(session_lock_);
            throw runtime_error("Cannot lock recording session");
        }
    }
    ~RecordingIndex() { if (session_lock_ >= 0) close(session_lock_); }
    RecordingIndex(const RecordingIndex&) = delete;
    RecordingIndex& operator=(const RecordingIndex&) = delete;
    void add(const RecordingEntry& entry)
    {
        entries_.push_back(entry);
        PendingFile pending(path_);
        ofstream output(pending.path(), ios::binary | ios::trunc);
        output.exceptions(ios::failbit | ios::badbit);
        output << index_header << '\n';
        for (const auto& row : entries_)
            output << row.file << '\t' << row.started_utc << '\t' << row.duration_us
                   << '\t' << row.bytes << '\t' << row.packets << '\n';
        output.close();
        fs::rename(pending.path(), path_); // Linux同目录rename替换是原子的。
    }
};

inline vector<RecordingEntry> read_index(const fs::path& path)
{
    ifstream input(path);
    if (!input) throw runtime_error("Cannot open index: " + path.string());
    string line;
    if (!getline(input, line) || line != index_header)
        throw runtime_error("Invalid index header: " + path.string());
    vector<RecordingEntry> rows;
    size_t line_number = 1;
    while (getline(input, line)) {
        ++line_number;
        try {
            vector<string> fields;
            size_t start = 0;
            while (true) {
                const size_t end = line.find('\t', start);
                fields.push_back(line.substr(start, end == string::npos ? end : end - start));
                if (end == string::npos) break;
                start = end + 1;
            }
            if (fields.size() != 5) throw runtime_error("Expected 5 columns");
            // 索引只允许本目录下的文件名，不能通过../访问任意路径。
            if (fields[0].empty() || fields[0] == "." || fields[0] == ".." ||
                fs::path(fields[0]).filename().string() != fields[0] || fields[0].find('\r') != string::npos)
                throw runtime_error("Invalid recording filename");
            validate_utc(fields[1]);
            auto integer = [](const string& value) -> unsigned long long {
                if (value.empty() || value.find_first_not_of("0123456789") != string::npos)
                    throw runtime_error("Invalid integer");
                return stoull(value);
            };
            const auto duration = integer(fields[2]);
            if (!duration || duration > static_cast<unsigned long long>(INT64_MAX))
                throw runtime_error("Invalid media duration");
            RecordingEntry row{fields[0], fields[1], static_cast<int64_t>(duration),
                               integer(fields[3]), static_cast<size_t>(integer(fields[4]))};
            if (!row.bytes || !row.packets) throw runtime_error("Empty recording");
            for (const auto& old : rows)
                if (old.file == row.file) throw runtime_error("Duplicate filename");
            rows.push_back(row);
        } catch (const exception& error) {
            throw runtime_error(path.string() + ": line " + to_string(line_number) + ": " + error.what());
        }
    }
    if (input.bad()) throw runtime_error("Index read failed: " + path.string());
    return rows;
}
