#!/usr/bin/env python3
"""Convert Magic Lantern raw clips (.MLV) from a Canon 7D Mark II to MP4.

Examples:
  mlv2mp4.py M13-2358.MLV                  convert one clip
  mlv2mp4.py /path/to/card/*.MLV -o out    convert several into the folder "out"
  mlv2mp4.py clip.MLV --preview            save one picture, to check the look first
  mlv2mp4.py clip.MLV --ev 0.5             half a stop brighter than automatic
  mlv2mp4.py clip.MLV --wb camera          use the camera's own white balance
  mlv2mp4.py clip.MLV --wb 1.6,2.4         set the red and blue gains yourself
  mlv2mp4.py clip.MLV --prores             ProRes .mov, better for editing
  mlv2mp4.py clip.MLV --audio MVI_0042.MOV add the sound of Canon's video (H.264 proxy)
  mlv2mp4.py clip.MLV --audio MVI_0042.MOV --audio-start 1.25
                                           sync by hand: the moment in the MOV that
                                           matches the first raw frame, in seconds

The original clips are only read, never changed.
Needs: python, numpy, dcraw, ffmpeg.
"""
import argparse
import collections
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

try:
    import numpy as np
except ImportError:
    sys.exit("numpy is missing. On Arch: sudo pacman -S python-numpy")

STANDARD_FPS = [(24000, 1001), (24, 1), (25, 1), (30000, 1001), (30, 1),
                (50, 1), (60000, 1001), (60, 1)]

# The 7D2 records black strips next to the picture: raw width -> picture columns.
# 1984: up to test16; 1856: newer builds leave most of the left strip out.
PICTURE_COLUMNS = {1984: (144, 1976), 1856: (16, 1848)}

MARGIN = 4


class ClipError(Exception):
    pass


