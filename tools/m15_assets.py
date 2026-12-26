"""Generate seamless, half-scale stereo tones for the two M1.5 scenes."""
import argparse
import math
import os
from pathlib import Path
import struct
import wave


def write_tone(path, frequency):
    # One second holds an integer number of cycles. Do not duplicate the endpoint.
    rate = 48000
    samples = (round(16384 * math.sin(math.tau * frequency * i / rate)) for i in range(rate))
    block = b"".join(struct.pack("<hh", sample, sample) for sample in samples)
    with wave.open(str(path), "wb") as wav:
        wav.setparams((2, 2, rate, rate * 10, "NONE", "not compressed"))
        for _ in range(10):
            wav.writeframesraw(block)
    print(path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out-dir", type=Path)
    output = parser.parse_args().out_dir
    if output is None:
        cache = Path(os.environ.get("CACHE_ROOT", ""))
        if not cache.is_absolute():
            parser.error("Set CACHE_ROOT to an absolute path or pass --out-dir.")
        output = cache / "Packages/StreamRelay/m15"
    output.mkdir(parents=True, exist_ok=True)
    for hz in (440, 880):
        write_tone(output / f"tone_{hz}.wav", hz)
