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

W, H = 2280, 1950
DX = 80  # gap between the apps column and the server, room for arrow labels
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
text(52, 88, "Distributed Real-Time Ride-Booking Platform", 50, "bold")
text(52, 132, "Real-time ride booking in C++20: live state in memory, PostgreSQL as the source of truth", 24, "reg", SUB)

# ---------------------------------------------------------------- left column: apps
LX, LW = 52, 340
box(LX, 465, LW, 100, "Driver apps", "web · React · C# · simulator", "gray")
box(LX, 640, LW, 100, "Live operations map", "every driver and surge zone", "gray")
box(LX, 845, LW, 245, "Rider apps", "web · React · C#", "gray")
box(LX, 1160, LW, 110, "nginx · optional", "TLS 1.3 · https and wss", "pink", dashed=True)

# key
text(LX, 1340, "Key", 23, "semi", SUB)
arrow([(LX, 1385), (LX + 64, 1385)])
text(LX + 82, 1392, "data flow", 20, "reg", SUB)
arrow([(LX + 190, 1385), (LX + 254, 1385)], dashed=True)
text(LX + 272, 1392, "optional", 20, "reg", SUB)

out.append(f'<g transform="translate({DX},0)">')
# ---------------------------------------------------------------- the server process
SX, SY, SW, SH = 445, 168, 1160, 1232
group(SX, SY, SW, SH, "uberlite_server · one C++20 process, one thread per job", "server", sw=3)

# several nodes (optional)
group(470, 220, 1110, 180, "Several nodes · optional", "pink")
box(495, 275, 500, 100, "Shard map", "rendezvous hashing on H3 cells", "pink", dashed=True)
box(1040, 275, 515, 100, "Node relay", "307 redirects · driver handoff", "pink", dashed=True)

# network
group(492, 420, 318, 700, "Network · Drogon ×4", "peach")
box(510, 465, 282, 100, "Driver WebSocket", "32-byte GPS pings", "peach")
box(510, 650, 282, 110, "Auth on every call", "JWT · revocation list", "peach")
box(510, 845, 282, 100, "HTTP API", "quote · book · route", "peach")
box(510, 990, 282, 100, "Rider WebSocket", "live trip pushes", "peach")

# live location
group(855, 420, 725, 330, "Live location · in memory", "green")
box(880, 465, 300, 100, "Shard queues", "lock-free, bounded", "green")
box(1235, 465, 320, 100, "Geo shard threads ×4", "one writer per driver", "green")
box(880, 620, 300, 100, "Geo index", "H3 hexagons, ring search", "green")
box(1235, 620, 320, 100, "Driver registry", "CAS state · seqlock position", "green")

# matching
group(855, 790, 725, 330, "Matching", "lav")
box(880, 845, 310, 100, "Dispatcher", "4 threads, event-driven", "lav")
box(1250, 845, 305, 100, "Waiting index", "oldest trip first, per zone", "lav")
box(975, 990, 270, 100, "Road graph", "Dijkstra drive times", "lav", dashed=True)
box(1275, 990, 280, 100, "Batch solver", "Hungarian, every 2 s", "lav", dashed=True)

# background threads
group(470, 1160, 1110, 215, "Background threads", "white")
bx = [492, 710, 928, 1146, 1364]
names = [("Recovery", "Postgres + Redis"), ("Surge engine", "EWMA, every 5 s"), ("Revocations", "sync from Redis"),
         ("Redis flush", "positions, 1 s"), ("Trace archiver", "io_uring + LZ4")]
for x, (t, s) in zip(bx, names):
    box(x, 1215, 198, 120, t, s, "white" if t == "Recovery" else "lav")

# ---------------------------------------------------------------- right column
RX, RW = 1655, 490
box(RX, 275, RW, 100, "Other nodes · optional", "same server, other city areas", "pink", dashed=True)

group(RX, 420, RW, 330, "No double booking · 3 layers", "pink")
box(RX + 25, 465, RW - 50, 80, "CAS reservation", "one matcher wins", "pink")
box(RX + 25, 560, RW - 50, 80, "Optimistic SQL", "UPDATE … WHERE state = from", "pink")
box(RX + 25, 655, RW - 50, 80, "Partial unique index", "one active trip per driver", "pink")

