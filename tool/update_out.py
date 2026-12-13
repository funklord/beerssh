#!/usr/bin/env python3
"""What goes on the holder's server for an update by the phone's browser.

    update_out.py APK AAPT2 OUTDIR

The web-based updater (project.md sec 19.8, "The web-based updater"): an APK signed
with the key of the one installed, with a higher versionCode, opens from the
phone's browser and installs over it, keeping its data -- no debugging, no
store. This writes what the server offers, reading the package name,
versionCode and versionName from the APK itself (aapt2), never from the
Makefile's idea of them:

    <program>-<code>.apk   named per release, so a phone half-way through a
                           download never gets the tail of a newer one
    latest.txt             the versionCode, size and digest, for a later
                           self-updater or a script
    index.html             the page opened on the phone to install it

BeerSSH's and beersshd's go in OUTDIR/beerssh and OUTDIR/beersshd.

Refuses a versionCode that does not exceed the one OUTDIR already offers:
Android will not install it as an update. Older packages are left, since a
phone may be downloading one; delete them by name. Copy OUTDIR's contents
up, latest.txt last.

After fuzzypickles' tool/update_out.py, which serves its self-updating build.
"""

import hashlib
import html
import os
import re
import shutil
import subprocess
import sys

PROGRAMS = {
	"se.vibes.beerssh": ("beerssh", "BeerSSH", "An SSH client: terminals that survive the "
	                     "background and the network."),
	"se.vibes.beersshd": ("beersshd", "beersshd", "An SSH and SFTP server for this phone."),
}


def badging(aapt2, apk):
	out = subprocess.run([aapt2, "dump", "badging", apk], check=True, capture_output=True,
	                     text=True).stdout
	m = re.search(r"^package: name='([^']+)' versionCode='(\d+)' versionName='([^']*)'", out, re.M)
	if not m:
		sys.exit("update_out: cannot read the package line from aapt2 for " + apk)
	return m.group(1), int(m.group(2)), m.group(3)


def offered(outdir):
	try:
		with open(os.path.join(outdir, "latest.txt")) as f:
			for line in f:
				if line.startswith("versionCode "):
					return int(line.split()[1])
	except FileNotFoundError:
		pass
	return 0


def main():
	if len(sys.argv) != 4:
		sys.exit(__doc__)
	apk, aapt2, outdir = sys.argv[1:]
	package, code, version = badging(aapt2, apk)
	if package not in PROGRAMS:
		sys.exit("update_out: %s is %s, neither BeerSSH nor beersshd" % (apk, package))
	program, title, about = PROGRAMS[package]
	before = offered(outdir)
	if code <= before:
		sys.exit("update_out: versionCode %d does not exceed %d, which %s already offers.\n"
		         "update_out:   Raise VERSION (1.02-004 -> 1.02-005) and build again."
		         % (code, before, outdir))
	os.makedirs(outdir, exist_ok=True)
	name = "%s-%d.apk" % (program, code)
	shutil.copyfile(apk, os.path.join(outdir, name))
	h = hashlib.sha256()
	with open(apk, "rb") as f:
		for block in iter(lambda: f.read(1 << 20), b""):
			h.update(block)
	size = os.path.getsize(apk)
	page = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>%(title)s</title>
<style>
body { font: 18px/1.5 sans-serif; margin: 0 auto; max-width: 32em; padding: 24px 16px; }
a.get { display: block; margin: 24px 0; padding: 16px; border-radius: 12px; text-align: center;
        background: #2e7d32; color: #fff; font-size: 22px; text-decoration: none; }
small { color: #666; }
</style>
</head>
<body>
<h1>%(title)s</h1>
<p>%(about)s</p>
<a class="get" href="%(name)s">Download %(title)s %(version)s</a>
<p>When it has downloaded, open it. Your phone may ask whether to allow
installing apps from your browser: allow it, then tap Install, or Update
where it is installed already. What it holds is kept.</p>
<p><small>%(mb).0f MB.</small></p>
</body>
</html>
""" % {"title": html.escape(title), "about": html.escape(about), "name": html.escape(name),
       "version": html.escape(version), "mb": size / 1e6}
	with open(os.path.join(outdir, "index.html"), "w") as f:
		f.write(page)
	manifest = ("%s-update 1\nversionCode %d\nversion %s\napk %s\nsize %d\nsha256 %s\n"
	            % (program, code, version, name, size, h.hexdigest()))
	tmp = os.path.join(outdir, "latest.txt.new")
	with open(tmp, "w") as f:
		f.write(manifest)
	os.replace(tmp, os.path.join(outdir, "latest.txt"))
	print("update_out: %s offers %s (versionCode %d), %d bytes" % (outdir, name, code, size))


if __name__ == "__main__":
	main()
