package se.vibes.update;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.Signature;
import java.security.spec.X509EncodedKeySpec;
import java.util.Base64;

/**
 * latest.txt, believed only whole and signed (project.md sec 19.8), as
 * tool/update_out.py writes it, and fuzzypickles' reads its own:
 *
 *   beerssh-update 2
 *   package se.vibes.beerssh
 *   versionCode 102025
 *   version 1.02-025
 *   apk beerssh-102025.apk
 *   size 68342303
 *   sha256 <64 hex>
 *   signature <base64: ECDSA P-256 with SHA-256, of every byte before it>
 *
 * Nothing of Android's is used here, so that tool/test_update.py runs this
 * very class on the machine that builds it.
 */
final class UpdateOffer {

	/* Larger than any build of these apps by a wide margin; a file
	 * naming more is wrong and is not followed. */
	private static final long MAX_APK = 256L * 1024 * 1024;

	long code = 0;
	long size = 0;
	String of = "";
	String version = "";
	String apk = "";
	String sha256 = "";

	private UpdateOffer() {}

	/* `key` the publishing key's public half, base64; `own` this app's
	 * package. Throws, saying why, for anything that is not such an offer. */
	static UpdateOffer read(byte[] all, String key, String own) throws IOException, GeneralSecurityException {
		final String mark = "\nsignature ";
		final String text = new String(all, StandardCharsets.ISO_8859_1); /* a byte a character */
		final int at = text.lastIndexOf(mark);
		if (at < 0) throw new IOException("latest.txt is not signed");
		final Signature check = Signature.getInstance("SHA256withECDSA");
		check.initVerify(KeyFactory.getInstance("EC").generatePublic(new X509EncodedKeySpec(Base64.getDecoder().decode(key))));
		check.update(all, 0, at + 1);
		final byte[] signed;
		try {
			signed = Base64.getDecoder().decode(text.substring(at + mark.length()).trim());
		} catch (IllegalArgumentException e) {
			throw new IOException("latest.txt's signature is not base64");
		}
		if (!check.verify(signed)) throw new IOException("latest.txt is not signed by the publishing key");

		final String[] lines = text.substring(0, at).split("\n");
		/* Which program is the package's to say; the kind is what is read. */
		if (!lines[0].endsWith("-update 2"))
			throw new IOException("latest.txt is of a kind this version does not read: " + lines[0]);
		final UpdateOffer o = new UpdateOffer();
		for (String line : lines) {
			final int sp = line.indexOf(' ');
			if (sp <= 0) continue;
			final String value = line.substring(sp + 1);
			try {
				switch (line.substring(0, sp)) {
				case "package": o.of = value; break;
				case "versionCode": o.code = Long.parseLong(value); break;
				case "version": o.version = value; break;
				case "apk": o.apk = value; break;
				case "size": o.size = Long.parseLong(value); break;
				case "sha256": o.sha256 = value; break;
				default: break; /* a line from a later release */
				}
			} catch (NumberFormatException e) {
				throw new IOException("latest.txt has no number where one belongs: " + line);
			}
		}
		if (!o.of.equals(own)) throw new IOException("latest.txt is for " + o.of + ", another app");
		/* The file name is a name in the same directory, never a path or
		 * another host: the offer cannot send the download elsewhere. */
		if (o.code <= 0 || o.size <= 0 || o.size > MAX_APK || o.version.isEmpty()
		    || !o.apk.matches("[A-Za-z0-9_-][A-Za-z0-9._-]*") || !o.sha256.matches("[0-9a-f]{64}"))
			throw new IOException("latest.txt lacks something, or says it wrongly");
		return o;
	}
}
