#!/usr/bin/env python3
"""Prebuilt-frame throughput sender for the native helper.

The protocol self-test builds every frame in Python and therefore cannot
measure pipeline throughput at 4K (section 3.2 of the 4K60 plan, retained in
the project history).
This harness builds one prebuilt frame, sends it repeatedly with separate
header/payload ``sendall`` calls (the same shape as the mod's AsyncIpc), and
reports the helper's own receive timing.

It launches a real helper against the bundled AMF ffmpeg by default:

    ./scripts/helper-throughput.py --width 3840 --height 2160 --frames 240
    ./scripts/helper-throughput.py --pattern zero --frames 240

Use ``--helper``/``--ffmpeg``/``--amf-dir`` to point at a different build, and
``--flatpak`` to run the helper inside the configured Bottles sandbox.

The printed ``receive`` fps comes from the helper's ``--debug-timing`` line and
excludes startup, finalization, and muxing. Treat synthetic content as a
pipeline ceiling: confirm real gameplay numbers with the DEGAUSS protocol in
docs/TESTING.md.
"""

import argparse
import os
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import time

MAGIC = 0x57415231
VERSION = 14
CODEC_AV1 = 2
FINAL_FRAME_INDEX = 0xFFFFFFFF
STATUS_MAGIC = 0x57415354

# magic, version, token, width, height, fps, quality, gop, audio rate,
# audio channels, preset, pre-encode(reserved off), caq, motion boost, reserved
HANDSHAKE_FMT = "<IIQ" + "I" * 8 + "BBB1s"
FRAME_FMT = "<II"
FINISH_REQUEST_FMT = "<IQ"
ACK_FMT = "<B3sI1024s"
FINAL_FMT = "<IB3sIiI256sI1024s"


def repo_root() -> str:
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def bottle_drive_c() -> str:
    bottles = os.environ.get(
        "BOTTLES_DATA",
        os.path.join(os.path.expanduser("~"), ".var/app/com.usebottles.bottles/data/bottles"),
    )
    bottle = os.environ.get("BOTTLE_PATH", "Geometry-Dash")
    return os.path.join(bottles, "bottles", bottle, "drive_c")


def default_workdir() -> str:
    # The Flatpak sandbox has a private /tmp and hidden ~/.cache, so keep
    # artifacts under the bottle's drive_c, which both peers can see.
    drive_c = bottle_drive_c()
    if os.path.isdir(drive_c):
        return os.path.join(drive_c, "chromarecorder-throughput")
    return os.path.join(os.path.expanduser("~"), ".cache", "chromarecorder-throughput")


def pick_ports() -> tuple[int, int]:
    sockets = []
    ports = []
    for _ in range(2):
        sock = socket.socket()
        sock.bind(("127.0.0.1", 0))
        sockets.append(sock)
        ports.append(sock.getsockname()[1])
    for sock in sockets:
        sock.close()
    return ports[0], ports[1]


def connect_with_retry(port: int, timeout: float) -> socket.socket:
    deadline = time.monotonic() + timeout
    last_error = None
    while time.monotonic() < deadline:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=timeout)
        except OSError as exc:
            last_error = exc
            time.sleep(0.05)
    raise SystemExit(f"could not connect to helper on port {port}: {last_error}")


def recv_exact(sock: socket.socket, length: int) -> bytes:
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise SystemExit(f"helper closed after {len(data)} of {length} bytes")
        data.extend(chunk)
    return bytes(data)


def frame_size(width: int, height: int) -> int:
    return width * height * 3 // 2


