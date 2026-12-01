"""容量保护与循环清理：仅使用临时生成文件，不填满磁盘、不使用用户samples。"""
import http.client
import http.server
import json
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path
from test_segments import validate

ROOT = Path(__file__).resolve().parents[1]
HEADER = "file\tstarted_utc\tduration_us\tbytes\tpackets\n"
sys.path.insert(0, str(ROOT / "tools"))
from serve_test_stream import LiveHandler


def main():
    available = threading.Event()
    class Source(LiveHandler):
        def log_message(self, *args): pass
        def do_GET(self):
            if not available.is_set(): self.send_error(503); return
            self.path = "/live.ts"; super().do_GET()
    source = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Source)
    threading.Thread(target=source.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{source.server_port}/live.ts"
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
        root = Path(temporary)
        proc = None
        def launch(directory):
            child = subprocess.Popen([str(ROOT / "build/video_serve"), str(directory), "0", "--source", url],
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            assert select.select([child.stdout], [], [], 5)[0]
            return child, int(child.stdout.readline().split(":")[-1].split("/")[0])
        def request(path, method="GET", values=None, protected=True):
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            headers = {"Content-Type": "application/x-www-form-urlencoded"}
            if protected: headers["X-Recorder-Control"] = "1"
            try:
                connection.request(method, path, urllib.parse.urlencode(values) if values is not None else None, headers)
                response = connection.getresponse()
                return response.status, json.loads(response.read())
            finally: connection.close()
        def policy(): return request("/api/storage/policy")[1]
        def save(maximum=0, minimum=0, auto=False, confirm=False):
            return request("/api/storage/policy", "POST", {"max_bytes": maximum, "min_free_bytes": minimum,
                           "auto_delete": int(auto), "confirm_cleanup": int(confirm)})
        def state(): return request("/api/recorder/status")[1]
        def wait(expected, seconds=10):
            deadline = time.monotonic() + seconds
            while time.monotonic() < deadline:
                current = state()
                if current["state"] == expected: return current
                time.sleep(0.05)
            raise AssertionError((expected, state(), policy()))
        def start():
            return request("/api/recorder/start", "POST", {"total_seconds": 30, "segment_seconds": 1, "retries": 0})
        def fixture(folder, name, size, when):
            folder.mkdir(exist_ok=True)
            file = folder / name; file.write_bytes(b"x" * size)
            with (folder / "index.tsv").open("a") as index:
                if index.tell() == 0: index.write(HEADER)
                index.write(f"{name}\t{when}\t1000000\t{size}\t25\n")
            return file
        try:
            old_a = fixture(root / "history", "a.mp4", 60000, "2023-01-01T00:00:00Z")
            old_b = fixture(root / "history", "b.mp4", 60000, "2024-01-01T00:00:00Z")
            newest = fixture(root / "history", "c.mp4", 60000, "2025-01-01T00:00:00Z")
            unindexed = root / "unindexed.mp4"; unindexed.write_bytes(b"u" * 25000)
            pending = root / "pending.mp4.part-ABCDEF"; pending.write_bytes(b"p" * 10000)
            proc, port = launch(root)
            assert policy()["max_bytes"] == 10 * 1024**3 and policy()["min_free_bytes"] == 1024**3
            assert not policy()["auto_delete"]
            assert save(150000, auto=True)[0] == 400
            assert save(-1)[0] == 400
            assert request("/api/storage/policy", "POST", {"max_bytes": 1, "min_free_bytes": 0, "auto_delete": 0}, protected=False)[0] == 403
            capacity = request("/api/storage")[1]["filesystem_capacity_bytes"]
            assert save(minimum=capacity)[0] == 400
            assert save(150000)[0] == 200 and start()[0] == 409
            assert all(file.exists() for file in (old_a, old_b, newest, unindexed, pending))
            assert not state()["active"]
            print("PASS defaults do not delete; over-quota start blocked; confirmation and policy validation")

            assert save(150000, auto=True, confirm=True)[0] == 200
            time.sleep(1.1)
            assert old_a.exists() and old_b.exists(), "Idle server must not clean"
            assert start()[0] == 202
            wait("error")  # 输入503，但启动前的清理应已完成。
            assert not old_a.exists() and not old_b.exists() and newest.exists()
            assert unindexed.exists() and pending.exists() and policy()["deleted_count"] == 2
            proc.terminate(); proc.communicate(timeout=8)
            proc, port = launch(root)
            assert policy()["auto_delete"] and policy()["max_bytes"] == 150000
            assert newest.exists()
            print("PASS oldest-first cleanup, temp/unindexed protection and persisted opt-in policy")

            available.set(); assert save()[0] == 200 and start()[0] == 202
            active = wait("recording")
            assert save(1)[0] == 200
            stopped = wait("storage_stopped")
            assert "录像总容量" in stopped["stop_reason"] and not stopped["active"]
            validate(Path(active["directory"]))
            assert newest.exists() and unindexed.exists() and pending.exists()
            print("PASS active recording stops on quota, saves current segment, default leaves old files intact")

            assert save(minimum=capacity - 1)[0] == 200
            assert start()[0] == 409 and newest.exists()
            assert save()[0] == 200 and start()[0] == 202
            low = wait("recording")
            assert save(minimum=capacity - 1)[0] == 200
            assert "可用空间" in wait("storage_stopped")["stop_reason"]
            validate(Path(low["directory"]))
            print("PASS low-free threshold blocks start and stops active recording without filling disk")

            assert save()[0] == 200 and start()[0] == 202
            loop = wait("recording")
            oldest = fixture(root / "loop", "oldest.mp4", 2 * 1024**2, "2020-01-01T00:00:00Z")
            newer = fixture(root / "loop", "newer.mp4", 2 * 1024**2, "2021-01-01T00:00:00Z")
            usage = request("/api/storage")[1]
            assert save(usage["video_bytes"] + usage["temporary_bytes"] - 1024**2, auto=True, confirm=True)[0] == 200
            deadline = time.monotonic() + 5
            while oldest.exists():
                assert time.monotonic() < deadline, policy()
                time.sleep(0.05)
            assert newer.exists() and pending.exists() and state()["active"]
            request("/api/recorder/stop", "POST", {})
            wait("stopped"); validate(Path(loop["directory"]))
            print("PASS active loop cleanup removes oldest completed segment and recording continues")

            proc.terminate(); proc.communicate(timeout=8)
            isolated = root / "no-eligible"; isolated.mkdir()
            only = isolated / "keep.mp4"; only.write_bytes(b"keep")
            temp = isolated / "keep.mp4.part-X"; temp.write_bytes(b"temp")
            proc, port = launch(isolated)
            assert save(1, auto=True, confirm=True)[0] == 200
            assert start()[0] == 409 and only.exists() and temp.exists()
            print("PASS no eligible indexed recordings: stop instead of deleting unindexed or temporary files")
        finally:
            if proc and proc.poll() is None:
                proc.terminate(); proc.communicate(timeout=8)
            source.shutdown(); source.server_close()
    print("All storage guard checks passed.")


if __name__ == "__main__": main()
