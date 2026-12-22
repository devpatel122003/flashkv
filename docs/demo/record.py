#!/usr/bin/env python3
"""Records a real run of docs/demo/demo.sh with the time each line appeared,
then renders it as an animated GIF (docs/demo/demo.gif). Needs Pillow and the
DejaVu Sans Mono font.

  python3 docs/demo/record.py            (after cmake --build build)

Lines appear in the order and grouping they were printed, but not in real
time: each line stays at least MIN_GAP on screen so it can be read (the whole
run takes about 1.6 s), and the 1.2 s wait for the key to expire is
shortened to MAX_GAP. The real timestamps are written next to the GIF
(demo.timing.txt) so the recording can be checked.
"""

import os
import subprocess
import sys
import time

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"
MIN_GAP = 0.3  # seconds
MAX_GAP = 1.0
SAME_FRAME = 0.002
HOLD_END = 4.0  # seconds the final frame stays up
COLORS = {"c": (143, 184, 255), "p": (242, 200, 121), "o": (230, 230, 230)}


def record():
    t0 = time.monotonic()
    p = subprocess.Popen(
        ["sh", "docs/demo/demo.sh"],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    )
    lines = [(0.0, "$ sh docs/demo/demo.sh")]
    for line in p.stdout:
        lines.append((time.monotonic() - t0, line.rstrip("\n")))
    if p.wait() != 0:
        sys.exit(f"demo.sh failed with {p.returncode}")
    return lines


def render(lines, path):
    font = ImageFont.truetype(FONT, 15)
    line_h, pad = 22, 20
    width = 840
    height = pad * 2 + line_h * len(lines)
    # Lines printed within SAME_FRAME of each other appear together, so the six
    # pipelined replies show up at once, as they arrived.
    stops = [i for i in range(1, len(lines)) if lines[i][0] - lines[i - 1][0] > SAME_FRAME]
    stops.append(len(lines))
    frames, durations = [], []
    shown = 0.0
    for k, i in enumerate(stops):
        img = Image.new("RGB", (width, height), (17, 21, 28))
        d = ImageDraw.Draw(img)
        for j, (_, text) in enumerate(lines[:i]):
            kind = "c" if text.startswith("#") else "p" if text.startswith("$") else "o"
            d.text((pad, pad + j * line_h), text, font=font, fill=COLORS[kind])
        frames.append(img.convert("P", palette=Image.Palette.ADAPTIVE, colors=16))
        if k + 1 == len(stops):
            gap = HOLD_END
        else:
            gap = min(MAX_GAP, max(MIN_GAP, lines[i][0] - lines[i - 1][0]))
        durations.append(int(gap * 1000))
        shown += gap
    frames[0].save(
        path, save_all=True, append_images=frames[1:], duration=durations, loop=0, optimize=True
    )
    return shown


def main():
    lines = record()
    with open(os.path.join(HERE, "demo.timing.txt"), "w") as f:
        for t, text in lines:
            f.write(f"{t:7.3f}  {text}\n")
    gif = os.path.join(HERE, "demo.gif")
    shown = render(lines, gif)
    real = lines[-1][0]
    print(f"wrote {gif}: {len(lines)} lines, {real:.2f} s recorded, {shown:.2f} s shown")


if __name__ == "__main__":
    main()
