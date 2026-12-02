// 使用服务同一翻译单元内的缓存类型，替换时钟测试过期，无需等待15分钟。
#define main video_server_main_for_cache_test
#include "../src/video_serve.cpp"
#undef main
#include <cassert>

int main(int argc, char** argv)
{
    assert(argc == 2);
    const fs::path root(argv[1]);
    vector<BulkSelection> selected;
    for (const auto& movie : catalog(root))
        if (movie.available && movie.deletable) selected.push_back({movie.relative, movie.version});
    assert(!selected.empty());
    auto now = chrono::steady_clock::now();
    DownloadStore store(chrono::seconds(2), [&] { return now; });
    const auto first = store.prepare(selected, root);
    auto held = store.get(first.first.substr(15));
    weak_ptr<ZipArchive> first_lifetime = held;
    const auto second = store.prepare(selected, root);
    weak_ptr<ZipArchive> second_lifetime = store.get(second.first.substr(15), false);
    bool blocked = false;
    try { store.prepare(selected, root); } catch (const RecorderConflict&) { blocked = true; }
    assert(blocked);
    now += chrono::seconds(3);
    store.prune();
    assert(!store.get(first.first.substr(15)) && !store.get(second.first.substr(15)));
    assert(second_lifetime.expired());
    // 已经开始的连接可继续读过期ZIP，但仍占用一个缓存名额。
    assert(!first_lifetime.expired() && held->size > 0);
    const auto third = store.prepare(selected, root);
    auto third_held = store.get(third.first.substr(15));
    blocked = false;
    try { store.prepare(selected, root); } catch (const RecorderConflict&) { blocked = true; }
    assert(blocked);
    held.reset();
    assert(first_lifetime.expired());
    store.prepare(selected, root); // 过期连接释放后才腾出名额。
    weak_ptr<ZipArchive> third_lifetime = third_held;
    third_held.reset();
    now += chrono::seconds(3);
    store.prune();
    assert(third_lifetime.expired());
    cout << "PASS expiry removes tickets, releases idle archives, retains active readers and enforces live archive limit\n";
}
