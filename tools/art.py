"""Draws the icon, the LiveArea pictures and the README banner. Everything here is drawn from
scratch, nothing is taken from the game. Needs Microsoft Edge (or Chrome) and ffmpeg:

    python tools/art.py [--browser <msedge.exe>] [--ffmpeg <ffmpeg.exe>] [--out <folder>]

Without --out the files of the project are replaced: packaging/*.png, packaging/icon.ico and
docs/banner.png. The Vita accepts only pictures with a palette of 256 colours.
"""
import argparse
import math
import pathlib
import random
import shutil
import struct
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
INK = "#17060f"

DEFS = f"""
<defs>
 <linearGradient id="liquid" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#ffa6c9"/><stop offset=".45" stop-color="#ff4f90"/><stop offset="1" stop-color="#c00f57"/></linearGradient>
 <linearGradient id="glass" x1="0" y1="0" x2="1" y2="0"><stop offset="0" stop-color="#fff" stop-opacity=".62"/><stop offset=".3" stop-color="#ffe3ef" stop-opacity=".3"/><stop offset=".75" stop-color="#ffd0e4" stop-opacity=".24"/><stop offset="1" stop-color="#fff" stop-opacity=".5"/></linearGradient>
 <linearGradient id="horn" x1="0" y1="0" x2=".6" y2="1"><stop offset="0" stop-color="#efe6ee"/><stop offset=".55" stop-color="#a596a8"/><stop offset="1" stop-color="#65546a"/></linearGradient>
 <linearGradient id="letters" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#ffd9e7"/><stop offset=".34" stop-color="#ff7eae"/><stop offset=".62" stop-color="#ff2f7b"/><stop offset="1" stop-color="#b80c52"/></linearGradient>
 <linearGradient id="pale" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#ffffff"/><stop offset="1" stop-color="#f3c3d8"/></linearGradient>
 <linearGradient id="pane" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#ffd0ea"/><stop offset=".45" stop-color="#ff6fbd"/><stop offset="1" stop-color="#8d1472"/></linearGradient>
 <linearGradient id="wall" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#2a0c22"/><stop offset="1" stop-color="#0c040b"/></linearGradient>
 <linearGradient id="shelf" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#c23bb4"/><stop offset="1" stop-color="#5a1262"/></linearGradient>
 <linearGradient id="bar" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#4a1528"/><stop offset=".12" stop-color="#2a0b18"/><stop offset="1" stop-color="#0b0308"/></linearGradient>
 <radialGradient id="heat"><stop offset="0" stop-color="#ff5fa8" stop-opacity=".85"/><stop offset=".5" stop-color="#d81f7c" stop-opacity=".32"/><stop offset="1" stop-color="#d81f7c" stop-opacity="0"/></radialGradient>
 <radialGradient id="flame"><stop offset="0" stop-color="#ffe9c2"/><stop offset=".3" stop-color="#ff9a6b" stop-opacity=".75"/><stop offset="1" stop-color="#ff3d7a" stop-opacity="0"/></radialGradient>
 <radialGradient id="back" cx=".5" cy=".42" r=".72"><stop offset="0" stop-color="#ff5b9c"/><stop offset=".42" stop-color="#b3155f"/><stop offset="1" stop-color="#250718"/></radialGradient>
 <radialGradient id="dim" cx=".5" cy=".45" r=".75"><stop offset=".45" stop-color="#050104" stop-opacity="0"/><stop offset="1" stop-color="#050104" stop-opacity=".9"/></radialGradient>
 <linearGradient id="side"><stop offset="0" stop-color="#0d040b" stop-opacity="0"/><stop offset=".2" stop-color="#0d040b" stop-opacity=".5"/><stop offset="1" stop-color="#0d040b" stop-opacity=".5"/></linearGradient>
 <filter id="soft" x="-40%" y="-40%" width="180%" height="180%"><feGaussianBlur stdDeviation="1.3"/></filter>
 <filter id="glow" x="-60%" y="-60%" width="220%" height="220%"><feGaussianBlur stdDeviation="16"/></filter>
</defs>"""


