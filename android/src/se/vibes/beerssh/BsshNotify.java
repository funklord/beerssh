package se.vibes.beerssh;

import android.app.Activity;
import android.app.Application;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.service.notification.StatusBarNotification;
import android.util.Log;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

/*
 * A program's own notification (kitty's OSC 99, and OSC 9 and 777), posted
 * as one of its own rather than folded into the sessions' status line --
 * the holder's answer, 2026-12-15, with a setting to turn it off. Buttons
 * and a dismissal come back by broadcast; a tap opens BeerSSH through
 * BsshNotifyActivity, since from Android 12 a broadcast may not open an
 * activity. What comes back goes to nativeEvent, which the session turns
 * into kitty's answers.
 */
public class BsshNotify {
	private static final String TAG = "beerssh.notify";
	private static final String CHANNEL = "beerssh_programs";
	private static final String CHANNEL_URGENT = "beerssh_programs_urgent";
	private static final String ACTION = "se.vibes.beerssh.NOTIFICATION";
	private static final int ID_BASE = 4000;

	static native void nativeEvent(int handle, int button, boolean closed);

	/* How long Android may take to take down, or to list, a notification. */
	private static final long SETTLE_MS = 1000;

	private static boolean s_listening;

	/* The ones posted and not yet told to be over, by when. */
	private static final Map<Integer, Long> s_up = new HashMap<>();

	private static void over(int handle) {
		synchronized (s_up) {
			s_up.remove(handle);
		}
	}

	/* Told by the native side; a missing native half is not an error here. */
	static void report(int handle, int button, boolean closed) {
		if (closed) over(handle);
		try {
			nativeEvent(handle, button, closed);
		} catch (UnsatisfiedLinkError error) {
			Log.w(TAG, "notification " + handle + ": nobody to tell (" + error.getMessage() + ")");
		}
	}

	/*
	 * The ones gone with nothing said. Android bundles an app's
	 * notifications once there are two, and a tap on the bundle takes all
	 * of them down and opens the app, sending neither their tap nor their
	 * dismissal (seen on Android 16, 2026-12-16): a program that asked to
	 * be told was left waiting, and its notification counted as up for
	 * good. The app coming forward is when that has happened, so it asks
	 * what is still up.
	 */
	private static void settle(Context context) {
		NotificationManager manager = context.getSystemService(NotificationManager.class);
		if (manager == null) return;
		Set<Integer> shown = new HashSet<>();
		for (StatusBarNotification each : manager.getActiveNotifications()) shown.add(each.getId() - ID_BASE);
		ArrayList<Integer> gone = new ArrayList<>();
		synchronized (s_up) {
			for (Map.Entry<Integer, Long> each : s_up.entrySet()) {
				boolean settled = SystemClock.elapsedRealtime() - each.getValue() >= SETTLE_MS;
				if (settled && !shown.contains(each.getKey())) gone.add(each.getKey());
			}
		}
		for (int handle : gone) {
			Log.i(TAG, "notification " + handle + " is no longer up and nothing said so; told as dismissed");
			report(handle, 0, true);
		}
	}

	private static void settle_when_shown(final Context context) {
		if (!(context instanceof Application)) return;
		final Handler later = new Handler(Looper.getMainLooper());
		((Application) context).registerActivityLifecycleCallbacks(new Application.ActivityLifecycleCallbacks() {
			@Override
			public void onActivityResumed(Activity activity) {
				later.postDelayed(new Runnable() {
					@Override
					public void run() { settle(context); }
				}, SETTLE_MS);
			}
			@Override public void onActivityCreated(Activity activity, Bundle state) {}
			@Override public void onActivityStarted(Activity activity) {}
			@Override public void onActivityPaused(Activity activity) {}
			@Override public void onActivityStopped(Activity activity) {}
			@Override public void onActivitySaveInstanceState(Activity activity, Bundle state) {}
			@Override public void onActivityDestroyed(Activity activity) {}
		});
	}

