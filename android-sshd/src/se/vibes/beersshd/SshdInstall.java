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
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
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
 */
public class SshdInstall {

	private static final String ACTION = "se.vibes.beersshd.INSTALL_STATUS";
	private static final String EXTRA_TOKEN = "se.vibes.beersshd.token";
	private static final String EXTRA_NAME = "se.vibes.beersshd.name";
	private static final String CHANNEL_ID = "beersshd_install";
	private static final int NOTIFICATION_BASE = 7300;
	private static final long CONFIRM_MS = 10 * 60 * 1000;
	private static final long CHECK_MS = 30 * 1000;
	private static final String TAG = "beersshd.install";

	private static native void nativeInstalled(long token, boolean installed, String message);

	private static boolean listening;

	public static void install(Context context, final String path, final long token) {
		final Context application = context.getApplicationContext();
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
			nativeInstalled(token, false, "the installer did not take it: " + error.getMessage());
			return;
		}

		listen(context);
		Intent status = new Intent(ACTION).setPackage(context.getPackageName()).putExtra(EXTRA_TOKEN, token)
			.putExtra(EXTRA_NAME, name);
		/* Mutable: the installer fills in its answer. */
		PendingIntent pending = PendingIntent.getBroadcast(context, id, status,
			PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE);
		try (PackageInstaller.Session session = installer.openSession(id)) {
			session.commit(pending.getIntentSender());
			Log.i(TAG, "install " + token + ": session " + id + " committed, waiting for its answer");
		} catch (Exception error) {
			Log.w(TAG, "install " + token + ": session " + id + " would not commit", error);
			nativeInstalled(token, false, "the installer did not take it: " + error.getMessage());
		}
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
		Log.i(TAG, "install " + token + ": the installer answered " + status + " for " + name
			+ (message != null ? " (" + message + ")" : ""));

		if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
			Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
			ask(context, confirm, token, name);
			give_up_after(token, SystemClock.elapsedRealtime() + CONFIRM_MS);
			return;
		}

		NotificationManager manager = context.getSystemService(NotificationManager.class);
		if (manager != null) manager.cancel(NOTIFICATION_BASE + (int) (token % 1000));
		if (status == PackageInstaller.STATUS_SUCCESS)
			nativeInstalled(token, true, "installed " + (name != null ? name : "the package"));
		else
			nativeInstalled(token, false, message != null ? message : "the installer said " + status);
	}

	/*
	 * Ten minutes by the clock that counts sleep. A delay posted once runs
	 * on uptime, which stops while the phone sleeps -- the Fold was up 6d3h
	 * and awake 3d17h of it (2026-12-14) -- so a login asked at night waited
	 * past twelve minutes and was still waiting. Looked at every half
	 * minute the process runs instead, so the answer goes within half a
	 * minute of the phone next being awake past the limit.
	 */
	private static void give_up_after(final long token, final long deadline) {
		final Handler handler = new Handler(Looper.getMainLooper());
		handler.postDelayed(new Runnable() {
			@Override
			public void run() {
				if (SystemClock.elapsedRealtime() >= deadline) {
					Log.w(TAG, "install " + token + ": not confirmed on the phone within ten minutes");
					nativeInstalled(token, false, "not confirmed on the phone within ten minutes");
				} else
					handler.postDelayed(this, CHECK_MS);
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
