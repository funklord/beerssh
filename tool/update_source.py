#!/usr/bin/env python3
"""The Android package source of a build that updates itself.

    update_source.py ANDROID_DIR UPDATE_DIR OUT_DIR PACKAGE URL PUBLIC_KEY_PEM

ANDROID_DIR copied to OUT_DIR with the updater added: UPDATE_DIR's classes,
and in the manifest the install permission, the URL, the publishing key's
public half and the provider, where its two "bssh-update" markers stand. For
an http: URL, leave to fetch from that one host in the clear. Added to a
copy, so that no other build has any of it; a marker that is not there once
fails, since the build would otherwise never update (project.md sec 19.8).

After fuzzypickles' tool of the same name.
"""

import pathlib
import re
import shutil
import subprocess
import sys
import urllib.parse
import xml.dom.minidom

PERMISSION = '<uses-permission android:name="android.permission.REQUEST_INSTALL_PACKAGES"/>'


def main():
	if len(sys.argv) != 7:
		sys.exit(__doc__)
	android, update, out, package, url, pem = sys.argv[1:]
	at = urllib.parse.urlsplit(url)
	if at.scheme not in ("http", "https") or not at.hostname or not url.endswith("/") \
	   or re.search(r'["<>&\s]', url):
		sys.exit("update_source: not an http(s) directory ending in a slash: " + url)
	key = subprocess.run(["openssl", "pkey", "-pubin", "-in", pem, "-noout", "-text"],
	                     capture_output=True, text=True)
	if key.returncode or "prime256v1" not in key.stdout:
		sys.exit("update_source: %s is not the public half of a P-256 key: %s" % (pem, key.stderr.strip()))
	public = "".join(line for line in pathlib.Path(pem).read_text().split("\n") if "-----" not in line)

	out = pathlib.Path(out)
	if out.name != "package-source" or ".." in out.parts:
		sys.exit("update_source: not a package-source directory: %s" % out)
	shutil.copytree(android, out, dirs_exist_ok=True)
	shutil.copytree(pathlib.Path(update) / "src", out / "src", dirs_exist_ok=True)

	# Written over the last build's copy, so a file gone from the sources since
	# would still be compiled in. Said, rather than deleted from here.
	wanted = {each.relative_to(top) for top in (pathlib.Path(android), pathlib.Path(update))
	          for each in top.rglob("*") if each.is_file()}
	wanted.add(pathlib.Path("res/xml/bssh_update_network.xml"))
	stale = sorted(str(each) for each in out.rglob("*") if each.is_file() and each.relative_to(out) not in wanted)
	if stale:
		sys.exit("update_source: no longer in the sources: %s\nupdate_source:   Remove them and build again."
		         % " ".join(stale))

	manifest = out / "AndroidManifest.xml"
	text = manifest.read_text()

	def put(pattern, what):
		nonlocal text
		text, times = re.subn(pattern, lambda _: what, text)
		if times != 1:
			sys.exit("update_source: %s has %r %d times, not once" % (manifest, pattern, times))

	put(r"<!-- bssh-update: permission.*?-->", "" if PERMISSION in text else PERMISSION)
	put(r"<!-- bssh-update: application.*?-->",
	    '<meta-data android:name="%s.update_url" android:value="%s"/>\n'
	    '\t\t<meta-data android:name="%s.update_key" android:value="%s"/>\n'
	    '\t\t<provider android:name="se.vibes.update.Updater$Provider" android:authorities="%s.update"\n'
	    '\t\t          android:exported="false" android:grantUriPermissions="true"/>'
	    % (package, url, package, public, package))
	if at.scheme == "http":
		put(r'android:allowBackup="false"',
		    'android:allowBackup="false" android:networkSecurityConfig="@xml/bssh_update_network"')
		(out / "res/xml").mkdir(parents=True, exist_ok=True)
		(out / "res/xml/bssh_update_network.xml").write_text(
			'<?xml version="1.0" encoding="utf-8"?>\n<network-security-config>\n'
			'\t<domain-config cleartextTrafficPermitted="true">\n'
			'\t\t<domain includeSubdomains="false">%s</domain>\n'
			'\t</domain-config>\n</network-security-config>\n' % at.hostname)
	xml.dom.minidom.parseString(text)
	manifest.write_text(text)
	print("update_source: %s looks for updates at %s" % (package, url))


if __name__ == "__main__":
	main()
