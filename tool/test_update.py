#!/usr/bin/env python3
"""The self-updating builds' offer, made and read (project.md sec 19.8).

tool/update_out.py writes a latest.txt with a key made for the run, from a
stand-in for aapt2, and the app's own UpdateOffer.java, compiled here, reads
it: the true one is believed, and each of the wrong ones a broken-into server
could put there is refused, saying why. And update_source.py adds the updater
to a copy of the package source, whose original has no trace of it.

Skipped, saying so, where there is no JDK or openssl: a machine that cannot
build the app. Everything is in one temporary directory, removed at the end.
"""

import base64
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

TOP = pathlib.Path(__file__).resolve().parent.parent
UPDATE = TOP / "android-update"
OFFER = UPDATE / "src/se/vibes/update/UpdateOffer.java"
PACKAGE = "se.vibes.beerssh"
READER = """package se.vibes.update;
public final class Reader {
	public static void main(String[] a) throws Exception {
		try {
			UpdateOffer o = UpdateOffer.read(java.nio.file.Files.readAllBytes(java.nio.file.Path.of(a[0])), a[1], a[2]);
			System.out.println("offer " + o.code + " " + o.version + " " + o.apk + " " + o.size + " " + o.sha256);
		} catch (java.io.IOException why) {
			System.out.println("refused: " + why.getMessage());
		}
	}
}
"""
failed = 0


def check(what, ok, said=""):
	global failed
	print("  %-58s %s" % (what, "ok" if ok else "FAILED  " + said))
	failed += not ok


def run(*words):
	return subprocess.run([str(w) for w in words], capture_output=True, text=True, timeout=120)


def key(work, name):
	private, public = work / (name + ".pem"), work / (name + ".pub")
	run("openssl", "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256", "-out", private).check_returncode()
	run("openssl", "pkey", "-in", private, "-pubout", "-out", public).check_returncode()
	return private, public


def main():
	for need in ("javac", "java", "openssl"):
		if not shutil.which(need):
			print("test_update: skipped, there is no %s here" % need)
			return
	with tempfile.TemporaryDirectory() as where:
		work = pathlib.Path(where)
		private, public = key(work, "publish")
		other, other_public = key(work, "other")
		(work / "Reader.java").write_text(READER)
		made = run("javac", "-d", work / "classes", OFFER, work / "Reader.java")
		if made.returncode:
			sys.exit("test_update: UpdateOffer.java does not compile:\n" + made.stderr)

		apk = work / "in.apk"
		apk.write_bytes(os.urandom(5000))
		aapt2, out = work / "aapt2", work / "out"

		def badging(package=PACKAGE, code=102025, install=True):
			aapt2.write_text("#!/bin/sh\ncat <<'X'\npackage: name='%s' versionCode='%d' versionName='1.02-025'\n%sX\n" % (
				package, code, "A: http://schemas.android.com/apk/res/android:name=\"%s.update_key\"\n" % package if install else ""))
			aapt2.chmod(0o755)

		def write(private_key=private, public_key=public):
			return run(sys.executable, TOP / "tool/update_out.py", apk, aapt2, out, private_key, public_key)

		def read(body, own=PACKAGE):
			at = work / "latest.txt"
			at.write_bytes(body)
			der = "".join(line for line in public.read_text().split("\n") if "-----" not in line)
			r = run("java", "-cp", work / "classes", "se.vibes.update.Reader", at, der, own)
			return (r.stdout + r.stderr).strip()

		badging(install=False)
		r = write()
		check("an APK that does not update itself is not offered", r.returncode != 0 and "does not update itself" in r.stderr and not out.exists(), r.stderr)
		badging(package="se.vibes.other")
		r = write()
		check("nor is another app's", r.returncode != 0 and "neither BeerSSH nor beersshd" in r.stderr and not out.exists(), r.stderr)
		badging()
		r = write(private_key=work / "none.pem")
		check("nor anything with no key to sign with", r.returncode != 0 and "android-publish-key" in r.stderr and not out.exists(), r.stderr)
		r = write(public_key=other_public)
		check("nor by a key the app does not carry", r.returncode != 0 and "not the other half" in r.stderr and not out.exists(), r.stderr)
		r = write()
		check("a true one is written", r.returncode == 0 and (out / "beerssh-102025.apk").read_bytes() == apk.read_bytes(), r.stderr)
		true = (out / "latest.txt").read_bytes()
		check("and the app believes it", read(true).startswith("offer 102025 1.02-025 beerssh-102025.apk 5000 "), read(true))
		r = write()
		check("the same version again is not offered", r.returncode != 0 and "does not exceed" in r.stderr and (out / "latest.txt").read_bytes() == true, r.stderr)

		def signed(text, by=private):
			plain, sig = work / "plain", work / "sig"
			plain.write_bytes(text)
			run("openssl", "dgst", "-sha256", "-sign", by, "-out", sig, plain).check_returncode()
			return text + b"signature " + base64.b64encode(sig.read_bytes()) + b"\n"

		body = true[:true.rindex(b"signature ")]
		for what, offer, why in (
			("with no signature", body, "is not signed"),
			("with a version changed", true.replace(b"versionCode 102025", b"versionCode 902025"), "not signed by the publishing key"),
			("with a line added after the signature", true + b"versionCode 9\n", "base64"),
			("with a line added before it", b"apk evil.apk\n" + true, "not signed by the publishing key"),
			("signed by another key", signed(body, other), "not signed by the publishing key"),
			("of the kind before signatures", signed(body.replace(b"update 2", b"update 1")), "of a kind"),
			("for another app", signed(body.replace(PACKAGE.encode(), b"se.vibes.other")), "another app"),
			("naming a path", signed(body.replace(b"apk beerssh", b"apk ../beerssh")), "says it wrongly"),
			("with no digest", signed(body.replace(b"sha256", b"sha257")), "says it wrongly"),
			("with a version that is no number", signed(body.replace(b"versionCode 1", b"versionCode x")), "no number"),
		):
			said = read(offer)
			check("refused: one " + what, said.startswith("refused: ") and why in said, said)

		for package, android in ((PACKAGE, "android"), ("se.vibes.beersshd", "android-sshd")):
			source = work / package / "package-source"
			source.parent.mkdir()
			r = run(sys.executable, TOP / "tool/update_source.py", TOP / android, UPDATE, source, package,
			        "http://updates.invalid/b/", public)
			text = (source / "AndroidManifest.xml").read_text() if r.returncode == 0 else ""
			check("the updater goes into a copy of %s" % android, text.count("se.vibes.update.Updater$Provider") == 1
			      and text.count('"android.permission.REQUEST_INSTALL_PACKAGES"') == 1 and "bssh-update:" not in text
			      and package + ".update_key" in text and (source / "src/se/vibes/update/Updater.java").is_file()
			      and "updates.invalid" in (source / "res/xml/bssh_update_network.xml").read_text(), r.stderr)
			plain = [p for p in (TOP / android).rglob("*") if p.suffix in (".java", ".xml")]
			trace = [str(p) for p in plain for w in ("Updater", "update_url", "update_key") if w in p.read_text()]
			check("and no other build of it has a trace", len(plain) > 3 and not trace, " ".join(trace))
	if failed:
		sys.exit("test_update: %d failed" % failed)
	print("test_update: all passed")


if __name__ == "__main__":
	main()
