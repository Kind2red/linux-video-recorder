"""历史查询的时间边界、跨目录排序、丢失文件、索引损坏及参数校验。"""
import csv
import io
import tempfile
from pathlib import Path
from test_remux import run

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build/video_history"
HEADER = "file\tstarted_utc\tduration_us\tbytes\tpackets\n"


def query(root, *options):
    return list(csv.DictReader(io.StringIO(run(BINARY, root, *options).stdout), delimiter="\t"))


def main():
    with tempfile.TemporaryDirectory(dir=ROOT / "build") as tmp:
        root = Path(tmp)
        early, later = root / "early", root / "later"
        early.mkdir(); later.mkdir()
        (early / "first.mp4").write_bytes(b"fixture")
        (early / "index.tsv").write_text(HEADER + "first.mp4\t2026-11-30T09:00:00Z\t1500000\t7\t10\n")
        (later / "index.tsv").write_text(HEADER + "second.mp4\t2026-11-30T10:00:00Z\t2000000\t8\t20\n")
        rows = query(root)
        assert [r["started_utc"] for r in rows] == ["2026-11-30T09:00:00Z", "2026-11-30T10:00:00Z"]
        assert [r["status"] for r in rows] == ["available", "missing"]
        assert rows[0]["duration_seconds"] == "1.500"
        assert Path(rows[0]["path"]) == early / "first.mp4"
        assert len(query(early)) == 1
        assert len(query(root, "--from", "2026-11-30T10:00:00Z", "--to", "2026-11-30T10:00:00Z")) == 1
        assert not query(root, "--from", "2026-12-01T00:00:00Z")
        print("PASS recursive history, start-time inclusive bounds, sorting, absolute paths, missing file status")
        for args in [("--from", "2026-02-30T00:00:00Z"), ("--to", "tomorrow"),
                     ("--from",), ("--unknown", "x"),
                     ("--from", "2027-01-01T00:00:00Z", "--to", "2026-01-01T00:00:00Z"),
                     ("--to", "2026-01-01T00:00:00Z", "--to", "2026-01-01T00:00:00Z")]:
            run(BINARY, root, *args, success=False)
        run(BINARY, root / "absent", success=False)
        empty = root / "empty"; empty.mkdir()
        run(BINARY, empty, success=False)
        # 损坏索引不能被悄悄当作空历史，也不输出半份查询结果。
        for content in ("bad header\n", HEADER + "broken row\n",
                        HEADER + "../escape.mp4\t2026-11-30T09:00:00Z\t1\t1\t1\n",
                        HEADER + "x.mp4\t2026-11-30T09:00:00Z\t-1\t1\t1\n"):
            (later / "index.tsv").write_text(content)
            result = run(BINARY, root, success=False)
            assert not result.stdout
        print("PASS invalid arguments, invalid calendar date, missing index, malformed and unsafe rows")
    print("All history checks passed.")


if __name__ == "__main__":
    main()
