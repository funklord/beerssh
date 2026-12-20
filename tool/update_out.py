#!/usr/bin/env python3
"""What goes on the holder's server for an update.

    update_out.py APK AAPT2 OUTDIR PRIVATE_KEY_PEM PUBLIC_KEY_PEM

The web-based updater (project.md sec 19.8): reading the package name,
versionCode and versionName from the APK itself (aapt2), never from the
Makefile's idea of them, this writes into OUTDIR

    <program>-<code>.apk   named per release, so a phone half-way through a
                           download never gets the tail of a newer one
    latest.txt             what the installed app reads (UpdateOffer.java),
                           signed
    index.html             the page opened on the phone to install it first

BeerSSH's and beersshd's go in directories of their own.

Refuses a versionCode that does not exceed the one OUTDIR already offers:
Android will not install it as an update. And an APK with no updater in it.

latest.txt is signed by the program's publishing key, ECDSA P-256 with
SHA-256 over every byte before its last line; openssl asks for the key's
passphrase on the terminal, which makes this the holder's step. Nothing in
OUTDIR changes where the key cannot sign, or where its signature does not
verify by the half the app carries. Older packages are left, since a phone
may be downloading one; delete them by name. Copy OUTDIR's contents up,
latest.txt last.

After fuzzypickles' tool of the same name, whose offers are of the same form.
"""

import base64
import hashlib
import html
import os
import re
import shutil
import subprocess
import sys
import tempfile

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
	tree = subprocess.run([aapt2, "dump", "xmltree", "--file", "AndroidManifest.xml", apk],
	                      check=True, capture_output=True, text=True).stdout
	if m.group(1) + ".update_key" not in tree:
		sys.exit("update_out: %s does not update itself; make android-update builds one that does" % apk)
	return m.group(1), int(m.group(2)), m.group(3)


def signed(text, private, public):
	"""text with its last line added: the signature of all before it."""
	if not os.path.isfile(private):
		sys.exit("update_out: cannot sign: there is no %s.\n"
		         "update_out:   The holder makes it, once: make android-publish-key" % private)
	with tempfile.TemporaryDirectory() as work:
		plain, sig = os.path.join(work, "plain"), os.path.join(work, "sig")
		with open(plain, "wb") as f:
			f.write(text)
		if subprocess.run(["openssl", "dgst", "-sha256", "-sign", private, "-out", sig, plain]).returncode:
			sys.exit("update_out: cannot sign with %s: no passphrase, or a wrong one. Nothing is offered.\n"
			         "update_out:   The holder runs, in a terminal: make android-update-sign" % private)
		if subprocess.run(["openssl", "dgst", "-sha256", "-verify", public, "-signature", sig, plain],
		                  stdout=subprocess.DEVNULL).returncode:
			sys.exit("update_out: %s is not the other half of %s, which the app carries. Nothing is offered."
			         % (public, private))
		with open(sig, "rb") as f:
			return text + b"signature " + base64.b64encode(f.read()) + b"\n"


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
	if len(sys.argv) != 6:
		sys.exit(__doc__)
	apk, aapt2, outdir, private, public = sys.argv[1:]
	package, code, version = badging(aapt2, apk)
	if package not in PROGRAMS:
		sys.exit("update_out: %s is %s, neither BeerSSH nor beersshd" % (apk, package))
	program, title, about = PROGRAMS[package]
	before = offered(outdir)
	if code <= before:
		sys.exit("update_out: versionCode %d does not exceed %d, which %s already offers.\n"
		         "update_out:   Raise VERSION (1.02-004 -> 1.02-005) and build again."
		         % (code, before, outdir))
	name = "%s-%d.apk" % (program, code)
	h = hashlib.sha256()
	with open(apk, "rb") as f:
		for block in iter(lambda: f.read(1 << 20), b""):
			h.update(block)
	size = os.path.getsize(apk)
	manifest = signed(("%s-update 2\npackage %s\nversionCode %d\nversion %s\napk %s\nsize %d\nsha256 %s\n"
	                   % (program, package, code, version, name, size, h.hexdigest())).encode(), private, public)
	os.makedirs(outdir, exist_ok=True)
	shutil.copyfile(apk, os.path.join(outdir, name))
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
<p>You only do this once. After that %(title)s tells you itself when a new
version is ready, and one tap installs it.</p>
<p><small>%(mb).0f MB.</small></p>
</body>
</html>
""" % {"title": html.escape(title), "about": html.escape(about), "name": html.escape(name),
       "version": html.escape(version), "mb": size / 1e6}
	with open(os.path.join(outdir, "index.html"), "w") as f:
		f.write(page)
	tmp = os.path.join(outdir, "latest.txt.new")
	with open(tmp, "wb") as f:
		f.write(manifest)
	os.replace(tmp, os.path.join(outdir, "latest.txt"))
	print("update_out: %s offers %s (versionCode %d), %d bytes" % (outdir, name, code, size))


if __name__ == "__main__":
	main()