def place(body, x, y, s=1.0, extra=""):
    return f'<g transform="translate({x:.2f} {y:.2f}) scale({s:.4f}) {extra}">{body}</g>'


# ---- the shot glass with horns: about 280 wide and 290 high around (0, 0) ----------------------
def horn():
    ridges = "".join(f'<path d="{d}"/>' for d in (
        "M24,-104 Q54,-100 82,-92", "M31,-131 Q58,-122 84,-108", "M48,-153 Q68,-140 90,-124",
        "M76,-166 Q88,-150 100,-130", "M106,-160 Q110,-146 113,-131"))
    return f"""<path d="M24,-70 C10,-150 84,-196 130,-148 C150,-126 146,-100 130,-84 C131,-112 116,-134 98,-126 C82,-118 80,-94 84,-70 Z"
      fill="url(#horn)" stroke="{INK}" stroke-width="10" stroke-linejoin="round"/>
      <g fill="none" stroke="{INK}" stroke-width="4.5" stroke-linecap="round" opacity=".62">{ridges}</g>"""


def mascot():
    body = "M-80,-72 L-60,92 Q-58,106 -44,106 L44,106 Q58,106 60,92 L80,-72 Z"
    return f"""
    {horn()}<g transform="scale(-1 1)">{horn()}</g>
    <path d="{body}" fill="#3a0c25" fill-opacity=".72"/>
    <path d="M-69,-28 C-44,-44 -22,-14 4,-28 C28,-42 48,-18 69,-30 L56,70 Q54,80 43,80 L-43,80 Q-54,80 -56,70 Z" fill="url(#liquid)"/>
    <path d="M-69,-28 C-44,-44 -22,-14 4,-28 C28,-42 48,-18 69,-30" fill="none" stroke="#ffe0ec" stroke-width="6"/>
    <path d="{body}" fill="url(#glass)" stroke="{INK}" stroke-width="11" stroke-linejoin="round"/>
    <path d="M-46,93 H46" stroke="#fff" stroke-opacity=".6" stroke-width="8" stroke-linecap="round"/>
    <ellipse cx="0" cy="-72" rx="80" ry="14" fill="#ffe9f2" fill-opacity=".5" stroke="{INK}" stroke-width="10"/>
    <ellipse cx="0" cy="-70" rx="62" ry="7" fill="#7a1743" fill-opacity=".55"/>
    <path d="M-61,-46 L-47,64" stroke="#fff" stroke-opacity=".9" stroke-width="8" stroke-linecap="round"/>
    <g fill="#ff1e68" fill-opacity=".6"><ellipse cx="-39" cy="35" rx="11" ry="6"/><ellipse cx="39" cy="35" rx="11" ry="6"/></g>
    <circle cx="-26" cy="9" r="19" fill="{INK}"/><path d="M-26,-3 V21 M-38,9 H-14" stroke="#fff" stroke-width="6" stroke-linecap="round"/>
    <circle cx="26" cy="9" r="19" fill="#fff" stroke="{INK}" stroke-width="6"/><circle cx="26" cy="9" r="9.5" fill="none" stroke="#ff1f69" stroke-width="6"/>
    <circle cx="26" cy="9" r="3.4" fill="{INK}"/>
    <path d="M-15,36 Q0,54 15,36 Z" fill="{INK}" stroke="{INK}" stroke-width="5" stroke-linejoin="round"/>
    <path d="M1,45 C1,52 2,60 5,64 A5.4,5.4 0 0 0 11,60 C13,54 11,47 9,43 Z" fill="#ffe7f0" stroke="{INK}" stroke-width="3"/>
    """


