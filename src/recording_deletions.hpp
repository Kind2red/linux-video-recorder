#pragma once
#include "recording_index.hpp"

inline constexpr const char* deletion_directory = ".recording-deletions";

inline bool recording_deleted(const fs::path& index, const string& filename)
{
    const fs::path folder = index.parent_path() / deletion_directory;
    // 标记仅在真实目录/普通文件中有效，不跟随指向其他目录的符号链接。
    if (!fs::is_directory(fs::symlink_status(folder))) return false;
    const fs::path marker = folder / filename;
    if (!fs::is_regular_file(fs::symlink_status(marker))) return false;
    ifstream input(marker, ios::binary);
    return input.get() == 'D'; // 空标记是尚未提交的删除，不隐藏仍存在的视频。

}

inline vector<RecordingEntry> visible_recordings(const fs::path& index)
{
    auto rows = read_index(index);
    vector<RecordingEntry> visible;
    for (auto& row : rows)
        if (!recording_deleted(index, row.file)) visible.push_back(move(row));
    return visible;
}
