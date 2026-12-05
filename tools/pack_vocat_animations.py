"""Export the VoCat Canvas preview as independently seekable RGB565 firmware frames."""
import argparse
import base64
from collections import Counter
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import zlib

FRAME_EXPORT = """
const pen = document.querySelector('canvas').getContext('2d', {willReadFrequently:true});
const timeline = {}, timeLabel = {}, expression = {value:'neutral'};
"""
CAPTURE = """
async function pack(draw, time, y, height) {
  draw(time);
  const rgba = pen.getImageData(0, y, 360, height).data;
  const pixels = new Uint16Array(rgba.length / 4);
  for (let i = 0; i < pixels.length; ++i) {
    pixels[i] = (rgba[i*4] >> 3) << 11 | (rgba[i*4+1] >> 2) << 5 | (rgba[i*4+2] >> 3);
  }
  const stream = new Blob([pixels]).stream().pipeThrough(new CompressionStream('deflate'));
  const out = new Uint8Array(await new Response(stream).arrayBuffer());
  return btoa(String.fromCharCode(...out));
}
atlas.onload = async () => {
  const boot = [], music = [];
  for (let i = 0; i < 48; ++i) boot.push(await pack(renderBoot, i * 50, 0, 360));
  for (const face of ['neutral', 'idle', 'sleepy']) {
    expression.value = face;
    for (let i = 48; i < 56; ++i) boot.push(await pack(renderBoot, i * 50, 0, 360));
  }
  for (let i = 0; i < 44; ++i) music.push(await pack(renderMusic, i * beatDuration * 4 / 44, 110, 160));
  document.querySelector('#result').textContent = JSON.stringify({boot, music});
};
atlas.src = 'data:image/png;base64,' + document.querySelector('#atlas').textContent.trim();
"""


def export_frames(preview, browser):
    source = preview.read_text(encoding="utf-8")
    atlas = re.search(r'<script type="application/octet-stream" id="emote-atlas">([\sA-Za-z0-9+/=]+)</script>', source)
    if not atlas:
        raise ValueError("Missing embedded sprite atlas")
    art = source[source.index("    const handoff ="):source.index("    function stopAnimation()")]
    art = art.replace("      drawMusicCaption(time);", "")
    art = art.replace("pen.strokeStyle = '#e5f4ff';", "pen.strokeStyle = '#ffffff';")
    art = art.replace("pen.globalAlpha = .66 + .34 * lift;", "pen.globalAlpha = 1;")
    art = art.replace("pen.fillStyle = pen.strokeStyle = '#e9d9fb';",
                      "pen.fillStyle = pen.strokeStyle = '#e7c6ef';")
    # Keep the opening legible on the round LCD and preserve all original face handoffs.
    art = art.replace('const begin = warm ? 185 : 80;', 'const begin = warm ? 120 : 0;')
    art = art.replace('const open = progress(time, begin, begin + 560, easeOut);',
                      'const open = (warm ? 0 : .24) + (warm ? 1 : .76) * progress(time, begin, begin + 480, easeOut);')
    art = art.replace('progress(time, begin, begin + 410) *',
                      '(warm ? progress(time, begin, begin + 290) : .78 + .22 * progress(time, 0, 300)) *')
    art = art.replace('(warm ? 29 : 41) * taper', '(warm ? 47 : 58) * taper')
    art = art.replace("['#4e215800', '#a465b454', '#e5a1d4aa', '#ffdbd0e6', '#cd8ac380', '#5c2b6600']",
                      "['#411942', '#9f4f96', '#db7bb5', '#ffd4cf', '#a75caa', '#4b245f']")
    art = art.replace("['#19396900', '#526cca5c', '#78bbe0a5', '#aaf2fff4', '#7760ca8c', '#2c3b8300']",
                      "['#122c65', '#295eac', '#49b9e5', '#cdfbff', '#5375d7', '#24356d']")
    art = art.replace('opacity * (warm ? .72 : .87)', 'opacity')
    art = art.replace('pen.shadowBlur = 24;', 'pen.shadowBlur = 9;')
    art = art.replace('const bloom = .24 + .76 *', 'const bloom = .52 + .48 *')
    art = art.replace("progress(time, 90, 715) * (1 - progress(time, 1650, 2375))",
                      "(.14 + .52 * progress(time, 0, 680)) * (1 - progress(time, 1650, 2375))")
    with tempfile.TemporaryDirectory() as tmp:
        document = Path(tmp) / "frames.html"
        document.write_text(
            "<!doctype html><meta charset=utf-8><meta http-equiv=Content-Security-Policy "
            """content="default-src 'none'; script-src 'unsafe-inline'; img-src data:">"""
            '<canvas width="360" height="360"></canvas><pre id="result"></pre>'
            '<script type="application/octet-stream" id="atlas">' + "".join(atlas[1].split()) + "</script>"
            "<script>" + FRAME_EXPORT + art + CAPTURE + "</script>",
            encoding="utf-8",
        )
        out = subprocess.check_output(
            [str(browser), "--headless", "--no-first-run", "--disable-gpu", "--disable-background-networking",
             "--user-data-dir=" + str(Path(tmp) / "profile"), "--virtual-time-budget=20000",
             "--dump-dom", document.as_uri()],
            stderr=subprocess.DEVNULL, timeout=60, text=True, encoding="utf-8",
        )
        result = re.search(r'<pre id="result">(.+?)</pre>', out)
        if not result:
            raise RuntimeError("Canvas exported no frames")
        return {clip: [zlib.decompress(base64.b64decode(frame)) for frame in seq]
                for clip, seq in json.loads(result[1]).items()}


