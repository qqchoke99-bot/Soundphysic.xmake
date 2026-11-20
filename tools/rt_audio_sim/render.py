#!/usr/bin/env python3
"""Draw the RT Audio (Beta) ray-trace figure from real simulation data.

Reads the data file written by tools/rt_audio_sim/main.cpp (which runs the shipped
spr::measureSppRoom code) and renders a 3D isometric view of the actual traced rays,
plus a panel of the parameters RT Audio would write to OpenAL EFX.

Every number printed here comes out of the data file; nothing is invented.
"""
import math
import sys

from PIL import Image, ImageDraw, ImageFont

BG = (14, 16, 22)
BOX_EDGE = (70, 78, 92)
BOX_FACE = (26, 30, 38)
EARLY = (255, 176, 60)
LATE = (86, 156, 255)
HIDDEN = (110, 116, 128)
SOURCE = (255, 88, 88)
LISTENER = (60, 200, 255)
TEXT = (226, 232, 240)
DIM = (150, 160, 176)


def load(path):
    data = {
        "metrics": {},
        "efx": {},
        "segments": [],
    }
    with open(path) as fh:
        for line in fh:
            parts = line.split()
            if not parts:
                continue
            key = parts[0]
            if key in ("source", "listener"):
                data[key] = tuple(float(v) for v in parts[1:4])
            elif key == "scenario":
                data["scenario"] = " ".join(parts[1:])
            elif key == "metric":
                data["metrics"][parts[1]] = float(parts[2])
            elif key == "efx":
                data["efx"][parts[1]] = float(parts[2])
            elif key in ("box", "airbox"):
                data[key] = tuple(int(v) for v in parts[1:7])
            elif key == "door":
                data["door"] = parts[1] == "1"
            elif key == "seg":
                v = [float(x) for x in parts[1:7]]
                data["segments"].append(
                    ((v[0], v[1], v[2]), (v[3], v[4], v[5]), parts[7] == "1", int(parts[8]))
                )
    return data


def font(size):
    for path in (
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
    ):
        try:
            return ImageFont.truetype(path, size)
        except OSError:
            continue
    return ImageFont.load_default()


