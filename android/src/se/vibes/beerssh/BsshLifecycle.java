package se.vibes.beerssh;

import android.app.Activity;
import android.app.Application;
import android.content.Context;
import android.content.res.Configuration;
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManager;
import android.media.Image;
import android.media.ImageReader;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.util.Log;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;

import org.qtproject.qt.android.BsshDisplayScale;
import org.qtproject.qt.android.BsshSurfaceFeed;

/*
 * Tells the hang watchdog (project.md sec 5.1) when the window comes in
 * front of the user and when it goes away.
 *
 * Java because ActivityLifecycleCallbacks is an interface only Java can
 * implement -- sec 5.2's rule, Java only where the platform forces it, and
 * this holds no logic: two callbacks, one native call each.
 *
 * WHY NOT QT'S OWN STATE, which is what the watchdog read first. Qt learns
 * of a resume in QtActivityBase.onResume() AFTER super.onResume(), and its
 * thread applies it asynchronously -- after the window work where the
 * deadlock is suspected -- so a wedged Qt thread never hears that the app
 * came back. And on pause Qt stops delivering timers before it posts the
 * state, so the watchdog's heartbeat stopped still saying "foreground".
 * These callbacks run on Android's UI thread: onActivityResumed from
 * super.onResume(), before any of Qt's resume work, and onActivityPaused
 * from onPause(). Neither goes near Qt's event loop.
 */
public class BsshLifecycle implements Application.ActivityLifecycleCallbacks {

	/* Registered from C++ before watch() is called. */
	private static native void nativeForeground(boolean foreground);
	private static native void nativeScaleChanged();
	private static native void nativeGone();

	/* How long a display may take to go, and how long a window has to be
	 * unfocusable for Android to notice. */
	private static final int BSSH_FOCUS_SETTLE_MS = 1000;
	private static final int BSSH_FOCUS_OUT_MS = 200;

	/* For saying goodbye to the servers; what has not ended by then is ended. */
	private static final int BSSH_GONE_LIMIT_MS = 4000;

	/* The activity while it is stopped, and null otherwise. */
	private static volatile Activity stopped;

	/* Made on first need and kept: Qt may still be drawing into it. */
	private static ImageReader spare;

	/*
	 * A Context rather than an Activity, because Qt's context is whichever
	 * of the two exists: the callbacks are the APPLICATION's either way,
	 * and they report the activity whenever it comes and goes.
	 */
	public static void watch(Context context) {
		Application application = (Application) context.getApplicationContext();
		application.registerActivityLifecycleCallbacks(new BsshLifecycle());
		BsshExits.record(context);
		BsshUpdater.start(context);
		final Activity activity = BsshDisplayScale.activity();
		if (activity != null) activity.runOnUiThread(() -> scale_watch(activity));
	}

	/*
	 * Tells Qt when the display's scale changes: "Display size" in the
	 * settings, or a monitor with a scale of its own (project.md sec 8.2).
	 * Qt reads the density when a DISPLAY changes, which can be before the
	 * activity has the new one, and tells nobody. So it went on in the old
	 * scale, and drew in that of one change before at the next, with half
	 * the keyboard off the screen.
	 *
	 * A view, since the activity is Qt's and its configuration reaches what
	 * is in its window. It has no size and draws nothing.
	 */
	private static void scale_watch(final Activity activity) {
		final View watcher = new View(activity) {
			private int density = getResources().getConfiguration().densityDpi;

			@Override
			protected void onConfigurationChanged(Configuration now) {
				super.onConfigurationChanged(now);
				if (now.densityDpi == density) return;
				density = now.densityDpi;
				/* Once the rest of the window has heard of it too. */
				post(() -> nativeScaleChanged());
			}
		};
		((ViewGroup) activity.getWindow().getDecorView()).addView(watcher, 0, 0);

		final DisplayManager displays = (DisplayManager) activity.getSystemService(Context.DISPLAY_SERVICE);
		displays.registerDisplayListener(new DisplayManager.DisplayListener() {
			@Override
			public void onDisplayAdded(int id) {}

			@Override
			public void onDisplayChanged(int id) {}

			@Override
			public void onDisplayRemoved(int id) {
				watcher.postDelayed(() -> ask_for_focus(activity), BSSH_FOCUS_SETTLE_MS);
			}
		}, null);
	}

	/*
	 * When a monitor goes that the window had been on, Android tells the
	 * window it lost the focus there, after it got it on the phone, and goes
	 * on counting it as the focused one. So it dropped every key of a
	 * keyboard that is not on the screen, until the app was left and opened
	 * again. Out of the running for a moment, it is chosen anew and told.
	 * Nothing is taken from another window by it.
	 */
	private static void ask_for_focus(final Activity activity) {
		final Window window = activity.getWindow();
		if (stopped != null || window.getDecorView().hasWindowFocus()) return;
		window.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE);
		window.getDecorView().postDelayed(
			() -> window.clearFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE), BSSH_FOCUS_OUT_MS);
	}

	/*
	 * Frees Qt's main thread from a wait for a surface that cannot come
	 * (project.md sec 5.6). Qt waits with no timeout, and only a surface ends
	 * the wait, and a stopped activity gets none until it is shown again. So
	 * it gets one nobody sees. The suspend queued behind it then takes it
	 * away, and starting again brings the real one. From the hang watchdog,
	 * on its thread; it does nothing while the activity is started, since a
	 * wait there ends by itself.
	 */
	public static void release() {
		final Activity activity = stopped;
		if (activity == null) return;
		activity.runOnUiThread(() -> {
			if (stopped != activity) return;
			if (spare == null) {
				spare = ImageReader.newInstance(64, 64, PixelFormat.RGBA_8888, 2);
				spare.setOnImageAvailableListener(reader -> {
					final Image image = reader.acquireLatestImage();
					if (image != null) image.close();
				}, new Handler(Looper.getMainLooper()));
			}
			final int windows = BsshSurfaceFeed.feed(activity.getWindow().getDecorView(),
			                                         spare.getSurface());
			Log.w("beerssh", "main loop silent while stopped: spare surface to "
			                 + windows + " window(s)");
		});
	}

	@Override
	public void onActivityResumed(Activity activity) {
		nativeForeground(true);
	}

	@Override
	public void onActivityPaused(Activity activity) {
		nativeForeground(false);
	}

	@Override
	public void onActivityCreated(Activity activity, Bundle state) {}

	@Override
	public void onActivityStarted(Activity activity) {
		stopped = null;
	}

	@Override
	public void onActivityStopped(Activity activity) {
		stopped = activity;
	}

	@Override
	public void onActivitySaveInstanceState(Activity activity, Bundle state) {}

	@Override
	public void onActivityDestroyed(Activity activity) {
		if (stopped == activity) stopped = null;
		if (activity != BsshDisplayScale.activity() || activity.isChangingConfigurations()) return;

		/*
		 * Swiped out of the recent apps, with the service keeping the
		 * process (project.md sec 5.1). Qt now waits on this thread for its
		 * main() to return, with no limit, and asks it to only where the
		 * event loop stops in the background, which ours does not. So BeerSSH
		 * could not be opened again until it was stopped by force.
		 */
		BsshExits.note("its activity was destroyed (swiped from the recent apps, or Android took it)");
		nativeGone();
		final Thread limit = new Thread(() -> {
			try {
				Thread.sleep(BSSH_GONE_LIMIT_MS);
			} catch (InterruptedException e) {
				/* Then it ends now. */
			}
			Process.killProcess(Process.myPid());
		});
		limit.setDaemon(true);
		limit.start();
	}
}
