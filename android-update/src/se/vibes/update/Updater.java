package se.vibes.update;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.app.Application;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.ContentProvider;
import android.content.ContentValues;
import android.content.Context;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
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
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Set;

/**
 * The web-based updater (project.md sec 19.8; the holder's name for it,
 * 2026-12-13): a build that keeps itself current from the holder's web
 * server. BeerSSH's and beersshd's both, so nothing here names either: the
 * package, its label and what the build put in its manifest say which.
 *
 * ONLY A BUILD THAT WAS GIVEN A URL HAS THIS CLASS AT ALL. It lies outside
 * both packages' sources; `make android-update` copies it in and adds to the
 * manifest the URL, the publishing key's public half and the provider below
 * (tool/update_source.py). Every other build -- the emulator's, the Play
 * bundle, whose policy forbids an app updating itself -- has no trace of it.
 * The provider is started by Android with the app's process, and starts the
 * checks, so nothing else names it.
 *
 * WHAT IT DOES. A minute after the process starts, and every six hours after,
 * it reads <url>latest.txt (UpdateOffer). A versionCode above the installed
 * one is downloaded into the app's own files -- on an unmetered network only,
 * being tens of megabytes -- and offered in a notification. A tap hands it to
 * Android's installer, which asks once to allow installs from this app and
 * then to confirm the update.
 *
 * THE SERVER IS NOT BELIEVED; TWO KEYS ARE. latest.txt counts only where the
 * publishing key signed it, which is kept off the server, and the APK only
 * where, read as Android would read it, it is this app, the version said,
 * newer than the one installed, and signed with the installed app's key.
 * Android's own check at the install does not see to that: an APK of another
 * name it would offer as a new app, under our notification, and a debuggable
 * app takes an older version. So a server broken into, or anybody on the way
 * to it, can withhold an update and nothing more.
 */
public final class Updater {

	private static final String TAG = "updater";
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
	/*
	 * Where latest.txt could not be fetched. Android 16 cuts the network of an
	 * app that left the screen with no service in front, so an app opened for
	 * less than a minute failed its first check, and six hours on it was as
	 * likely to be away again (seen on the emulator, 2026-12-21). Past due, the
	 * check comes within a nap of the app being back. Only for this small file:
	 * a download that fails is tens of megabytes, and waits the six hours.
	 */
	private static final long RETRY_MS = 15L * 60 * 1000;
	static final String APK_NAME = "update.apk";
	static final String APK_TYPE = "application/vnd.android.package-archive";

	private static Thread checker = null;

	private Updater() {}

	/* What `make android-update` built in: the `url`, or the publishing `key`. */
	private static String builtIn(Context ctx, String name) {
		try {
			ApplicationInfo ai = ctx.getPackageManager().getApplicationInfo(
			        ctx.getPackageName(), PackageManager.GET_META_DATA);
			String value = ai.metaData == null
			        ? null : ai.metaData.getString(ctx.getPackageName() + ".update_" + name);
			return value == null || value.isEmpty() ? null : value;
		} catch (PackageManager.NameNotFoundException e) {
			return null;
		}
	}