def main():
    src = sys.argv[1] if len(sys.argv) > 1 else "assets/rt-audio-sim-data.txt"
    out = sys.argv[2] if len(sys.argv) > 2 else "assets/rt-audio-sim.png"
    d = load(src)

    W, H = 1180, 820
    img = Image.new("RGB", (W, H), BG)
    dr = ImageDraw.Draw(img)

    f_big = font(26)
    f_mid = font(17)
    f_small = font(14)
    f_mono = font(15)

    # ---------------- isometric projection ----------------
    # Room spans box[0..2] .. box[3..5]; centre it and scale to the canvas.
    bx = d["box"]
    cx = (bx[0] + bx[3]) / 2.0
    cy = (bx[1] + bx[4]) / 2.0
    cz = (bx[2] + bx[5]) / 2.0

    scale = 58.0
    ox, oy = W * 0.42, H * 0.46

    def proj(p):
        # Move through the room's vertical centre, then project isometrically.
        x = p[0] - cx
        y = p[1] - cy
        z = p[2] - cz
        # Rotate 45 deg about Y so the box is seen corner-on.
        rx = (x - z) * math.cos(math.radians(30))
        rz = (x + z) * math.sin(math.radians(30))
        return (ox + rx * scale, oy - y * scale * 0.92 - rz * scale * 0.55)

    # ---------------- box ----------------
    x0, y0, z0 = bx[0], bx[1], bx[2]
    x1, y1, z1 = bx[3], bx[4], bx[5]
    corners = {
        "000": (x0, y0, z0),
        "100": (x1, y0, z0),
        "110": (x1, y0, z1),
        "010": (x0, y0, z1),
        "001": (x0, y1, z0),
        "101": (x1, y1, z0),
        "111": (x1, y1, z1),
        "011": (x0, y1, z1),
    }
    edges = [
        ("000", "100"), ("100", "110"), ("110", "010"), ("010", "000"),
        ("001", "101"), ("101", "111"), ("111", "011"), ("011", "001"),
        ("000", "001"), ("100", "101"), ("110", "111"), ("010", "011"),
    ]

    # Back faces lightly filled so the room reads as a volume, not a wireframe.
    for quad in (("001", "101", "111", "011"), ("000", "001", "011", "010"),
                 ("010", "011", "111", "110")):
        dr.polygon([proj(corners[c]) for c in quad], fill=BOX_FACE)

    for a, b in edges:
        dr.line([proj(corners[a]), proj(corners[b])], fill=BOX_EDGE, width=2)

    # ---------------- rays ----------------
    # Draw back-to-front-ish: hidden returns first so visible ones stay on top.
    segs = sorted(d["segments"], key=lambda s: (0 if s[2] else 1))
    for a, b, visible, bounce in segs:
        if visible:
            colour = EARLY if bounce == 0 else LATE
            width = 2 if bounce == 0 else 1
        else:
            colour = HIDDEN
            width = 1
        dr.line([proj(a), proj(b)], fill=colour, width=width)

    # Hit points.
    for a, b, visible, bounce in segs:
        if not visible:
            continue
        p = proj(b)
        r = 3 if bounce == 0 else 2
        dr.ellipse([p[0] - r, p[1] - r, p[0] + r, p[1] + r],
                   fill=EARLY if bounce == 0 else LATE)

    # ---------------- source + listener ----------------
    sp = proj(d["source"])
    lp = proj(d["listener"])
    dr.ellipse([sp[0] - 11, sp[1] - 11, sp[0] + 11, sp[1] + 11], outline=SOURCE, width=3)
    dr.ellipse([sp[0] - 4, sp[1] - 4, sp[0] + 4, sp[1] + 4], fill=SOURCE)
    dr.ellipse([lp[0] - 9, lp[1] - 9, lp[0] + 9, lp[1] + 9], outline=LISTENER, width=3)
    dr.ellipse([lp[0] - 3, lp[1] - 3, lp[0] + 3, lp[1] + 3], fill=LISTENER)

    # Labels go in the empty left margin with leader lines, so they never sit on the rays
    # or under the parameter panel.
    sx, sy = 40, 120
    dr.line([(sx + 132, sy + 8), (sp[0] - 12, sp[1] - 12)], fill=(120, 70, 70), width=1)
    dr.text((sx, sy), "sound source", font=f_small, fill=SOURCE)
    dr.text((sx, sy + 18), f"({d['source'][0]:.1f}, {d['source'][1]:.1f}, "
            f"{d['source'][2]:.1f})", font=f_small, fill=DIM)

    lx2, ly2 = sx, sy + 64
    dr.line([(lx2 + 150, ly2 + 8), (lp[0] - 12, lp[1] + 6)], fill=(60, 110, 130), width=1)
    dr.text((lx2, ly2), "listener", font=f_small, fill=LISTENER)
    dr.text((lx2, ly2 + 18), "rays fire from here", font=f_small, fill=DIM)

    # ---------------- header ----------------
    dr.text((28, 22), "RT Audio (Beta) - measured ray trace", font=f_big, fill=TEXT)
    dr.text((28, 54), f"{d.get('scenario', '')} - every line below is an actual raycast "
            f"from spr::measureSppRoom", font=f_small, fill=DIM)

    # ---------------- legend ----------------
    lx, ly = 28, H - 118
    dr.rectangle([lx, ly, lx + 30, ly + 5], fill=EARLY)
    dr.text((lx + 40, ly - 6), "first bounce, clear return", font=f_small, fill=DIM)
    dr.rectangle([lx, ly + 22, lx + 30, ly + 27], fill=LATE)
    dr.text((lx + 40, ly + 16), "2nd / 3rd bounce, clear return", font=f_small, fill=DIM)
    dr.rectangle([lx, ly + 44, lx + 30, ly + 49], fill=HIDDEN)
    dr.text((lx + 40, ly + 38), "return blocked (occluded path)", font=f_small, fill=DIM)
    dr.text((lx + 40, ly + 60), f"{len(d['segments'])} traced segments", font=f_small,
            fill=DIM)

    # ---------------- parameter panel ----------------
    px, py = W - 402, 92
    pw, ph = 374, 392
    dr.rounded_rectangle([px, py, px + pw, py + ph], radius=10, fill=(20, 23, 31),
                         outline=(52, 58, 70), width=1)
    dr.text((px + 18, py + 14), "what the toggle changes", font=f_mid, fill=TEXT)

    m = d["metrics"]
    e = d["efx"]
    rows = [
        ("rays cast", f"{int(m.get('rays', 0))}"),
        ("visible returns", f"{int(m.get('visibleReturns', 0))}"),
        ("early visibility", f"{m.get('earlyVisibility', 0):.3f}"),
        ("mean visible distance", f"{m.get('meanVisibleDistance', 0):.2f} m"),
        ("", ""),
        ("REFLECTIONS_GAIN", f"{e.get('reflectionsGain', 0):.3f}"),
        ("REFLECTIONS_DELAY", f"{e.get('reflectionsDelay', 0) * 1000:.1f} ms"),
        ("", ""),
        ("OFF state delay", f"{e.get('baselineDelay', 0) * 1000:.1f} ms"),
        ("OFF state gain", f"{e.get('baselineGain', 0):.3f}"),
        ("port chamber", "ON" if e.get("portChamber", 0) else "OFF"),
    ]
    ry = py + 52
    for label, value in rows:
        if label:
            dr.text((px + 18, ry), label, font=f_mono, fill=DIM)
            dr.text((px + pw - 18 - dr.textlength(value, font=f_mono), ry), value,
                    font=f_mono, fill=TEXT)
        ry += 25

    dr.text((px + 18, py + ph - 52),
            "OFF is bit-identical to the", font=f_small, fill=DIM)
    dr.text((px + 18, py + ph - 34),
            "build before this feature.", font=f_small, fill=DIM)

    img.save(out)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
