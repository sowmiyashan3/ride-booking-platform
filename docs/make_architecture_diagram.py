"""Run: python3 docs/make_architecture_diagram.py docs/architecture.svg
     rsvg-convert -w 2280 docs/architecture.svg -o docs/architecture.png
Needs the Inter font (apt install fonts-inter), used to check that every label fits its box.

Draws docs/architecture.svg for the ride-booking platform:
cream background, pastel rounded boxes, coloured group panels, labelled orthogonal arrows, a key."""
import sys
from html import escape
from PIL import ImageFont

FONT_DIR = "/usr/share/fonts/opentype/inter/"
F = {
    "bold": lambda s: ImageFont.truetype(FONT_DIR + "Inter-Bold.otf", s),
    "semi": lambda s: ImageFont.truetype(FONT_DIR + "Inter-SemiBold.otf", s),
    "reg": lambda s: ImageFont.truetype(FONT_DIR + "Inter-Regular.otf", s),
}
WEIGHT = {"bold": 700, "semi": 600, "reg": 400}

INK, SUB, ARROW, LABEL = "#1F1D2E", "#5E5A70", "#2B2939", "#4A4660"
STYLES = {  # box fill, stroke
    "lav": ("#EEEBFD", "#8F85DF"),
    "peach": ("#FFEFE6", "#E59A6A"),
    "green": ("#E6F6EC", "#5DB37E"),
    "yellow": ("#FFF5D6", "#D4B03C"),
    "pink": ("#FDE3EA", "#DB7F9C"),
    "gray": ("#F0EEF2", "#A8A3B4"),
    "white": ("#FFFFFF", "#A8A3B4"),
}
GROUPS = {  # fill, stroke, label colour
    "lav": ("#EEEAFD", "#9A90E6", "#6E62C8"),
    "peach": ("#FDE8DD", "#EBA77E", "#B0602A"),
    "green": ("#E3F4EA", "#6CBB8A", "#2C8452"),
    "pink": ("#FDE6EC", "#DE8FA6", "#C04A6E"),
    "white": ("#FFFFFF", "#A8A3B4", "#6B6680"),
    "server": ("#FFFFFF", "#8F85DF", "#6E62C8"),
}

W, H = 1940, 1150
out = []
warnings = []


def width(text, weight, size):
    return F[weight](size).getlength(text)


def text(x, y, s, size, weight="reg", color=INK, anchor="start"):
    out.append(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" font-weight="{WEIGHT[weight]}" '
               f'fill="{color}" text-anchor="{anchor}">{escape(s)}</text>')


def group(x, y, w, h, label, style, sw=2.5):
    fill, stroke, lc = GROUPS[style]
    out.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="22" fill="{fill}" stroke="{stroke}" stroke-width="{sw}"/>')
    text(x + 26, y + 36, label, 23, "semi", lc)


def box(x, y, w, h, title, sub=None, style="lav", dashed=False):
    fill, stroke = STYLES[style]
    dash = ' stroke-dasharray="9 7"' if dashed else ""
    out.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="16" fill="{fill}" stroke="{stroke}" stroke-width="2.5"{dash}/>')
    cx = x + w / 2
    ts, ss = 24, 19
    for s, size, wt in ((title, ts, "semi"), (sub, ss, "reg")):
        if s and width(s, wt, size) > w - 28:
            warnings.append(f"too wide: {s!r} ({width(s, wt, size):.0f} > {w - 28})")
    if sub:
        text(cx, y + h / 2 - 4, title, ts, "semi", INK, "middle")
        text(cx, y + h / 2 + 26, sub, ss, "reg", SUB, "middle")
    else:
        text(cx, y + h / 2 + 8, title, ts, "semi", INK, "middle")


def arrow(points, label=None, at=None, dashed=False, anchor="start", head=True):
    d = "M " + " L ".join(f"{px} {py}" for px, py in points)
    dash = ' stroke-dasharray="8 7"' if dashed else ""
    marker = ' marker-end="url(#ah)"' if head else ""
    out.append(f'<path d="{d}" fill="none" stroke="{ARROW}" stroke-width="2.6" stroke-linejoin="round"{dash}{marker}/>')
    if label:
        lx, ly = at
        text(lx, ly, label, 19, "semi", LABEL, anchor)


