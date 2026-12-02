"""录像重命名：仅使用隔离生成视频，验证实际文件/索引和后续操作。"""
import concurrent.futures
import fcntl
import http.client
import io
import json
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import zipfile
from argparse import Namespace
from pathlib import Path
from test_remux import ffmpeg

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from serve_windows_camera import CameraServer


def main():
    source = CameraServer(("127.0.0.1", 0), Namespace(ffmpeg="/usr/bin/ffmpeg", test_source=True, device=None, size=None, fps=None))
    threading.Thread(target=source.serve_forever, daemon=True).start()
    proc = None
    try:
        with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
            root = Path(temporary)
            session = root / "fixture"; session.mkdir()
            clip = session / "old.mp4"
            ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25", "-t", "2",
                   "-c:v", "libx264", "-pix_fmt", "yuv420p", "-movflags", "+faststart", clip)
            original = clip.read_bytes()
            index = session / "index.tsv"
            index.write_text(f"file\tstarted_utc\tduration_us\tbytes\tpackets\nold.mp4\t2026-12-02T00:00:00Z\t2000000\t{len(original)}\t50\n")
            proc = subprocess.Popen([str(ROOT / "build/video_serve"), str(root), "0", "--source",
                f"http://127.0.0.1:{source.server_port}/camera.ts"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            assert select.select([proc.stdout], [], [], 5)[0]
            port = int(proc.stdout.readline().split(":")[-1].split("/")[0])
            def request(path, method="GET", data=None, custom=True):
                headers = {"Content-Type": "application/x-www-form-urlencoded"}
                if custom: headers["X-Recorder-Control"] = "1"
                c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
                try:
                    c.request(method, path, urllib.parse.urlencode(data) if data is not None else None, headers)
                    r = c.getresponse(); return r.status, r.read()
                finally: c.close()
            def rows(): return json.loads(request("/api/recordings")[1])
            def rename(row, name, custom=True):
                return request("/api/recordings/rename", "POST", {"file":urllib.parse.unquote(row["url"][7:]), "version":row["version"], "name":name}, custom)
            row = rows()[0]
            assert request("/api/recordings/rename")[0] == 405
            assert rename(row, "new.mp4", False)[0] == 403
            for bad in ["", "../escape.mp4", "a/b.mp4", "a\\b.mp4", ".hidden.mp4", "bad\n.mp4", "wrong.txt", "a"*201+".mp4"]:
                assert rename(row, bad)[0] == 400, bad
                assert clip.read_bytes() == original
            stale = dict(row, version="stale")
            assert rename(stale, "new.mp4")[0] == 409
            collision = session / "exists.mp4"; collision.write_bytes(b"do not overwrite")
            assert rename(row, collision.name)[0] == 409 and collision.read_bytes() == b"do not overwrite"
            collision.unlink()
            # 会话锁防止一个活跃写入者用内存旧索引覆盖改名。
            with (session / ".recording-session.lock").open("a") as lock:
                fcntl.flock(lock, fcntl.LOCK_SH)
                assert rename(row, "new.mp4")[0] == 409
            code, body = rename(row, "中文 录像.mp4")
            assert code == 200, body
            new = session / "中文 录像.mp4"
            assert not clip.exists() and new.read_bytes() == original
            changed = rows()[0]
            assert changed["file"] == new.name and changed["started_utc"] == row["started_utc"]
            assert changed["duration_us"] == row["duration_us"] and changed["bytes"] == row["bytes"]
            assert request(row["url"])[0] == 404 and request(changed["url"])[1] == original
            assert new.name in subprocess.check_output([str(ROOT/"build/video_history"), str(root)], text=True)
            ffmpeg("-xerror", "-i", new, "-f", "null", "-")
            code, body = request("/api/recordings/download-batch", "POST", {"file":urllib.parse.unquote(changed["url"][7:]), "version":changed["version"]})
            assert code == 200
            with zipfile.ZipFile(io.BytesIO(request(json.loads(body)["url"])[1])) as archive:
                assert archive.read("fixture/"+new.name) == original and archive.testzip() is None
            print("PASS real rename, Unicode name, index/history, playback/download ZIP, collision/version/path and session lock")
            # 并发改名只能有一方成功，另一方使用旧路径会被拒绝。
            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                results = list(pool.map(lambda name:rename(changed,name), ["one.mp4","two.mp4"]))
            assert sum(code==200 for code,_ in results)==1
            current = rows()[0]
            code, _ = request("/api/recordings/delete", "POST", {"file":urllib.parse.unquote(current["url"][7:]), "version":current["version"]})
            assert code == 200 and not rows()
            # 真实录像进程持锁，停止后才允许改名。
            assert request("/api/recorder/start", "POST", {"total_seconds":30,"segment_seconds":1,"retries":0})[0] == 202
            deadline = time.monotonic()+12
            while not rows():
                assert time.monotonic()<deadline
                time.sleep(.1)
            active = rows()[0]
            assert rename(active, "active.mp4")[0] == 409
            request("/api/recorder/stop", "POST")
            while json.loads(request("/api/recorder/status")[1])["active"]:
                assert time.monotonic()<deadline
                time.sleep(.1)
            assert rename(active, "stopped.mp4")[0] == 200
            assert any(row["file"] == "stopped.mp4" for row in rows())
            print("PASS concurrent rename, delete after rename, real active writer rejects rename and stopped writer permits it")
    finally:
        if proc is not None and proc.poll() is None:
            proc.send_signal(signal.SIGINT); proc.wait(timeout=10)
        source.shutdown();source.stop_capture();source.server_close()
    print("All recording rename checks passed.")


if __name__ == "__main__": main()
