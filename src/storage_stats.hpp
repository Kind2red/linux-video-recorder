#pragma once
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <filesystem>
#include <map>
#include <string>
#include <sys/stat.h>

struct StorageStats {
    uintmax_t video_count = 0;
    uintmax_t video_bytes = 0;
    uintmax_t temporary_count = 0;
    uintmax_t temporary_bytes = 0;
    uintmax_t directory_bytes = 0;
    uintmax_t directory_allocated_bytes = 0;
    uintmax_t filesystem_available_bytes = 0;
    uintmax_t filesystem_capacity_bytes = 0;
    uintmax_t skipped_files = 0;
};

inline bool video_name(std::string name)
{
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::tolower(ch); });
    const std::string extension = std::filesystem::path(name).extension().string();
    return extension == ".mp4" || extension == ".mkv" || extension == ".mov" || extension == ".ts";
}

inline StorageStats storage_stats(const std::filesystem::path& root)
{
    namespace fs = std::filesystem;
    StorageStats result;
    const auto space = fs::space(root);
    result.filesystem_available_bytes = space.available;
    result.filesystem_capacity_bytes = space.capacity;
    struct File { uintmax_t size, allocated; bool video, temporary; };
    // 临时文件发布时可能与最终名字短暂共用inode；硬链接按同一文件统计，避免双计。
    std::map<std::pair<uintmax_t, uintmax_t>, File> files;
    std::error_code error;
    fs::recursive_directory_iterator item(root, error), end;
    if (error) { ++result.skipped_files; return result; }
    while (item != end) {
        const auto path = item->path();
        struct stat info{};
        // lstat不跟随符号链接；录像目录外的文件不计入。
        if (lstat(path.c_str(), &info) < 0) {
            // 正常发布/清理期间消失的文件不是权限或扫描故障。
            if (errno != ENOENT && errno != ENOTDIR) ++result.skipped_files;
        }
        else if (S_ISREG(info.st_mode) && info.st_size >= 0 && info.st_blocks >= 0) {
            const std::string name = path.filename().string();
            const size_t part = name.rfind(".part-");
            const bool metadata = path.parent_path().filename() == ".recording-deletions";
            const bool video = !metadata && video_name(name);
            const bool temporary = !metadata && part != std::string::npos && video_name(name.substr(0, part));
            auto entry = files.emplace(std::make_pair(static_cast<uintmax_t>(info.st_dev), static_cast<uintmax_t>(info.st_ino)),
                                      File{static_cast<uintmax_t>(info.st_size), static_cast<uintmax_t>(info.st_blocks) * 512,
                                           video, temporary});
            if (!entry.second) {
                entry.first->second.video |= video;
                entry.first->second.temporary |= temporary;
            }
        }
        item.increment(error);
        if (error) { ++result.skipped_files; error.clear(); }
    }
    for (const auto& entry : files) {
        const auto& file = entry.second;
        result.directory_bytes += file.size;
        result.directory_allocated_bytes += file.allocated;
        if (file.video) { ++result.video_count; result.video_bytes += file.size; }
        else if (file.temporary) { ++result.temporary_count; result.temporary_bytes += file.size; }
    }
    return result;
}
