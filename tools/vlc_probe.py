"""Probe HTTP-FLV with portable VLC 3 on Windows.

A batch shares one libvlc instance. Every run owns a new media, player,
callback set and video buffer. Frame times measure vmem display, before OS composition.
"""
import argparse
import ctypes as ct
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import struct
import threading
import time


CACHE = Path(os.environ.get("CACHE_ROOT", ""))
if not CACHE.is_absolute():
    raise SystemExit("Set CACHE_ROOT to an absolute path first.")
WIDTH, HEIGHT = 1280, 720
RATE = 48000
BUFFERING, END_REACHED, ENCOUNTERED_ERROR = 0x103, 0x109, 0x10A
Ptr = ct.c_void_p
VideoLock = ct.CFUNCTYPE(Ptr, Ptr, ct.POINTER(Ptr))
VideoUnlock = ct.CFUNCTYPE(None, Ptr, Ptr, ct.POINTER(Ptr))
VideoDisplay = ct.CFUNCTYPE(None, Ptr, Ptr)
AudioPlay = ct.CFUNCTYPE(None, Ptr, Ptr, ct.c_uint, ct.c_int64)


class VlcEvent(ct.Structure):
    # Only the first member of the buffering event's payload is needed.
    _fields_ = [("type", ct.c_int), ("object", Ptr), ("new_cache", ct.c_float)]


class MediaStats(ct.Structure):
    # libvlc_media_stats_t in VLC 3. All fields are 32 bits.
    _fields_ = [
        ("read_bytes", ct.c_int), ("input_bitrate", ct.c_float),
        ("demux_read_bytes", ct.c_int), ("demux_bitrate", ct.c_float),
        ("demux_corrupted", ct.c_int), ("demux_discontinuity", ct.c_int),
        ("decoded_video", ct.c_int), ("decoded_audio", ct.c_int),
        ("displayed_pictures", ct.c_int), ("lost_pictures", ct.c_int),
        ("played_abuffers", ct.c_int), ("lost_abuffers", ct.c_int),
        ("sent_packets", ct.c_int), ("sent_bytes", ct.c_int), ("send_bitrate", ct.c_float),
    ]


EventCallback = ct.CFUNCTYPE(None, ct.POINTER(VlcEvent), Ptr)


def load_libvlc():
    directory = CACHE / "Packages/StreamRelay/players/vlc-3.0.24"
    search_path = os.add_dll_directory(str(directory))
    # CDLL releases the GIL during stop, allowing outstanding callbacks to return.
    lib = ct.CDLL(str(directory / "libvlc.dll"))
    lib._search_path = search_path

    def bind(name, result, *args):
        function = getattr(lib, "libvlc_" + name)
        function.restype = result
        function.argtypes = args

    bind("get_version", ct.c_char_p)
    bind("new", Ptr, ct.c_int, ct.POINTER(ct.c_char_p))
    bind("release", None, Ptr)
    bind("media_new_location", Ptr, Ptr, ct.c_char_p)
    bind("media_add_option", None, Ptr, ct.c_char_p)
    bind("media_get_stats", ct.c_int, Ptr, ct.POINTER(MediaStats))
    bind("media_release", None, Ptr)
    bind("media_player_new_from_media", Ptr, Ptr)
    bind("media_player_play", ct.c_int, Ptr)
    bind("media_player_get_time", ct.c_int64, Ptr)
    bind("media_player_stop", None, Ptr)
    bind("media_player_release", None, Ptr)
    bind("video_set_callbacks", None, Ptr, VideoLock, VideoUnlock, VideoDisplay, Ptr)
    bind("video_set_format", None, Ptr, ct.c_char_p, ct.c_uint, ct.c_uint, ct.c_uint)
    bind("audio_set_callbacks", None, Ptr, AudioPlay, Ptr, Ptr, Ptr, Ptr, Ptr)
    bind("audio_set_format", None, Ptr, ct.c_char_p, ct.c_uint, ct.c_uint)
    bind("media_player_event_manager", Ptr, Ptr)
    bind("event_attach", ct.c_int, Ptr, ct.c_int, EventCallback, Ptr)
    bind("event_detach", None, Ptr, ct.c_int, EventCallback, Ptr)
    return lib


