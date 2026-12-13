#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure a tap against changed pixels in a short Android screen recording. Requires av and Pillow."""

import argparse
from collections import deque
import io
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import time
import uuid

import av
from PIL import Image, ImageChops


def timestamps(video):
    # Android screenrecord's Winscope v2 clock is elapsed realtime, in nanoseconds.
    magic = b"#VV1NSC0PET1ME2#"
    pos = video.find(magic)
    if pos == -1:
        raise ValueError("screenrecord supplied no Winscope v2 timestamps")
    pos += len(magic)
    version, _, count = struct.unpack_from("<IqI", video, pos)
    if version != 2 or not 2 <= count <= 4096:
        raise ValueError("invalid screen recording metadata")
    times = struct.unpack_from(f"<{count}Q", video, pos + 16)
    if any(b < a for a, b in zip(times, times[1:])):
        raise ValueError("screen recording timestamps are out of order")
    return times


def fraction_changed(baseline, image, box):
    hist = ImageChops.difference(baseline.crop(box), image.crop(box)).histogram()
    return sum(hist[19:]) / sum(hist)


def measure(video, down, x, y):
    times = timestamps(video)
    if not times[0] < down < times[-1]:
        raise ValueError("tap falls outside the recording")
    before = deque()
    changes = {}
    with av.open(io.BytesIO(video)) as movie:
        count = 0
        for frame in movie.decode(video=0):
            if count >= len(times):
                raise ValueError("more video frames than timestamps")
            stamp = times[count]
            if count == 0:
                first_pts = frame.time
                w, h = frame.width, frame.height
                cx, cy = round(x * w), round(y * h)
                radius = max(1, round(min(w, h) * 0.06))
                boxes = {
                    "tap_region": (max(0, cx - radius), max(0, cy - radius),
                                   min(w, cx + radius), min(h, cy + radius)),
                    "page_body": (w // 12, h // 6, 11 * w // 12, 5 * h // 6),
                }
                changes = {key: [] for key in boxes}
            if abs(frame.time - first_pts - (stamp - times[0]) / 1e9) > 0.005:
                raise ValueError("video timestamps disagree with display metadata")
            count += 1
            if stamp > down + 1_000_000_000:
                continue
            image = frame.to_image().convert("L")
            if stamp < down:
                before.append((stamp, image))
                while len(before) > 1 and before[0][0] < stamp - 400_000_000:
                    before.popleft()
            else:
                for key, box in boxes.items():
                    changes[key].append((stamp, fraction_changed(before[-1][1], image, box)))
    if count != len(times) or not before:
        raise ValueError("screen recording lacks a matching video frame or baseline")
    result = {"recorded_frames": count, "recorded_size": [w, h]}
    for key, values in changes.items():
        if any(fraction_changed(before[-1][1], image, boxes[key]) > 0.025
               for stamp, image in before if stamp >= down - 400_000_000):
            result[key] = {"status": "moving baseline"}
            continue
        previous = before[-1][0]
        result[key] = {"status": "no sustained change in first second"}
        for (stamp, change), (_, following) in zip(values, values[1:]):
            if min(change, following) > 0.04:
                result[key] = {"previous_ms": round((previous - down) / 1e6, 2),
                               "first_changed_ms": round((stamp - down) / 1e6, 2)}
                break
            previous = stamp
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("x", type=int)
    parser.add_argument("y", type=int)
    parser.add_argument("--package", default="dev.idroid.panel")
    parser.add_argument("--serial", default=os.environ.get("ANDROID_SERIAL"))
    parser.add_argument("--display-id", help="physical ID of the default display on a multi-display device")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    adb = ["adb"] + (["-s", args.serial] if args.serial else [])

    def check_focus():
        windows = subprocess.check_output([*adb, "shell", "dumpsys", "window"], text=True)
        if not any("mCurrentFocus=" in line and args.package + "/" in line for line in windows.splitlines()):
            raise ValueError(f"{args.package} is not in the foreground")

    check_focus()
    display = ["-d", args.display_id] if args.display_id else []
    shot = subprocess.check_output([*adb, "exec-out", "screencap", *display, "-p"])
    with Image.open(io.BytesIO(shot)) as image:
        w, h = image.size
    if not (0 <= args.x < w and 0 <= args.y < h):
        parser.error("tap lies outside the display")
    scale = min(384 / min(w, h), 832 / max(w, h))
    size = "x".join(str(max(16, round(n * scale / 16) * 16)) for n in (w, h))
    remote = f"/data/local/tmp/idroid-tap-{uuid.uuid4().hex}.mp4"
    display = ["--display-id", args.display_id] if args.display_id else []
    try:
        with subprocess.Popen([*adb, "shell", "screenrecord", *display, "--size", size,
                               "--bit-rate", "8000000", "--time-limit", "5", remote]) as recorder:
            time.sleep(1)
            if recorder.poll() is not None:
                raise RuntimeError("screen recording ended before the tap")
            check_focus()
            report = subprocess.check_output([*adb, "shell", "am", "instrument", "-w", "-r",
                                              "-e", "gesture", "tap", "-e", "x", str(args.x),
                                              "-e", "y", str(args.y), "dev.idroid.framebench/.Drag"], text=True)
            try:
                status = recorder.wait(timeout=15)
            except subprocess.TimeoutExpired:
                recorder.kill()
                raise
            if status != 0:
                raise RuntimeError("screen recording failed")
        check_focus()
        fields = dict(re.findall(r"INSTRUMENTATION_RESULT: (downElapsedNs|sentElapsedNs|upElapsedNs)=(\d+)", report))
        if len(fields) != 3:
            raise ValueError("installed framebench did not report tap times")
        down = int(fields["downElapsedNs"])
        video = subprocess.check_output([*adb, "exec-out", "cat", remote])
    finally:
        subprocess.run([*adb, "shell", "rm", "-f", remote], check=True)
    result = measure(video, down, args.x / w, args.y / h)
    result["down_injection_return_ms"] = round((int(fields["sentElapsedNs"]) - down) / 1e6, 2)
    result["up_ms"] = round((int(fields["upElapsedNs"]) - down) / 1e6, 2)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