# ---- letters: 140 high, stems 28 wide with a thorn in the middle -------------------------------
def stem(x, top=0, bottom=140, w=28, thorn=70):
    return (f"M{x-9},{top} H{x+w+9} L{x+w},{top+12} V{thorn-11} L{x+w+9},{thorn} L{x+w},{thorn+11} V{bottom-12} L{x+w+9},{bottom} "
            f"H{x-9} L{x},{bottom-12} V{thorn+11} L{x-9},{thorn} L{x},{thorn-11} V{top+12} Z")


GLYPHS = {
    "P": (104, [stem(10), "M30,0 H64 Q102,4 102,34 L109,42 L102,50 Q102,82 64,86 H30 Z M38,17 V69 H56 Q72,66 72,43 Q72,20 56,17 Z"]),
    "U": (116, ["M1,0 H47 L38,12 V59 L47,70 L38,81 V100 Q40,118 58,120 Q76,118 78,100 V81 L69,70 L78,59 V12 L69,0 H115 L106,12 V59 L115,70 "
                "L106,81 V104 Q104,136 66,139 L58,150 L50,139 Q12,136 10,104 V81 L1,70 L10,59 V12 Z"]),
    "K": (116, [stem(10), "M34,64 L74,12 L66,0 H116 L104,10 L64,62 L104,126 L118,140 H66 L73,128 L42,82 L34,88 Z"]),
    "E": (96, [stem(10), "M30,0 H92 L95,34 Q86,18 70,17 H30 Z M30,61 H62 L73,50 V91 L62,79 H30 Z M30,123 H70 Q88,121 97,102 L93,140 H30 Z"]),
    "Y": (116, ["M-3,0 H44 L37,11 L59,54 L80,11 L72,0 H119 L107,11 L73,78 V128 L83,140 H35 L45,128 V78 L9,11 Z"]),
    "V": (112, ["M-3,0 H43 L36,12 L57,92 L78,12 L70,0 H115 L105,12 L68,134 L56,152 L44,134 L7,12 Z"]),
    "I": (48, [stem(10)]),
    "T": (106, ["M-2,0 H108 L111,40 Q100,19 80,18 H67 V59 L76,70 L67,81 V128 L77,140 H29 L39,128 V81 L30,70 L39,59 V18 H26 Q6,19 -5,40 Z"]),
    "A": (116, ["M58,-12 L70,6 L106,128 L119,140 H71 L79,128 L73,104 H42 L36,128 L45,140 H-3 L9,128 L46,6 Z M57,44 L47,87 H68 Z"]),
}


def word(text, fill="url(#letters)", gap=13, outline=22, drips=(), rim="#fff"):
    """The word from its upper left corner, and its width."""
    x, shapes = 0.0, []
    for c in text:
        wide, paths = GLYPHS[c]
        shapes += [f'<path transform="translate({x:.1f} 0)" fill-rule="evenodd" d="{d}"/>' for d in paths]
        x += wide + gap
    for at, length, r in drips:
        shapes.append(f'<path d="M{at-r*1.5},134 Q{at-r},{140} {at-r*.8},{140+length*.6} A{r},{r*1.25} 0 1 0 {at+r*.8},{140+length*.6} '
                      f'Q{at+r},{140} {at+r*1.5},134 Z"/>')
    all_ = "".join(shapes)
    # One gradient over the whole word: the shapes are a mask.
    name = "word" + text
    width = x - gap
    return f"""<mask id="{name}" maskUnits="userSpaceOnUse" x="-30" y="-30" width="{width+60:.0f}" height="260"><g fill="#fff">{all_}</g></mask>
      <g fill="{INK}" stroke="{INK}" stroke-width="{outline}" stroke-linejoin="round">{all_}</g>
      <g fill="none" stroke="{rim}" stroke-opacity=".16" stroke-width="{outline*.3:.1f}" stroke-linejoin="round">{all_}</g>
      <rect mask="url(#{name})" x="-30" y="-14" width="{width+60:.0f}" height="{190}" fill="{fill}"/>
      <g mask="url(#{name})"><path d="M-30,-20 H{width+30:.0f} V44 Q{width/2:.0f},66 -30,48 Z" fill="#fff" fill-opacity=".2"/></g>""", width


