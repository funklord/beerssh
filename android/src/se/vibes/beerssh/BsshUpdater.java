package se.vibes.beerssh;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.ConnectivityManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.SystemClock;
import android.provider.OpenableColumns;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;

/**
 * The web-based updater (project.md sec 19.8; the holder's name for it,
 * 2026-12-13): a build that keeps itself current from the holder's web
 * server, ported from fuzzypickles' Updater.java.
 *
 * ONLY A BUILD THAT WAS GIVEN A URL DOES ANYTHING. `make android-update`
 * puts it in the manifest as meta-data, with the install permission and the
 * provider below; every other build -- the emulator builds, the Play
 * bundle, whose policy forbids an app updating itself -- has neither, and
 * start() returns at once.
 *
 * WHAT IT DOES. A minute after the app starts, and every six hours after
 * while it runs, it reads <url>latest.txt, which tool/update_out.py writes:
 *
 *   beerssh-update 1
 *   versionCode 102005
 *   version 1.02-005
 *   apk beerssh-102005.apk
 *   size 68342303
 *   sha256 <64 hex>
 *
 * A versionCode above the installed one is downloaded into the app's own
 * files -- on an unmetered network only, being tens of megabytes -- checked
 * against its size and digest, and offered in a notification. A tap hands
 * it to Android's installer, which asks once to allow installs from BeerSSH
 * and then to confirm the update.
 *
 * THE SIGNATURE IS THE GUARD, NOT THE SERVER. Android installs an update only
 * when it is signed with the key of the installed app, so a server broken
 * into can offer a file and nothing more. The digest is for a truncated or
 * corrupted download, met otherwise as "App not installed".
 */
public final class BsshUpdater {

	private static final String TAG = "updater";
	private static final String META_URL = "se.vibes.beerssh.update_url";
	private static final String CHANNEL_ID = "updates";
	private static final int NOTIFICATION_ID = 7105;
	private static final long FIRST_CHECK_MS = 60L * 1000;
	private static final long CHECK_EVERY_MS = 6L * 60 * 60 * 1000;
	/*
	 * Six hours by the clock that counts sleep. Thread.sleep's stops while
	 * the phone sleeps -- the Fold slept nearly half of six days up
	 * (2026-12-14) -- so one sleep of six hours came round in about eleven.
	 * Slept in minutes, and the deadline read from elapsedRealtime.
	 */
	private static final long NAP_MS = 60L * 1000;
	/* Larger than any build this app has made by a wide margin; a manifest
	 * naming more is wrong and is not followed. */
	private static final long MAX_APK = 256L * 1024 * 1024;
	static final String AUTHORITY = "se.vibes.beerssh.update";
	static final String APK_NAME = "beerssh.apk";
	static final String APK_TYPE = "application/vnd.android.package-archive";

	private static Thread checker = null;

	private BsshUpdater() {}

	/* The URL `make android-update` built in, or null for any other build. */
	static String updateUrl(Context ctx) {
		try {
			ApplicationInfo ai = ctx.getPackageManager().getApplicationInfo(
			        ctx.getPackageName(), PackageManager.GET_META_DATA);
			Bundle meta = ai.metaData;
			String url = meta == null ? null : meta.getString(META_URL);
			if (url == null || url.isEmpty()) return null;
			return url.endsWith("/") ? url : url + "/";
		} catch (PackageManager.NameNotFoundException e) {
			return null;
		}
	}

	/* From BsshLifecycle.watch: starts the checks once per process. */
	static synchronized void start(final Context context) {
		final Context ctx = context.getApplicationContext();
		final String url = updateUrl(ctx);
		if (url == null || checker != null) return;
		checker = new Thread(new Runnable() {
			@Override
			public void run() {
				long due = SystemClock.elapsedRealtime() + FIRST_CHECK_MS;
				for (;;) {
					try {
						for (long left; (left = due - SystemClock.elapsedRealtime()) > 0;)
							Thread.sleep(Math.min(left, NAP_MS));
					} catch (InterruptedException e) {
						return;
					}
					due = SystemClock.elapsedRealtime() + CHECK_EVERY_MS;
					try {
						check(ctx, url);
					} catch (Exception e) {
						/* An unreachable server is the common case on a
						 * phone, and the next check is six hours away. */
						Log.i(TAG, "no update check: " + e);
					}
				}
			}
		}, "update-check");
		checker.setDaemon(true);
		checker.start();
	}

	static File dir(Context ctx) {
		return new File(ctx.getFilesDir(), "update");
	}

