"""安装固定版本的官方MediaMTX测试依赖；不安装系统服务。仅支持Linux x86_64。"""
import argparse
import hashlib
import io
import platform
import tarfile
import urllib.request
from pathlib import Path

VERSION = "v1.22.0"
SHA256 = "48a22c9e14fce39f7f4fe8082c4a6a02b3e323e245335e30d14bda0a96ed8174"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, help="Use an already downloaded official release archive")
    args = parser.parse_args()
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
        raise SystemExit("Run in x86_64 Ubuntu/WSL")
    url = f"https://github.com/bluenviron/mediamtx/releases/download/{VERSION}/mediamtx_{VERSION}_linux_amd64.tar.gz"
    # 下载和校验都完成后才替换可执行文件，不直接解压归档中的任意路径。
    if args.archive:
        with args.archive.open("rb") as archive:
            data = archive.read(64 * 1024 * 1024 + 1)
    else:
        with urllib.request.urlopen(url, timeout=60) as response:
            data = response.read(64 * 1024 * 1024 + 1)
    if len(data) > 64 * 1024 * 1024 or hashlib.sha256(data).hexdigest() != SHA256:
        raise SystemExit("MediaMTX archive checksum mismatch")
    destination = Path(__file__).resolve().parents[1] / ".tools/mediamtx"
    destination.parent.mkdir(exist_ok=True)
    with tarfile.open(fileobj=io.BytesIO(data)) as archive:
        member = archive.getmember("mediamtx")
        if not member.isfile():
            raise SystemExit("Invalid executable in archive")
        content = archive.extractfile(member).read()
    temporary = destination.with_suffix(".download")
    temporary.write_bytes(content)
    temporary.chmod(0o755)
    temporary.replace(destination)
    print(f"Installed MediaMTX {VERSION}: {destination}")


if __name__ == "__main__":
    main()
