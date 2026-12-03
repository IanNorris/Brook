# Chromium Web Audio comparison

This disposable headless QEMU fixture compares a Web Audio chime with an HTML
media tone using the same pinned Chromium and clocked OSS plugin. It tests only
app-generated synthetic audio. The preload records open, setup and close results
for `/dev/dsp` and bounded sample-write summaries. It does not log samples.
QEMU's emulated HDA sink records the test WAV for frequency analysis.

Build the preload with
`cc -shared -fPIC -O2 -Wall -Wextra -Werror oss_trace.c -o oss_trace.so`.
Use the Brook development environment, the int30s set and Intel HDA module,
and a regular-file copy source for the matching USB system image. Run the
fixture under `flock /tmp/brook-qemu.lock`. See `run_qemu.py --help` for inputs.
Run with `--web-first` first, then repeat with `--web-first --alsa-default` and
a fresh output directory. Run `check_pcm.py` on each output WAV with
`--expect-web silent` for the control and `--expect-web audible` for the candidate.
The KVM runs require a working native playback clock.

The pinned Chromium ALSA device probe enumerates physical ALSA cards unless
it receives an explicit ALSA output device. Brook's default PCM is a virtual
plugin with a direct OSS endpoint. The native-clocked control rendered a
signal inside the Web Audio graph, with no DSP open until HTML media. The
candidate opened a DSP stream for each arm. The 1046.5 Hz Web Audio tone
appeared in four 50 ms windows in the candidate HDA WAV and zero in the
control. The media control remained audible and reached its ended event.
The candidate reported 42.7 ms base latency and approximately 168–176 ms
output latency. These are Chromium's reported latencies in the KVM fixture.

The TCG run fell back to legacy audio without a native playback clock. Both
arms then lack a valid control because the clocked plugin rejects GETOPTR
with EOPNOTSUPP. Use the clocked comparison for this regression.

Chromium source: [ALSA device discovery and stream creation](https://raw.githubusercontent.com/chromium/chromium/148.0.7778.96/media/audio/alsa/audio_manager_alsa.cc).