	private static synchronized void listen(Context context) {
		if (s_listening) return;
		BroadcastReceiver receiver = new BroadcastReceiver() {
			@Override
			public void onReceive(Context context, Intent intent) {
				int handle = intent.getIntExtra("handle", 0);
				int button = intent.getIntExtra("button", 0);
				boolean closed = intent.getBooleanExtra("closed", false);
				Log.i(TAG, "notification " + handle + (closed ? " dismissed" : " button " + button));
				if (!closed) {
					/* A button leaves the notification up; it is done with, so it goes. */
					NotificationManager manager = context.getSystemService(NotificationManager.class);
					if (manager != null) manager.cancel(ID_BASE + handle);
					report(handle, button, false);
				}
				report(handle, 0, true);
			}
		};
		IntentFilter filter = new IntentFilter(ACTION);
		if (Build.VERSION.SDK_INT >= 33)
			context.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
		else
			context.registerReceiver(receiver, filter);
		settle_when_shown(context);
		s_listening = true;
	}

	private static void channels(NotificationManager manager) {
		if (manager.getNotificationChannel(CHANNEL) == null) {
			NotificationChannel channel = new NotificationChannel(
				CHANNEL, "Notifications from programs", NotificationManager.IMPORTANCE_DEFAULT);
			channel.setDescription("A program in a terminal saying something, such as that a job is done");
			manager.createNotificationChannel(channel);
		}
		if (manager.getNotificationChannel(CHANNEL_URGENT) == null) {
			NotificationChannel channel = new NotificationChannel(
				CHANNEL_URGENT, "Urgent notifications from programs", NotificationManager.IMPORTANCE_HIGH);
			channel.setDescription("What a program in a terminal marked urgent");
			manager.createNotificationChannel(channel);
		}
	}

	private static PendingIntent broadcast(Context context, int handle, int code, int button, boolean closed) {
		Intent intent = new Intent(ACTION).setPackage(context.getPackageName())
			.putExtra("handle", handle).putExtra("button", button).putExtra("closed", closed);
		return PendingIntent.getBroadcast(context, handle * 16 + code, intent,
			PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
	}

	public static void post(Context context, int handle, String title, String body, String[] buttons,
	                        int urgency, long expireMs) {
		Context application = context.getApplicationContext();
		NotificationManager manager = application.getSystemService(NotificationManager.class);
		if (manager == null) return;
		channels(manager);
		listen(application);

		Intent open = new Intent(application, BsshNotifyActivity.class).putExtra("handle", handle);
		PendingIntent tap = PendingIntent.getActivity(application, handle, open,
			PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
		Notification.Builder builder = new Notification.Builder(application, urgency >= 2 ? CHANNEL_URGENT : CHANNEL)
			.setSmallIcon(R.drawable.ic_stat_session)
			.setContentTitle(title)
			.setContentText(body)
			.setStyle(new Notification.BigTextStyle().bigText(body))
			.setContentIntent(tap)
			.setDeleteIntent(broadcast(application, handle, 15, 0, true))
			.setAutoCancel(true);
		for (int i = 0; i < buttons.length && i < 3; ++i)
			builder.addAction(new Notification.Action.Builder(null, buttons[i],
				broadcast(application, handle, i + 1, i + 1, false)).build());
		if (expireMs > 0) builder.setTimeoutAfter(expireMs);
		synchronized (s_up) {
			s_up.put(handle, SystemClock.elapsedRealtime());
		}
		manager.notify(ID_BASE + handle, builder.build());
		Log.i(TAG, "notification " + handle + " posted with " + Math.min(buttons.length, 3) + " buttons");
	}

	public static void cancel(Context context, int handle) {
		over(handle);
		NotificationManager manager = context.getApplicationContext().getSystemService(NotificationManager.class);
		if (manager != null) manager.cancel(ID_BASE + handle);
	}
}
