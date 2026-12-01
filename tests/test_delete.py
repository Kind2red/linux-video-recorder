"""仅删除TemporaryDirectory内测试文件，绝不使用用户samples目录。"""
import concurrent.futures
import csv
import http.client
import http.server
import json
import os
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path
from test_remux import run

ROOT = Path(__file__).resolve().parents[1]
HEADER = "file\tstarted_utc\tduration_us\tbytes\tpackets\n"


def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temp:
        root = Path(temp)
        folder = root / "old 录像"; folder.mkdir()
        alpha = folder / "alpha.mp4"; alpha.write_bytes(b"A" * 8192)
        beta = folder / "中文 video.mp4"; beta.write_bytes(b"B" * 4096)
        index = folder / "index.tsv"
        index.write_text(HEADER + "alpha.mp4\t2026-12-01T10:00:00Z\t1000000\t8192\t25\n"
                         + "中文 video.mp4\t2026-12-01T10:00:01Z\t1000000\t4096\t25\n"
                         + "missing.mp4\t2026-12-01T10:00:02Z\t1000000\t10\t25\n", encoding="utf-8")
        pending = folder / "pending.mp4.part-ABCDEF"; pending.write_bytes(b"P" * 100)
        other = folder / "not-indexed.mp4"; other.write_bytes(b"KEEP")
        proc = subprocess.Popen([str(ROOT / "build/video_serve"), str(root), "0"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert select.select([proc.stdout], [], [], 5)[0]
            port = int(proc.stdout.readline().split(":")[-1].split("/")[0])
            def request(path, method="GET", body=None, protected=True, origin=None):
                headers = {"Content-Type": "application/x-www-form-urlencoded"}
                if protected: headers["X-Recorder-Control"] = "1"
                if origin: headers["Origin"] = origin
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                try:
                    connection.request(method, path, body=body, headers=headers)
                    response = connection.getresponse()
                    return response.status, response.read()
                finally: connection.close()
            def rows(): return json.loads(request("/api/recordings")[1])
            def storage(): return json.loads(request("/api/storage")[1])
            def delete(relative, version, **kwargs):
                return request("/api/recordings/delete", "POST",
                               urllib.parse.urlencode({"file": relative, "version": version}), **kwargs)
            original = next(row for row in rows() if row["file"] == "alpha.mp4")
            relative = urllib.parse.unquote(original["url"][7:])
            assert original["deletable"]
            assert request("/api/recordings/delete")[0] == 405
            assert delete(relative, original["version"], protected=False)[0] == 403
            assert delete(relative, original["version"], origin="http://other.invalid")[0] == 403
            assert alpha.exists()
            assert delete(relative, "stale-version")[0] == 409 and alpha.exists()
            before = storage()
            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                outcomes = list(pool.map(lambda _: delete(relative, original["version"]), range(2)))
            assert all(code == 200 for code, _ in outcomes), outcomes
            assert not alpha.exists()
            assert not any(row["file"] == "alpha.mp4" for row in rows())
            assert "alpha.mp4" not in run(ROOT / "build/video_history", folder).stdout
            assert request(original["url"])[0] == 404
            after = storage()
            assert after["video_count"] == before["video_count"] - 1
            assert after["video_bytes"] == before["video_bytes"] - 8192
            assert "alpha.mp4" in index.read_text()  # 不重写正在使用的原始索引。
            print("PASS confirmed indexed deletion, concurrent repeats, history/media removal and space refresh")

            missing = next(row for row in rows() if row["file"] == "missing.mp4")
            assert delete(urllib.parse.unquote(missing["url"][7:]), "missing")[0] == 200
            assert not any(row["file"] == "missing.mp4" for row in rows())
            beta_row = next(row for row in rows() if row["file"] == beta.name)
            # 先有空删除标记的中断状态不隐藏文件，重试可完成。
            (folder / ".recording-deletions" / beta.name).touch()
            assert any(row["file"] == beta.name for row in rows())
            assert delete(urllib.parse.unquote(beta_row["url"][7:]), beta_row["version"])[0] == 200
            assert not beta.exists()
            for path in ("../outside.mp4", "/etc/hosts", "old 录像/not-indexed.mp4", "old 录像/pending.mp4.part-ABCDEF", "old 录像/index.tsv"):
                assert delete(path, "missing")[0] == 400, path
            assert pending.read_bytes() == b"P" * 100 and other.read_bytes() == b"KEEP"

            unsafe = root / "unsafe"; unsafe.mkdir()
            victim = unsafe / "keep.mp4"; victim.write_bytes(b"keep")
            (unsafe / "index.tsv").write_text(HEADER + "keep.mp4\t2026-12-01T10:00:00Z\t1\t4\t1\n")
            current = next(row for row in rows() if row["file"] == "keep.mp4")
            (unsafe / ".recording-deletions").symlink_to(folder, target_is_directory=True)
            assert delete("unsafe/keep.mp4", current["version"])[0] == 400
            assert victim.read_bytes() == b"keep"
            print("PASS missing-record removal, incomplete-marker recovery, Unicode, temp/unindexed/path/symlink protection")

            # 真实录像子进程继续更新同一index.tsv时，已删除段不能重新出现。
            sys.path.insert(0, str(ROOT / "tools"))
            from serve_test_stream import LiveHandler
            live = http.server.ThreadingHTTPServer(("127.0.0.1", 0), LiveHandler)
            threading.Thread(target=live.serve_forever, daemon=True).start()
            recorder = subprocess.Popen([str(ROOT / "build/video_segment"), f"http://127.0.0.1:{live.server_port}/live.ts",
                                         str(root / "active"), "15", "1"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                deadline = time.monotonic() + 10
                selected = None
                while not selected:
                    selected = next((row for row in rows() if row["url"].startswith("/media/active%2F")), None)
                    assert time.monotonic() < deadline
                    time.sleep(0.05)
                assert delete(urllib.parse.unquote(selected["url"][7:]), selected["version"])[0] == 200
                while True:
                    with (root / "active/index.tsv").open() as file:
                        recorded = list(csv.DictReader(file, delimiter="\t"))
                    if len(recorded) >= 3: break
                    assert time.monotonic() < deadline
                    time.sleep(0.05)
                recorder.send_signal(signal.SIGINT)
                stdout, stderr = recorder.communicate(timeout=7)
                assert recorder.returncode == 0, stderr
                assert all(row["url"] != selected["url"] for row in rows())
                assert selected["file"] not in run(ROOT / "build/video_history", root / "active").stdout
                assert not list((root / "active").glob("*.part-*"))
                print("PASS deletion during active recording remains deleted after subsequent index updates")
            finally:
                if recorder.poll() is None: recorder.kill(); recorder.communicate()
                live.shutdown(); live.server_close()
        finally:
            proc.terminate(); proc.communicate(timeout=7)
            assert proc.returncode == 0
    print("All deletion checks passed.")


if __name__ == "__main__": main()
