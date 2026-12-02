#pragma once
#include <sys/syscall.h>
#include <linux/fs.h>

// 与删除共用根目录锁；目录描述符限制访问范围，renameat2拒绝覆盖目标。
inline string rename_recording(const fs::path& root, const BulkSelection& selected, const string& name)
{
    if (name.empty() || name.size() > 200 || name.front() == '.' || name.front() == ' ' ||
        name.back() == ' ' || name.back() == '.' || fs::path(name).extension() != ".mp4" ||
        name.find_first_of("/\\:*?\"<>|") != string::npos)
        throw runtime_error("新名称须为不超过200字节的MP4文件名，不能包含路径或特殊符号");
    for (unsigned char ch : name)
        if (ch < 32 || ch == 127) throw runtime_error("文件名不能包含控制字符");
    Descriptor lock(open((root / ".recording-delete.lock").c_str(), O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (lock.value < 0 || flock(lock.value, LOCK_EX) < 0) throw runtime_error("Cannot lock recording rename");
    // 先复用批量下载的路径、索引归属和版本检查；缺失/已删/临时文件均不能改名。
    auto source = open_selection(root, selected, false);
    const fs::path relative(selected.file);
    Descriptor directory(open(root.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.value < 0) throw runtime_error("Cannot open recording root");
    for (const auto& part : relative.parent_path()) {
        const int next = openat(directory.value, part.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) throw runtime_error("Unsafe recording directory");
        close(directory.value); directory.value = next;
    }
    Descriptor session(openat(directory.value, ".recording-session.lock", O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
    struct stat info{};
    if (session.value < 0 || fstat(session.value, &info) < 0 || !S_ISREG(info.st_mode))
        throw runtime_error("Unsafe recording session lock");
    if (flock(session.value, LOCK_EX | LOCK_NB) < 0)
        throw RecorderConflict("这批录像仍在写入，请停止该次录像后再重命名");
    const string old = relative.filename().string();
    if (old == name) return "{\"renamed\":false}";
    Descriptor index(openat(directory.value, "index.tsv", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (index.value < 0 || fstat(index.value, &info) < 0 || !S_ISREG(info.st_mode))
        throw runtime_error("Unsafe recording index");
    auto rows = read_index(fs::path("/proc/self/fd") / to_string(index.value));
    auto found = rows.end();
    for (auto item = rows.begin(); item != rows.end(); ++item) {
        if (item->file == name) throw RecorderConflict("新名称已存在于索引中，请换一个名称");
        if (item->file == old) found = item;
    }
    if (found == rows.end()) throw RecorderConflict("录像记录已变化，请刷新列表");
    const fs::path anchored = fs::path("/proc/self/fd") / to_string(directory.value);
    struct stat marker{};
    const auto marker_path = anchored / deletion_directory / name;
    if (lstat(marker_path.c_str(), &marker) == 0 || errno != ENOENT)
        throw RecorderConflict("新名称与删除记录冲突，请换一个名称");
    found->file = name;
    PendingFile pending(anchored / "index.tsv");
    ofstream output(pending.path(), ios::binary | ios::trunc);
    output.exceptions(ios::badbit | ios::failbit);
    output << index_header << '\n';
    for (const auto& row : rows)
        output << row.file << '\t' << row.started_utc << '\t' << row.duration_us << '\t'
               << row.bytes << '\t' << row.packets << '\n';
    output.close();
    if (fstatat(directory.value, old.c_str(), &info, AT_SYMLINK_NOFOLLOW) < 0 || file_version(info) != selected.version)
        throw RecorderConflict("录像文件已变化，请刷新列表");
    if (syscall(SYS_renameat2, directory.value, old.c_str(), directory.value, name.c_str(), RENAME_NOREPLACE) < 0) {
        if (errno == EEXIST) throw RecorderConflict("同名文件已存在，不会覆盖，请换一个名称");
        throw runtime_error("Cannot rename recording file");
    }
    try {
        fs::rename(pending.path(), anchored / "index.tsv");
    } catch (...) {
        // 普通索引提交失败时回滚文件名；两个文件不是掉电原子事务。
        if (syscall(SYS_renameat2, directory.value, name.c_str(), directory.value, old.c_str(), RENAME_NOREPLACE) < 0)
            throw runtime_error("Index update failed and rename rollback failed; inspect recording directory");
        throw;
    }
    return "{\"renamed\":true,\"file\":" + json_string(name) + ",\"url\":" +
        json_string("/media/" + url_encode((relative.parent_path() / name).generic_string())) + "}";
}