# ---- the bar ------------------------------------------------------------------------------------
def arch(x, y, w, h):
    return f"M{x-w/2:.1f},{y:.1f} V{y-h+w*.55:.1f} Q{x-w/2:.1f},{y-h+w*.12:.1f} {x:.1f},{y-h:.1f} Q{x+w/2:.1f},{y-h+w*.12:.1f} {x+w/2:.1f},{y-h+w*.55:.1f} V{y:.1f} Z"


def window(x, y, w, h):
    bars = "".join(f"M{x+w*k:.1f},{y:.1f} V{y-h-4:.1f} " for k in (-.25, 0, .25))
    bars += "".join(f"M{x-w/2:.1f},{y-h*k:.1f} H{x+w/2:.1f} " for k in (.2, .4, .6))
    r = w * .19
    top = y - h + w * .42
    return f"""<path d="{arch(x, y, w*1.16, h*1.08)}" fill="#ff5bb0" opacity=".5" filter="url(#glow)"/>
      <path d="{arch(x, y, w*1.12, h*1.05)}" fill="#1a0714"/>
      <clipPath id="pane{int(x)}"><path d="{arch(x, y, w, h)}"/></clipPath>
      <path d="{arch(x, y, w, h)}" fill="url(#pane)"/>
      <g clip-path="url(#pane{int(x)})" fill="none" stroke="#2a0a20" stroke-width="{w*.026:.1f}"><path d="{bars}"/>
      <circle cx="{x}" cy="{top:.1f}" r="{r:.1f}" fill="#ffc6e4"/><path d="M{x-r:.1f},{top:.1f} H{x+r:.1f} M{x:.1f},{top-r:.1f} V{top+r:.1f}"/></g>"""


def bottle(x, y, w, h, kind, colour):
    n = w * (.34 if kind != 2 else .42)
    s = h * (.42 if kind == 0 else .5 if kind == 1 else .34)
    return (f'<path d="M{x-w/2:.1f},{y:.1f} V{y-h+s:.1f} Q{x-w/2:.1f},{y-h+s*.62:.1f} {x-n/2:.1f},{y-h+s*.5:.1f} V{y-h:.1f} H{x+n/2:.1f} V{y-h+s*.5:.1f} '
            f'Q{x+w/2:.1f},{y-h+s*.62:.1f} {x+w/2:.1f},{y-h+s:.1f} V{y:.1f} Z" fill="{colour}"/>'
            f'<path d="M{x-w*.32:.1f},{y-h*.1:.1f} V{y-h+s*1.15:.1f}" stroke="#ffd3ee" stroke-opacity=".45" stroke-width="{w*.1:.1f}"/>')


def shelves(x, y, w, h, rows, dice):
    out = [f'<rect x="{x:.1f}" y="{y-h:.1f}" width="{w:.1f}" height="{h:.1f}" fill="#d53ac4" opacity=".35" filter="url(#glow)"/>',
           f'<rect x="{x-6:.1f}" y="{y-h-6:.1f}" width="{w+12:.1f}" height="{h+12:.1f}" fill="#15060f"/>',
           f'<rect x="{x:.1f}" y="{y-h:.1f}" width="{w:.1f}" height="{h:.1f}" fill="url(#shelf)"/>']
    step = h / rows
    for r in range(rows):
        base, at = y - r * step - 5, x + 7
        while True:
            bw = dice.uniform(.17, .28) * step
            if at + bw > x + w - 5:
                break
            out.append(bottle(at + bw / 2, base, bw, step * dice.uniform(.52, .84), dice.randrange(3),
                              dice.choice(("#3b0a45", "#571152", "#7b1660", "#2a0733", "#a51f6c", "#48105a"))))
            at += bw + step * .05
        out.append(f'<rect x="{x:.1f}" y="{base:.1f}" width="{w:.1f}" height="6" fill="#1d0815"/>')
    return "".join(out)


