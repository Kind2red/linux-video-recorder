"""网页控制通过真实video_segment进程验证，不替换成假录像进程。"""
import concurrent.futures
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
from pathlib import Path
from test_segments import validate

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from serve_windows_camera import CameraHandler, CameraServer


def main():
    # 使用同一份输入桥接，但仅生成彩条，不开启摄像头。
    from argparse import Namespace
    args = Namespace(ffmpeg="/usr/bin/ffmpeg", test_source=True, device=None, size=None, fps=None)
    available = threading.Event(); available.set()
    class FlakyHandler(CameraHandler):
        def do_GET(self):
            if not available.is_set():
                self.send_error(503); return
            super().do_GET()
        def log_message(self, *args): pass
    source = CameraServer(("127.0.0.1", 0), args)
    source.RequestHandlerClass = FlakyHandler
    threading.Thread(target=source.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{source.server_port}/camera.ts"

    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
        folder = Path(temporary)
        proc = subprocess.Popen([str(ROOT / "build/video_serve"), str(folder), "0", "--source", url],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert select.select([proc.stdout], [], [], 5)[0]
            port = int(proc.stdout.readline().split(":")[-1].split("/")[0])
            def request(path, method="GET", body=None, custom=True, origin=None):
                headers = {"Content-Type": "application/x-www-form-urlencoded"}
                if custom: headers["X-Recorder-Control"] = "1"
                if origin: headers["Origin"] = origin
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                try:
                    connection.request(method, path, body=body, headers=headers)
                    response = connection.getresponse()
                    return response.status, json.loads(response.read())
                finally: connection.close()
            def status(): return request("/api/recorder/status")[1]
            def wait_for(state, seconds=10):
                deadline = time.monotonic() + seconds
                while time.monotonic() < deadline:
                    value = status()
                    if value["state"] == state: return value
                    assert value["state"] != "error", value
                    time.sleep(0.05)
                raise AssertionError(("State timeout", state, status()))
            assert status()["state"] == "idle" and status()["enabled"]
            assert request("/api/recorder/start", "POST", "", custom=False)[0] == 403
            assert request("/api/recorder/start", "POST", "", origin="http://elsewhere.invalid")[0] == 403
            assert request("/api/recorder/start")[0] == 405
            for body in ("total_seconds=nan", "segment_seconds=0", "retries=101", "url=anything", "retries=1&retries=2"):
                assert request("/api/recorder/start", "POST", body)[0] == 400
            assert not status()["active"]
            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                starts = list(pool.map(lambda _: request("/api/recorder/start", "POST", "total_seconds=30&segment_seconds=1&retries=5"), range(4)))
            assert sorted(item[0] for item in starts) == [202, 409, 409, 409], starts
            assert request("/api/recorder/start", "POST", "")[0] == 409
            value = wait_for("recording")
            recording_directory = Path(value["directory"])
            deadline = time.monotonic() + 8
            while not list(recording_directory.glob("*.mp4")):
                assert time.monotonic() < deadline
                time.sleep(0.05)
            print("PASS start -> recording, validation, duplicate start and request-origin protection")

            # 终止输入编码器并暂时让新连接503，触发真实录像程序重连。
            available.clear(); source.stop_capture()
            wait_for("reconnecting")
            available.set()
            wait_for("recording")
            assert request("/api/recorder/stop", "POST", "")[0] == 200
            finished = wait_for("stopped")
            assert finished["exit_code"] == 0 and not finished["active"]
            validate(recording_directory)
            assert request("/api/recorder/stop", "POST", "")[0] == 200
            print("PASS reconnecting -> recording -> stop; valid segments/index retained; repeated stop is harmless")

            # 再开始一次证明旧进程已回收、目录不复用；总时长自动结束。
            assert request("/api/recorder/start", "POST", "total_seconds=5&segment_seconds=1&retries=0")[0] == 202
            second = wait_for("recording")
            assert second["directory"] != str(recording_directory)
            wait_for("stopped", seconds=9)
            validate(Path(second["directory"]))
            print("PASS restart with unique directory and normal timed completion")

            # 失败可见，不能一直显示录像中。
            available.clear()
            assert request("/api/recorder/start", "POST", "retries=0")[0] == 202
            deadline = time.monotonic() + 5
            while status()["state"] != "error":
                assert time.monotonic() < deadline
                time.sleep(0.05)
            assert status()["exit_code"] != 0
            print("PASS input failure becomes error state")

            available.set()
            assert request("/api/recorder/start", "POST", "total_seconds=30&segment_seconds=1&retries=0")[0] == 202
            third = wait_for("recording")
            children = set()
            for task in Path(f"/proc/{proc.pid}/task").iterdir():
                children.update((task / "children").read_text().split())
            assert children
            proc.send_signal(signal.SIGTERM)
            proc.communicate(timeout=8)
            assert proc.returncode == 0
            assert all(not Path("/proc", child).exists() for child in children)
            validate(Path(third["directory"]))
            print("PASS server shutdown gracefully stops and reaps its recorder")
        finally:
            if proc.poll() is None:
                proc.terminate()
                try: proc.communicate(timeout=8)
                except subprocess.TimeoutExpired: proc.kill(); proc.communicate()
            source.shutdown(); source.stop_capture(); source.server_close()
    print("All recorder control checks passed.")


if __name__ == "__main__": main()
