#!/usr/bin/env python3
"""Levels of a 16-bit stereo WAV: overall peak and RMS, then RMS per window, so a check can tell sound from
silence over time.   wavlevels.py FILE.wav [SECONDS_PER_WINDOW]      Our own code."""
import array
import math
import sys

data = open(sys.argv[1], 'rb').read()
win = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0
rate = int.from_bytes(data[24:28], 'little')
pos = 12
while pos < len(data):
    kind, n = data[pos:pos + 4], int.from_bytes(data[pos + 4:pos + 8], 'little')
    if kind == b'data':
        break
    pos += 8 + n
pcm = array.array('h', data[pos + 8:pos + 8 + n - n % 4])
frames = len(pcm) // 2
peak = max((abs(v) for v in pcm), default=0)
rms = math.sqrt(sum(v * v for v in pcm) / max(1, len(pcm)))
print(f'{sys.argv[1]}: {frames} frames, {frames / rate:.1f} s at {rate} Hz; peak {peak}, RMS {rms:.1f}')
step = int(win * rate) * 2
row = []
for i in range(0, len(pcm), step):
    part = pcm[i:i + step]
    r = math.sqrt(sum(v * v for v in part) / max(1, len(part)))
    row.append(f'{i // 2 / rate:.0f}s:{r:.0f}')
print(f'RMS per {win:.0f} s: ' + ' '.join(row))
