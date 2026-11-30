"""验证分段边界、独立解码、压缩视频包保留及停止收尾。"""
import functools
import http.server
import resource
import csv
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from test_remux import ffmpeg, run, inspect

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/video_segment"


def validate(folder):
    segments = sorted(folder.glob("*.mp4"))
    assert segments
    for number, path in enumerate(segments, 1):
        assert re.fullmatch(r"[0-9]{8}_[0-9]{6}_" + f"{number:04d}" + r"\.mp4", path.name)
        data = inspect(path)
        video = next(s for s in data["streams"] if s["codec_type"] == "video")
        packets = [p for p in data["packets"] if p["stream_index"] == video["index"]]
        assert "K" in packets[0]["flags"], path
        assert abs(float(packets[0]["dts_time"])) < 0.01
        for stream in data["streams"]:
            times = [int(p["dts"]) for p in data["packets"] if p["stream_index"] == stream["index"]]
            assert times == sorted(times), path
        ffmpeg("-xerror", "-i", path, "-f", "null", "-")
    with (folder / "index.tsv").open() as file:
        rows = list(csv.DictReader(file, delimiter="\t"))
    assert [row["file"] for row in rows] == [p.name for p in segments]
    for row, path in zip(rows, segments):
        assert int(row["bytes"]) == path.stat().st_size
        assert abs(int(row["duration_us"]) / 1000000 - float(inspect(path)["format"]["duration"])) < 0.001
        assert int(row["packets"]) > 0
    assert not list(folder.glob("*.part-*"))
    history = run(ROOT / "build/video_history", folder)
    queried = list(csv.DictReader(history.stdout.splitlines(), delimiter="\t"))
    assert len(queried) == len(segments)
    assert all(row["status"] == "available" for row in queried)
    assert {Path(row["path"]).name for row in queried} == {p.name for p in segments}
    return segments


def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
        folder = Path(temporary)
        source = folder / "source.mp4"
        # 闭合GOP、每秒一个关键帧，同时加入B帧和音频。
        ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25",
               "-f", "lavfi", "-i", "sine=sample_rate=48000", "-t", "7",
               "-c:v", "libx264", "-g", "25", "-keyint_min", "25", "-sc_threshold", "0",
               "-bf", "2", "-pix_fmt", "yuv420p", "-c:a", "aac", "-movflags", "+faststart", source)
        handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(folder))
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://127.0.0.1:{server.server_port}/source.mp4"
        try:
            output = folder / "segments"
            run(BINARY, url, output, 30, 2)
            pieces = validate(output)
            assert len(pieces) == 4, pieces
            before = inspect(source)
            original = [p["data_hash"] for p in before["packets"] if p["stream_index"] == 0]
            copied = []
            for path in pieces:
                data = inspect(path)
                copied += [p["data_hash"] for p in data["packets"] if p["stream_index"] == 0]
            assert original == copied, "Video packets were lost or altered"
            for path in pieces[:-1]:
                assert abs(float(inspect(path)["format"]["duration"]) - 2) < 0.25
            print("PASS 4 numbered segments: keyframes, B-frames, audio, timestamps, video hashes, decoding")
            marker = pieces[0].read_bytes()
            run(BINARY, url, output, 30, 2, success=False)
            assert pieces[0].read_bytes() == marker
            for value in ("0", "nan", "-1", "2x"):
                run(BINARY, url, folder / "invalid", 30, value, success=False)
            print("PASS existing directory preserved and invalid durations rejected")
            # 限制子进程单文件大小，验证真正的写入失败不会发布坏文件。
            failed = folder / "failed-write"
            def limit_file_size():
                resource.setrlimit(resource.RLIMIT_FSIZE, (1024, 1024))
                signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            failure = subprocess.run([str(BINARY), url, str(failed), "30", "2"],
                                     capture_output=True, text=True, timeout=15,
                                     preexec_fn=limit_file_size)
            assert failure.returncode != 0
            assert not list(failed.glob("*.mp4"))
            assert not list(failed.glob("*.part-*"))
            print("PASS output write failure cleans unfinished segment")
        finally:
            server.shutdown(); server.server_close()

        # 持续流走真正的实时生成器，验证实际经过时间及SIGINT收尾。
        sys.path.insert(0, str(ROOT / "tools"))
        from serve_test_stream import LiveHandler
        live = http.server.ThreadingHTTPServer(("127.0.0.1", 0), LiveHandler)
        threading.Thread(target=live.serve_forever, daemon=True).start()
        live_url = f"http://127.0.0.1:{live.server_port}/live.ts"
        try:
            for mode in ("timer", "signal", "index_failure"):
                output = folder / mode
                proc = subprocess.Popen([str(BINARY), live_url, str(output),
                                         "5" if mode == "timer" else "30", "2"],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                try:
                    if mode == "signal":
                        deadline = time.monotonic() + 18
                        while len(list(output.glob("*.mp4"))) < 1:
                            assert proc.poll() is None, "Early exit"
                            assert time.monotonic() < deadline, "No segment published"
                            time.sleep(0.1)
                        time.sleep(0.6)
                        proc.send_signal(signal.SIGINT)
                    if mode == "index_failure":
                        deadline = time.monotonic() + 15
                        while not output.is_dir():
                            assert proc.poll() is None
                            assert time.monotonic() < deadline
                            time.sleep(0.01)
                        # 用目录占住索引文件名，强制原子替换失败。
                        (output / "index.tsv").mkdir()
                    stdout, stderr = proc.communicate(timeout=20)
                    if mode == "index_failure":
                        assert proc.returncode != 0
                        assert "Video saved but index update failed" in stderr, stderr
                        saved = list(output.glob("*.mp4"))
                        assert saved
                        for path in saved: ffmpeg("-xerror", "-i", path, "-f", "null", "-")
                        assert not list(output.glob("*.part-*"))
                        print("PASS index update failure reports saved video and cleans temporary files")
                        continue
                    assert proc.returncode == 0, stderr
                    pieces = validate(output)
                    assert len(pieces) >= 2
                    print("PASS live", mode, "stop: completed segments and partial final segment decode")
                finally:
                    if proc.poll() is None:
                        proc.kill(); proc.wait()
        finally:
            live.shutdown(); live.server_close()
    print("All segment checks passed.")


if __name__ == "__main__":
    main()
