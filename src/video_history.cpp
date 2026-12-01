#include "recording_deletions.hpp"
#include <algorithm>

int main(int argc, char* argv[])
{
    if (argc < 2) {
        cerr << "Usage: video_history <recording_directory_or_root> [--from UTC] [--to UTC]\n"
             << "UTC example: 2026-11-30T10:00:00Z (filters segment start time, inclusive)\n";
        return 1;
    }
    try {
        string from, to;
        for (int i = 2; i < argc; i += 2) {
            if (i + 1 >= argc) throw runtime_error("Missing option value");
            const string option(argv[i]);
            string* target = option == "--from" ? &from : option == "--to" ? &to : nullptr;
            if (!target || !target->empty()) throw runtime_error("Unknown or duplicate option: " + option);
            *target = argv[i + 1];
            validate_utc(*target);
        }
        if (!from.empty() && !to.empty() && from > to) throw runtime_error("--from is after --to");
        const fs::path root = fs::absolute(argv[1]);
        if (!fs::is_directory(root)) throw runtime_error("History root must be an existing directory");
        struct Result { RecordingEntry entry; fs::path path; };
        vector<Result> matches;
        size_t indexes = 0;
        // 可查询一次录像目录，也可查询samples下多个录像目录；不跟随目录符号链接。
        for (const auto& file : fs::recursive_directory_iterator(root)) {
            if (file.path().filename() != "index.tsv" || !file.is_regular_file()) continue;
            ++indexes;
            for (const auto& row : visible_recordings(file.path())) {
                if ((!from.empty() && row.started_utc < from) || (!to.empty() && row.started_utc > to)) continue;
                matches.push_back({row, file.path().parent_path() / row.file});
            }
        }
        if (!indexes) throw runtime_error("No index.tsv found; older recordings are not indexed automatically");
        sort(matches.begin(), matches.end(), [](const Result& a, const Result& b) {
            if (a.entry.started_utc != b.entry.started_utc) return a.entry.started_utc < b.entry.started_utc;
            return a.path.string() < b.path.string();
        });
        cout << "started_utc\tduration_seconds\tbytes\tstatus\tpath\n";
        for (const auto& match : matches) {
            const auto& row = match.entry;
            cout << row.started_utc << '\t' << fixed << setprecision(3)
                 << row.duration_us / 1000000.0 << '\t' << row.bytes << '\t'
                 << (fs::is_regular_file(match.path) ? "available" : "missing") << '\t'
                 << match.path.string() << '\n';
        }
        return 0;
    } catch (const exception& error) {
        cerr << "History query failed: " << error.what() << '\n';
        return 1;
    }
}
