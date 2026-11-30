"""用FFmpeg实时生成测试画面和声音，通过本机HTTP持续发送，不需要摄像头。"""
import argparse
import http.server
import subprocess


class LiveHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path != "/live.ts":
            self.send_error(404)
            return
        command = ["ffmpeg", "-hide_banner", "-loglevel", "error", "-re",
                   "-f", "lavfi", "-i", "testsrc=size=320x240:rate=25",
                   "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
                   "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                   "-g", "25", "-keyint_min", "25", "-sc_threshold", "0",
                   "-c:a", "aac", "-f", "mpegts", "pipe:1"]
        with subprocess.Popen(command, stdout=subprocess.PIPE) as process:
            self.send_response(200)
            self.send_header("Content-Type", "video/mp2t")
            self.end_headers()
            try:
                while data := process.stdout.read(1316):
                    self.wfile.write(data)
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8001)
    args = parser.parse_args()
    server = http.server.ThreadingHTTPServer(("127.0.0.1", args.port), LiveHandler)
    print(f"Live stream: http://127.0.0.1:{server.server_port}/live.ts", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
