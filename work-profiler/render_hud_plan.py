"""Offline render of the hud_mode=double plan (runtime/hud_plan.h) across the shape ladder: one labelled frame per
window size and mode, as boxes, on one contact sheet. Needs Pillow.
Usage: gcc -O2 -o /tmp/thp work-profiler/test_hud_plan.c -lm && /tmp/thp --ladder > ladder.txt
       python3 work-profiler/render_hud_plan.py ladder.txt sheet.png"""
import sys
from PIL import Image, ImageDraw, ImageFont

rows = {}
for line in open(sys.argv[1]):
    W, H, asked, mode, why, share, u, name, x, y, w, h, grows = line.split()
    key = (float(W), float(H))
    rows.setdefault(key, {}).setdefault(int(asked), {"mode": int(mode), "why": why, "share": float(share), "pieces": []})[
        "pieces"].append((name, float(x), float(y), float(w), float(h), int(grows)))

try:
    font = ImageFont.truetype("DejaVuSans.ttf", 13)
    bold = ImageFont.truetype("DejaVuSans-Bold.ttf", 15)
except OSError:
    font = bold = ImageFont.load_default()
CELL_W, CELL_H, PAD, HEAD = 560, 330, 16, 40
COL = {"status": (90, 160, 255), "minimap": (90, 220, 140), "escape": (200, 200, 200), "bossrush": (200, 200, 200)}
MODES = {0: "Normal", 1: "Hidden", 2: "Double"}
sheet = Image.new("RGB", (PAD + 2 * (CELL_W + PAD), PAD + len(rows) * (CELL_H + HEAD + PAD)), (24, 24, 28))
d = ImageDraw.Draw(sheet)
for r, ((W, H), modes) in enumerate(rows.items()):
    for c, asked in enumerate(sorted(modes)):
        m = modes[asked]
        s = min(CELL_W / W, CELL_H / H)
        ox = PAD + c * (CELL_W + PAD) + (CELL_W - W * s) / 2
        oy = PAD + r * (CELL_H + HEAD + PAD) + HEAD
        title = "%dx%d  asked %s -> %s" % (W, H, MODES[asked], MODES[m["mode"]])
        if m["why"] != "-":
            title += "  (stepped down: %s)" % m["why"]
        d.text((PAD + c * (CELL_W + PAD), oy - HEAD + 4), title, fill=(255, 255, 255), font=bold)
        d.text((PAD + c * (CELL_W + PAD), oy - HEAD + 22), "groups at Double would cover %.1f %% of the picture" % (m["share"] * 100),
               fill=(170, 170, 170), font=font)
        d.rectangle([ox, oy, ox + W * s, oy + H * s], fill=(52, 56, 64), outline=(255, 210, 0), width=2)
        for name, x, y, w, h, grows in m["pieces"]:
            box = [ox + x * s, oy + y * s, ox + (x + w) * s, oy + (y + h) * s]
            col = COL[name]
            if grows:
                d.rectangle(box, fill=tuple(v // 3 for v in col), outline=col, width=2)
            else:   # shown only at times (escape, Boss Rush): outline only
                d.rectangle(box, outline=col, width=1)
            label = "%s %dx%d" % (name, round(w), round(h))
            tw = d.textlength(label, font=font)
            tx = min(max(box[0] + 3, ox + 2), ox + W * s - tw - 2)
            d.text((tx, box[1] + 2 if grows else box[3] + 2), label, fill=col, font=font)
sheet.save(sys.argv[2])
print(sys.argv[2], sheet.size)
