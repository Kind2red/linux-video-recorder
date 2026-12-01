"""回放服务集成测试：列表、筛选、Range字节内容、并发请求和媒体解码。"""
import concurrent.futures
import http.client
import json
import select
import subprocess
import tempfile
from pathlib import Path
from test_remux import ffmpeg, run

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/video_serve"
HEADER = "file\tstarted_utc\tduration_us\tbytes\tpackets\n"


def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temp:
        root = Path(temp)
        folder = root / "录像 demo"; folder.mkdir()
        media = folder / "test.mp4"
        # 故意不使用faststart，验证播放器可以通过Range读取文件尾的索引。
        ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25",
               "-f", "lavfi", "-i", "sine=sample_rate=48000", "-t", "2",
               "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", media)
        original = media.read_bytes()
        index = folder / "index.tsv"
        content = HEADER + f"test.mp4\t2026-11-30T10:00:00Z\t2000000\t{len(original)}\t100\n"
        content += "missing.mp4\t2026-11-30T11:00:00Z\t1000000\t1\t1\n"
        index.write_text(content)
        proc = subprocess.Popen([str(BINARY), str(root), "0"], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        try:
            assert select.select([proc.stdout], [], [], 5)[0], "No startup message"
            address = proc.stdout.readline().strip().split("http://", 1)[1]
            port = int(address.split(":")[1].split("/")[0])
            def request(path, method="GET", headers=None):
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                try:
                    connection.request(method, path, headers=headers or {})
                    response = connection.getresponse()
                    return response.status, dict(response.getheaders()), response.read()
                finally:
                    connection.close()
            status, headers, page = request("/")
            assert status == 200 and b"<video" in page and b"/api/recordings" in page
            assert headers["Content-Type"].startswith("text/html")
            control = json.loads(request("/api/recorder/status")[2])
            assert not control["enabled"] and not control["active"]
            assert request("/api/recorder/start", "POST", {"X-Recorder-Control": "1", "Content-Type": "application/x-www-form-urlencoded"})[0] == 409
            status, headers, data = request("/api/recordings")
            rows = json.loads(data)
            assert status == 200 and len(rows) == 2
            assert [r["available"] for r in rows] == [True, False]
            url = rows[0]["url"]
            filtered = request("/api/recordings?from=2026-11-30T10%3A00%3A00Z&to=2026-11-30T10%3A00%3A00Z")
            assert filtered[0] == 200 and len(json.loads(filtered[2])) == 1
            assert json.loads(request("/api/recordings?from=2027-01-01T00:00:00Z")[2]) == []
            assert request("/api/recordings?from=2026-02-30T00:00:00Z")[0] == 400
            assert request("/api/recordings?from=2027-01-01T00:00:00Z&to=2026-01-01T00:00:00Z")[0] == 400
            print("PASS playback page, JSON list, Unicode paths, UTC filtering, missing-file status")

            status, headers, data = request(url)
            assert status == 200 and data == original
            assert headers["Accept-Ranges"] == "bytes"
            assert request(url, "HEAD")[2] == b""
            assert int(request(url, "HEAD")[1]["Content-Length"]) == len(original)
            assert request(url, "HEAD", {"Range": "bytes=0-9"})[0] == 200
            cases = [("bytes=0-99", 0, 99), ("bytes=100-", 100, len(original)-1),
                     ("bytes=-100", len(original)-100, len(original)-1),
                     ("bytes=0-999999999", 0, len(original)-1),
                     ("bytes=-999999999", 0, len(original)-1)]
            for value, start, end in cases:
                status, headers, data = request(url, headers={"Range": value})
                assert status == 206 and data == original[start:end+1]
                assert headers["Content-Range"] == f"bytes {start}-{end}/{len(original)}"
                assert int(headers["Content-Length"]) == len(data)
            for value in ("bytes=999999999-", "bytes=9-2", "bytes=-0", "bytes=0-1,4-5", "bytes=bad"):
                status, headers, _ = request(url, headers={"Range": value})
                assert status == 416 and headers["Content-Range"] == f"bytes */{len(original)}"
            # 通过真实FFmpeg客户端读取/跳转，不仅比较响应文本。
            ffmpeg("-xerror", "-i", f"http://127.0.0.1:{port}" + url, "-f", "null", "-")
            ffmpeg("-ss", "1", "-xerror", "-i", f"http://127.0.0.1:{port}" + url, "-f", "null", "-")
            print("PASS full/HEAD/range/suffix/416 responses and HTTP decode/seek of tail-index MP4")

            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                results = list(pool.map(lambda _: request(url, headers={"Range": "bytes=10-99"}), range(24)))
            assert all(status == 206 and data == original[10:100] for status, _, data in results)
            assert request("/no-such-page")[0] == 404
            assert request(rows[1]["url"])[0] == 404
            assert request(url, "POST")[0] == 405
            for path in ("/media/..%2Foutside.mp4", "/media/%00", "/media/%GG"):
                assert request(path)[0] in (400, 404)
            # 索引之外的文件不可通过猜测文件名下载。
            (folder / "private.mp4").write_bytes(b"private")
            assert request("/media/%E5%BD%95%E5%83%8F%20demo%2Fprivate.mp4")[0] == 404
            outside = root.parent / (root.name + "-outside.mp4")
            outside.write_bytes(b"outside")
            try:
                (folder / "escape.mp4").symlink_to(outside)
                index.write_text(content + "escape.mp4\t2026-11-30T12:00:00Z\t1\t7\t1\n")
                assert len(json.loads(request("/api/recordings")[2])) == 2
                assert request("/media/%E5%BD%95%E5%83%8F%20demo%2Fescape.mp4")[0] == 404
            finally:
                outside.unlink()
            index.write_text(content + "new.mp4\t2026-11-30T13:00:00Z\t1\t1\t1\n")
            assert len(json.loads(request("/api/recordings")[2])) == 3
            index.write_text("broken index\n")
            status, _, data = request("/api/recordings")
            assert status == 400 and "error" in json.loads(data)
            print("PASS concurrent requests, live index refresh, bad methods/paths and indexed-file restriction")
        finally:
            proc.terminate()
            stdout, stderr = proc.communicate(timeout=7)
            assert proc.returncode == 0, stderr
        run(BINARY, root, "bad-port", success=False)
        run(BINARY, root, "8080", "not-an-ip", success=False)
    print("All playback checks passed.")


if __name__ == "__main__":
    main()