def candle(x, y, h):
    return f"""<circle cx="{x}" cy="{y-h-9}" r="46" fill="url(#flame)" opacity=".8"/>
      <path d="M{x-7},{y} V{y-h} Q{x},{y-h-4} {x+7},{y-h} V{y} Z" fill="#f2b7c4"/><path d="M{x+1},{y} V{y-h} L{x+7},{y-h} V{y} Z" fill="#a84766"/>
      <path d="M{x},{y-h-22} Q{x+8},{y-h-8} {x},{y-h-2} Q{x-8},{y-h-8} {x},{y-h-22} Z" fill="#fff1cf"/>"""


def shot(x, y, s):
    glass = f"""<path d="M-26,-62 L-19,-5 Q-18,0 -13,0 H13 Q18,0 19,-5 L26,-62 Z" fill="#3a0c25" fill-opacity=".5"/>
      <path d="M-22.5,-40 L-17.5,-11 H17.5 L22.5,-40 Q0,-34 -22.5,-40 Z" fill="url(#liquid)"/>
      <path d="M-26,-62 L-19,-5 Q-18,0 -13,0 H13 Q18,0 19,-5 L26,-62 Z" fill="url(#glass)" stroke="{INK}" stroke-width="4.5" stroke-linejoin="round"/>
      <ellipse cx="0" cy="-62" rx="26" ry="5" fill="#ffe9f2" fill-opacity=".45" stroke="{INK}" stroke-width="4"/>
      <path d="M-18,-50 L-14,-16" stroke="#fff" stroke-opacity=".85" stroke-width="3.4" stroke-linecap="round"/>
      <path d="M-34,0 H34" stroke="#ff6aa6" stroke-opacity=".35" stroke-width="3" stroke-linecap="round"/>"""
    return place(glass, x, y, s)


def ask(x, y, s):
    mark = "M-13,-26 Q-12,-42 2,-42 Q17,-41 17,-27 Q17,-17 7,-12 Q3,-9 4,-2 M4,9 V10"
    return place(f'<g fill="none" stroke-linecap="round" stroke-linejoin="round"><path d="{mark}" stroke="{INK}" stroke-width="16"/>'
                 f'<path d="{mark}" stroke="#fff4f8" stroke-width="8"/></g>', x, y, s)


def room(w, h, counter, cx, win, side, rows, seed=5):
    """Window at cx (width, height), shelves of the width `side` from both edges, the counter at `counter`."""
    dice = random.Random(seed)
    ww, wh = win
    out = [f'<rect width="{w}" height="{h}" fill="url(#wall)"/>', window(cx, counter + 4, ww, wh)]
    tall = wh * .86
    for x in side[0]:
        out.append(shelves(x, counter + 4, side[1], tall, rows, dice))
    scene = f'<g filter="url(#soft)">{"".join(out)}</g>'
    return f"""{scene}<ellipse cx="{cx}" cy="{counter-wh*.35:.0f}" rx="{ww*1.5:.0f}" ry="{wh*.8:.0f}" fill="url(#heat)" opacity=".55"/>
      <rect y="{counter}" width="{w}" height="{h-counter}" fill="url(#bar)"/><rect y="{counter}" width="{w}" height="3" fill="#ff7db1" opacity=".55"/>
      <ellipse cx="{cx}" cy="{counter+8}" rx="{ww*1.25:.0f}" ry="{(h-counter)*.34:.0f}" fill="url(#heat)" opacity=".45"/>"""


def dust(w, h, count, seed):
    dice = random.Random(seed)
    return "".join(f'<circle cx="{dice.uniform(0, w):.0f}" cy="{dice.uniform(0, h):.0f}" r="{dice.uniform(.7, 2.2):.1f}" fill="#ffd3e8" opacity="{dice.uniform(.15, .6):.2f}"/>'
                   for _ in range(count))


