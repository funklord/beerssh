package se.vibes.beersshd;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.util.HashMap;
import java.util.Map;
import java.io.OutputStream;

/*
 * A login's `install PATH` (project.md sec 19.8): an APK in the served
 * folder handed to Android's installer, adb's `install` for a phone whose
 * debugging is off. Not `pm install` run as a program: that needs a
 * permission only the system holds.
 *
 * Android asks the person holding the phone to confirm, the first time for
 * each app at least. From Android 12 an update of an app beersshd installed
 * itself goes through without asking (USER_ACTION_NOT_REQUIRED, with
 * UPDATE_PACKAGES_WITHOUT_USER_ACTION declared; without that it asked every
 * time on the API 36 emulator). Where it
 * asks, a notification carries the question, since an app in the background
 * may not open a screen; the login waits for the answer, ten minutes at
 * most.
 *
 * The answer goes back by nativeInstalled, once; a token the C++ side no
 * longer holds is ignored there, so answering twice is harmless.
 *
 * An answer counts only for the install it was made for: the installer's
 * session id and the package must be the ones this install read and
 * committed. On the Fold (2026-12-15) a login asking for hydra was told
 * `installed se.vibes.snurra`, another session's install at the same
 * moment, and hydra was not installed; twice before that a login waited
 * past ten minutes with no answer at all. Not reproduced on the API 36
 * emulator, where two at once were each answered right. So an answer that
 * names another session or package is logged and dropped, and every
 * install has a deadline, not only one waiting for a tap.
 *
 * An install Android neither answers nor asks about is taken back and handed
 * over again. Two of seven on the Fold on 2026-12-17 had no answer in five
 * minutes, and the same APK went in within 12 seconds the next time; the
 * seven's longest answer took 51.
 */
public class SshdInstall {

	private static final String ACTION = "se.vibes.beersshd.INSTALL_STATUS";
	private static final String EXTRA_TOKEN = "se.vibes.beersshd.token";
	private static final String EXTRA_NAME = "se.vibes.beersshd.name";
	private static final String CHANNEL_ID = "beersshd_install";
	private static final int NOTIFICATION_BASE = 7300;
	private static final long CONFIRM_MS = 10 * 60 * 1000;
	private static final long CHECK_MS = 30 * 1000;
	private static final long ANSWER_MS = 2 * 60 * 1000;
	private static final int TRIES = 3;
	private static final int NO_SESSION = -2;   /* -1 is an answer that names none */
	private static final String EXTRA_SESSION = "se.vibes.beersshd.session";

	/* What an install committed, until it is answered. */
	private static final class waiting {
		int session;
		String path;
		String name;
		long deadline;
		boolean asked;
		int tries;
	}

	private static final Map<Long, waiting> g_waiting = new HashMap<>();
	private static Context g_context;
	private static final String TAG = "beersshd.install";

	private static native void nativeInstalled(long token, boolean installed, String message);

	private static boolean listening;

	public static void install(Context context, final String path, final long token) {
		final Context application = context.getApplicationContext();
		g_context = application;
		new Thread(new Runnable() {
			@Override
			public void run() {
				hand_over(application, path, token);
			}
		}, "beersshd-install").start();
	}

	private static void hand_over(Context context, String path, long token) {
		File file = new File(path);
		Log.i(TAG, "install " + token + ": " + path + ", " + file.length() + " bytes, reading its package");
		PackageInfo archive = context.getPackageManager().getPackageArchiveInfo(path, 0);
		String name = archive != null ? archive.packageName : null;
		Log.i(TAG, "install " + token + ": package " + name + ", handing it to the installer");
		PackageInstaller installer = context.getPackageManager().getPackageInstaller();
		PackageInstaller.SessionParams params =
			new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
		params.setSize(file.length());
		if (Build.VERSION.SDK_INT >= 31)
			params.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_NOT_REQUIRED);

		int id;
		try {
			id = installer.createSession(params);
			synchronized (g_waiting) {
				waiting entry = g_waiting.get(token);
				if (entry == null) entry = new waiting();
				entry.session = id;
				entry.path = path;
				entry.name = name;
				entry.tries++;
				entry.deadline = 0;
				g_waiting.put(token, entry);
			}
			try (PackageInstaller.Session session = installer.openSession(id);
			     InputStream in = new FileInputStream(file);
			     OutputStream out = session.openWrite("base.apk", 0, file.length())) {
				byte[] buffer = new byte[64 * 1024];
				for (int n; (n = in.read(buffer)) > 0; )
					out.write(buffer, 0, n);
				session.fsync(out);
			}
		} catch (Exception error) {
			Log.w(TAG, "install " + token + ": the installer did not take it", error);
			finish(token, false, "the installer did not take it: " + error.getMessage());
			return;
		}

