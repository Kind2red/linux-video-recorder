"""本机HTTP模拟网络视频，不依赖公网摄像头。"""
import http.server
import threading
import subprocess
import tempfile
import time
import signal
from pathlib import Path
from test_remux import ffmpeg, run, assert_media_equal
ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/video_record"

def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
        folder = Path(tmp)
        media = folder / "input.mp4"
        ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25", "-t", "2",
               "-c:v", "mpeg4", "-pix_fmt", "yuv420p", "-movflags", "+faststart", media)
        transport = folder / "live.ts"
        ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25", "-t", "60",
               "-c:v", "mpeg2video", "-pix_fmt", "yuv420p", "-f", "mpegts", transport)
        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *args): pass
            def do_GET(self):
                if self.path == "/stall":
                    time.sleep(12)
                    return
                self.send_response(200)
                if self.path == "/file": self.send_header("Content-Length", str(media.stat().st_size))
                self.end_headers()
                try:
                    data = media.read_bytes() if self.path == "/file" else transport.read_bytes()
                    for offset in range(0, len(data), 1316):
                        self.wfile.write(data[offset:offset+1316]); self.wfile.flush()
                        if self.path != "/file": time.sleep(0.02)
                except (BrokenPipeError, ConnectionResetError): pass
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True); thread.start()
        base = "http://127.0.0.1:" + str(server.server_port)
        try:
            copied = folder / "http.mp4"
            run(BINARY, base + "/file", copied, 10)
            assert_media_equal(media, copied)
            print("PASS HTTP input: packet contents preserved and decodable")
            for mode in ("duration", "signal"):
                output = folder / (mode + ".ts")
                start = time.monotonic()
                proc = subprocess.Popen([str(BINARY), base + "/live", str(output),
                                         "1" if mode == "duration" else "30"],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                if mode == "signal":
                    # 临时文件出现说明探测已完成、进入录像准备阶段。
                    deadline = time.monotonic() + 12
                    while not list(folder.glob(mode + ".ts.part-*")):
                        assert proc.poll() is None, "Recorder exited before output opened"
                        assert time.monotonic() < deadline
                        time.sleep(0.05)
                    time.sleep(1)
                    proc.send_signal(signal.SIGINT)
                out, err = proc.communicate(timeout=18)
                assert proc.returncode == 0, err
                assert time.monotonic() - start < 18
                assert output.stat().st_size > 0
                ffmpeg("-xerror", "-i", output, "-f", "null", "-")
                assert not list(folder.glob("*.part-*"))
                print("PASS", mode, "stop: finalized output decodes")
            for value in ("0", "-1", "nan", "2x"):
                run(BINARY, base + "/file", folder / "bad.mp4", value, success=False)
            failure = subprocess.run([str(BINARY), base + "/stall", str(folder / "timeout.mp4"), "1"],
                                     capture_output=True, text=True, timeout=15)
            assert failure.returncode != 0
            assert not (folder / "timeout.mp4").exists()
            assert not list(folder.glob("*.part-*"))
            print("PASS invalid duration and stalled connection timeout")
        finally:
            server.shutdown(); server.server_close()
    print("All network checks passed.")
if __name__ == "__main__": main()
