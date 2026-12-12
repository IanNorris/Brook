"""Verify the known tones in the disposable guest's HDA WAV capture."""

import argparse
from array import array
import json
import math
import sys
import wave


def tone_amplitude(samples, frequency, rate):
    coefficient = 2 * math.cos(2 * math.pi * frequency / rate)
    previous = older = 0.0
    for sample in samples:
        previous, older = sample + coefficient * previous - older, previous
    power = previous**2 + older**2 - coefficient * previous * older
    return 2 * math.sqrt(max(0.0, power)) / len(samples)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wav")
    parser.add_argument("--expect-web", required=True, choices=("audible", "silent"))
    args = parser.parse_args()
    with wave.open(args.wav, "rb") as audio:
        rate, channels = audio.getframerate(), audio.getnchannels()
        if audio.getsampwidth() != 2:
            parser.error("expected signed 16-bit PCM")
        samples = array("h", audio.readframes(audio.getnframes()))
    if sys.byteorder != "little":
        samples.byteswap()
    samples = samples[::channels]
    window = rate // 20
    media_windows = 0
    web_windows = 0
    web_peak = 0.0
    for offset in range(0, len(samples) - window + 1, window):
        block = samples[offset:offset + window]
        media_windows += tone_amplitude(block, 784, rate) >= 500
        web_amplitude = tone_amplitude(block, 1046.5, rate)
        web_peak = max(web_peak, web_amplitude)
        web_windows += web_amplitude >= 100
    print(json.dumps({"rate_hz": rate, "media_windows": media_windows,
                      "web_windows": web_windows, "web_peak": round(web_peak, 1)}))
    web_matches = web_windows >= 2 if args.expect_web == "audible" else web_windows == 0
    return 0 if media_windows >= 20 and web_matches else 1


if __name__ == "__main__":
    sys.exit(main())