class Clip:
    def __init__(self, path):
        self.path = path
        self.frames = {}        # frame number -> (file, offset of image data)
        self.times = {}         # frame number -> microseconds
        self.wb = None
        self.header_fps = None
        self.width = None
        self.canon_start_us = None   # H.264 proxy: when Canon started recording, on this clip's clock

        self.parts = [path]
        # long recordings continue in .M00, .M01, ...
        stem = os.path.splitext(path)[0]
        for i in range(100):
            part = f"{stem}.M{i:02d}"
            if not os.path.exists(part):
                break
            self.parts.append(part)
        for part in self.parts:
            self._read_part(part)

        if self.width is None or not self.frames:
            raise ClipError("no video frames found")

        self.numbers = sorted(self.frames)
        self.fps = self._find_fps()

    def _read_part(self, part):
        size = os.path.getsize(part)
        with open(part, "rb") as f:
            if f.read(4) != b"MLVI":
                raise ClipError(f"{os.path.basename(part)} is not an MLV file")
            pos = 0
            while pos + 16 <= size:
                f.seek(pos)
                head = f.read(256)
                kind = head[:4]
                length = struct.unpack_from("<I", head, 4)[0]
                if length < 16 or pos + length > size:
                    print("  warning: the file is cut off, using the frames before that")
                    break
                if kind == b"MLVI":
                    video_class = struct.unpack_from("<H", head, 32)[0]
                    num, den = struct.unpack_from("<II", head, 44)
                    if video_class != 1:
                        raise ClipError("compressed raw is not supported, only uncompressed 14-bit")
                    if num and den:
                        self.header_fps = num / den
                elif kind == b"RAWI":
                    self.width, self.height = struct.unpack_from("<HH", head, 16)
                    info = struct.unpack_from("<9i", head, 20)
                    bits, self.black, self.white = info[6:9]
                    self.matrix = struct.unpack_from("<18i", head, 20 + 22 * 4)
                    if bits != 14:
                        raise ClipError(f"{bits}-bit raw is not supported, only 14-bit")
                    self.frame_bytes = self.width * self.height * 14 // 8
                elif kind == b"WBAL":
                    r, g, b = struct.unpack_from("<3I", head, 24)
                    if r and g and b:
                        self.wb = (g / r, g / b)
                elif kind == b"INFO":
                    text = head[16:min(length, 256)].split(b"\0")[0].decode("ascii", "replace")
                    found = re.search(r"canon_rec_started_us=(-?\d+)", text)
                    if found:
                        self.canon_start_us = int(found.group(1))
                elif kind == b"VIDF":
                    time, number = struct.unpack_from("<QI", head, 8)
                    space = struct.unpack_from("<I", head, 28)[0]
                    if self.width and 32 + space + self.frame_bytes <= length:
                        self.frames[number] = (part, pos + 32 + space)
                        self.times[number] = time
                pos += length

    def _find_fps(self):
        """The header is slightly off; the time stamps of the frames are accurate."""
        first, last = self.numbers[0], self.numbers[-1]
        seconds = (self.times[last] - self.times[first]) / 1e6
        fps = (last - first) / seconds if last - first >= 24 and seconds > 0 else self.header_fps
        if not fps:
            raise ClipError("could not find the frame rate")
        best = min(STANDARD_FPS, key=lambda s: abs(s[0] / s[1] - fps))
        if abs(best[0] / best[1] - fps) / fps < 0.005:
            return best
        return round(fps * 1000), 1000

    def picture_columns(self, raw):
        """Skip the black strips, but only if they are really there."""
        if self.width in PICTURE_COLUMNS:
            a, b = PICTURE_COLUMNS[self.width]
            if np.median(raw[:, a // 4:a - a // 4]) < self.black + 20:
                return a, b
        return 0, self.width & ~1

    def read(self, number):
        """One frame as 14-bit sensor values."""
        path, offset = self.frames[number]
        with open(path, "rb") as f:
            f.seek(offset)
            data = f.read(self.frame_bytes)
        return unpack14(data).reshape(self.height, self.width)

    def thumb(self, number, step=8):
        """Every step-th row of a frame, cheaper than read(); for brightness only."""
        path, offset = self.frames[number]
        with open(path, "rb") as f:
            f.seek(offset)
            data = f.read(self.frame_bytes)
        row = self.width * 14 // 8
        if self.width % 8:
            return self.read(number)[::step]
        rows = np.frombuffer(data, np.uint8)[:row * self.height].reshape(self.height, row)[::step]
        return unpack14(rows.tobytes()).reshape(len(rows), self.width)


def unpack14(data):
    """Canon's packed 14-bit data: 8 pixels in 7 little-endian words."""
    words = np.frombuffer(data, "<u2").reshape(-1, 7).astype(np.uint32)
    pixels = np.empty((len(words), 8), np.uint16)
    pixels[:, 0] = words[:, 0] >> 2
    for i in range(1, 7):
        high = (words[:, i - 1] & ((1 << (2 * i)) - 1)) << (14 - 2 * i)
        pixels[:, i] = high | (words[:, i] >> (2 + 2 * i))
    pixels[:, 7] = words[:, 6] & 0x3FFF
    return pixels.ravel()


def fix_dead_pixels(raw):
    """The camera stores dead pixels as exactly 0 (real black is about 2047).
    Rebuild them from neighbours of the same colour, along the smoothest direction."""
    dead = raw == 0
    if not dead.any():
        return raw
    y, x = np.nonzero(dead)
    m = MARGIN
    padded = np.pad(raw, m, mode="reflect").astype(np.float32)
    bad = np.pad(dead, m, constant_values=True)
    y, x = y + m, x + m
    best = np.full(len(y), np.inf, np.float32)
    value = np.zeros(len(y), np.float32)
    for dy, dx in ((0, 2), (2, 0), (2, 2), (2, -2)):
        a, b = padded[y - dy, x - dx], padded[y + dy, x + dx]
        bad_a, bad_b = bad[y - dy, x - dx], bad[y + dy, x + dx]
        hy, hx = dy // 2, dx // 2
        cost = abs(a - b) + abs(padded[y - hy, x - hx] - padded[y + hy, x + hx])
        cost = cost + 1e5 * (bad_a.astype(int) + bad_b)
        guess = np.where(bad_a & ~bad_b, b, np.where(bad_b & ~bad_a, a, (a + b) / 2))
        better = cost < best
        best[better] = cost[better]
        value[better] = guess[better]
    raw = raw.copy()
    raw[y - m, x - m] = np.rint(value)
    return raw


def write_dng(path, raw, clip):
    """Minimal DNG file, so that dcraw can process the frame."""
    height, width = raw.shape
    data = raw.astype("<u2").tobytes()
    name = b"Canon EOS 7D Mark II\0"
    matrix = struct.pack("<18i", *clip.matrix)
    BYTE, TEXT, SHORT, LONG, SRATIONAL = 1, 2, 3, 4, 10

    def tags(data_offset):
        return [
            (254, LONG, [0]), (256, LONG, [width]), (257, LONG, [height]),
            (258, SHORT, [16]), (259, SHORT, [1]), (262, SHORT, [32803]),
            (271, TEXT, b"Canon\0"), (272, TEXT, name), (273, LONG, [data_offset]),
            (274, SHORT, [1]), (277, SHORT, [1]), (278, LONG, [height]),
            (279, LONG, [len(data)]), (284, SHORT, [1]),
            (33421, SHORT, [2, 2]), (33422, BYTE, bytes([0, 1, 1, 2])),
            (50706, BYTE, bytes([1, 4, 0, 0])), (50708, TEXT, name),
            (50714, LONG, [clip.black]), (50717, LONG, [clip.white]),
            (50721, SRATIONAL, matrix), (50778, SHORT, [21]),
        ]

    def build(data_offset):
        items = tags(data_offset)
        extra_offset = 8 + 2 + 12 * len(items) + 4
        entries = extra = b""
        for tag, kind, value in items:
            if kind in (BYTE, TEXT):
                packed, count = value, len(value)
            elif kind == SRATIONAL:
                packed, count = value, len(value) // 8
            else:
                packed = struct.pack(f"<{len(value)}{'H' if kind == SHORT else 'I'}", *value)
                count = len(value)
            if len(packed) <= 4:
                field = packed.ljust(4, b"\0")
            else:
                field = struct.pack("<I", extra_offset + len(extra))
                extra += packed + b"\0" * (len(packed) % 2)
            entries += struct.pack("<HHI", tag, kind, count) + field
        header = b"II*\0" + struct.pack("<IH", 8, len(items)) + entries + bytes(4) + extra
        return header

    header = build(len(build(0)))
    with open(path, "wb") as f:
        f.write(header + data)


def sample_frames(clip, count=9):
    picks = np.linspace(0, len(clip.numbers) - 1, min(count, len(clip.numbers))).round().astype(int)
    return [clip.numbers[i] for i in picks]


def choose_look(clip, args):
    """One white balance and brightness for the whole clip, so that nothing flickers."""
    first = clip.read(clip.numbers[0])
    columns = clip.picture_columns(first)
    rows = clip.height & ~1
    colours = []
    for number in sample_frames(clip):
        raw = fix_dead_pixels(clip.read(number)[:rows, columns[0]:columns[1]]).astype(np.float32)
        raw -= clip.black
        green = (raw[0::2, 1::2] + raw[1::2, 0::2]) / 2
        colours.append(np.stack([raw[0::2, 0::2], green, raw[1::2, 1::2]], -1).reshape(-1, 3))
    colours = np.concatenate(colours)

    full = clip.white - clip.black
    usable = colours[(colours[:, 1] > 60) & (colours.max(1) < 0.95 * full)]
    if len(usable) < 1000:
        usable = colours
    mean = np.maximum(usable.mean(0), 1)
    neutral = (mean[1] / mean[0], mean[1] / mean[2])
    camera = clip.wb or neutral

    if args.wb == "camera":
        red, blue = camera
    elif args.wb == "neutral":
        red, blue = neutral
    elif args.wb == "auto":
        # halfway: removes most of a colour cast, but keeps some of the mood
        red, blue = ((c * n) ** 0.5 for c, n in zip(camera, neutral))
    else:
        red, blue = args.wb
    gains = np.clip([red, 1.0, blue], 0.2, 8)
    gains = gains / gains.min()

    # bring all but the very brightest parts just below white
    bright = np.percentile((colours * gains).max(1), 99.7) / full
    brightness = float(np.clip(0.9 / max(bright, 1e-3), 1, 8)) * 2 ** args.ev
    return columns, rows, gains, brightness


def develop(clip, number, look, folder):
    """Raw frame -> 16-bit RGB"""
    (left, right), rows, gains, brightness = look
    raw = fix_dead_pixels(clip.read(number)[:rows, left:right])
    dng = os.path.join(folder, f"{number}.dng")
    write_dng(dng, raw, clip)
    result = subprocess.run(
        ["dcraw", "-c", "-6", "-W", "-q", "3", "-o", "1", "-b", f"{brightness:.4f}",
         "-r", f"{gains[0]:.4f}", f"{gains[1]:.4f}", f"{gains[2]:.4f}", f"{gains[1]:.4f}", dng],
        capture_output=True)
    os.remove(dng)
    parts = result.stdout.split(b"\n", 3)
    if len(parts) != 4 or parts[0] != b"P6":
        raise ClipError("dcraw failed: " + result.stderr.decode(errors="replace").strip())
    width, height = map(int, parts[1].split())
    if (width, height) != (right - left, rows):
        raise ClipError(f"unexpected picture size from dcraw: {width}x{height}")
    return np.frombuffer(parts[3], ">u2").astype("<u2").tobytes()


def frames_in_order(clip, look, folder, workers):
    """Develop in parallel, but keep only a few frames in memory."""
    wanted = range(clip.numbers[0], clip.numbers[-1] + 1)
    with ThreadPoolExecutor(workers) as pool:
        queue = collections.deque()
        previous = None
        numbers = iter(wanted)
        done = False
        while queue or not done:
            while not done and len(queue) < workers * 2:
                number = next(numbers, None)
                if number is None:
                    done = True
                elif number in clip.frames:
                    queue.append(pool.submit(develop, clip, number, look, folder))
                else:
                    queue.append(None)      # lost while recording: repeat the previous one
            if queue:
                job = queue.popleft()
                previous = job.result() if job else previous
                yield previous


# ----------------------------------------------------------- sound sync
#
# With the H.264 proxy, Canon records its own video, with sound, while the raw
# clip is recorded.  Both come from the same sensor readout, one frame each,
# so the only unknown is which Canon frame matches the first raw frame.
# The camera notes when Canon started recording (good to a frame or two);
# matching how brightness changes in both videos finds the exact frame.

GRID = (8, 4)                   # areas compared, across and down
SYNC_SECONDS = 20               # how much of the clip is compared


def probe(path):
    """Width, height, frame rate of the video, and whether there is sound."""
    out = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "stream=codec_type,width,height,avg_frame_rate",
                          "-of", "json", path], capture_output=True, text=True)
    if out.returncode:
        raise ClipError(f"cannot read {os.path.basename(path)}: {out.stderr.strip()}")
    streams = json.loads(out.stdout).get("streams", [])
    video = next((s for s in streams if s.get("codec_type") == "video"), None)
    sound = any(s.get("codec_type") == "audio" for s in streams)
    if not video:
        return None, None, None, sound
    num, den = (int(x) for x in video.get("avg_frame_rate", "0/1").split("/"))
    return video["width"], video["height"], (num / den if den else None), sound


