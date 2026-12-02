"""真实RTSP/TCP协议集成测试：仅使用本机生成彩条，无摄像头。"""
import json
import queue
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from test_segments import validate

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from serve_rtsp_demo import RTSPDemo


def main():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    demo = RTSPDemo(port)
    recorder = server = None
    try:
        demo.start()
        with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
            folder = Path(temporary)
            # 用网页的同一探测接口验证RTSP来源，而非只检查ffprobe。
            import select
            import urllib.request
            import urllib.parse
            server = subprocess.Popen([str(ROOT / "build/video_serve"), str(folder), "0"],
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            assert select.select([server.stdout], [], [], 5)[0]
            line = server.stdout.readline()
            assert line, server.stderr.read()
            web_port = int(line.split(":")[-1].split("/")[0])
            request = urllib.request.Request(f"http://127.0.0.1:{web_port}/api/source/test",
                data=urllib.parse.urlencode({"url": demo.url}).encode(),
                headers={"X-Recorder-Control": "1", "Content-Type": "application/x-www-form-urlencoded"})
            opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
            with opener.open(request, timeout=12) as response:
                metadata = json.load(response)
            assert metadata == {"codec": "h264", "width": 320, "height": 240}, metadata
            print("PASS C++ web probe reads real RTSP/TCP H.264 stream metadata", flush=True)
            output = folder / "recordings"
            log = folder / "recorder.log"
            events = queue.Queue()
            with log.open("w+") as errors:
                recorder = subprocess.Popen([str(ROOT / "build/video_segment"), demo.url, str(output), "45", "1",
                    "--retries", "15", "--retry-delay", ".3", "--read-timeout", "2"],
                    stdout=subprocess.PIPE, stderr=errors, text=True)
                def pump():
                    for line in recorder.stdout:
                        events.put(line.strip())
                threading.Thread(target=pump, daemon=True).start()
                def wait(prefix, timeout=12):
                    until = time.monotonic() + timeout
                    while time.monotonic() < until:
                        if recorder.poll() is not None:
                            errors.flush();errors.seek(0)
                            raise AssertionError(errors.read())
                        try:
                            line = events.get(timeout=.1)
                        except queue.Empty:
                            continue
                        if line.startswith(prefix):
                            return line
                    raise AssertionError("Timed out waiting for " + prefix)
                wait("RecorderState: recording")
                wait("Saved:")
                before = sorted(output.glob("*.mp4"))
                assert before
                hashes = {p.name: p.read_bytes() for p in before}
                demo.pause()
                wait("RecorderState: reconnecting")
                # 丢弃暂停之前排队的保存事件，恢复后必须出现新的完整段。
                while not events.empty():
                    events.get_nowait()
                demo.resume()
                wait("RecorderState: recording")
                wait("Saved:")
                assert len(list(output.glob("*.mp4"))) > len(before)
                for name, content in hashes.items():
                    assert (output / name).read_bytes() == content
                recorder.send_signal(signal.SIGINT)
                assert recorder.wait(timeout=8) == 0
                errors.flush();errors.seek(0)
                assert "Retry " in errors.read()
            validate(output)
            assert not list(output.glob("*.part-*"))
            rows = subprocess.check_output([str(ROOT / "build/video_history"), str(output)], text=True)
            assert rows.count("available") == len(list(output.glob("*.mp4")))
            print("PASS RTSP segments saved, disconnect detected, reconnect resumes, old clips retained, SIGINT finalizes")
            print("PASS all segments decode, timestamps/index consistent, history available, no unfinished files")
    finally:
        if recorder is not None and recorder.poll() is None:
            recorder.send_signal(signal.SIGINT)
            try: recorder.wait(timeout=8)
            except subprocess.TimeoutExpired: recorder.kill();recorder.wait()
        if server is not None and server.poll() is None:
            server.send_signal(signal.SIGINT);server.wait(timeout=8)
        demo.close()
    print("All local RTSP integration checks passed (simulated source, not physical camera).")


if __name__ == "__main__":
    main()