# ---- pictures -----------------------------------------------------------------------------------
def icon(size=128):
    rays = "".join(f'<path d="M64,60 L{64+130*math.cos(a-.11):.1f},{60+130*math.sin(a-.11):.1f} L{64+130*math.cos(a+.11):.1f},{60+130*math.sin(a+.11):.1f} Z"/>'
                   for a in (k * math.pi / 7 for k in range(14)))
    return 128, 128, f"""<rect width="128" height="128" fill="url(#back)"/><g fill="#ffb4d4" opacity=".17">{rays}</g>
      <circle cx="64" cy="64" r="46" fill="#ff8fbd" opacity=".28"/><ellipse cx="64" cy="112" rx="30" ry="5" fill="#120409" opacity=".55"/>
      {place(mascot(), 64, 72.5, .372)}"""


def background():
    w, h = 840, 500
    title, wide = word("PUKEY", drips=((22, 30, 5), (168, 44, 6), (322, 24, 5), (438, 38, 6)))
    vita, vwide = word("VITA", fill="url(#pale)", outline=26)
    s, v = .72, .33
    x = (w - wide * s) / 2
    return w, h, f"""{room(w, h, 392, 420, (270, 372), ((14, 128, 616, 730), 96), 4)}
      {place(shot(0, 0, 1), 176, 452, 1.15)}{place(shot(0, 0, 1), 420, 466, 1.25)}{place(shot(0, 0, 1), 664, 452, 1.15)}
      {ask(176, 366, .74)}{ask(420, 372, .8)}{ask(664, 366, .74)}
      {candle(52, 446, 40)}{candle(84, 462, 24)}{candle(788, 446, 40)}{candle(756, 462, 24)}
      <rect width="{w}" height="{h}" fill="url(#dim)"/>{dust(w, h, 40, 3)}
      {place(title, x, 22, s)}{place(vita, x+wide*s-vwide*v+6, 128, v)}"""


def startup():
    w, h = 280, 158
    return w, h, f"""{room(w, h, 124, 140, (112, 122), ((4, 56, 182, 234), 42), 3, 9)}
      <rect width="{w}" height="{h}" fill="url(#dim)"/>{shot(52, 142, .72)}{shot(228, 142, .72)}{ask(52, 90, .44)}{ask(228, 90, .44)}
      {place(mascot(), 140, 92, .44)}<rect x="1.5" y="1.5" width="{w-3}" height="{h-3}" fill="none" stroke="#ff6aa6" stroke-opacity=".8" stroke-width="3"/>"""


def banner():
    w, h = 1280, 460
    title, wide = word("PUKEY", drips=((22, 34, 5), (168, 48, 6), (322, 26, 5), (438, 42, 6)))
    vita, vwide = word("VITA", fill="url(#pale)", outline=24)
    s, v = 1.17, .62
    x = 520
    line = x + 14
    return w, h, f"""{room(w, h, 356, 250, (300, 372), ((-30, 1090), 0), 4)}
      <g filter="url(#soft)">{shelves(480, 360, 132, 316, 4, random.Random(2))}{shelves(636, 360, 132, 316, 4, random.Random(8))}{shelves(792, 360, 132, 316, 4, random.Random(4))}
      {shelves(948, 360, 132, 316, 4, random.Random(6))}{shelves(1104, 360, 150, 316, 4, random.Random(12))}{shelves(-62, 360, 110, 316, 4, random.Random(7))}</g>
      <rect y="356" width="{w}" height="104" fill="url(#bar)"/><rect y="356" width="{w}" height="3" fill="#ff7db1" opacity=".55"/>
      <ellipse cx="250" cy="380" rx="280" ry="46" fill="url(#heat)" opacity=".6"/>
      <rect x="380" width="{w-380}" height="356" fill="url(#side)"/>
      <rect width="{w}" height="{h}" fill="url(#dim)" opacity=".8"/>{dust(w, h, 70, 11)}
      <ellipse cx="250" cy="250" rx="260" ry="230" fill="url(#heat)" opacity=".6"/><ellipse cx="250" cy="395" rx="112" ry="16" fill="#0a0206" opacity=".7"/>
      {candle(48, 402, 52)}{candle(86, 420, 30)}{candle(424, 416, 34)}
      {place(mascot(), 250, 262, 1.26)}
      {place(title, x, 58, s)}{place(vita, x+wide*s-vwide*v, 262, v)}
      <text x="{line}" y="326" font-family="Bahnschrift Condensed, Bahnschrift, Arial Narrow, sans-serif" font-size="28" letter-spacing="1" fill="#ffd9e8">Your copy of the game on PS Vita</text>
      {shot(line+34, 432, .98)}{shot(line+124, 432, .98)}{shot(line+214, 432, .98)}"""