# ---------------------------------------------------------------- frame
out.append(f'<rect width="{W}" height="{H}" fill="#FDF7F1"/>')
text(52, 88, "Distributed Real-Time Ride-Booking Platform", 48, "bold")
text(52, 130, "C++20 server: live state in memory, PostgreSQL as the source of truth", 24, "reg", SUB)

# ---------------------------------------------------------------- apps
box(52, 300, 300, 110, "Driver apps", "web · React · C# · simulator", "gray")
box(52, 555, 300, 245, "Rider apps", "web · React · C#", "gray")

text(52, 930, "Key", 23, "semi", SUB)
arrow([(52, 972), (116, 972)])
text(134, 979, "data flow", 20, "reg", SUB)
arrow([(52, 1017), (116, 1017)], dashed=True)
text(134, 1024, "optional", 20, "reg", SUB)

# ---------------------------------------------------------------- server
group(430, 175, 1010, 900, "Server · one C++20 process, one thread per job", "server", sw=3)

group(455, 225, 300, 600, "Network", "peach")
box(475, 300, 260, 110, "Driver WebSocket", "32-byte GPS pings", "peach")
box(475, 432, 260, 100, "JWT auth", "15-min tokens, revocable", "peach")
box(475, 555, 260, 110, "HTTP API", "quote · book · cancel", "peach")
box(475, 690, 260, 110, "Rider WebSocket", "live trip updates", "peach")

group(790, 225, 625, 245, "Live location · in memory", "green")
box(815, 300, 280, 110, "Geo shard threads", "4 threads, lock-free", "green")
box(1125, 300, 265, 110, "Geo index", "H3 hexagon grid", "green")

group(790, 505, 625, 320, "Matching", "lav")
box(815, 555, 280, 110, "Dispatcher", "4 threads, CAS reserve", "lav")
box(1125, 555, 265, 110, "Smarter matching", "road ETA · batch", "lav", dashed=True)
box(905, 695, 485, 105, "No double booking", "CAS · optimistic SQL · unique index", "pink")

group(455, 860, 960, 190, "Background threads", "white")
box(480, 910, 280, 110, "Surge pricing", "every 5 s", "lav")
box(795, 910, 280, 110, "Redis flush", "positions, every 1 s", "lav")
box(1110, 910, 280, 110, "Trace archiver", "io_uring + LZ4", "lav")

# ---------------------------------------------------------------- right column
box(1490, 300, 400, 110, "Other servers · optional", "each owns part of the city", "pink", dashed=True)
group(1490, 505, 400, 570, "Storage", "lav")
box(1515, 555, 350, 110, "PostgreSQL + PostGIS", "trips, audit log, quotes", "yellow")
box(1515, 715, 350, 110, "Redis", "positions · pub/sub", "yellow")
box(1515, 910, 350, 110, "GPS trace files", "compressed, checksummed", "yellow")

# ---------------------------------------------------------------- arrows
arrow([(352, 340), (475, 340)], "pings", (362, 330))
arrow([(475, 372), (352, 372)], "offers", (362, 398))
arrow([(352, 610), (475, 610)], "book", (362, 600))
arrow([(475, 745), (352, 745)], "updates", (362, 735))

arrow([(735, 355), (815, 355)])
arrow([(1095, 355), (1125, 355)])
arrow([(1258, 410), (1258, 488), (1000, 488), (1000, 555)], "nearest free drivers", (1012, 535))
arrow([(735, 610), (815, 610)], "trip", (748, 600))
arrow([(1125, 610), (1095, 610)], dashed=True)
arrow([(860, 665), (860, 745), (735, 745)])
arrow([(1000, 665), (1000, 695)])

arrow([(1415, 610), (1515, 610)], "SQL", (1440, 600))
arrow([(935, 910), (935, 842), (1690, 842), (1690, 825)])
arrow([(1390, 965), (1515, 965)])
arrow([(1690, 410), (1690, 505)], "pub/sub", (1702, 465), dashed=True)
svg = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" '
       f'font-family="Inter, \'Segoe UI\', Helvetica, Arial, sans-serif">\n'
       '<defs><marker id="ah" viewBox="0 0 12 12" refX="10.5" refY="6" markerWidth="12" markerHeight="12" '
       'markerUnits="userSpaceOnUse" orient="auto"><path d="M0,0 L12,6 L0,12 z" fill="#2B2939"/></marker></defs>\n'
       + "\n".join(out) + "\n</svg>\n")
open(sys.argv[1], "w").write(svg)
for w_ in warnings:
    print("WARN", w_)
print("written", sys.argv[1])
