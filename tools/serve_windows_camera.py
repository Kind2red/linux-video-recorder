"""Windows摄像头输入桥接：DirectShow -> H.264/MPEG-TS -> HTTP -> WSL录像程序。

只有收到/camera.ts请求才开启摄像头。不采集麦克风，同时只允许一个采集客户端。
"""
import argparse
import hashlib
import http.server
import os
from pathlib import Path
import queue
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading


def find_ffmpeg(argument=None):
    portable = Path(__file__).resolve().parents[1] / ".tools" / "ffmpeg.exe"
    selected = argument or os.environ.get("FFMPEG_BINARY") or shutil.which("ffmpeg")
    if not selected and portable.is_file(): selected = str(portable)
    if not selected or not Path(selected).is_file():
        raise ValueError("Windows ffmpeg.exe not found. Use --ffmpeg C:\\path\\to\\ffmpeg.exe")
    executable = Path(selected).resolve()
    # Windows摄像头采集使用本地exe。WSL共享目录中的exe先复制到本机临时缓存。
    if sys.platform == "win32" and str(executable).startswith("\\\\"):
        with executable.open("rb") as source:
            digest = hashlib.file_digest(source, "sha256").hexdigest()[:16]
        cache = Path(tempfile.gettempdir()) / "linux-video-recorder-tools"
        cache.mkdir(exist_ok=True)
        local = cache / ("ffmpeg-" + digest + ".exe")
        if not local.exists():
            shutil.copyfile(executable, local)
        executable = local
    return str(executable)


def list_devices(ffmpeg):
    result = subprocess.run([ffmpeg, "-hide_banner", "-list_devices", "true", "-f", "dshow", "-i", "dummy"],
                            capture_output=True, timeout=15)
    # dshow列完设备也可能返回非零，不能把这个退出码直接当成枚举失败。
    text = result.stderr.decode("utf-8", errors="replace")
    return re.findall(r'"(.*)" \((?:video|none)\)', text), text