def audio_rate(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries", "stream=sample_rate",
                          "-of", "csv=p=0", path], capture_output=True, text=True).stdout.strip()
    return int(out) if out.isdigit() else 48000


def grid_means(image):
    gx, gy = GRID
    h, w = image.shape
    image = image[:h - h % gy, :w - w % gx]
    return image.reshape(gy, image.shape[0] // gy, gx, image.shape[1] // gx).mean((1, 3)).ravel()


def raw_brightness(clip, count):
    """log brightness of each area, for the first frames of the clip"""
    left, right = clip.picture_columns(clip.read(clip.numbers[0]))
    first = clip.numbers[0]
    values, previous = [], None
    for number in range(first, first + count):
        if number in clip.frames:
            image = clip.thumb(number)[:, left:right].astype(np.float32) - clip.black
            previous = np.log(np.maximum(grid_means(image), 1.0))
        values.append(previous)         # lost frames: same as the one before, like the MP4
    return np.array(values)


def video_brightness(path, size, aspect, seconds):
    """Same for Canon's video: the part that shows what the raw frames show."""
    width, height = size
    if aspect > width / height:         # raw is wider: a band across the middle
        crop = f"crop=iw:round(iw/{aspect:.5f}/2)*2"
    else:
        crop = f"crop=round(ih*{aspect:.5f}/2)*2:ih"
    gx, gy = GRID
    w, h = gx * 8, gy * 8
    out = subprocess.run(["ffmpeg", "-v", "error", "-t", f"{seconds:.3f}", "-i", path, "-an",
                          "-vf", f"{crop},scale={w}:{h}:flags=area,format=gray",
                          "-f", "rawvideo", "-"], capture_output=True)
    if out.returncode:
        raise ClipError("could not read Canon's video: " + out.stderr.decode(errors="replace").strip())
    frames = np.frombuffer(out.stdout, np.uint8)
    frames = frames[:len(frames) // (w * h) * (w * h)].reshape(-1, h, w).astype(np.float32)
    linear = np.clip((frames - 16) / 219, 1e-3, 1) ** 2.2
    return np.log(np.array([grid_means(f) for f in linear]))


def match_scores(raw, video, lags):
    """How well the brightness changes agree, for each lag (raw frame f = video frame f + lag).

    The changes are whitened first (GCC-PHAT): smooth motion would otherwise
    give a broad hill instead of a sharp peak at the right frame."""
    dr, dv = np.diff(raw, axis=0), np.diff(video, axis=0)
    dr, dv = dr - dr.mean(0), dv - dv.mean(0)
    n = 1 << int(math.ceil(math.log2(len(dr) + len(dv))))
    cross = (np.fft.rfft(dv, n, axis=0) * np.conj(np.fft.rfft(dr, n, axis=0))).sum(1)
    cross /= np.abs(cross) + 1e-12 * np.abs(cross).max()
    scores = np.fft.irfft(cross, n)
    return np.array([scores[lag % n] for lag in lags])


def find_sync(clip, path, fps):
    """Seconds into Canon's video that match the first raw frame, how it was found, and if it is sure."""
    rate = fps[0] / fps[1]
    width, height, video_fps, sound = probe(path)
    if not sound:
        raise ClipError(f"{os.path.basename(path)} has no sound (Sound recording was off?)")

    estimate = None
    if clip.canon_start_us is not None:
        first_us = clip.times[clip.numbers[0]]
        estimate = (first_us - clip.canon_start_us) / 1e6

    if not width or not video_fps or abs(video_fps - rate) / rate > 0.01:
        if estimate is None:
            raise ClipError("cannot line up the sound: the frame rates differ and the camera's timing is missing")
        return estimate, "camera timing only (frame rates differ)", False

    count = min(len(range(clip.numbers[0], clip.numbers[-1] + 1)), round(SYNC_SECONDS * rate))
    if estimate is not None:
        low, high = round((estimate - 3) * rate), round((estimate + 3) * rate)
    else:
        low, high = round(-2 * rate), round(15 * rate)
    lags = range(low, high + 1)

    aspect = clip.picture_aspect
    raw = raw_brightness(clip, count)
    video = video_brightness(path, (width, height), aspect, (high + count) / rate + 1)
    scores = match_scores(raw, video, lags)
    best = int(np.argmax(scores))
    lag = lags[best]
    # how far the best match stands out from all the others
    others = np.array([s for i, s in enumerate(scores) if abs(i - best) > 3])
    spread = others.std() if len(others) > 10 else 0
    stands_out = (scores[best] - others.mean()) / spread if spread > 0 else 0
    sure = stands_out >= 8
    if estimate is not None and abs(lag / rate - estimate) > 1.0:
        sure = stands_out >= 12               # far from the camera's timing: need more proof
    if sure:
        return lag / rate, f"matched by picture (certainty {stands_out:.0f})", True
    if estimate is not None:
        return estimate, f"camera timing (picture match unclear, {stands_out:.1f})", True
    return lag / rate, f"best guess, picture match unclear ({stands_out:.1f})", False


def ffmpeg_command(size, fps, args, output, audio=None, audio_start=0.0):
    colour = "setparams=color_primaries=bt709:color_trc=bt709:colorspace=bt709:range=tv"
    to_video = "scale=out_color_matrix=bt709:out_range=tv"
    clean = "hqdn3d=1.5:1.5:3:3"
    sharpen = "unsharp=5:5:0.4:5:5:0"
    command = ["ffmpeg", "-y", "-v", "error", "-f", "rawvideo", "-pix_fmt", "rgb48le",
               "-s", f"{size[0]}x{size[1]}", "-r", f"{fps[0]}/{fps[1]}", "-i", "-"]
    sound = []
    if audio and not args.preview:
        pad = "apad"                    # silence at the end, if the raw video is longer than Canon's
        if audio_start >= 0:
            command += ["-ss", f"{audio_start:.6f}", "-i", audio]
        else:                           # raw started before Canon: real silence first
            command += ["-i", audio]
            pad = f"adelay=delays={round(-audio_start * audio_rate(audio))}S:all=1,apad"
        sound = ["-map", "0:v", "-map", "1:a:0", "-af", pad, "-shortest"]
        sound += ["-c:a", "pcm_s16le"] if args.prores else ["-c:a", "aac", "-b:a", "320k"]
    if args.preview:
        return command + ["-vf", f"{clean},{sharpen}", "-frames:v", "1", "-pix_fmt", "rgb24", output]
    if args.prores:
        return command + sound + ["-vf", f"{clean},{to_video},format=yuv422p10le,{colour}",
                                  "-c:v", "prores_ks", "-profile:v", "3", output]
    return command + sound + ["-vf", f"{clean},{sharpen},{to_video},format=yuv420p,{colour}",
                              "-c:v", "libx264", "-preset", "slow", "-crf", str(args.crf),
                              "-movflags", "+faststart", output]


def convert(path, args):
    print(os.path.basename(path))
    ending = ".png" if args.preview else ".mov" if args.prores else ".mp4"
    output = os.path.join(args.output, os.path.splitext(os.path.basename(path))[0] + ending)
    if os.path.exists(output) and not args.force:
        raise ClipError(f"{output} already exists (use --force to replace it)")

    clip = Clip(path)
    look = choose_look(clip, args)
    (left, right), rows, gains, brightness = look
    size = right - left, rows
    total = clip.numbers[-1] - clip.numbers[0] + 1
    missing = total - len(clip.numbers)
    print(f"  {size[0]}x{size[1]}, {clip.fps[0] / clip.fps[1]:.3f} fps, {total} frames, "
          f"{total * clip.fps[1] / clip.fps[0]:.1f} s")
    print(f"  brightness {np.log2(brightness):+.1f} stops, white balance {gains[0] / gains[1]:.2f},{gains[2] / gains[1]:.2f}")
    if missing:
        print(f"  warning: {missing} frames are missing, repeating the ones before them")

    audio, audio_start, report = None, 0.0, None
    if args.audio and not args.preview:
        audio = args.audio
        clip.picture_aspect = size[0] / size[1]
        if args.audio_start is not None:
            audio_start, how, sure = args.audio_start, "set by hand", True
        else:
            audio_start, how, sure = find_sync(clip, audio, clip.fps)
        print(f"  sound: {os.path.basename(audio)}, from {audio_start:.3f} s ({how})")
        if not sure:
            print("  warning: the sound may be out of sync; fix it with --audio-start")
        report = {"audio": audio, "start": audio_start, "how": how, "sure": sure}

    os.makedirs(args.output, exist_ok=True)
    unfinished = os.path.join(args.output, ".unfinished-" + os.path.basename(output))
    process = None
    try:
        with tempfile.TemporaryDirectory(prefix="mlv2mp4-") as folder:
            process = subprocess.Popen(ffmpeg_command(size, clip.fps, args, unfinished, audio, audio_start),
                                       stdin=subprocess.PIPE)
            if args.preview:
                images = [develop(clip, clip.numbers[len(clip.numbers) // 2], look, folder)]
            else:
                images = frames_in_order(clip, look, folder, args.jobs)
            try:
                for count, image in enumerate(images, 1):
                    process.stdin.write(image)
                    if not args.preview and (count % 10 == 0 or count == total):
                        print(f"\r  {count * 100 // total}%", end="", flush=True)
                process.stdin.close()
            except BrokenPipeError:
                pass
            if not args.preview:
                print()
            if process.wait() != 0:
                raise ClipError("ffmpeg failed, see the message above")
        os.replace(unfinished, output)
    finally:
        if process and process.poll() is None:
            process.kill()
            process.wait()
        if os.path.exists(unfinished):
            os.remove(unfinished)
    print(f"  saved {output} ({os.path.getsize(output) / 1e6:.1f} MB)")
    if report and args.sync_report:
        with open(args.sync_report, "w") as f:
            json.dump(report, f)


def parse_wb(text):
    if text in ("auto", "camera", "neutral"):
        return text
    try:
        red, blue = (float(v) for v in text.split(","))
        if 0.2 <= red <= 8 and 0.2 <= blue <= 8:
            return red, blue
    except ValueError:
        pass
    raise argparse.ArgumentTypeError("use auto, camera, neutral, or two gains from 0.2 to 8, like 1.6,2.4")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("clips", nargs="+", metavar="clip.MLV")
    parser.add_argument("-o", "--output", default=".", metavar="FOLDER", help="where to save (default: current folder)")
    parser.add_argument("--ev", type=float, default=0, help="brighter (+) or darker (-) than automatic, in stops")
    parser.add_argument("--wb", type=parse_wb, default="auto", help="auto, camera, neutral, or RED,BLUE gains")
    parser.add_argument("--preview", action="store_true", help="only save the middle frame, as PNG")
    parser.add_argument("--prores", action="store_true", help="ProRes 422 HQ .mov instead of MP4")
    parser.add_argument("--crf", type=int, default=16, help="MP4 quality: lower is better and bigger (default 16)")
    parser.add_argument("--force", action="store_true", help="replace existing output files")
    parser.add_argument("--audio", metavar="FILE", help="Canon's video recorded with the clip (H.264 proxy): use its sound")
    parser.add_argument("--audio-start", type=float, metavar="SECONDS",
                        help="the moment in FILE that matches the first raw frame (default: found automatically)")
    parser.add_argument("--sync-report", metavar="FILE", help=argparse.SUPPRESS)
    parser.add_argument("--jobs", type=int, default=max(1, min(10, (os.cpu_count() or 4) - 2)),
                        help="frames to process at the same time")
    args = parser.parse_args()
    args.jobs = max(1, args.jobs)

    if args.audio and len(args.clips) > 1:
        sys.exit("--audio works with one clip at a time")
    for tool in ("dcraw", "ffmpeg", "ffprobe"):
        if not shutil.which(tool):
            sys.exit(f"{tool} is missing. On Arch: sudo pacman -S {tool}")

    failed = 0
    for path in args.clips:
        try:
            convert(path, args)
        except (ClipError, OSError) as error:
            print(f"  skipped: {error}", file=sys.stderr)
            failed += 1
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit("\nstopped")
