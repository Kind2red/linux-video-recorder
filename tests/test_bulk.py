"""仅对临时生成的文件测试批量删除、ZIP字节/CRC和边界，不使用samples。"""
import http.client
import io
import json
import os
import select
import subprocess
import tempfile
import urllib.parse
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = "file\tstarted_utc\tduration_us\tbytes\tpackets\n"


def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as temporary:
        root = Path(temporary)
        originals = {"one/shared.mp4": b"A" * 9001, "two/shared.mp4": b"B" * 9003,
                     "中文 空格/录像.mp4": bytes(range(256)) * 1000}
        for relative, data in originals.items():
            path = root / relative; path.parent.mkdir(exist_ok=True); path.write_bytes(data)
            (path.parent / "index.tsv").write_text(HEADER + f"{path.name}\t2026-12-01T10:00:00Z\t1000000\t{len(data)}\t25\n", encoding="utf-8")
        missing = root / "missing"; missing.mkdir()
        (missing / "index.tsv").write_text(HEADER + "absent.mp4\t2026-12-01T10:00:00Z\t1\t1\t1\n")
        proc = subprocess.Popen([str(ROOT / "build/video_serve"), str(root), "0"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            assert select.select([proc.stdout], [], [], 5)[0]
            port = int(proc.stdout.readline().split(":")[-1].split("/")[0])
            def request(path, method="GET", body=None, protected=True, origin=None):
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
                headers = {"Content-Type": "application/x-www-form-urlencoded"}
                if protected: headers["X-Recorder-Control"] = "1"
                if origin: headers["Origin"] = origin
                try:
                    connection.request(method, path, body, headers)
                    response = connection.getresponse()
                    return response.status, dict(response.getheaders()), response.read()
                finally: connection.close()
            def rows():
                return {urllib.parse.unquote(row["url"][7:]): row for row in json.loads(request("/api/recordings")[2])}
            def body_for(selected):
                return urllib.parse.urlencode([(key, value) for path, version in selected for key, value in (("file", path), ("version", version))])
            def post(kind, selected, **kwargs):
                return request("/api/recordings/" + kind + "-batch", "POST", body_for(selected), **kwargs)
            initial = rows()
            selected = [(path, initial[path]["version"]) for path in originals]
            assert post("download", selected, protected=False)[0] == 403
            assert post("delete", selected, origin="http://other.invalid")[0] == 403
            assert request("/api/recordings/delete-batch")[0] == 405
            for entries in ([], [selected[0], selected[0]], [selected[0], ("../escape.mp4", "missing")],
                            [("one/not-indexed.mp4", "missing")], [("one\\shared.mp4", "missing")]):
                assert post("delete", entries)[0] == 400
                assert all((root / path).exists() for path in originals)
            stale = [selected[0], (selected[1][0], "stale")]
            assert post("delete", stale)[0] == 409
            assert all((root / path).exists() for path in originals)
            assert post("download", [("missing/absent.mp4", "missing")])[0] == 409
            fifo_folder = root / "fifo"; fifo_folder.mkdir()
            os.mkfifo(fifo_folder / "pipe.mp4")
            (fifo_folder / "index.tsv").write_text(HEADER + "pipe.mp4\t2026-12-01T10:00:00Z\t1\t1\t1\n")
            assert post("download", [("fifo/pipe.mp4", "missing")])[0] == 409
            (fifo_folder / "pipe.mp4").unlink(); (fifo_folder / "index.tsv").unlink(); fifo_folder.rmdir()
            print("PASS preflight rejects stale/unsafe/duplicate/empty/nonregular selections without deleting any file")

            # 两份待下载包的容量限制，以及一次性下载令牌。
            tickets = []
            for _ in range(2):
                code, _, data = post("download", selected)
                assert code == 200, data
                tickets.append(json.loads(data))
            assert post("download", selected)[0] == 409
            for ticket in tickets:
                assert request(ticket["url"], "HEAD")[0] == 405
                code, headers, data = request(ticket["url"])
                assert code == 200 and headers["Content-Type"] == "application/zip"
                assert "attachment" in headers["Content-Disposition"]
                assert int(headers["Content-Length"]) == len(data) == ticket["bytes"]
                with zipfile.ZipFile(io.BytesIO(data)) as archive:
                    assert archive.testzip() is None
                    assert set(archive.namelist()) == set(originals)
                    for path, content in originals.items(): assert archive.read(path) == content
                assert request(ticket["url"])[0] == 404
            assert all((root / path).read_bytes() == content for path, content in originals.items())
            print("PASS ZIP CRC/content, Unicode names, same basenames in separate directories, ticket limits and one-time download")

            # 大小上限在读取稀疏文件之前检查，不实际写入或读取1GiB数据。
            big = root / "large"; big.mkdir()
            with (big / "huge.mp4").open("wb") as file: file.truncate(1024**3 + 1)
            (big / "index.tsv").write_text(HEADER + f"huge.mp4\t2026-12-01T10:00:00Z\t1\t{1024**3+1}\t1\n")
            current = rows()
            assert post("download", [("large/huge.mp4", current["large/huge.mp4"]["version"])])[0] == 400
            many = root / "many"; many.mkdir()
            entries = []
            for number in range(101):
                name = f"{number}.mp4"; (many / name).write_bytes(b"x")
                entries.append(f"{name}\t2026-12-01T10:00:00Z\t1\t1\t1\n")
            (many / "index.tsv").write_text(HEADER + "".join(entries))
            current = rows()
            many_selected = [(f"many/{n}.mp4", current[f"many/{n}.mp4"]["version"]) for n in range(101)]
            assert post("delete", many_selected)[0] == 400
            assert len(list(many.glob("*.mp4"))) == 101
            print("PASS 1GiB archive and 100-item selection limits")

            # 预检通过后，某条标记目录不可写/不安全：逐项返回成功与失败，不伪装成整批成功。
            (root / "two/.recording-deletions").write_bytes(b"not a directory")
            code, _, data = post("delete", [selected[0], selected[1]])
            result = json.loads(data)
            assert code == 200 and result["deleted_count"] == 1 and result["failed_count"] == 1
            assert not (root / selected[0][0]).exists() and (root / selected[1][0]).exists()
            assert any(not item["deleted"] and "error" in item for item in result["results"])
            (root / "two/.recording-deletions").unlink()
            code, _, data = post("delete", [selected[1], selected[2], ("missing/absent.mp4", "missing")])
            assert code == 200 and json.loads(data)["deleted_count"] == 3
            remaining = rows()
            assert not any(path in remaining for path in originals)
            assert "missing/absent.mp4" not in remaining
            assert post("delete", [selected[0]])[0] == 200
            print("PASS partial failure report, retries, missing-row cleanup and history updates")
        finally:
            proc.terminate(); proc.communicate(timeout=7)
            assert proc.returncode == 0
    print("All bulk checks passed.")


if __name__ == "__main__": main()
