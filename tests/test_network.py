"""本机HTTP模拟网络视频，不依赖公网摄像头。"""
import http.server
import threading
import subprocess
import tempfile
import time
import signal
import ssl
import json
import select
import urllib.request
import urllib.parse
from pathlib import Path
from test_remux import ffmpeg, run, assert_media_equal
ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/video_record"

def main(secure=False):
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
                if self.path == "/missing":
                    self.send_error(404); return
                if self.path == "/redirect":
                    self.send_response(302); self.send_header("Location", "/file"); self.end_headers(); return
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
        if secure:
            # 证书只在本次测试目录内使用，不修改系统信任库。
            cert, key = folder / "certificate.pem", folder / "key.pem"
            subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                            "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1,DNS:localhost",
                            "-keyout", str(key), "-out", str(cert)],
                           check=True, capture_output=True, timeout=15)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(cert, key)
            server.socket = context.wrap_socket(server.socket, server_side=True)
        thread = threading.Thread(target=server.serve_forever, daemon=True); thread.start()
        scheme = "https" if secure else "http"
        base = scheme + "://127.0.0.1:" + str(server.server_port)
        try:
            if secure:
                # 独立验证确实是TLS服务，使用局部CA验证证书，不用未校验的Python客户端。
                opener = urllib.request.build_opener(urllib.request.ProxyHandler({}),
                    urllib.request.HTTPSHandler(context=ssl.create_default_context(cafile=str(cert))))
                with opener.open(base + "/file", timeout=5) as response:
                    assert response.read() == media.read_bytes()
                print("PASS local TLS handshake with test-local CA; system trust store unchanged", flush=True)
            copied = folder / "http.mp4"
            run(BINARY, base + "/file", copied, 10)
            assert_media_equal(media, copied)
            print("PASS", scheme.upper(), "input: packet contents preserved and decodable", flush=True)
            redirected = folder / "redirect.mp4"
            run(BINARY, base + "/redirect", redirected, 10)
            assert_media_equal(media, redirected)
            run(BINARY, base + "/missing", folder / "missing.mp4", 10, success=False)
            assert not (folder / "missing.mp4").exists()
            print("PASS same-scheme redirect and 404 cleanup", flush=True)

            # 同时覆盖分段录像和网页探测接口；不连接用户正在运行的网页服务。
            from test_segments import validate
            segments = folder / "segments"
            run(ROOT / "build/video_segment", base + "/file", segments, 10, 1)
            validate(segments)
            web = subprocess.Popen([str(ROOT / "build/video_serve"), str(folder), "0"],
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                assert select.select([web.stdout], [], [], 5)[0]
                line = web.stdout.readline()
                assert line
                port = int(line.split(":")[-1].split("/")[0])
                request = urllib.request.Request(f"http://127.0.0.1:{port}/api/source/test",
                    data=urllib.parse.urlencode({"url": base + "/file"}).encode(),
                    headers={"X-Recorder-Control": "1", "Content-Type": "application/x-www-form-urlencoded"})
                opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                with opener.open(request, timeout=12) as response:
                    metadata = json.load(response)
                assert metadata == {"codec": "mpeg4", "width": 160, "height": 120}, metadata
            finally:
                web.send_signal(signal.SIGINT); web.wait(timeout=8)
            print("PASS segment decode/timestamps/index/history and C++ web source probe", flush=True)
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
