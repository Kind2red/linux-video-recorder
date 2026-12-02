#include "recording_index.hpp"
#include "playback_page.hpp"
#include "recorder_controller.hpp"
#include "storage_stats.hpp"
#include "recording_deletions.hpp"
#include <sys/file.h>
#include <algorithm>
#include <cstring>
#include <cctype>
#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>

// Linux文件描述符也用RAII：正常返回、异常、客户端断开都会关闭。
struct Descriptor {
    int value;
    explicit Descriptor(int fd) : value(fd) {}
    ~Descriptor() { if (value >= 0) close(value); }
    Descriptor(Descriptor&& other) noexcept : value(other.value) { other.value = -1; }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
};

bool send_all(int socket, const string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t count = send(socket, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        sent += static_cast<size_t>(count);
    }
    return true;
}

string json_string(const string& value)
{
    string out = "\"";
    const char* hex = "0123456789abcdef";
    for (unsigned char ch : value) {
        if (ch == '"' || ch == '\\') { out += '\\'; out += ch; }
        else if (ch < 32) { out += "\\u00"; out += hex[ch >> 4]; out += hex[ch & 15]; }
        else out += ch;
    }
    return out + '"';
}

string url_encode(const string& value)
{
    string out;
    const char* hex = "0123456789ABCDEF";
    for (unsigned char ch : value) {
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') out += ch;
        else { out += '%'; out += hex[ch >> 4]; out += hex[ch & 15]; }
    }
    return out;
}

string url_decode(const string& value)
{
    string out;
    auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < value.size(); ++i) {
        char ch = value[i];
        if (ch == '%') {
            if (i + 2 >= value.size() || hex(value[i + 1]) < 0 || hex(value[i + 2]) < 0)
                throw runtime_error("Invalid URL encoding");
            ch = static_cast<char>(hex(value[i + 1]) * 16 + hex(value[i + 2]));
            i += 2;
        }
        if (static_cast<unsigned char>(ch) < 32 || ch == 127) throw runtime_error("Control character in URL");
        out += ch;
    }
    return out;
}

// 逐个比较路径分量，不能用字符串前缀判断（/video2不属于/video）。
bool contained(const fs::path& root, const fs::path& path)
{
    auto item = path.begin();
    for (const auto& part : root) {
        if (item == path.end() || *item++ != part) return false;
    }
    return true;
}

string file_version(const struct stat& info)
{
    return to_string(info.st_dev) + ':' + to_string(info.st_ino) + ':' + to_string(info.st_size) + ':' +
        to_string(info.st_ctim.tv_sec) + ':' + to_string(info.st_ctim.tv_nsec);
}
struct Movie { RecordingEntry entry; fs::path path; string relative; bool available; string version; bool deletable; uintmax_t bytes; };
vector<Movie> catalog(const fs::path& root)
{
    vector<Movie> movies;
    for (const auto& file : fs::recursive_directory_iterator(root)) {
        if (file.path().filename() != "index.tsv" || !file.is_regular_file()) continue;
        if (!contained(root, fs::canonical(file.path()))) continue;
        for (const auto& row : visible_recordings(file.path())) {
            const fs::path path = fs::weakly_canonical(file.path().parent_path() / row.file);
            // 不把目录外的符号链接目标发布为可下载文件。
            if (!contained(root, path) || path.extension() != ".mp4") continue;
            const fs::path original = file.path().parent_path() / row.file;
            struct stat info{};
            const bool exists = lstat(original.c_str(), &info) == 0;
            const bool deletable = (!exists && errno == ENOENT) || (exists && S_ISREG(info.st_mode) && original == path);
            movies.push_back({row, path, path.lexically_relative(root).generic_string(), fs::is_regular_file(path),
                              exists && S_ISREG(info.st_mode) ? file_version(info) : "missing", deletable,
                              exists && S_ISREG(info.st_mode) ? static_cast<uintmax_t>(info.st_size) : row.bytes});
        }
    }
    sort(movies.begin(), movies.end(), [](const Movie& a, const Movie& b) {
        return a.entry.started_utc == b.entry.started_utc ? a.relative < b.relative
                                                        : a.entry.started_utc < b.entry.started_utc;
    });
    return movies;
}

