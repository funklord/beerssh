#!/usr/bin/env python3
"""Draws BeerSSH's and beersshd's icons, every size from one source.

    tool/icon.py           # writes them all into the tree
    tool/icon.py --check   # says whether the files in the tree are what it draws

The mark is a beer mug, the holder's choice of four drawn on 2026-12-23
(project.md sec 0.1): BeerSSH's has a prompt in the beer, beersshd's a
folder and a teal tile, so the two read as one family and are told apart
at a glance, the handle left clear on both.

The mark is drawn, not scaled, at three grids: 16 (for 16 and 22 px), 32
(32 px) and 64 (48 px and up, and every Android layer). The small ones
have fewer parts with their edges on whole pixels, which is what a
downscale of the large one loses.

Written:
  packaging/se.vibes.beerssh.svg, packaging/icon/N.png   BeerSSH's desktop icon
  android/res/mipmap-*/ic_launcher*.png                  BeerSSH's launcher icon
  android-sshd/res/mipmap-*/ic_launcher*.png             beersshd's
  .../mipmap-anydpi-v26/ic_launcher.xml                  the adaptive icon: a
      background, a foreground inside the 66 dp safe zone, and a monochrome
      layer for Android 13's themed icons

The PNGs are committed, so a build needs no renderer; this needs inkscape
(1.0 or later), run once for every file through its --shell.
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

DARK = "#1d1a17"
AMBER = "#f2a516"
AMBER_D = "#c97f06"
CREAM = "#fff3d4"
TEAL_DARK = "#123c38"

TILE = {"beerssh": DARK, "beersshd": TEAL_DARK}

DESKTOP_SIZES = (16, 22, 32, 48, 64, 128)   # the Makefile's ICON_SIZES
MIPMAP = {"mdpi": 1, "hdpi": 1.5, "xhdpi": 2, "xxhdpi": 3, "xxxhdpi": 4}
RES = {"beerssh": "android/res", "beersshd": "android-sshd/res"}


def svg(view, body, note=""):
	comment = f"<!-- {note} -->\n" if note else ""
	return ('<?xml version="1.0" encoding="UTF-8"?>\n' + comment
	        + f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {view} {view}" '
	        f'width="{view}" height="{view}">\n{body}\n</svg>\n')


def rect(x, y, w, h, fill, r=0):
	return f'<rect x="{x:g}" y="{y:g}" width="{w:g}" height="{h:g}" rx="{r:g}" fill="{fill}"/>'


def path(d, fill="none", stroke=None, width=0):
	s = f'<path d="{d}" fill="{fill}"'
	if stroke:
		s += f' stroke="{stroke}" stroke-width="{width:g}" stroke-linecap="round" stroke-linejoin="round"'
	return s + "/>"


def pixels(cells, fill):
	"""Whole pixels on the 16 grid: cells is a list of (x, y)."""
	return path("".join(f"M{x} {y}h1v1h-1z" for x, y in cells), fill=fill)


def mug(g, app, tile=True):
	"""The mark on grid g, with its desktop tile or without (Android's foreground)."""
	out = []
	if g == 16:
		if tile:
			out.append(rect(1, 1, 14, 14, TILE[app], 3))
		out.append(rect(3, 5, 7, 8, AMBER))                                       # glass
		out.append(rect(10, 6, 3, 1, AMBER) + rect(12, 6, 1, 5, AMBER)
		           + rect(10, 10, 3, 1, AMBER))                                   # handle
		out.append(rect(3, 3, 7, 2, CREAM) + rect(4, 2, 2, 1, CREAM)
		           + rect(7, 2, 2, 1, CREAM))                                     # foam
		if app == "beerssh":
			out.append(pixels([(4, 7), (5, 8), (4, 9)], DARK) + rect(6, 10, 2, 1, DARK))   # >_
		else:
			out.append(rect(4, 7, 2, 1, DARK) + rect(4, 8, 5, 3, DARK))               # folder
		return "".join(out)

	s = g / 64
	if tile:
		out.append(rect(4 * s, 4 * s, 56 * s, 56 * s, TILE[app], 12 * s))
	# the handle, behind the glass
	out.append(path(f"M{38*s:g} {26*s:g}h{8*s:g}a{6*s:g} {6*s:g} 0 0 1 {6*s:g} {6*s:g}v{8*s:g}"
	                f"a{6*s:g} {6*s:g} 0 0 1 -{6*s:g} {6*s:g}h-{8*s:g}",
	                stroke=AMBER, width=5 * s))
	# the glass, tapering a little, its far side darker
	out.append(path(f"M{14*s:g} {20*s:g}h{28*s:g}l-{2*s:g} {30*s:g}q0 {4*s:g} -{4*s:g} {4*s:g}"
	                f"h-{16*s:g}q-{4*s:g} 0 -{4*s:g} -{4*s:g}z", fill=AMBER))
	out.append(path(f"M{34*s:g} {20*s:g}h{8*s:g}l-{2*s:g} {30*s:g}q0 {4*s:g} -{4*s:g} {4*s:g}h-{2*s:g}z",
	                fill=AMBER_D))
	# the head
	out.append(path(f"M{12*s:g} {24*s:g}a{5*s:g} {5*s:g} 0 0 1 {3*s:g} -{9*s:g}"
	                f"a{7*s:g} {7*s:g} 0 0 1 {12*s:g} -{3*s:g}a{6*s:g} {6*s:g} 0 0 1 {11*s:g} {2*s:g}"
	                f"a{5*s:g} {5*s:g} 0 0 1 {6*s:g} {8*s:g}v{2*s:g}h-{32*s:g}z", fill=CREAM))
	if app == "beerssh":
		# a prompt in the beer: this is a terminal
		out.append(path(f"M{20*s:g} {32*s:g}l{6*s:g} {5*s:g}l-{6*s:g} {5*s:g}", stroke=DARK, width=4 * s))
		out.append(rect(29 * s, 41 * s, 8 * s, 4 * s, DARK, 1 * s))
	else:
		# a folder in the beer: this serves files
		out.append(path(f"M{19*s:g} {31*s:g}h{7*s:g}l{2*s:g} {3*s:g}h{9*s:g}v{11*s:g}"
		                f"q0 {1*s:g} -{1*s:g} {1*s:g}h-{16*s:g}q-{1*s:g} 0 -{1*s:g} -{1*s:g}z",
		                fill=DARK))
	return "".join(out)


def monochrome(body):
	"""Android tints this layer and reads only its alpha, so what is dark in
	the colour mark has to be a hole: the mark becomes a mask, its light
	parts white and its dark parts black."""
	light = {AMBER, AMBER_D, CREAM}
	masked = re.sub(r'(fill|stroke)="(#[0-9a-fA-F]{6})"',
	                lambda m: f'{m.group(1)}="{"#ffffff" if m.group(2).lower() in light else "#000000"}"',
	                body)
	return ('<mask id="m" maskUnits="userSpaceOnUse" x="0" y="0" width="108" height="108">'
	        + masked + '</mask><rect width="108" height="108" fill="#ffffff" mask="url(#m)"/>')


ADAPTIVE = ('<?xml version="1.0" encoding="utf-8"?>\n'
            '<!-- Written by tool/icon.py. -->\n'
            '<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">\n'
            '\t<background android:drawable="@mipmap/ic_launcher_background"/>\n'
            '\t<foreground android:drawable="@mipmap/ic_launcher_foreground"/>\n'
            '\t<monochrome android:drawable="@mipmap/ic_launcher_monochrome"/>\n'
            '</adaptive-icon>\n')


def plan(scratch):
	"""(texts, renders): files written as they are, and (svg, png, px) to render."""
	texts, renders = {}, []
	for app in ("beerssh", "beersshd"):
		src = {}
		for g in (16, 32, 64):
			src[g] = os.path.join(scratch, f"{app}-{g}.svg")
			texts[src[g]] = svg(g, mug(g, app))
		# Android's layers are 108 units, the 64 mark shown at 66 and centred,
		# so that all of it is inside the safe zone every mask keeps.
		fg = f'<g transform="translate(21 21) scale({66 / 64:g})">{mug(64, app, tile=False)}</g>'
		layers = {"foreground": fg, "background": rect(0, 0, 108, 108, TILE[app]),
		          "monochrome": monochrome(fg)}
		for name, body in layers.items():
			src[name] = os.path.join(scratch, f"{app}-{name}.svg")
			texts[src[name]] = svg(108, body)
		res = os.path.join(ROOT, RES[app])
		for density, factor in MIPMAP.items():
			folder = os.path.join(res, f"mipmap-{density}")
			renders.append((src[64], os.path.join(folder, "ic_launcher.png"), int(48 * factor)))
			for name in layers:
				renders.append((src[name], os.path.join(folder, f"ic_launcher_{name}.png"),
				                int(108 * factor)))
		texts[os.path.join(res, "mipmap-anydpi-v26", "ic_launcher.xml")] = ADAPTIVE
		if app == "beerssh":
			texts[os.path.join(ROOT, "packaging", "se.vibes.beerssh.svg")] = svg(
			        64, mug(64, app), "BeerSSH's icon, written by tool/icon.py: edit that, not this.")
			for n in DESKTOP_SIZES:
				g = 16 if n <= 22 else 32 if n == 32 else 64
				renders.append((src[g], os.path.join(ROOT, "packaging", "icon", f"{n}.png"), n))
	return texts, renders


def render(renders):
	"""One inkscape for every file."""
	commands, outputs = [], []
	for source, png, px in renders:
		os.makedirs(os.path.dirname(png), exist_ok=True)
		outputs.append(png)
		commands.append(f"file-open:{source}; export-filename:{png}; export-width:{px}; "
		                f"export-height:{px}; export-do; file-close")
	done = subprocess.run(["timeout", "600", "inkscape", "--shell"], text=True,
	                      input="\n".join(commands) + "\nquit\n", capture_output=True)
	missing = [o for o in outputs if not os.path.exists(o)]
	if done.returncode != 0 or missing:
		sys.stderr.write(done.stderr[-2000:])
		sys.exit(f"icon: inkscape exited {done.returncode}, {len(missing)} of {len(outputs)} files missing")
	return outputs


def main(argv):
	check = argv[1:] == ["--check"]
	if argv[1:] and not check:
		sys.exit(__doc__)
	with tempfile.TemporaryDirectory() as scratch:
		texts, renders = plan(scratch)
		stale = []
		for name, text in texts.items():
			if name.startswith(scratch):
				with open(name, "w") as f:
					f.write(text)
			elif check:
				if not os.path.exists(name) or open(name).read() != text:
					stale.append(name)
			else:
				os.makedirs(os.path.dirname(name), exist_ok=True)
				with open(name, "w") as f:
					f.write(text)
		if check:
			# PNGs are compared as files that exist: inkscape's bytes differ by version.
			stale += [png for _, png, _ in renders if not os.path.exists(png)]
			for name in stale:
				print(f"icon: {os.path.relpath(name, ROOT)} is not what tool/icon.py draws")
			return 1 if stale else 0
		render(renders)
		print(f"icon: {len(texts) - sum(n.startswith(scratch) for n in texts)} files written "
		      f"and {len(renders)} rendered")
	return 0


if __name__ == "__main__":
	sys.exit(main(sys.argv))