def command_for(args):
    base = [args.ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin"]
    if args.test_source:
        base += ["-re", "-f", "lavfi", "-i", "testsrc=size=320x240:rate=25"]
    else:
        base += ["-f", "dshow", "-rtbufsize", "64M"]
        if args.size:
            base += ["-video_size", args.size]
        if args.fps:
            base += ["-framerate", str(args.fps)]
        base += ["-i", "video=" + args.device]
    # 摄像头采集端编码；WSL端仍只重新封装，不重复编码。
    return base + ["-an", "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
                   "-pix_fmt", "yuv420p", "-vf", "scale=trunc(iw/2)*2:trunc(ih/2)*2",
                   "-g", "25", "-keyint_min", "25", "-sc_threshold", "0", "-bf", "0",
                   "-flush_packets", "1", "-f", "mpegts", "pipe:1"]


class CameraServer(http.server.ThreadingHTTPServer):
    daemon_threads = False
    def __init__(self, address, args):
        super().__init__(address, CameraHandler)
        self.args = args
        self.capture_lock = threading.Lock()
        self.process_lock = threading.Lock()
        self.capture = None

    def stop_capture(self):
        with self.process_lock:
            process = self.capture
            if process and process.poll() is None:
                process.terminate()


class CameraHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/":
            message = "Camera input bridge. Use /camera.ts with video_segment; this is not a browser player.\n"
            data = message.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        if self.path != "/camera.ts":
            self.send_error(404)
            return
        if not self.server.capture_lock.acquire(blocking=False):
            self.send_error(409, "Camera already in use by another stream client")
            return
        process = None
        reader = None
        stopped = threading.Event()
        packets = queue.Queue(maxsize=8)
        try:
            with tempfile.TemporaryFile() as errors:
                print("Starting " + ("test pattern" if self.server.args.test_source else "CAMERA: " + self.server.args.device)
                      + ". Microphone is OFF.", flush=True)
                process = subprocess.Popen(command_for(self.server.args), stdout=subprocess.PIPE, stderr=errors)
                with self.server.process_lock:
                    self.server.capture = process
                def pump():
                    try:
                        while not stopped.is_set():
                            data = process.stdout.read1(1316)
                            while not stopped.is_set():
                                try:
                                    packets.put(data, timeout=0.2)
                                    break
                                except queue.Full:
                                    continue
                            if not data: break
                    except (OSError, ValueError):
                        if not stopped.is_set():
                            try: packets.put(b"", timeout=0.2)
                            except queue.Full: pass
                reader = threading.Thread(target=pump, daemon=True)
                reader.start()
                try:
                    first = packets.get(timeout=12)
                except queue.Empty:
                    self.send_error(503, "Camera did not produce video within 12 seconds")
                    return
                if not first:
                    errors.seek(0)
                    print("Camera startup failed:\n" + errors.read(8192).decode("utf-8", errors="replace"), file=sys.stderr)
                    self.send_error(503, "Camera cannot start; check device, privacy settings and other camera apps")
                    return
                self.connection.settimeout(3)
                self.send_response(200)
                self.send_header("Content-Type", "video/mp2t")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                data = first
                try:
                    while data:
                        self.wfile.write(data)
                        self.wfile.flush()
                        data = packets.get(timeout=12)
                except (OSError, queue.Empty):
                    pass
        finally:
            stopped.set()
            if process:
                if process.poll() is None: process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill(); process.wait()
                if reader: reader.join(timeout=2)
                process.stdout.close()
            with self.server.process_lock:
                self.server.capture = None
            self.server.capture_lock.release()
            print("Capture stopped; camera released.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", help="Windows ffmpeg.exe path; or set FFMPEG_BINARY")
    parser.add_argument("--list-devices", action="store_true")
    parser.add_argument("--list-options", action="store_true")
    parser.add_argument("--device")
    parser.add_argument("--bind", default="auto", help="auto selects the Windows WSL virtual adapter")
    parser.add_argument("--port", type=int, default=18002)
    parser.add_argument("--size", help="Optional supported capture size, e.g. 640x480")
    parser.add_argument("--fps", type=int, help="Optional supported capture frame rate")
    parser.add_argument("--test-source", action="store_true", help="Use a generated pattern without opening a camera")
    args = parser.parse_args()
    try:
        args.ffmpeg = find_ffmpeg(args.ffmpeg)
        if args.size and not re.fullmatch(r"[1-9][0-9]*x[1-9][0-9]*", args.size):
            raise ValueError("Invalid size; expected WIDTHxHEIGHT")
        if args.fps is not None and not 1 <= args.fps <= 120:
            raise ValueError("FPS must be in [1, 120]")
        if not 0 <= args.port <= 65535: raise ValueError("Invalid port")
        if not args.test_source:
            if sys.platform != "win32": raise ValueError("Run this camera tool in Windows PowerShell, not WSL")
            devices, detail = list_devices(args.ffmpeg)
            if args.list_devices:
                print("Video devices:")
                for device in devices: print(device)
                if not devices: print(detail)
                return 0
            if not args.device:
                available = re.findall(r'"(.*)" \(video\)', detail)
                if len(available) != 1:
                    raise ValueError("Use --list-devices then --device to select one camera")
                args.device = available[0]
            if args.device not in devices: raise ValueError("Selected camera not found: " + args.device)
            if args.list_options:
                subprocess.run([args.ffmpeg, "-hide_banner", "-list_options", "true", "-f", "dshow",
                                "-i", "video=" + args.device], timeout=15)
                return 0
        if args.bind == "auto":
            args.bind = "127.0.0.1"
            if sys.platform == "win32":
                route = subprocess.run(["wsl.exe", "-d", "Ubuntu", "--", "ip", "route", "show", "default"],
                                       capture_output=True, timeout=15)
                match = re.search(r"default via ([0-9.]+)", route.stdout.decode("utf-8", errors="replace"))
                if match: args.bind = match.group(1)
        server = CameraServer((args.bind, args.port), args)
        print(f"Input bridge: http://{args.bind}:{server.server_port}/camera.ts", flush=True)
        print("Camera opens only when a recorder connects. Press Ctrl+C to stop. No microphone capture.", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            server.stop_capture()
            server.server_close()
        return 0
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        print("Camera bridge failed:", error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