	private static long installedCode(Context ctx) throws PackageManager.NameNotFoundException {
		PackageInfo pi = ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), 0);
		return pi.getLongVersionCode();
	}

	/* One check; public to the package so a test can run it at once. */
	static void check(Context ctx, String url) throws Exception {
		String text = new String(fetchSmall(new URL(url + "latest.txt")), StandardCharsets.UTF_8);
		Offer offer = Offer.parse(text);
		if (offer == null) {
			Log.w(TAG, "latest.txt is not an update manifest this build reads");
			return;
		}
		File d = dir(ctx);
		File apk = new File(d, APK_NAME);
		File ready = new File(d, "ready");
		if (offer.code <= installedCode(ctx)) {
			/* Installed already, or older: nothing to offer, and a download
			 * left from before the update is forty megabytes of nothing. */
			apk.delete();
			ready.delete();
			new File(d, APK_NAME + ".part").delete();
			cancel(ctx);
			return;
		}
		String have = ready.exists() ? new String(readAll(ready), StandardCharsets.UTF_8).trim() : "";
		if (have.equals(offer.code + " " + offer.sha256) && apk.length() == offer.size) {
			notifyReady(ctx, offer.version);
			return;
		}
		ConnectivityManager cm = ctx.getSystemService(ConnectivityManager.class);
		if (cm != null && cm.isActiveNetworkMetered()) {
			Log.i(TAG, "version " + offer.version + " waits for an unmetered network");
			return;
		}
		ready.delete();
		if (!d.isDirectory() && !d.mkdirs()) throw new IOException("cannot make " + d);
		File part = new File(d, APK_NAME + ".part");
		download(new URL(url + offer.apk), part, offer.size, offer.sha256);
		if (!part.renameTo(apk)) throw new IOException("cannot move the download into place");
		try (FileOutputStream out = new FileOutputStream(ready)) {
			out.write((offer.code + " " + offer.sha256 + "\n").getBytes(StandardCharsets.UTF_8));
		}
		Log.i(TAG, "version " + offer.version + " downloaded and checked");
		notifyReady(ctx, offer.version);
	}

	private static HttpURLConnection open(URL url) throws IOException {
		HttpURLConnection c = (HttpURLConnection) url.openConnection();
		c.setConnectTimeout(20000);
		c.setReadTimeout(60000);
		c.setUseCaches(false);
		c.setRequestProperty("User-Agent", "beerssh-updater");
		if (c.getResponseCode() != HttpURLConnection.HTTP_OK) {
			int code = c.getResponseCode();
			c.disconnect();
			throw new IOException(url + " answered " + code);
		}
		return c;
	}

	private static byte[] fetchSmall(URL url) throws IOException {
		HttpURLConnection c = open(url);
		try (InputStream in = c.getInputStream()) {
			ByteArrayOutputStream out = new ByteArrayOutputStream();
			byte[] buf = new byte[1024];
			int n;
			while ((n = in.read(buf)) > 0) {
				out.write(buf, 0, n);
				if (out.size() > 4096) throw new IOException(url + " is too long for a manifest");
			}
			return out.toByteArray();
		} finally {
			c.disconnect();
		}
	}

	private static void download(URL url, File to, long size, String sha256) throws Exception {
		HttpURLConnection c = open(url);
		MessageDigest md = MessageDigest.getInstance("SHA-256");
		long got = 0;
		try (InputStream in = c.getInputStream(); FileOutputStream out = new FileOutputStream(to)) {
			byte[] buf = new byte[64 * 1024];
			int n;
			while ((n = in.read(buf)) > 0) {
				got += n;
				if (got > size) throw new IOException(url + " is longer than latest.txt says");
				md.update(buf, 0, n);
				out.write(buf, 0, n);
			}
		} catch (Exception e) {
			to.delete();
			throw e;
		} finally {
			c.disconnect();
		}
		if (got != size || !hex(md.digest()).equals(sha256)) {
			to.delete();
			throw new IOException(url + " does not match latest.txt's size and sha256");
		}
	}

	private static byte[] readAll(File f) throws IOException {
		try (InputStream in = new java.io.FileInputStream(f)) {
			ByteArrayOutputStream out = new ByteArrayOutputStream();
			byte[] buf = new byte[256];
			int n;
			while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
			return out.toByteArray();
		}
	}

	private static String hex(byte[] b) {
		StringBuilder s = new StringBuilder(b.length * 2);
		for (byte x : b) s.append(String.format("%02x", x & 0xff));
		return s.toString();
	}

	private static void notifyReady(Context ctx, String version) {
		if (Build.VERSION.SDK_INT >= 33
		    && ctx.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)
		               != PackageManager.PERMISSION_GRANTED)
			return;
		NotificationManager nm = ctx.getSystemService(NotificationManager.class);
		NotificationChannel channel = new NotificationChannel(
		        CHANNEL_ID, "Updates", NotificationManager.IMPORTANCE_DEFAULT);
		channel.setDescription("A new version of BeerSSH is ready to install.");
		nm.createNotificationChannel(channel);
		Intent install = new Intent(Intent.ACTION_VIEW)
		        .setDataAndType(Uri.parse("content://" + AUTHORITY + "/" + APK_NAME), APK_TYPE)
		        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK);
		PendingIntent tap = PendingIntent.getActivity(
		        ctx, 0, install, PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
		Notification.Builder b = new Notification.Builder(ctx, CHANNEL_ID);
		b.setContentTitle("BeerSSH " + version + " is ready")
		 .setContentText("Tap to install the update.")
		 .setSmallIcon(android.R.drawable.stat_sys_download_done)
		 .setContentIntent(tap)
		 /* Kept after a tap: an installer closed by mistake would otherwise
		  * leave nothing to tap until the next check, six hours away. The
		  * check after the update has gone in takes it away. */
		 .setAutoCancel(false);
		nm.notify(NOTIFICATION_ID, b.build());
	}

	private static void cancel(Context ctx) {
		ctx.getSystemService(NotificationManager.class).cancel(NOTIFICATION_ID);
	}

	/* latest.txt, read strictly: a line this build does not know is ignored,
	 * a missing or malformed field refuses the whole offer. */
	static final class Offer {
		long code = -1;
		long size = -1;
		String version = null;
		String apk = null;
		String sha256 = null;

		static Offer parse(String text) {
			String[] lines = text.split("\n");
			if (lines.length == 0 || !lines[0].trim().equals("beerssh-update 1")) return null;
			Offer o = new Offer();
			for (int i = 1; i < lines.length; i++) {
				String line = lines[i].trim();
				int sp = line.indexOf(' ');
				if (sp <= 0) continue;
				String key = line.substring(0, sp);
				String value = line.substring(sp + 1).trim();
				try {
					switch (key) {
					case "versionCode": o.code = Long.parseLong(value); break;
					case "size": o.size = Long.parseLong(value); break;
					case "version": o.version = value; break;
					case "apk": o.apk = value; break;
					case "sha256": o.sha256 = value.toLowerCase(); break;
					default: break;
					}
				} catch (NumberFormatException e) {
					return null;
				}
			}
			/* The file name is a name in the same directory, never a path or
			 * another host: the manifest cannot send the download elsewhere. */
			if (o.code <= 0 || o.size <= 0 || o.size > MAX_APK || o.version == null
			    || o.apk == null || !o.apk.matches("[A-Za-z0-9._-]+") || o.apk.startsWith(".")
			    || o.sha256 == null || !o.sha256.matches("[0-9a-f]{64}"))
				return null;
			return o;
		}
	}

	/**
	 * Hands the downloaded file to the installer, which reads it through a
	 * content: URI -- a file: one is refused since Android 7. One file, read
	 * only, granted per tap; not exported. Written here rather than taken from
	 * AndroidX's FileProvider, which this package does not otherwise need.
	 */
	public static final class Provider extends ContentProvider {
		@Override
		public boolean onCreate() {
			return true;
		}

		private File file() {
			return new File(dir(getContext()), APK_NAME);
		}

		private boolean ours(Uri uri) {
			return ("/" + APK_NAME).equals(uri.getPath());
		}

		@Override
		public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
			if (!ours(uri) || !"r".equals(mode)) throw new FileNotFoundException(uri.toString());
			return ParcelFileDescriptor.open(file(), ParcelFileDescriptor.MODE_READ_ONLY);
		}

		@Override
		public String getType(Uri uri) {
			return ours(uri) ? APK_TYPE : null;
		}

		@Override
		public Cursor query(Uri uri, String[] projection, String selection, String[] args, String order) {
			if (!ours(uri)) return null;
			MatrixCursor c = new MatrixCursor(new String[] {OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE});
			c.addRow(new Object[] {APK_NAME, file().length()});
			return c;
		}

		@Override
		public Uri insert(Uri uri, ContentValues values) {
			return null;
		}

		@Override
		public int delete(Uri uri, String selection, String[] args) {
			return 0;
		}

		@Override
		public int update(Uri uri, ContentValues values, String selection, String[] args) {
			return 0;
		}
	}
}