def render(picture, path, args, width, palette):
    """An SVG drawn by the browser four times larger, then reduced."""
    w, h, body = picture
    grow = max(1.0, 4 * width / w) if width <= 840 else 2 * width / w
    grow = min(grow, 8.0)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        page, shot_ = pathlib.Path(tmp, "a.html"), pathlib.Path(tmp, "a.png")
        page.write_text(f'<!doctype html><meta charset="utf-8"><style>html,body{{margin:0;background:#000;overflow:hidden}}svg{{display:block}}</style>'
                        f'<svg xmlns="http://www.w3.org/2000/svg" width="{w*grow:.0f}" height="{h*grow:.0f}" viewBox="0 0 {w} {h}">{DEFS}{body}</svg>', encoding="utf-8")
        subprocess.run([args.browser, "--headless=new", "--disable-gpu", "--hide-scrollbars", "--no-first-run", f"--user-data-dir={tmp}/p",
                        f"--window-size={w*grow:.0f},{h*grow:.0f}", f"--screenshot={shot_}", page.as_uri()],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90)
        high = round(h * width / w)
        size = f"crop={w*grow:.0f}:{h*grow:.0f}:0:0,scale={width}:{high}:flags=lanczos+accurate_rnd,format=rgb24"
        if palette:
            size += ",split[a][b];[a]palettegen=max_colors=256:reserve_transparent=0:stats_mode=full[p];[b][p]paletteuse=dither=sierra2_4a"
        subprocess.run([args.ffmpeg, "-y", "-loglevel", "error", "-i", str(shot_), "-filter_complex", size, "-frames:v", "1", "-compression_level", "9",
                        "-map_metadata", "-1", str(path)], check=True)


def ico(files, path):
    data = [f.read_bytes() for f in files]
    at = 6 + 16 * len(data)
    head = struct.pack("<3H", 0, 1, len(data))
    for d in data:
        side = struct.unpack_from(">I", d, 16)[0]
        head += struct.pack("<4B2H2I", side % 256, side % 256, 0, 0, 1, 32, len(d), at)
        at += len(d)
    path.write_bytes(head + b"".join(data))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    edge = r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe"
    p.add_argument("--browser", default=edge if pathlib.Path(edge).exists() else shutil.which("chrome") or "chrome")
    p.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "ffmpeg")
    p.add_argument("--out", type=pathlib.Path)
    args = p.parse_args()
    pack = args.out or ROOT / "packaging"
    docs = args.out or ROOT / "docs"
    pack.mkdir(parents=True, exist_ok=True)
    render(icon(), pack / "icon0.png", args, 128, True)
    render(background(), pack / "bg.png", args, 840, True)
    render(startup(), pack / "startup.png", args, 280, True)
    render(banner(), docs / "banner.png", args, 1280, False)
    with tempfile.TemporaryDirectory() as tmp:
        sizes = [pathlib.Path(tmp, f"{n}.png") for n in (16, 32, 48, 256)]
        for f in sizes:
            render(icon(), f, args, int(f.stem), False)
        ico(sizes, pack / "icon.ico")


if __name__ == "__main__":
    main()