group(RX, 790, RW, 585, "Storage", "lav")
box(RX + 25, 845, RW - 50, 120, "PostgreSQL + PostGIS", "trips, audit log, quotes, tokens", "yellow")
box(RX + 25, 1000, RW - 50, 120, "Redis", "positions · revocations · pub/sub", "yellow")
box(RX + 25, 1215, RW - 50, 120, "data/traces/", "GPS history, CRC32C blocks", "yellow")

# ---------------------------------------------------------------- arrows
# apps -> server (inside the shifted group, so the apps' right edge is at 392 - DX = 312)
arrow([(312, 500), (510, 500)], "pings, commands", (322, 490))
arrow([(510, 535), (312, 535)], "offers, acks", (322, 562))
arrow([(312, 690), (350, 690), (350, 868), (510, 868)])
text(362, 790, "snapshot", 19, "semi", LABEL)
arrow([(312, 915), (510, 915)], "quote, book", (362, 905))
arrow([(510, 1040), (312, 1040)], "trip updates", (322, 1030))
arrow([(312, 1215), (445, 1215)], "TLS in front", (322, 1205), dashed=True)

# location pipeline
arrow([(792, 515), (880, 515)])
arrow([(1180, 515), (1235, 515)])
arrow([(1395, 565), (1395, 620)])
arrow([(1270, 565), (1270, 592), (1030, 592), (1030, 620)])
arrow([(1060, 720), (1060, 845)], "nearest idle", (1072, 777))
arrow([(1212, 845), (1212, 670), (1235, 670)], "CAS", (1224, 777))

# matching
arrow([(792, 895), (880, 895)], "new trip", (800, 885))
arrow([(1190, 895), (1250, 895)])
arrow([(920, 945), (920, 1040), (792, 1040)])
arrow([(1110, 990), (1110, 945)], dashed=True)
arrow([(1415, 990), (1415, 945)], dashed=True)

# to storage and other nodes
arrow([(1580, 905), (1680, 905)], "SQL", (1600, 893))
arrow([(1555, 325), (1655, 325)], dashed=True)
text(1572, 313, "pub/sub", 19, "semi", LABEL)
arrow([(1245, 1215), (1245, 1145), (1760, 1145), (1760, 1120)], "batched", (1262, 1136))
arrow([(1562, 1275), (1680, 1275)])

out.append("</g>")
# observability
group(52, 1440, 2173, 205, "Observability", "pink")
box(550, 1500, 360, 110, "Lock-free histograms", "p50 to p999 per stage", "lav")
box(990, 1500, 360, 110, "/metrics · /v1/stats", "Prometheus text, JSON", "lav")
box(1430, 1500, 330, 110, "Prometheus · optional", "scrapes every few s", "pink", dashed=True)
box(1840, 1500, 360, 110, "Grafana · optional", "latency, queues, trips", "pink", dashed=True)
arrow([(730, 1400), (730, 1500)], "every stage timed", (742, 1430))
arrow([(910, 1555), (990, 1555)])
arrow([(1350, 1555), (1430, 1555)], dashed=True)
arrow([(1760, 1555), (1840, 1555)], dashed=True)

# testing
group(52, 1680, 2173, 220, "Testing", "white")
tw, tg, tx = 490, 50, 90
tests = [("Load simulator", "thousands of drivers and riders"), ("74 unit tests", "ThreadSanitizer, AddressSanitizer"),
         ("Crash test", "kill -9, then 7 invariant checks"), ("Browser test", "a full ride in real Chrome")]
for i, (t, s) in enumerate(tests):
    box(tx + i * (tw + tg) + 15, 1745, tw, 115, t, s, "gray")

svg = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" '
       f'font-family="Inter, \'Segoe UI\', Helvetica, Arial, sans-serif">\n'
       '<defs><marker id="ah" viewBox="0 0 12 12" refX="10.5" refY="6" markerWidth="12" markerHeight="12" '
       'markerUnits="userSpaceOnUse" orient="auto"><path d="M0,0 L12,6 L0,12 z" fill="#2B2939"/></marker></defs>\n'
       + "\n".join(out) + "\n</svg>\n")
open(sys.argv[1], "w").write(svg)
for w_ in warnings:
    print("WARN", w_)
print("written", sys.argv[1])
