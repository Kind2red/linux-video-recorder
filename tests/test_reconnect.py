"""故障注入：EOF、拒绝连接/503、读超时、恢复、等待中停止及致命写盘错误。"""
import csv
import http.server
import resource
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from test_remux import ffmpeg
from test_segments import validate

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/video_segment"
sys.path.insert(0, str(ROOT / "tools"))
from serve_test_stream import LiveHandler


def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
        root = Path(temporary)
        transport = root / "first.ts"
        ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25", "-t", "8",
               "-c:v", "libx264", "-preset", "ultrafast", "-g", "25", "-keyint_min", "25",
               "-sc_threshold", "0", "-bf", "0", "-pix_fmt", "yuv420p", "-f", "mpegts", transport)
        data = transport.read_bytes()
        counts = {}
        lock = threading.Lock()
        class Handler(LiveHandler):
            def log_message(self, *args): pass
            def do_GET(self):
                path = self.path
                with lock:
                    counts[path] = counts.get(path, 0) + 1
                    attempt = counts[path]
                if path in ("/down", "/cancel"):
                    self.send_error(503)
                elif path == "/stall" and attempt == 1:
                    time.sleep(5)
                elif (path == "/recover" and attempt == 1) or path == "/disk":
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    try: self.wfile.write(data)
                    except OSError: pass
                else:
                    self.path = "/live.ts"
                    super().do_GET()
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        base = f"http://127.0.0.1:{server.server_port}"
        def command(path, total=9, delay="0.1", retries="2", timeout="3"):
            return [str(BINARY), base + path, str(root / path[1:]), str(total), "1",
                    "--retries", retries, "--retry-delay", delay, "--read-timeout", timeout]
        try:
            for path in ("/recover", "/stall"):
                result = subprocess.run(command(path, total=10), capture_output=True, text=True, timeout=18)
                assert result.returncode == 0, result.stderr
                assert counts[path] == 2, (path, counts, result.stderr)
                pieces = validate(root / path[1:])
                assert len(pieces) >= 2
                assert "Retry 1/2" in result.stderr
                with (root / path[1:] / "index.tsv").open() as index:
                    rows = list(csv.DictReader(index, delimiter="\t"))
                assert len(rows) == len(pieces)
                print("PASS", path, "recovery: reconnected, numbered segments/index preserved, independent decoding")
            result = subprocess.run(command("/down"), capture_output=True, text=True, timeout=8)
            assert result.returncode != 0 and counts["/down"] == 3
            assert "retry budget exhausted" in result.stderr
            assert not list((root / "down").glob("*.part-*"))
            print("PASS permanent failure: initial attempt + 2 retries, nonzero exit, no temporary files")

            start = time.monotonic()
            proc = subprocess.Popen(command("/cancel", total=30, delay="10", retries="5"),
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                deadline = time.monotonic() + 5
                while counts.get("/cancel", 0) < 1:
                    assert time.monotonic() < deadline
                    time.sleep(0.02)
                time.sleep(0.2)
                proc.send_signal(signal.SIGINT)
                stdout, stderr = proc.communicate(timeout=3)
                assert proc.returncode == 0, stderr
                assert counts["/cancel"] == 1 and time.monotonic() - start < 4
            finally:
                if proc.poll() is None: proc.kill(); proc.wait()
            print("PASS Ctrl+C interrupts retry wait without another attempt")

            def limited():
                resource.setrlimit(resource.RLIMIT_FSIZE, (1024, 1024))
                signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            result = subprocess.run(command("/disk"), capture_output=True, text=True,
                                    timeout=10, preexec_fn=limited)
            assert result.returncode != 0 and counts["/disk"] == 1
            assert "Retry " not in result.stderr
            assert not list((root / "disk").glob("*.part-*"))
            print("PASS output I/O error is fatal and does not reconnect")
        finally:
            server.shutdown(); server.server_close()
    print("All reconnect checks passed.")


if __name__ == "__main__": main()