		listen(context);
		/* Data of its own, so no two installs can share a PendingIntent. */
		Intent status = new Intent(ACTION).setPackage(context.getPackageName())
			.setData(Uri.parse("beersshd-install:" + id + "/" + token))
			.putExtra(EXTRA_TOKEN, token).putExtra(EXTRA_SESSION, id).putExtra(EXTRA_NAME, name);
		/* Mutable: the installer fills in its answer. */
		PendingIntent pending = PendingIntent.getBroadcast(context, id, status,
			PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE);
		try (PackageInstaller.Session session = installer.openSession(id)) {
			session.commit(pending.getIntentSender());
			Log.i(TAG, "install " + token + ": session " + id + " committed, waiting for its answer");
			/*
			 * The deadline runs from the commit. Unless the answer came first:
			 * a question for the holder arrives within 44 ms on the Fold and
			 * has set its own ten minutes.
			 */
			synchronized (g_waiting) {
				waiting entry = g_waiting.get(token);
				if (entry != null && entry.deadline == 0)
					entry.deadline = SystemClock.elapsedRealtime() + ANSWER_MS;
			}
		} catch (Exception error) {
			Log.w(TAG, "install " + token + ": session " + id + " would not commit", error);
			finish(token, false, "the installer did not take it: " + error.getMessage());
			return;
		}
		watch(token);
	}

	/* The one way an install is answered: once, and forgotten after. */
	private static void finish(long token, boolean installed, String message) {
		synchronized (g_waiting) {
			if (g_waiting.remove(token) == null && installed) {
				Log.w(TAG, "install " + token + ": answered after it was given up on; not passed on");
				return;
			}
		}
		nativeInstalled(token, installed, message);
	}

	/* One receiver for every install, for as long as the process lives. */
	private static synchronized void listen(Context context) {
		if (listening) return;
		BroadcastReceiver receiver = new BroadcastReceiver() {
			@Override
			public void onReceive(Context context, Intent intent) {
				answered(context, intent);
			}
		};
		IntentFilter filter = new IntentFilter(ACTION);
		/* The status intents carry data, which a filter without it refuses. */
		filter.addDataScheme("beersshd-install");
		if (Build.VERSION.SDK_INT >= 33)
			context.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
		else
			context.registerReceiver(receiver, filter);
		listening = true;
	}

	@SuppressWarnings("deprecation")
	private static void answered(Context context, Intent intent) {
		final long token = intent.getLongExtra(EXTRA_TOKEN, 0);
		int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
		String name = intent.getStringExtra(PackageInstaller.EXTRA_PACKAGE_NAME);
		if (name == null) name = intent.getStringExtra(EXTRA_NAME);
		String message = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
		int session = intent.getIntExtra(PackageInstaller.EXTRA_SESSION_ID, intent.getIntExtra(EXTRA_SESSION, -1));
		Log.i(TAG, "install " + token + ": the installer answered " + status + " for " + name
			+ " in session " + session + (message != null ? " (" + message + ")" : ""));

		waiting entry;
		synchronized (g_waiting) {
			entry = g_waiting.get(token);
		}
		if (entry == null) {
			Log.w(TAG, "install " + token + ": no login waits for this answer; dropped");
			return;
		}
		if (session != entry.session || (name != null && entry.name != null && !name.equals(entry.name))) {
			Log.w(TAG, "install " + token + ": the answer is for session " + session + " and " + name
				+ ", not this install's " + entry.session + " and " + entry.name + "; dropped");
			return;
		}

		if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
			Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
			ask(context, confirm, token, name);
			synchronized (g_waiting) {
				entry.deadline = SystemClock.elapsedRealtime() + CONFIRM_MS;
				entry.asked = true;
			}
			return;
		}

		NotificationManager manager = context.getSystemService(NotificationManager.class);
		if (manager != null) manager.cancel(NOTIFICATION_BASE + (int) (token % 1000));
		if (status == PackageInstaller.STATUS_SUCCESS)
			finish(token, true, "installed " + (name != null ? name : "the package"));
		else
			finish(token, false, message != null ? message : "the installer said " + status);
	}

	/*
	 * Each install's deadline -- two minutes from the commit for the installer
	 * to answer, before it is tried again, and ten from the moment it asks the phone's holder -- by the clock that
	 * counts sleep. A delay posted once runs on uptime, which stops while
	 * the phone sleeps -- the Fold was up 6d3h and awake 3d17h of it
	 * (2026-12-14) -- so a login asked at night waited past twelve minutes
	 * and was still waiting. Looked at every half minute the process runs
	 * instead, so the answer goes within half a minute of the phone next
	 * being awake past the limit.
	 */
	private static void watch(final long token) {
		final Handler handler = new Handler(Looper.getMainLooper());
		handler.postDelayed(new Runnable() {
			@Override
			public void run() {
				boolean asked;
				int session;
				int tries;
				final String path;
				synchronized (g_waiting) {
					waiting entry = g_waiting.get(token);
					if (entry == null) return;
					if (SystemClock.elapsedRealtime() < entry.deadline) {
						handler.postDelayed(this, CHECK_MS);
						return;
					}
					asked = entry.asked;
					session = entry.session;
					tries = entry.tries;
					path = entry.path;
					/*
					 * No longer this install's: abandoning it has the
					 * installer answer for it at once, "aborted", which
					 * was before the next try had a session to its name
					 * and would have ended the install.
					 */
					entry.session = NO_SESSION;
				}
				/*
				 * Given up on, so taken back: the installer's session
				 * abandoned and its question taken down. Left open, a tap
				 * hours later installed it -- on the Fold (2026-12-15) an
				 * older hydra over the newer one a later login had put
				 * there, a debuggable app taking a lower version.
				 */
				if (g_context != null) {
					try {
						g_context.getPackageManager().getPackageInstaller().abandonSession(session);
						Log.i(TAG, "install " + token + ": session " + session + " abandoned");
					} catch (Exception error) {
						Log.w(TAG, "install " + token + ": session " + session + " would not be abandoned", error);
					}
					NotificationManager manager = g_context.getSystemService(NotificationManager.class);
					if (manager != null) manager.cancel(NOTIFICATION_BASE + (int) (token % 1000));
				}
				if (!asked && tries < TRIES && g_context != null) {
					Log.w(TAG, "install " + token + ": no answer within two minutes, so it is handed over again, "
						+ (tries + 1) + " of " + TRIES);
					/* Reads the whole APK, so not on this thread; and
					 * watches it from its own commit. */
					new Thread(new Runnable() {
						@Override
						public void run() {
							hand_over(g_context, path, token);
						}
					}, "beersshd-install").start();
					return;
				}
				final String why = asked ? "not confirmed on the phone within ten minutes"
				                         : "the installer gave no answer, asked " + tries + " times over two minutes each";
				Log.w(TAG, "install " + token + ": " + why);
				finish(token, false, why);
			}
		}, CHECK_MS);
	}

	/* The installer's own question, behind a notification to tap. */
	private static void ask(Context context, Intent confirm, long token, String name) {
		if (confirm == null) {
			Log.w(TAG, "install " + token + ": the installer asked for a confirmation and gave nothing to show");
			return;
		}
		Log.i(TAG, "install " + token + ": the installer asks the phone's holder; a notification carries it");
		/* A task of its own, fresh: the installer's last one may still hold
		 * the Settings page its "allow from this source" opened, and a tap
		 * brought that back instead of this question (API 36 emulator). */
		confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
		NotificationManager manager = context.getSystemService(NotificationManager.class);
		if (manager == null) return;
		if (manager.getNotificationChannel(CHANNEL_ID) == null)
			manager.createNotificationChannel(new NotificationChannel(
				CHANNEL_ID, "Installs", NotificationManager.IMPORTANCE_HIGH));
		PendingIntent open = PendingIntent.getActivity(context, (int) (token % 1000), confirm,
			PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
		Notification notification = new Notification.Builder(context, CHANNEL_ID)
			.setSmallIcon(android.R.drawable.stat_sys_download_done)
			.setContentTitle("Install " + (name != null ? name : "an app") + "?")
			.setContentText("Asked from a computer through beersshd. Tap to answer.")
			.setContentIntent(open)
			.setAutoCancel(true)
			.build();
		manager.notify(NOTIFICATION_BASE + (int) (token % 1000), notification);
	}
}