def palette_for(frames):
    # One palette for the entire splash prevents temporal color jumps.
    colors = Counter(rgb for frame in frames for rgb, in struct.iter_unpack("<H", frame))
    colors.pop(0, None)
    data = [(rgb, ((rgb >> 11) * 2, (rgb >> 5) & 63, (rgb & 31) * 2), weight)
            for rgb, weight in colors.items()]
    boxes = [data]
    while len(boxes) < 255:
        candidates = []
        for index, box in enumerate(boxes):
            if len(box) < 2:
                continue
            scale = [max(p[1][c] for p in box) - min(p[1][c] for p in box) for c in range(3)]
            axis = max(range(3), key=scale.__getitem__)
            candidates.append((scale[axis] * sum(p[2] for p in box), index, axis))
        if not candidates:
            break
        _, index, axis = max(candidates)
        box = sorted(boxes[index], key=lambda p: p[1][axis])
        halfway = sum(p[2] for p in box) / 2
        total = 0
        for split, point in enumerate(box[:-1], 1):
            total += point[2]
            if total >= halfway:
                break
        boxes[index:index + 1] = [box[:split], box[split:]]
    palette = [0]
    for box in boxes:
        count = sum(p[2] for p in box)
        average = [sum(p[1][c] * p[2] for p in box) / count for c in range(3)]
        palette.append(round(average[0] / 2) << 11 | round(average[1]) << 5 | round(average[2] / 2))
    palette = list(dict.fromkeys(palette))
    channels = [((rgb >> 11) * 2, (rgb >> 5) & 63, (rgb & 31) * 2) for rgb in palette]
    mapping = bytearray(65536)
    for rgb, (red, green, blue), _ in data:
        # Median-cut box boundaries are not color boundaries. Use the nearest representative
        # with extra weight for green, so the ribbon does not jump between adjacent shades.
        mapping[rgb] = min(range(len(channels)),
                           key=lambda i: (red - channels[i][0]) ** 2 + 2 * (green - channels[i][1]) ** 2
                           + (blue - channels[i][2]) ** 2)
    return palette + [0] * (256 - len(palette)), mapping


def write_clip(path, frames, height, exact_frames=(), indexed=False):
    assert frames and all(len(frame) == 360 * height * 2 for frame in frames)
    palette_data = b""
    indexed = indexed or bool(exact_frames)
    if indexed:
        palette, mapping = palette_for(frame for i, frame in enumerate(frames) if i not in exact_frames)
        palette_data = struct.pack("<256H", *palette)
        frames = [frame if i in exact_frames else bytes(mapping[rgb] for rgb, in struct.iter_unpack("<H", frame))
                  for i, frame in enumerate(frames)]
    compressed = [zlib.compress(frame, 9) for frame in frames]
    offsets = [0]
    for frame in compressed:
        offsets.append(offsets[-1] + len(frame))
    for i in exact_frames:
        offsets[i] |= 1 << 31
    path.write_bytes(struct.pack("<4H", 360, height, len(frames), indexed)
                     + struct.pack(f"<{len(offsets)}I", *offsets) + palette_data + b"".join(compressed))
    print(f"{path.name}: {len(frames)} frames, {path.stat().st_size:,} bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("preview", type=Path)
    parser.add_argument("--browser", required=True, type=Path, help="Path to an Edge or Chromium executable")
    parser.add_argument("--output", type=Path, required=True)
    clips = parser.add_mutually_exclusive_group()
    clips.add_argument("--music-only", action="store_true")
    clips.add_argument("--boot-only", action="store_true")
    args = parser.parse_args()
    frames = export_frames(args.preview, args.browser)
    args.output.mkdir(parents=True, exist_ok=True)
    # Keep the first glow and all three face transitions at full RGB565 precision.
    if not args.music_only:
        write_clip(args.output / "vocat_boot_frames.bin", frames["boot"], 360, exact_frames=(0, *range(48, 72)))
    if not args.boot_only:
        write_clip(args.output / "vocat_music_frames.bin", frames["music"], 160, indexed=True)
