"""统计真实目录，覆盖旧视频、未索引文件、临时视频、硬链接和删除更新。"""
import http.client
import json
import os
from pathlib import Path
import select
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temp:
        root = Path(temp)
        older = root / "older"; older.mkdir()
        (root / "old.mp4").write_bytes(b"123")
        (older / "other.MOV").write_bytes(b"12345")
        pending = root / "new.mp4.part-ABCDEF"
        pending.write_bytes(b"1234567")
        (root / "index.tsv").write_bytes(b"bad index")
        (root / "audio.wav").write_bytes(b"audio")
        sparse = root / "sparse.ts"
        with sparse.open("wb") as file: file.truncate(1024 * 1024)
        os.link(root / "old.mp4", root / "same.mp4")
        (root / "outside.mp4").symlink_to("/etc/hosts")
        proc = subprocess.Popen([str(ROOT / "build/video_serve"), str(root), "0"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert select.select([proc.stdout], [], [], 5)[0]
            port = int(proc.stdout.readline().split(":")[-1].split("/")[0])
            def request(path="/api/storage", method="GET"):
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                try:
                    connection.request(method, path)
                    response = connection.getresponse()
                    data = response.read()
                    assert response.status == 200, data
                    return data
                finally: connection.close()
            value = json.loads(request())
            assert value["video_count"] == 3
            assert value["video_bytes"] == 3 + 5 + 1024 * 1024
            assert value["temporary_count"] == 1 and value["temporary_bytes"] == 7
            unique = {}
            for path in root.rglob("*"):
                if path.is_file() and not path.is_symlink():
                    stat = path.stat(); unique[(stat.st_dev, stat.st_ino)] = stat
            assert value["directory_bytes"] == sum(s.st_size for s in unique.values())
            assert value["directory_allocated_bytes"] == sum(s.st_blocks * 512 for s in unique.values())
            assert 0 < value["filesystem_available_bytes"] <= value["filesystem_capacity_bytes"]
            assert not value["skipped_files"]
            assert request(method="HEAD") == b""
            assert b'id="video-bytes"' in request("/")
            pending.write_bytes(b"X" * 100)
            assert json.loads(request())["temporary_bytes"] == 100
            # 模拟发布中的两个硬链接名字，不把相同内容算两次。
            os.link(pending, root / "new.mp4")
            value = json.loads(request())
            assert value["video_count"] == 4 and value["temporary_count"] == 0
            assert value["video_bytes"] == 3 + 5 + 1024 * 1024 + 100
            pending.unlink()
            (older / "other.MOV").unlink()
            value = json.loads(request())
            assert value["video_count"] == 3 and value["video_bytes"] == 3 + 1024 * 1024 + 100
            print("PASS unindexed/old videos, uppercase extensions, temporary growth, hardlink deduplication, symlink exclusion and deletion")
            print("PASS logical size, actual allocated blocks, filesystem space, HEAD and page fields")
        finally:
            proc.terminate(); proc.communicate(timeout=7)
            assert proc.returncode == 0
    print("All storage checks passed.")


if __name__ == "__main__": main()
