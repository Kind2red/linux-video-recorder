"""Integration checks using generated media; run after building video_copy."""
import hashlib
import json
import resource
import signal
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BINARY = ROOT / "build" / "video_copy"


def run(*args, success=True):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if success and result.returncode != 0:
        raise AssertionError(result.stderr)
    if not success and result.returncode == 0:
        raise AssertionError("Expected failure: " + str(args))
    return result


def ffmpeg(*args):
    return run("ffmpeg", "-hide_banner", "-loglevel", "error", *args)


def inspect(path):
    return json.loads(run(
        "ffprobe", "-v", "error", "-show_streams", "-show_format", "-show_packets",
        "-show_data_hash", "sha256", "-of", "json", path).stdout)


def assert_media_equal(source, destination):
    before, after = inspect(source), inspect(destination)
    streams_before = [s for s in before["streams"] if s["codec_type"] in ("video", "audio")]
    streams_after = after["streams"]
    assert len(streams_before) == len(streams_after)
    assert abs(float(before["format"]["duration"]) - float(after["format"]["duration"])) < 0.15
    for old, new in zip(streams_before, streams_after):
        assert old["codec_type"] == new["codec_type"]
        assert old["codec_name"] == new["codec_name"]
        for field in ("width", "height", "sample_rate", "channels"):
            assert old.get(field) == new.get(field)
        old_packets = [p for p in before["packets"] if p["stream_index"] == old["index"]]
        new_packets = [p for p in after["packets"] if p["stream_index"] == new["index"]]
        assert [p["data_hash"] for p in old_packets] == [p["data_hash"] for p in new_packets]
        for left, right in zip(old_packets, new_packets):
            for field in ("pts_time", "dts_time"):
                if field in left and field in right:
                    assert abs(float(left[field]) - float(right[field])) < 0.003
    ffmpeg("-xerror", "-i", destination, "-map", "0:v", "-map", "0:a?", "-f", "null", "-")


def main():
    with tempfile.TemporaryDirectory(prefix="remux-", dir=ROOT / "build") as temporary:
        folder = Path(temporary)
        video = folder / "video.mp4"
        ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25", "-t", "2",
               "-c:v", "mpeg4", "-pix_fmt", "yuv420p", video)
        output = folder / "copied.mp4"
        run(BINARY, video, output)
        assert_media_equal(video, output)
        print("PASS video-only: codec, timestamps, packet hashes and decoding")

        av = folder / "audio-first.mp4"
        ffmpeg("-f", "lavfi", "-i", "testsrc=size=160x120:rate=25",
               "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
               "-map", "1:a", "-map", "0:v", "-t", "2", "-c:a", "aac",
               "-c:v", "mpeg4", "-bf", "2", "-pix_fmt", "yuv420p", av)
        av_output = folder / "av-copy.mp4"
        run(BINARY, av, av_output)
        assert_media_equal(av, av_output)
        print("PASS audio-first input with B-frames: audio/video preserved")

        subtitle = folder / "subtitle.srt"
        subtitle.write_text("1\n00:00:00,000 --> 00:00:01,000\nTest\n", encoding="utf-8")
        mixed = folder / "subtitle-first.mkv"
        ffmpeg("-i", subtitle, "-i", video, "-map", "0:s", "-map", "1:v",
               "-c", "copy", mixed)
        mapped = folder / "mapped.mp4"
        run(BINARY, mixed, mapped)
        assert_media_equal(mixed, mapped)
        print("PASS unsupported subtitle stream skipped; video index remapped")

        digest = hashlib.sha256(video.read_bytes()).hexdigest()
        run(BINARY, video, video, success=False)
        assert hashlib.sha256(video.read_bytes()).hexdigest() == digest
        marker = folder / "existing.mp4"
        marker.write_bytes(b"KEEP THIS FILE")
        run(BINARY, video, marker, success=False)
        assert marker.read_bytes() == b"KEEP THIS FILE"
        print("PASS source and existing output are never overwritten")

        run(BINARY, success=False)
        run(BINARY, folder / "missing.mp4", folder / "missing-out.mp4", success=False)
        run(BINARY, video, folder / "absent" / "copy.mp4", success=False)
        run(BINARY, video, folder / "unsupported.xyz", success=False)
        broken = folder / "invalid.mp4"
        broken.write_bytes(b"not a media file")
        run(BINARY, broken, folder / "broken-out.mp4", success=False)
        assert not (folder / "broken-out.mp4").exists()
        print("PASS invalid arguments, input, directory and format")

        audio = folder / "audio.wav"
        ffmpeg("-f", "lavfi", "-i", "sine=duration=1", audio)
        run(BINARY, audio, folder / "audio-out.mp4", success=False)
        assert not (folder / "audio-out.mp4").exists()
        print("PASS audio-only input rejected")

        # Force a real output I/O failure without filling the user's disk.
        failed_output = folder / "write-failure.mp4"
        def limit_file_size():
            resource.setrlimit(resource.RLIMIT_FSIZE, (1024, 1024))
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
        failure = subprocess.run([str(BINARY), str(video), str(failed_output)],
                                 capture_output=True, text=True,
                                 preexec_fn=limit_file_size)
        assert failure.returncode != 0
        assert not failed_output.exists()
        assert not list(folder.glob("*.part-*"))
        print("PASS output I/O failure cleans temporary output and does not publish a file")
    print("All remux integration checks passed.")


if __name__ == "__main__":
    try:
        main()
    except (AssertionError, OSError) as error:
        print("FAIL:", error, file=sys.stderr)
        raise