def build_frame(width: int, height: int, pattern: str) -> bytes:
    size = frame_size(width, height)
    if pattern == "zero":
        return bytes(size)
    if pattern == "noise":
        return random.Random(0x4B3630).randbytes(size)
    # Cheap vertical stripes in Y, neutral chroma (128) in UV.
    y_row = bytes(((x * 3) & 0xFF) for x in range(width))
    return y_row * height + bytes((128,)) * (width * height // 2)


def tail(path: str, lines: int = 40) -> str:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            return "".join(handle.readlines()[-lines:])
    except OSError:
        return ""


def ffprobe_summary(path: str) -> str:
    if not shutil.which("ffprobe"):
        return ""
    try:
        out = subprocess.run(
            [
                "ffprobe", "-v", "error",
                "-show_entries", "stream=codec_name,width,height,nb_frames,bit_rate",
                "-show_entries", "format=duration,size,bit_rate",
                "-of", "default=nw=1",
                path,
            ],
            check=False, capture_output=True, text=True, timeout=120,
        ).stdout
    except OSError:
        return ""
    return out.strip()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--helper", default=None,
                        help="defaults to helper/bin, or a fresh copy staged "
                             "in the workdir with --flatpak")
    parser.add_argument("--ffmpeg", default=None,
                        help="defaults to helper/bin/chromarecorder-ffmpeg")
    parser.add_argument("--amf-dir", default=None,
                        help="defaults to the ffmpeg binary's directory")
    parser.add_argument("--flatpak", action="store_true",
                        help="run the helper through the configured Bottles bottle")
    parser.add_argument("--width", type=int, default=3840)
    parser.add_argument("--height", type=int, default=2160)
    parser.add_argument("--fps", type=int, default=60)
    parser.add_argument("--frames", type=int, default=240)
    parser.add_argument("--quality", type=int, default=23)
    parser.add_argument("--gop", type=int, default=120)
    parser.add_argument("--preset", type=int, default=1)
    parser.add_argument("--caq", type=int, default=1)
    parser.add_argument("--motion-quality-boost", type=int, default=1)
    parser.add_argument("--pattern", choices=["stripes", "noise", "zero"], default="stripes")
    parser.add_argument("--workdir", default=None,
                        help="where the temporary output/log files are kept "
                             "(default: <bottle>/drive_c/chromarecorder-throughput)")
    parser.add_argument("--token", type=int, default=123456789)
    parser.add_argument("--timeout", type=float, default=180.0,
                        help="helper connect/finalize timeout in seconds")
    args = parser.parse_args()

    if args.frames <= 0:
        raise SystemExit("--frames must be positive")
    if args.workdir is None:
        args.workdir = default_workdir()
    os.makedirs(args.workdir, exist_ok=True)
    if args.helper is None:
        built = os.path.join(repo_root(), "helper/bin/chromarecorder-helper")
        if args.flatpak:
            # The sandbox cannot reliably see helper/bin, so stage a fresh
            # copy in the workdir (a drive_c path by default) every run.
            staged = os.path.join(args.workdir, "chromarecorder-helper")
            if not os.path.isfile(built) or not os.access(built, os.X_OK):
                raise SystemExit(f"helper is missing or not executable: {built} "
                                 "(run ./container/build-helper.sh first)")
            shutil.copy2(built, staged)
            os.chmod(staged, 0o755)
            args.helper = staged
        else:
            args.helper = built
    if not os.path.isfile(args.helper) or not os.access(args.helper, os.X_OK):
        raise SystemExit(f"helper is missing or not executable: {args.helper}")
    if args.ffmpeg is None:
        args.ffmpeg = os.path.join(repo_root(), "helper/bin/chromarecorder-ffmpeg")
    if args.flatpak:
        # Stage the bundled ffmpeg + AMF runtime next to the staged helper.
        for name in ("chromarecorder-ffmpeg", "libamfrt64.so.1", "libamdenc64.so"):
            src = os.path.join(repo_root(), "helper/bin", name)
            if not os.path.isfile(src):
                raise SystemExit(f"bundled {name} is missing at {src} "
                                 "(run ./container/build-ffmpeg.sh first)")
            dst = os.path.join(args.workdir, name)
            shutil.copy2(src, dst)
            if name == "chromarecorder-ffmpeg":
                os.chmod(dst, 0o755)
                args.ffmpeg = dst
        args.amf_dir = args.workdir
    elif args.amf_dir is None:
        args.amf_dir = os.path.dirname(os.path.abspath(args.ffmpeg))

    stamp = time.strftime("%Y%m%d-%H%M%S")
    stem = f"throughput-{stamp}-{args.width}x{args.height}-{args.frames}f"
    output = os.path.join(args.workdir, stem + ".mp4")
    helper_log = os.path.join(args.workdir, stem + ".helper.log")
    port, audio_port = pick_ports()

    helper_cmd = [args.helper]
    if args.flatpak:
        session = os.environ.get("BOTTLE_APP_ID", "com.usebottles.bottles")
        helper_cmd = ["flatpak", "run", f"--command={args.helper}", session]
    helper_cmd += [
        "--port", str(port), "--audio-port", str(audio_port),
        "--token", str(args.token),
        "--width", str(args.width), "--height", str(args.height),
        "--fps", str(args.fps), "--codec", str(CODEC_AV1),
        "--quality", str(args.quality), "--gop", str(args.gop),
        "--preset", str(args.preset),
        "--caq", str(args.caq),
        "--motion-quality-boost", str(args.motion_quality_boost),
        "--output", output, "--ffmpeg", args.ffmpeg,
        "--log", helper_log, "--debug-timing",
    ]
    if args.amf_dir:
        helper_cmd += ["--amf-dir", args.amf_dir]

    print(f"helper: {args.helper}")
    print(f"frame:  {args.width}x{args.height} {args.pattern} nv12 "
          f"({frame_size(args.width, args.height)} bytes), {args.frames} frames")
    log_handle = open(helper_log + ".stdout", "w", encoding="utf-8")
    started = time.monotonic()
    proc = subprocess.Popen(helper_cmd, stdout=log_handle, stderr=subprocess.STDOUT)
    try:
        sock = connect_with_retry(port, min(args.timeout, 30.0))
        handshake = struct.pack(
            HANDSHAKE_FMT,
            MAGIC, VERSION, args.token,
            args.width, args.height, args.fps,
            args.quality, args.gop,
            0, 0,  # audio disabled so the harness measures video only
            args.preset, 0, args.caq,
            args.motion_quality_boost, b"\0",
        )
        sock.sendall(handshake)
        accepted, _, path_length, ack_path = struct.unpack(
            ACK_FMT, recv_exact(sock, struct.calcsize(ACK_FMT))
        )
        if accepted != 1:
            raise SystemExit("helper rejected the handshake")
        actual_output = ack_path[:path_length].decode("utf-8", "replace")

        frame = build_frame(args.width, args.height, args.pattern)
        payload_size = len(frame)
        send_start = time.monotonic()
        last_report = send_start
        for index in range(args.frames):
            # Separate header/payload calls mirror IpcClient::sendFrame.
            sock.sendall(struct.pack(FRAME_FMT, payload_size, index))
            sock.sendall(frame)
            now = time.monotonic()
            if now - last_report >= 2.0:
                done = index + 1
                print(f"  sent {done}/{args.frames} "
                      f"({done / (now - send_start):.2f} fps sender-side)",
                      flush=True)
                last_report = now
        send_seconds = time.monotonic() - send_start

        finish = struct.pack(FINISH_REQUEST_FMT, args.frames, 0)
        sock.sendall(struct.pack(FRAME_FMT, len(finish), FINAL_FRAME_INDEX) + finish)
        final = struct.unpack(FINAL_FMT, recv_exact(sock, struct.calcsize(FINAL_FMT)))
        magic, ok, _, frames, ffmpeg_exit, reason_length, reason, final_path_length, final_path_bytes = final
        if magic != STATUS_MAGIC:
            raise SystemExit(f"invalid final status magic: {magic:#x}")
        reason_text = reason[:reason_length].decode("utf-8", "replace")
        final_path = final_path_bytes[:final_path_length].decode("utf-8", "replace")
        sock.close()

        try:
            proc.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            raise SystemExit("helper did not exit after FINAL")

        log_text = tail(helper_log) + tail(helper_log + ".stdout")
        match = re.search(r"receive=([0-9.]+) ms", log_text)
        if match is None:
            print(log_text, file=sys.stderr)
            raise SystemExit("helper timing line not found; see " + helper_log)

        receive_seconds = float(match.group(1)) / 1000.0
        print()
        print(f"receive: {match.group(1)} ms -> {args.frames / receive_seconds:.2f} fps "
              f"(helper timing line)")
        print(f"sender:  {send_seconds * 1000.0:.2f} ms -> {args.frames / send_seconds:.2f} fps "
              f"(first frame send -> last frame send)")
        print(f"wall:    {time.monotonic() - started:.2f} s (launch -> helper exit)")
        print(f"result:  ok={bool(ok)} frames={frames} ffmpeg_exit={ffmpeg_exit}"
              + (f" reason={reason_text}" if reason_text else ""))
        print(f"output:  {final_path or actual_output}")
        summary = ffprobe_summary(final_path or actual_output)
        if summary:
            print("ffprobe:")
            for line in summary.splitlines():
                print("  " + line)
        print(f"log:     {helper_log}")
        return 0 if ok and frames == args.frames and ffmpeg_exit == 0 else 1
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log_handle.close()


if __name__ == "__main__":
    sys.exit(main())
