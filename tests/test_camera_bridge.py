"""不打开摄像头的桥接集成检查，Windows/WSL均可运行。"""
import http.client
import importlib.util
import shutil
import subprocess
import sys
import threading
import time
from argparse import Namespace
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("camera_bridge", ROOT / "tools/serve_windows_camera.py")
bridge = importlib.util.module_from_spec(spec); spec.loader.exec_module(bridge)


def main():
    ffmpeg = sys.argv[1] if len(sys.argv) > 1 else shutil.which("ffmpeg")
    args = Namespace(ffmpeg=ffmpeg, test_source=True, device=None, size=None, fps=None)
    assert "-an" in bridge.command_for(args)
    server = bridge.CameraServer(("127.0.0.1", 0), args)
    thread = threading.Thread(target=server.serve_forever, daemon=True); thread.start()
    port = server.server_port
    def connect(path):
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
        connection.request("GET", path)
        return connection, connection.getresponse()
    try:
        client, response = connect("/")
        assert response.status == 200; response.read(); client.close()
        client, response = connect("/absent")
        assert response.status == 404; response.read(); client.close()
        client, response = connect("/camera.ts")
        assert response.status == 200
        data = response.read(1316)
        assert data and data[0] == 0x47, "Expected MPEG-TS data"
        with server.process_lock: process = server.capture
        assert process and process.poll() is None
        another, busy = connect("/camera.ts")
        assert busy.status == 409; busy.read(); another.close()
        response.close(); client.close()
        deadline = time.monotonic() + 10
        while process.poll() is None and time.monotonic() < deadline: time.sleep(0.05)
        assert process.poll() is not None, "Encoder still running after disconnect"
        deadline = time.monotonic() + 3
        while server.capture_lock.locked() and time.monotonic() < deadline: time.sleep(0.05)
        assert not server.capture_lock.locked()
        # 再接入一次确认设备锁已释放。
        client, response = connect("/camera.ts")
        assert response.status == 200 and response.read(188)[0] == 0x47
        response.close(); client.close()
        deadline = time.monotonic() + 10
        while server.capture_lock.locked() and time.monotonic() < deadline: time.sleep(0.05)
        assert not server.capture_lock.locked()
        original_command = bridge.command_for
        try:
            bridge.command_for = lambda _: [sys.executable, "-c", "import sys; sys.stderr.write('simulated capture failure'); sys.exit(1)"]
            client, response = connect("/camera.ts")
            assert response.status == 503
            response.read(); client.close()
        finally:
            bridge.command_for = original_command
        print("PASS HTTP input, MPEG-TS bytes, single-client lock, disconnect cleanup, reconnect and startup failure")
    finally:
        server.shutdown(); server.stop_capture(); server.server_close(); thread.join(timeout=2)


if __name__ == "__main__": main()
