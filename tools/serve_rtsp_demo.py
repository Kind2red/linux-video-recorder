"""本机RTSP模拟摄像头：MediaMTX负责协议，FFmpeg只生成H.264彩条。

不打开摄像头、不录音。终端输入p暂停推流、r恢复、q退出。
录像仍由本项目C++程序完成。
"""
import argparse
import select
import socket
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def terminate(process):
    if process is not None and process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


class RTSPDemo:
    def __init__(self, port=8554, mediamtx=None, ffmpeg="ffmpeg"):
        self.port = port
        self.url = f"rtsp://127.0.0.1:{port}/demo"
        self.binary = str(Path(mediamtx or ROOT / ".tools/mediamtx").resolve())
        self.ffmpeg = ffmpeg
        self.server = self.publisher = None
        self.temporary = tempfile.TemporaryDirectory(prefix="recorder-rtsp-")
        self.folder = Path(self.temporary.name)
        self.log = (self.folder / "server.log").open("w+")
        self.capture_log = (self.folder / "publisher.log").open("w+")

    def start(self):
        # 不允许意外连接同端口的另一个服务；不修改用户已有服务。
        with socket.socket() as check:
            check.bind(("127.0.0.1", self.port))
        config = self.folder / "mediamtx.yml"
        config.write_text(f"""logLevel: warn
rtspAddress: 127.0.0.1:{self.port}
rtspTransports: [tcp]
rtmp: false
hls: false
webrtc: false
srt: false
api: false
metrics: false
pprof: false
paths:
  demo:
    source: publisher
""")
        # 第三方服务可能生成自动证书等辅助文件，工作目录也放在临时目录。
        self.server = subprocess.Popen([self.binary, str(config)], cwd=self.folder,
                                       stdout=self.log, stderr=self.log)
        until = time.monotonic() + 5
        while time.monotonic() < until:
            if self.server.poll() is not None:
                self.log.seek(0)
                raise RuntimeError("MediaMTX failed: " + self.log.read())
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=.2):
                    break
            except OSError:
                time.sleep(.05)
        else:
            raise RuntimeError("RTSP listener startup timed out")
        self.resume()

    def resume(self):
        if self.publisher is not None and self.publisher.poll() is None:
            return
        self.publisher = subprocess.Popen([
            self.ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin", "-re",
            "-f", "lavfi", "-i", "testsrc=size=320x240:rate=25", "-an",
            "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
            "-pix_fmt", "yuv420p", "-g", "25", "-keyint_min", "25",
            "-sc_threshold", "0", "-bf", "0", "-f", "rtsp", "-rtsp_transport", "tcp", self.url,
        ], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=self.capture_log)
        time.sleep(.5)
        if self.publisher.poll() is not None:
            self.capture_log.seek(0)
            raise RuntimeError("Publisher failed: " + self.capture_log.read())

    def pause(self):
        terminate(self.publisher)
        self.publisher = None

    def close(self):
        self.pause()
        terminate(self.server)
        self.log.close()
        self.capture_log.close()
        self.temporary.cleanup()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8554)
    parser.add_argument("--mediamtx", type=Path)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("port must be 1..65535")
    demo = RTSPDemo(args.port, args.mediamtx)
    try:
        demo.start()
        print(f"RTSP test source: {demo.url}", flush=True)
        print("No camera or microphone. Type p + Enter to pause, r + Enter to resume, q + Enter to exit.", flush=True)
        # 定时查看子进程，服务故障时不会悄悄留一个失效终端。
        import sys
        while True:
            if demo.server.poll() is not None:
                raise RuntimeError("RTSP server exited")
            if demo.publisher is not None and demo.publisher.poll() is not None:
                raise RuntimeError("Test publisher exited")
            if not select.select([sys.stdin], [], [], .5)[0]:
                continue
            command = sys.stdin.readline()
            if not command or command.strip() == "q":
                break
            if command.strip() == "p":
                demo.pause()
                print("Paused: recorder should detect disconnection and retry.", flush=True)
            elif command.strip() == "r":
                demo.resume()
                print("Resumed: RTSP test source is publishing again.", flush=True)
    except KeyboardInterrupt:
        pass
    finally:
        demo.close()


if __name__ == "__main__":
    main()