	/* From the provider below: starts the checks once per process. */
	static synchronized void start(final Context ctx) {
		final String url = builtIn(ctx, "url");
		final String key = builtIn(ctx, "key");
		if (url == null || key == null) {
			Log.w(TAG, "no address or no publishing key was built in, so no updates are looked for");
			return;
		}
		if (checker != null) return;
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
						if (!check(ctx, url, key)) due = SystemClock.elapsedRealtime() + RETRY_MS;
					} catch (Exception e) {
						Log.i(TAG, "no update from " + url + ": " + e + "; looked for again in six hours");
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

	/* False where the server did not give its offer, to be asked again sooner. */
	@SuppressWarnings("deprecation") /* signingInfo is empty for a file before Android 13 */
	private static boolean check(Context ctx, String url, String key) throws Exception {
		byte[] said;
		try {
			said = fetchSmall(new URL(url + "latest.txt"));
		} catch (IOException e) {
			Log.i(TAG, "no answer from " + url + ": " + e + "; asked again in 15 minutes");
			return false;
		}
		UpdateOffer offer = UpdateOffer.read(said, key, ctx.getPackageName());
		PackageInfo own = ctx.getPackageManager().getPackageInfo(ctx.getPackageName(), PackageManager.GET_SIGNATURES);
		File d = dir(ctx);
		File apk = new File(d, APK_NAME);
		File part = new File(d, APK_NAME + ".part");
		part.delete();
		if (offer.code <= own.getLongVersionCode()) {
			/* Installed already, or older: nothing to offer, and a download
			 * left from before the update is forty megabytes of nothing. */
			Log.i(TAG, "version " + offer.version + " is offered and " + own.versionName
			           + " installed: nothing newer");
			apk.delete();
			cancel(ctx);
			return true;
		}
		if (apk.length() != offer.size || !digest(apk).equals(offer.sha256)) {
			/* One offered before and not the one named now goes, with its
			 * notification: a tap would meet another file, or none. */
			apk.delete();
			cancel(ctx);
			ConnectivityManager cm = ctx.getSystemService(ConnectivityManager.class);
			if (cm != null && cm.isActiveNetworkMetered()) {
				Log.i(TAG, "version " + offer.version + " waits for an unmetered network");
				return true;
			}
			if (!d.isDirectory() && !d.mkdirs()) throw new IOException("cannot make " + d);
			download(new URL(url + offer.apk), part, offer.size, offer.sha256);
			if (!part.renameTo(apk)) throw new IOException("cannot move the download into place");
		}
		String wrong = wrong(ctx, apk, own, offer);
		if (wrong != null) {
			apk.delete();
			cancel(ctx);
			Log.w(TAG, offer.apk + " is not offered, and deleted: " + wrong);
			return true;
		}
		Log.i(TAG, "version " + offer.version + " is here and checked");
		notifyReady(ctx, offer.version);
		return true;
	}

	/* Why a download is not this app's update, or null. */
	@SuppressWarnings("deprecation")
	private static String wrong(Context ctx, File apk, PackageInfo own, UpdateOffer offer) {
		PackageInfo got = ctx.getPackageManager().getPackageArchiveInfo(
		        apk.getPath(), PackageManager.GET_SIGNATURES);
		if (got == null) return "Android cannot read it, or its signature";
		if (!own.packageName.equals(got.packageName)) return "it is " + got.packageName + ", another app";
		if (got.getLongVersionCode() != offer.code)
			return "it is versionCode " + got.getLongVersionCode() + " where " + offer.code + " was said";
		if (got.signatures == null || got.signatures.length == 0) return "it is not signed";
		Set<Signature> theirs = new HashSet<>(Arrays.asList(got.signatures));
		Set<Signature> ours = new HashSet<>(Arrays.asList(own.signatures));
		return theirs.equals(ours) ? null : "it is signed with another key than this app";
	}

	private static HttpURLConnection open(URL url) throws IOException {
		HttpURLConnection c = (HttpURLConnection) url.openConnection();
		c.setConnectTimeout(20000);
		c.setReadTimeout(60000);
		c.setUseCaches(false);
		c.setRequestProperty("User-Agent", "updater");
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

	private static String digest(File f) throws Exception {
		MessageDigest md = MessageDigest.getInstance("SHA-256");
		try (InputStream in = new FileInputStream(f)) {
			byte[] buf = new byte[64 * 1024];
			int n;
			while ((n = in.read(buf)) > 0) md.update(buf, 0, n);
		}
		return hex(md.digest());
	}

	private static String hex(byte[] b) {
		StringBuilder s = new StringBuilder(b.length * 2);
		for (byte x : b) s.append(String.format("%02x", x & 0xff));
		return s.toString();
	}

	private static Intent install(Context ctx) {
		/* CLEAR_TASK: an installer screen the last update left open, with
		 * neither Done nor Open tapped, would otherwise come back and install
		 * nothing (seen on API 36). */
		return new Intent(Intent.ACTION_VIEW)
		        .setDataAndType(Uri.parse("content://" + ctx.getPackageName() + ".update/" + APK_NAME), APK_TYPE)
		        .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK
		                  | Intent.FLAG_ACTIVITY_CLEAR_TASK);
	}

	/*
	 * Android 13 and later allow a new app no notifications until the person
	 * does, so an update was fetched, checked and never mentioned. It is said
	 * in a dialog the next time the app comes to the front, once a version in
	 * each run of the app: not over what is being done now.
	 */
	private static String said = "";
	private static String waiting = null;
	private static boolean watching = false;

	private static synchronized void sayInApp(Context ctx, String version) {
		if (said.equals(version)) return;
		waiting = version;
		if (watching || !(ctx.getApplicationContext() instanceof Application)) return;
		watching = true;
		((Application) ctx.getApplicationContext()).registerActivityLifecycleCallbacks(
		        new Application.ActivityLifecycleCallbacks() {
			@Override public void onActivityStarted(Activity a) { offerIn(a); }
			@Override public void onActivityCreated(Activity a, Bundle state) {}
			@Override public void onActivityResumed(Activity a) {}
			@Override public void onActivityPaused(Activity a) {}
			@Override public void onActivityStopped(Activity a) {}
			@Override public void onActivitySaveInstanceState(Activity a, Bundle state) {}
			@Override public void onActivityDestroyed(Activity a) {}
		});
	}

	private static synchronized void offerIn(final Activity a) {
		if (waiting == null || !new File(dir(a), APK_NAME).exists()) return;
		said = waiting;
		waiting = null;
		CharSequence name = a.getApplicationInfo().loadLabel(a.getPackageManager());
		new AlertDialog.Builder(a)
		        .setTitle(name + " " + said + " is ready")
		        .setMessage("Install the update now?")
		        .setNegativeButton("Later", null)
		        .setPositiveButton("Install", new DialogInterface.OnClickListener() {
			@Override public void onClick(DialogInterface d, int which) {
				try {
					a.startActivity(install(a));
				} catch (RuntimeException e) {
					Log.w(TAG, "the installer did not start: " + e);
				}
			}
		}).show();
	}

	private static void notifyReady(Context ctx, String version) {
		if (Build.VERSION.SDK_INT >= 33
		    && ctx.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS)
		               != PackageManager.PERMISSION_GRANTED) {
			Log.i(TAG, "version " + version + " is said in the app itself: notifications are not allowed");
			sayInApp(ctx, version);
			return;
		}
		CharSequence name = ctx.getApplicationInfo().loadLabel(ctx.getPackageManager());
		NotificationManager nm = ctx.getSystemService(NotificationManager.class);
		NotificationChannel channel = new NotificationChannel(
		        CHANNEL_ID, "Updates", NotificationManager.IMPORTANCE_DEFAULT);
		channel.setDescription("A new version of " + name + " is ready to install.");
		nm.createNotificationChannel(channel);
		PendingIntent tap = PendingIntent.getActivity(
		        ctx, 0, install(ctx), PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
		Notification.Builder b = new Notification.Builder(ctx, CHANNEL_ID);
		b.setContentTitle(name + " " + version + " is ready")
		 .setContentText("Tap to install the update.")
		 .setSmallIcon(android.R.drawable.stat_sys_download_done)
		 .setContentIntent(tap)
		 /* Kept after a tap: an installer closed by mistake would otherwise
		  * leave nothing to tap until the next check, six hours away. The
		  * check after the update has gone in takes it away. */
		 .setAutoCancel(false)
		 /* Said again at each check, and heard once. */
		 .setOnlyAlertOnce(true);
		nm.notify(NOTIFICATION_ID, b.build());
	}

	private static void cancel(Context ctx) {
		ctx.getSystemService(NotificationManager.class).cancel(NOTIFICATION_ID);
	}

	/**
	 * Hands the downloaded file to the installer, which reads it through a
	 * content: URI -- a file: one is refused since Android 7. One file, read
	 * only, granted per tap; not exported. Written here rather than taken from
	 * AndroidX's FileProvider, which neither package otherwise needs. Its
	 * start, with the process, starts the checks.
	 */
	public static final class Provider extends ContentProvider {
		@Override
		public boolean onCreate() {
			start(getContext());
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