def classify_color(picture):
    # RV32 is B,G,R,X on Windows. Copy just the middle 64 pixels of each row.
    start = picture + ((HEIGHT // 2 - 32) * WIDTH + WIDTH // 2 - 32) * 4
    pixels = b"".join(ct.string_at(start + y * WIDTH * 4, 64 * 4) for y in range(64))
    blue, green, red = (sum(pixels[i::4]) / 4096 for i in range(3))
    if red > 150 and red > 2 * green and red > 2 * blue:
        return "A"
    if blue > 150 and blue > 2 * red and blue > 2 * green:
        return "B"
    return "unknown"


def classify_tone(samples):
    def power(hz):
        coefficient = 2 * math.cos(math.tau * hz / RATE)
        last = previous = 0.0
        for sample in samples:
            last, previous = sample + coefficient * last - previous, last
        return last * last + previous * previous - coefficient * last * previous

    low, high = power(440), power(880)
    # A sine with 1% full-scale peak has normalized power 0.0001.
    if 4 * max(low, high) < 0.0001 * len(samples) ** 2:
        return "none"
    if low >= 10 * high:
        return "440"
    if high >= 10 * low:
        return "880"
    return "none"


class Observation:
    def __init__(self, args, run, version):
        self.record = {
            "player": "vlc", "mode": args.mode, "config": f"caching={args.caching}",
            "run": run, "ok": False, "first_byte_ms": None, "first_frame_ms": None,
            "media_time_first_ms": None, "media_time_last_ms": None,
            "color_first": None, "colors": {"A": 0, "B": 0, "unknown": 0},
            "tones": {"440": 0, "880": 0, "none": 0}, "frames": 0, "max_gap_ms": None,
            "stalls": 0, "dropped": None, "ended": False, "error": None,
            "player_version": version,
            "extra": {"label": args.label, "first_byte": "not measured",
                      "duration_s": args.duration_s, "sample_s": args.sample_s},
        }
        self.buffers = [ct.create_string_buffer(WIDTH * HEIGHT * 4 + 31) for _ in range(8)]
        self.addresses = [(ct.addressof(b) + 31) & ~31 for b in self.buffers]
        self.slot = 0
        self.slot_lock = threading.Lock()
        self.pcm = bytearray()
        self.started = threading.Event()
        self.finished = threading.Event()
        self.previous_ns = None
        self.initial_buffered = False
        self.in_rebuffer = False
        self.lib = None

    def finish(self, error=None):
        if error and not self.record["error"]:
            self.record["error"] = error
        self.finished.set()
        self.started.set()  # Also wake the first-frame wait on EOF or error.

    def lock(self, opaque, planes):
        with self.slot_lock:
            addr = self.addresses[self.slot]
            self.slot = (self.slot + 1) % len(self.addresses)
        planes[0] = addr
        return addr

    def unlock(self, opaque, picture, planes):
        # The fixed vmem plane stays alive through the display callback.
        pass

    def display(self, opaque, picture):
        now = time.perf_counter_ns()
        if self.finished.is_set():
            return
        r = self.record
        if self.previous_ns is None:
            if now - self.request_ns > 10_000_000_000:
                self.finish("no first frame in 10s")
                return
            r["first_frame_ms"] = (now - self.request_ns) / 1e6
        else:
            gap = (now - self.previous_ns) / 1e6
            r["max_gap_ms"] = max(r["max_gap_ms"] or 0, gap)
        self.previous_ns = now
        r["frames"] += 1
        if self.lib is not None and opaque:
            media_time = self.lib.libvlc_media_player_get_time(opaque)
            if media_time >= 0:
                r["media_time_last_ms"] = int(media_time)
                if r["media_time_first_ms"] is None:
                    r["media_time_first_ms"] = int(media_time)
        if r["frames"] == 1 or r["frames"] % 10 == 0:
            try:
                color = classify_color(picture)
                r["colors"][color] += 1
                if r["frames"] == 1:
                    r["color_first"] = color
                    self.started.set()
            except Exception as exc:
                self.finish(f"video callback failed ({exc})")

    def audio(self, opaque, samples, count, pts):
        if self.finished.is_set():
            return
        try:
            # count is per channel. Never keep a pointer into VLC's audio buffer.
            self.pcm.extend(ct.string_at(samples, count * 4))
            size = RATE // 10 * 4
            while len(self.pcm) >= size:
                block = self.pcm[:size]
                del self.pcm[:size]
                mono = [(left + right) / 65536 for left, right in struct.iter_unpack("=hh", block)]
                self.record["tones"][classify_tone(mono)] += 1
        except Exception as exc:
            self.finish(f"audio callback failed ({exc})")

    def event(self, pointer, opaque):
        if self.finished.is_set():
            return
        event = pointer.contents
        if event.type == BUFFERING:
            if event.new_cache >= 99.9:
                self.initial_buffered = True
                self.in_rebuffer = False
            elif self.initial_buffered and not self.in_rebuffer:
                self.in_rebuffer = True
                self.record["stalls"] += 1
        elif event.type == END_REACHED:
            self.record["ended"] = True
            self.record["extra"]["ended_ms"] = (time.perf_counter_ns() - self.request_ns) / 1e6
            if not self.record["frames"]:
                self.finish("stream ended before first frame")
            elif self.record["mode"] != "watch":
                self.finish("stream ended during sampling")
            else:
                self.finish()
        elif event.type == ENCOUNTERED_ERROR:
            self.finish("libvlc MediaPlayerEncounteredError")

    def observe(self, lib, player, args):
        r = self.record
        r["wall_time"] = datetime.now(timezone.utc).isoformat(timespec="milliseconds")
        self.request_ns = time.perf_counter_ns()
        if lib.libvlc_media_player_play(player) != 0:
            self.finish("libvlc_media_player_play failed")
            return

        def remaining(seconds):
            return max(0, seconds - (time.perf_counter_ns() - self.request_ns) / 1e9)

        first_limit = min(10, args.duration_s) if args.mode == "watch" else 10
        if not self.started.wait(remaining(first_limit)):
            self.finish("no first frame in 10s" if first_limit == 10 else "no first frame during watch")
        if self.finished.is_set():
            return
        stop_at = args.duration_s
        if args.mode != "watch":
            seconds = args.duration_s if args.mode == "continuous" else args.sample_s
            stop_at = r["first_frame_ms"] / 1000 + seconds
        self.finished.wait(remaining(stop_at))
        self.finish()


def run_one(lib, instance, args, run, version):
    observation = Observation(args, run, version)
    observation.lib = lib
    # Keep every CFUNCTYPE alive until stop, event detachment and release complete.
    video = (VideoLock(observation.lock), VideoUnlock(observation.unlock), VideoDisplay(observation.display))
    audio = AudioPlay(observation.audio)
    callback = EventCallback(observation.event)
    media = lib.libvlc_media_new_location(instance, args.url.encode("utf-8"))
    if not media:
        raise RuntimeError("libvlc could not create media")
    player = None
    attached = []
    try:
        lib.libvlc_media_add_option(media, f":network-caching={args.caching}".encode())
        player = lib.libvlc_media_player_new_from_media(media)
        if not player:
            raise RuntimeError("libvlc could not create media player")
        lib.libvlc_video_set_callbacks(player, *video, player)
        lib.libvlc_video_set_format(player, b"RV32", WIDTH, HEIGHT, WIDTH * 4)
        lib.libvlc_audio_set_callbacks(player, audio, None, None, None, None, None)
        lib.libvlc_audio_set_format(player, b"S16N", RATE, 2)
        manager = lib.libvlc_media_player_event_manager(player)
        if not manager:
            raise RuntimeError("missing libvlc event manager")
        for event in (BUFFERING, END_REACHED, ENCOUNTERED_ERROR):
            if lib.libvlc_event_attach(manager, event, callback, None) != 0:
                raise RuntimeError(f"could not attach libvlc event {event:#x}")
            attached.append(event)
        observation.observe(lib, player, args)
        stats = MediaStats()
        if lib.libvlc_media_get_stats(media, ct.byref(stats)):
            observation.record["dropped"] = stats.lost_pictures
    finally:
        # Only the caller stops VLC. No callbacks hold locks across this call.
        observation.finish()
        if player:
            lib.libvlc_media_player_stop(player)
            for event in attached:
                lib.libvlc_event_detach(manager, event, callback, None)
            lib.libvlc_media_player_release(player)
        lib.libvlc_media_release(media)
    record = observation.record
    record["ok"] = record["first_frame_ms"] is not None and record["error"] is None
    return record


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["first-frame", "continuous", "reconnect", "watch"],
                        default="first-frame")
    parser.add_argument("--runs", type=int, default=30)
    parser.add_argument("--interval-ms", type=int, default=1000)
    parser.add_argument("--duration-s", type=float)
    parser.add_argument("--sample-s", type=float, default=5)
    parser.add_argument("--caching", type=int, default=300)
    parser.add_argument("--url", default="http://127.0.0.1:8080/live/demo.flv")
    parser.add_argument("--out", type=Path, default=CACHE / "TestResults/StreamRelay/m15/vlc.jsonl")
    parser.add_argument("--label", default="")
    args = parser.parse_args()
    if args.duration_s is None:
        args.duration_s = 60 if args.mode == "watch" else 600
    if args.runs < 1 or args.interval_ms < 0 or args.caching < 0:
        parser.error("runs must be positive and interval/caching non-negative")
    if not math.isfinite(args.duration_s) or args.duration_s <= 0:
        parser.error("duration must be positive and finite")
    if not math.isfinite(args.sample_s) or args.sample_s < 0:
        parser.error("sample time must be non-negative and finite")
    if args.mode in ("watch", "continuous"):
        args.runs = 1
    return args


def main():
    args = parse_args()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    lib = load_libvlc()
    version = lib.libvlc_get_version().decode()
    options = (ct.c_char_p * 2)(b"--no-video-title-show", b"--quiet")
    instance = lib.libvlc_new(len(options), options)
    if not instance:
        raise RuntimeError("libvlc_new failed. Check the portable VLC plugins directory.")
    try:
        with args.out.open("a", encoding="utf-8", newline="\n") as output:
            for run in range(1, args.runs + 1):
                record = run_one(lib, instance, args, run, version)
                print(json.dumps(record, ensure_ascii=False, allow_nan=False), file=output, flush=True)
                print(f"vlc {args.mode} {run}/{args.runs} first_frame_ms={record['first_frame_ms']} "
                      f"frames={record['frames']} {record['error'] or 'OK'}", flush=True)
                if run < args.runs:
                    time.sleep(args.interval_ms / 1000)
    finally:
        lib.libvlc_release(instance)


if __name__ == "__main__":
    main()