string headers(int code, const string& reason, const string& type, uint64_t size, const string& extra = "")
{
    return "HTTP/1.1 " + to_string(code) + ' ' + reason + "\r\nContent-Type: " + type +
        "\r\nContent-Length: " + to_string(size) + "\r\nConnection: close\r\n" +
        "X-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\n" + extra + "\r\n";
}

void reply(int socket, int code, const string& reason, const string& body, bool head,
           const string& type = "application/json; charset=utf-8", const string& extra = "")
{
    if (send_all(socket, headers(code, reason, type, body.size(), extra)) && !head) send_all(socket, body);
}

uint64_t integer(const string& value)
{
    if (value.empty() || value.find_first_not_of("0123456789") != string::npos)
        throw runtime_error("Invalid integer");
    return stoull(value);
}

// 删除仅面向已索引的MP4。真实文件在unlinkat时删除，原始索引保留审计记录。
// 独立删除标记避免录像子进程下次重写index.tsv时把已删除记录重新显示出来。
string delete_recording(const fs::path& root, const string& relative, const string& expected, bool already_locked = false)
{
    const fs::path requested(relative);
    if (relative.empty() || requested.is_absolute() || requested.extension() != ".mp4")
        throw runtime_error("Only indexed relative MP4 paths may be deleted");
    vector<string> parts;
    for (const auto& part : requested) {
        const string name = part.string();
        if (name.empty() || name == "." || name == ".." || name == deletion_directory)
            throw runtime_error("Invalid recording path");
        parts.push_back(name);
    }
    Descriptor lock_file(already_locked ? -1 : open((root / ".recording-delete.lock").c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!already_locked && (lock_file.value < 0 || flock(lock_file.value, LOCK_EX) < 0))
        throw runtime_error("Cannot lock recording deletion");
    Descriptor directory(open(root.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.value < 0) throw runtime_error("Cannot open recording root");
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        const int next = openat(directory.value, parts[i].c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) throw runtime_error("Recording parent directory missing or unsafe");
        close(directory.value); directory.value = next;
    }
    const string name = parts.back();
    Descriptor index_file(openat(directory.value, "index.tsv", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    struct stat index_info{};
    if (index_file.value < 0 || fstat(index_file.value, &index_info) < 0 || !S_ISREG(index_info.st_mode))
        throw runtime_error("Recording index is missing or unsafe");
    const auto rows = read_index(fs::path("/proc/self/fd") / to_string(index_file.value));
    if (none_of(rows.begin(), rows.end(), [&](const RecordingEntry& row) { return row.file == name; }))
        throw runtime_error("File is not a completed indexed recording");
    struct stat info{};
    const bool exists = fstatat(directory.value, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0;
    if (!exists && errno != ENOENT) throw runtime_error("Cannot inspect recording");
    if (exists && (!S_ISREG(info.st_mode) || file_version(info) != expected))
        throw RecorderConflict("Recording changed since listing; refresh before deleting");
    if (mkdirat(directory.value, deletion_directory, 0700) < 0 && errno != EEXIST)
        throw runtime_error("Cannot prepare deletion record");
    Descriptor markers(openat(directory.value, deletion_directory, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (markers.value < 0) throw runtime_error("Deletion record directory is unsafe");
    struct stat marker_info{};
    const bool marked = fstatat(markers.value, name.c_str(), &marker_info, AT_SYMLINK_NOFOLLOW) == 0;
    if (marked && (!S_ISREG(marker_info.st_mode) || marker_info.st_size > 1))
        throw RecorderConflict("Invalid deletion marker; inspect it manually");
    if (marked && marker_info.st_size == 1) {
        Descriptor previous(openat(markers.value, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        char state = 0;
        if (previous.value < 0 || pread(previous.value, &state, 1, 0) != 1 || state != 'D')
            throw RecorderConflict("Invalid deletion marker; inspect it manually");
        if (exists) throw RecorderConflict("Deleted recording path was reused; inspect it manually");
        return "{\"deleted\":true,\"already_deleted\":true}";
    }
    // 空标记先验证可写；unlink成功后才写D提交。意外中断不会把仍存在的视频隐藏。
    Descriptor marker(openat(markers.value, name.c_str(), O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC |
                             (marked ? 0 : O_EXCL), 0600));
    if (marker.value < 0) throw runtime_error("Cannot create deletion record");
    if (exists && unlinkat(directory.value, name.c_str(), 0) < 0) {
        const int error = errno;
        if (!marked) unlinkat(markers.value, name.c_str(), 0);
        throw runtime_error(string("Cannot delete video: ") + strerror(error));
    }
    if (pwrite(marker.value, "D", 1, 0) != 1)
        throw runtime_error("Video removed but deletion record could not be committed; refresh and remove its missing record");
    return "{\"deleted\":true,\"already_deleted\":false}";
}

#include "recording_bulk.hpp"
#include "recording_rename.hpp"
#include "storage_guard.hpp"

void serve(int client, const fs::path& root, RecorderController& recorder, StorageGuard& guard)
{
    const timeval timeout{3, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    bool head = false;
    downloads.prune();
    try {
        string request;
        array<char, 4096> buffer{};
        const auto deadline = chrono::steady_clock::now() + chrono::seconds(5);
        while (request.find("\r\n\r\n") == string::npos) {
            if (request.size() >= 16384 || chrono::steady_clock::now() > deadline)
                throw runtime_error("Request headers too large or slow");
            const ssize_t count = recv(client, buffer.data(), buffer.size(), 0);
            if (count <= 0) return;
            request.append(buffer.data(), static_cast<size_t>(count));
        }
        istringstream lines(request);
        string method, target, version, line;
        getline(lines, line);
        istringstream first(line);
        first >> method >> target >> version;
        head = method == "HEAD";
        if (version != "HTTP/1.1" && version != "HTTP/1.0") throw runtime_error("Invalid HTTP version");
        if (method != "GET" && !head && method != "POST") {
            reply(client, 405, "Method Not Allowed", "{}", head, "application/json", "Allow: GET, HEAD, POST\r\n");
            return;
        }
        map<string, string> fields;
        while (getline(lines, line) && line != "\r") {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t colon = line.find(':');
            if (colon == string::npos) throw runtime_error("Invalid HTTP header");
            string key = line.substr(0, colon), value = line.substr(colon + 1);
            transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) { return tolower(ch); });
            const size_t start = value.find_first_not_of(" \t");
            value = start == string::npos ? "" : value.substr(start);
            const size_t end = value.find_last_not_of(" \t");
            if (end != string::npos) value.resize(end + 1);
            if (!fields.emplace(key, value).second) throw runtime_error("Duplicate HTTP header");
        }
        const size_t query = target.find('?');
        const string route = target.substr(0, query);
        auto recorder_json = [&] {
            const auto value = recorder.status();
            return string("{\"enabled\":") + (value.enabled ? "true" : "false") +
                ",\"active\":" + (value.active ? "true" : "false") + ",\"state\":" + json_string(value.state) +
                ",\"directory\":" + json_string(value.directory) + ",\"exit_code\":" + to_string(value.exit_code) + ",\"stop_reason\":" + json_string(value.stop_reason) + "}";
        };
        if (route == "/api/source" && (method == "GET" || head)) {
            reply(client, 200, "OK", "{\"url\":" + json_string(recorder.source()) + "}", head); return;
        }
        if (route == "/api/storage/policy" && (method == "GET" || head)) {
            reply(client, 200, "OK", guard.json(), head); return;
        }
        if (route == "/api/recorder/status" && (method == "GET" || head)) {
            reply(client, 200, "OK", recorder_json(), head); return;
        }
        if (route == "/api/recorder/start" || route == "/api/recorder/stop" || route == "/api/recordings/delete" ||
            route == "/api/recordings/delete-batch" || route == "/api/recordings/download-batch" || route == "/api/storage/policy" || route == "/api/source" || route == "/api/source/test" || route == "/api/recordings/rename") {
            if (method != "POST") {
                reply(client, 405, "Method Not Allowed", "{}", head, "application/json", "Allow: POST\r\n"); return;
            }
            // 自定义头阻止跨站表单误启动；本地开发服务仍不包含用户认证。
            if (fields["x-recorder-control"] != "1" ||
                (fields.count("origin") && fields["origin"] != "http://" + fields["host"])) {
                reply(client, 403, "Forbidden", "{}", false); return;
            }
            if (fields.count("transfer-encoding")) throw runtime_error("Chunked request body unsupported");
            const uint64_t length = fields.count("content-length") ? integer(fields["content-length"]) : 0;
            const bool bulk = route == "/api/recordings/delete-batch" || route == "/api/recordings/download-batch";
            if (length > (bulk ? 65536 : 4096)) throw runtime_error("Control request body too large");
            const size_t body_start = request.find("\r\n\r\n") + 4;
            string body = request.substr(body_start);
            while (body.size() < length) {
                if (chrono::steady_clock::now() > deadline) throw runtime_error("Control body timeout");
                const ssize_t count = recv(client, buffer.data(), min<size_t>(buffer.size(), length - body.size()), 0);
                if (count <= 0) throw runtime_error("Incomplete control body");
                body.append(buffer.data(), static_cast<size_t>(count));
            }
            if (body.size() != length) throw runtime_error("Unexpected control body bytes");
            if (route == "/api/source" || route == "/api/source/test") {
                if (fields["content-type"] != "application/x-www-form-urlencoded" || body.rfind("url=", 0) != 0 || body.find('&') != string::npos)
                    throw runtime_error("Expected a single url parameter");
                const string source = url_decode(body.substr(4));
                if (route == "/api/source") {
                    recorder.save_source(source);
                    reply(client, 200, "OK", "{\"saved\":true}", false);
                } else {
                    const auto result = recorder.probe(source);
                    reply(client, 200, "OK", "{\"codec\":" + json_string(result.codec) + ",\"width\":" + to_string(result.width) +
                          ",\"height\":" + to_string(result.height) + "}", false);
                }
                return;
            }
            if (route == "/api/recordings/rename") {
                if (fields["content-type"] != "application/x-www-form-urlencoded") throw runtime_error("Rename requires form-urlencoded body");
                map<string, string> parameters;
                istringstream pairs(body); string pair;
                while (getline(pairs, pair, '&')) {
                    const size_t equal = pair.find('=');
                    if (equal == string::npos) throw runtime_error("Invalid rename parameters");
                    const string key = pair.substr(0, equal);
                    string value = pair.substr(equal + 1); replace(value.begin(), value.end(), '+', ' '); value = url_decode(value);
                    if ((key != "file" && key != "version" && key != "name") || !parameters.emplace(key, value).second)
                        throw runtime_error("Unknown or duplicate rename parameter");
                }
                if (parameters.size() != 3) throw runtime_error("Missing rename parameters");
                reply(client, 200, "OK", rename_recording(root, {parameters["file"], parameters["version"]}, parameters["name"]), false);
                return;
            }
            if (route == "/api/storage/policy") {
                if (fields["content-type"] != "application/x-www-form-urlencoded") throw runtime_error("Policy requires form-urlencoded body");
                map<string, string> parameters;
                istringstream pairs(body);
                string pair;
                while (getline(pairs, pair, '&')) {
                    const size_t equal = pair.find('=');
                    if (equal == string::npos) throw runtime_error("Invalid policy parameters");
                    const string key = pair.substr(0, equal), value = url_decode(pair.substr(equal + 1));
                    if ((key != "max_bytes" && key != "min_free_bytes" && key != "auto_delete" && key != "confirm_cleanup") ||
                        !parameters.emplace(key, value).second) throw runtime_error("Unknown or duplicate policy parameter");
                }
                if (!parameters.count("max_bytes") || !parameters.count("min_free_bytes") ||
                    !parameters.count("auto_delete") || (parameters["auto_delete"] != "0" && parameters["auto_delete"] != "1"))
                    throw runtime_error("Missing or invalid storage policy");
                guard.save({integer(parameters["max_bytes"]), integer(parameters["min_free_bytes"]), parameters["auto_delete"] == "1"},
                           parameters["confirm_cleanup"] == "1");
                reply(client, 200, "OK", guard.json(), false); return;
            }
            if (bulk) {
                if (fields["content-type"] != "application/x-www-form-urlencoded")
                    throw runtime_error("Batch request requires form-urlencoded body");
                const auto selected = parse_selection(body);
                if (route == "/api/recordings/delete-batch") {
                    reply(client, 200, "OK", delete_batch(root, selected), false);
                } else {
                    const auto ticket = downloads.prepare(selected, root);
                    reply(client, 200, "OK", "{\"url\":" + json_string(ticket.first) +
                          ",\"bytes\":" + to_string(ticket.second) + ",\"filename\":\"recordings.zip\"}", false);
                }
                return;
            }
            if (route == "/api/recordings/delete") {
                if (fields["content-type"] != "application/x-www-form-urlencoded")
                    throw runtime_error("Delete request requires form-urlencoded body");
                map<string, string> parameters;
                istringstream pairs(body);
                string pair;
                while (getline(pairs, pair, '&')) {
                    const size_t equal = pair.find('=');
                    if (equal == string::npos) throw runtime_error("Invalid delete parameters");
                    string key = pair.substr(0, equal), value = pair.substr(equal + 1);
                    replace(value.begin(), value.end(), '+', ' ');
                    value = url_decode(value);
                    if ((key != "file" && key != "version") || !parameters.emplace(key, value).second)
                        throw runtime_error("Unknown or duplicate delete parameter");
                }
                if (!parameters.count("file") || !parameters.count("version"))
                    throw runtime_error("Missing file or version");
                reply(client, 200, "OK", delete_recording(root, parameters["file"], parameters["version"]), false);
                return;
            }
            if (route == "/api/recorder/stop") {
                if (!body.empty()) throw runtime_error("Stop request must have an empty body");
                recorder.stop(); reply(client, 200, "OK", recorder_json(), false); return;
            }
            if (fields["content-type"] != "application/x-www-form-urlencoded")
                throw runtime_error("Start request requires form-urlencoded body");
            map<string, string> options;
            istringstream pairs(body);
            string pair;
            while (getline(pairs, pair, '&')) {
                const size_t equal = pair.find('=');
                if (equal == string::npos) throw runtime_error("Invalid start option");
                const string key = url_decode(pair.substr(0, equal)), value = url_decode(pair.substr(equal + 1));
                if ((key != "total_seconds" && key != "segment_seconds" && key != "retries") ||
                    !options.emplace(key, value).second) throw runtime_error("Unknown or duplicate start option");
            }
            const string total = options.count("total_seconds") ? options["total_seconds"] : "60";
            const string segment = options.count("segment_seconds") ? options["segment_seconds"] : "5";
            const string retries = options.count("retries") ? options["retries"] : "5";
            for (const string& text : {total, segment}) {
                size_t used;
                const double seconds = stod(text, &used);
                if (used != text.size() || !isfinite(seconds) || seconds < 1 || seconds > 86400)
                    throw runtime_error("Recording seconds must be in [1, 86400]");
            }
            if (integer(retries) > 100) throw runtime_error("Retries must be in [0, 100]");
            if (recorder.status().active) throw RecorderConflict("A recording is already active");
            guard.before_start();
            recorder.start(total, segment, retries);
            reply(client, 202, "Accepted", recorder_json(), false); return;
        }
        if (method == "POST") {
            reply(client, 405, "Method Not Allowed", "{}", false, "application/json", "Allow: GET, HEAD\r\n"); return;
        }
        if (route.rfind("/api/downloads/", 0) == 0) {
            const string token = route.substr(15);
            const auto archive = downloads.get(token, !head);
            if (!archive) { reply(client, 404, "Not Found", "{}", head); return; }
            const string etag = "\"" + token + "\"";
            uint64_t begin = 0, end = archive->size - 1;
            // HEAD只查询完整文件信息。If-Range不匹配则发送完整200，不拼接不同版本。
            const bool partial = !head && fields.count("range") &&
                (!fields.count("if-range") || fields["if-range"] == etag);
            if (partial) {
                try {
                    const string& range = fields.at("range");
                    if (range.rfind("bytes=", 0) != 0 || range.find(',') != string::npos)
                        throw runtime_error("Unsupported range");
                    const string bytes = range.substr(6);
                    const size_t dash = bytes.find('-');
                    if (dash == string::npos) throw runtime_error("Invalid range");
                    if (dash == 0) {
                        const uint64_t suffix = integer(bytes.substr(1));
                        if (!suffix) throw runtime_error("Invalid suffix");
                        begin = suffix >= archive->size ? 0 : archive->size - suffix;
                    } else {
                        begin = integer(bytes.substr(0, dash));
                        if (dash + 1 < bytes.size()) end = min(integer(bytes.substr(dash + 1)), end);
                        if (begin > end) throw runtime_error("Unsatisfiable range");
                    }
                } catch (const exception&) {
                    reply(client, 416, "Range Not Satisfiable", "{}", head, "application/json",
                          "Content-Range: bytes */" + to_string(archive->size) + "\r\n");
                    return;
                }
            }
            string extra = "Content-Disposition: attachment; filename=\"recordings.zip\"\r\nAccept-Ranges: bytes\r\nETag: " + etag + "\r\n";
            if (partial) extra += "Content-Range: bytes " + to_string(begin) + '-' + to_string(end) + '/' + to_string(archive->size) + "\r\n";
            if (!send_all(client, headers(partial ? 206 : 200, partial ? "Partial Content" : "OK", "application/zip",
                                          end - begin + 1, extra)) || head) return;
            array<char, 65536> data{};
            uint64_t offset = begin;
            while (offset <= end && !stop_requested) {
                const ssize_t count = pread(fileno(archive->file), data.data(),
                    min<uint64_t>(data.size(), end - offset + 1), static_cast<off_t>(offset));
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0 || !send_all(client, string(data.data(), static_cast<size_t>(count)))) return;
                offset += static_cast<uint64_t>(count);
            }
            return;
        }
        if (route == "/") {
            reply(client, 200, "OK", playback_page, head, "text/html; charset=utf-8");
            return;
        }
        if (route == "/api/storage") {
            const auto value = storage_stats(root);
            const string json = "{\"video_count\":" + to_string(value.video_count) +
                ",\"video_bytes\":" + to_string(value.video_bytes) +
                ",\"temporary_count\":" + to_string(value.temporary_count) +
                ",\"temporary_bytes\":" + to_string(value.temporary_bytes) +
                ",\"directory_bytes\":" + to_string(value.directory_bytes) +
                ",\"directory_allocated_bytes\":" + to_string(value.directory_allocated_bytes) +
                ",\"filesystem_available_bytes\":" + to_string(value.filesystem_available_bytes) +
                ",\"filesystem_capacity_bytes\":" + to_string(value.filesystem_capacity_bytes) +
                ",\"skipped_files\":" + to_string(value.skipped_files) + "}";
            reply(client, 200, "OK", json, head); return;
        }
        if (route == "/api/recordings") {
            map<string, string> filters;
            if (query != string::npos) {
                istringstream pairs(target.substr(query + 1));
                string pair;
                while (getline(pairs, pair, '&')) {
                    if (pair.empty()) continue;
                    const size_t equal = pair.find('=');
                    if (equal == string::npos) throw runtime_error("Invalid query option");
                    const string key = url_decode(pair.substr(0, equal));
                    const string value = url_decode(pair.substr(equal + 1));
                    if ((key != "from" && key != "to") || !filters.emplace(key, value).second)
                        throw runtime_error("Unknown or duplicate query option");
                    validate_utc(value);
                }
            }
            if (filters.count("from") && filters.count("to") && filters["from"] > filters["to"])
                throw runtime_error("from is after to");
            string json = "[";
            for (const auto& movie : catalog(root)) {
                const auto& row = movie.entry;
                if ((filters.count("from") && row.started_utc < filters["from"]) ||
                    (filters.count("to") && row.started_utc > filters["to"])) continue;
                if (json.size() > 1) json += ',';
                json += "{\"file\":" + json_string(row.file) + ",\"started_utc\":" + json_string(row.started_utc) +
                    ",\"duration_us\":" + to_string(row.duration_us) + ",\"bytes\":" + to_string(movie.bytes) +
                    ",\"available\":" + (movie.available ? "true" : "false") +
                    ",\"url\":" + json_string("/media/" + url_encode(movie.relative)) +
                    ",\"version\":" + json_string(movie.version) + ",\"deletable\":" +
                    (movie.deletable ? "true" : "false") + "}";
            }
            reply(client, 200, "OK", json + ']', head);
            return;
        }
        if (route.rfind("/media/", 0) != 0) { reply(client, 404, "Not Found", "{}", head); return; }
        const string relative = url_decode(route.substr(7));
        const auto movies = catalog(root);
        const auto found = find_if(movies.begin(), movies.end(), [&](const Movie& movie) {
            return movie.relative == relative && movie.available;
        });
        if (found == movies.end()) { reply(client, 404, "Not Found", "{}", head); return; }
        Descriptor file(open(found->path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        struct stat info{};
        if (file.value < 0 || fstat(file.value, &info) < 0 || !S_ISREG(info.st_mode) || info.st_size <= 0) {
            reply(client, 404, "Not Found", "{}", head); return;
        }
        const uint64_t size = static_cast<uint64_t>(info.st_size);
        uint64_t begin = 0, end = size - 1;
        const bool partial = !head && fields.count("range");
        if (partial) {
            try {
                const string& range = fields.at("range");
                if (range.rfind("bytes=", 0) != 0 || range.find(',') != string::npos) throw runtime_error("Unsupported range");
                const string bytes = range.substr(6);
                const size_t dash = bytes.find('-');
                if (dash == string::npos) throw runtime_error("Invalid range");
                if (dash == 0) {
                    const uint64_t suffix = integer(bytes.substr(1));
                    if (!suffix) throw runtime_error("Invalid suffix");
                    begin = suffix >= size ? 0 : size - suffix;
                } else {
                    begin = integer(bytes.substr(0, dash));
                    if (dash + 1 < bytes.size()) end = min(integer(bytes.substr(dash + 1)), size - 1);
                    if (begin >= size || begin > end) throw runtime_error("Unsatisfiable range");
                }
            } catch (const exception&) {
                reply(client, 416, "Range Not Satisfiable", "{}", head, "application/json",
                      "Content-Range: bytes */" + to_string(size) + "\r\n");
                return;
            }
        }
        string extra = "Accept-Ranges: bytes\r\n";
        if (partial) extra += "Content-Range: bytes " + to_string(begin) + '-' + to_string(end) + '/' + to_string(size) + "\r\n";
        if (!send_all(client, headers(partial ? 206 : 200, partial ? "Partial Content" : "OK",
                                     "video/mp4", end - begin + 1, extra)) || head) return;
        // 小块pread，不把整段视频读入内存。Range让播放器能先取文件尾索引，再拖动播放。
        uint64_t offset = begin;
        while (offset <= end && !stop_requested) {
            const size_t wanted = static_cast<size_t>(min<uint64_t>(buffer.size(), end - offset + 1));
            const ssize_t count = pread(file.value, buffer.data(), wanted, static_cast<off_t>(offset));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0 || !send_all(client, string(buffer.data(), static_cast<size_t>(count)))) return;
            offset += static_cast<uint64_t>(count);
        }
    } catch (const RecorderConflict& error) {
        reply(client, 409, "Conflict", "{\"error\":" + json_string(error.what()) + "}", head);
    } catch (const exception& error) {
        reply(client, 400, "Bad Request", "{\"error\":" + json_string(error.what()) + "}", head);
    }
}

// 固定4个工作线程，避免每个连接无限创建线程；排队连接最多32个。
class Workers {
    mutex mutex_;
    condition_variable ready_;
    deque<int> queue_;
    bool stopping_ = false;
    vector<thread> threads_;
public:
    Workers(const fs::path& root, RecorderController& recorder, StorageGuard& guard)
    {
        for (int i = 0; i < 4; ++i) threads_.emplace_back([this, root, &recorder, &guard] {
            while (true) {
                int fd;
                {
                    unique_lock<mutex> lock(mutex_);
                    ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                    if (stopping_) return;
                    fd = queue_.front(); queue_.pop_front();
                }
                Descriptor client(fd);
                serve(client.value, root, recorder, guard);
            }
        });
    }
    bool add(int fd)
    {
        lock_guard<mutex> lock(mutex_);
        if (queue_.size() >= 32) return false;
        queue_.push_back(fd); ready_.notify_one(); return true;
    }
    ~Workers()
    {
        {
            lock_guard<mutex> lock(mutex_);
            stopping_ = true;
            for (int fd : queue_) close(fd);
            queue_.clear();
        }
        ready_.notify_all();
        for (auto& worker : threads_) worker.join();
    }
};

int main(int argc, char* argv[])
{
    if (argc < 2) {
        cerr << "Usage: video_serve <recording_root> [port=8080] [bind=127.0.0.1] [--source URL]\n";
        return 1;
    }
    try {
        const fs::path root = fs::canonical(argv[1]);
        if (!fs::is_directory(root)) throw runtime_error("Recording root must be a directory");
        vector<string> positional;
        string source;
        for (int i = 2; i < argc; ++i) {
            if (string(argv[i]) == "--source") {
                if (++i >= argc || !source.empty()) throw runtime_error("Missing or duplicate source URL");
                source = argv[i];
                if (source.empty()) throw runtime_error("Empty source URL");
            } else positional.push_back(argv[i]);
        }
        if (positional.size() > 2) throw runtime_error("Too many server arguments");
        const uint64_t port = positional.empty() ? 8080 : integer(positional[0]);
        if (port > 65535) throw runtime_error("Invalid port");
        const string bind_address = positional.size() >= 2 ? positional[1] : "127.0.0.1";
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port));
        if (inet_pton(AF_INET, bind_address.c_str(), &address.sin_addr) != 1) throw runtime_error("Invalid IPv4 bind address");
        Descriptor listener(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (listener.value < 0) throw runtime_error("Cannot create socket");
        const int enabled = 1;
        setsockopt(listener.value, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
        if (bind(listener.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0 || listen(listener.value, 32) < 0)
            throw runtime_error(string("Cannot listen: ") + strerror(errno));
        socklen_t length = sizeof(address);
        if (getsockname(listener.value, reinterpret_cast<sockaddr*>(&address), &length) < 0) throw runtime_error("Cannot inspect listener");
        signal(SIGINT, request_stop);
        signal(SIGTERM, request_stop);
        const fs::path binary = fs::canonical("/proc/self/exe").parent_path() / "video_segment";
        RecorderController recorder(root, binary, source);
        StorageGuard guard(root, recorder);
        Workers workers(root, recorder, guard);
        cout << "Playback server: http://" << bind_address << ':' << ntohs(address.sin_port) << "/\n" << flush;
        while (!stop_requested) {
            pollfd event{listener.value, POLLIN, 0};
            const int result = poll(&event, 1, 200);
            if (result < 0 && errno == EINTR) continue;
            if (result < 0) throw runtime_error("Listener poll failed");
            if (!(event.revents & POLLIN)) continue;
            const int client = accept4(listener.value, nullptr, nullptr, SOCK_CLOEXEC);
            if (client < 0) continue;
            if (!workers.add(client)) close(client);
        }
        return 0;
    } catch (const exception& error) {
        cerr << "Playback server failed: " << error.what() << '\n';
        return 1;
    }
}
