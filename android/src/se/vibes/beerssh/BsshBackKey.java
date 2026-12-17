package se.vibes.beerssh;

import android.app.Activity;
import android.content.Context;
import android.view.KeyEvent;
import android.view.Window;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Proxy;

/*
 * Takes Back before Qt does (project.md sec 6.4, *Back while a menu opens*).
 *
 * Qt hands Back to its own thread and keeps Android's waiting for the
 * answer. Its own thread may at that moment be waiting for Android's, for
 * the surface of a menu or drop-down it has just opened, and then neither
 * goes on: the app stood still for good (API 36 emulator, 2026-12-11, the
 * first try). Here the key is answered at once and handed to Qt to deliver
 * when it can, which src/ui/back_key.cpp does.
 *
 * A wrapper round the window's callback rather than an activity of our
 * own, as bbq-predictor's BackKey.java is: the launcher names Qt's
 * activity. The manifest keeps enableOnBackInvokedCallback off, so a swipe
 * comes as this key too.
 *
 * And the Menu key, the one other that Qt waits for an answer to: it opens a
 * menu on its press, and its release came while the menu's surface was being
 * made. Android gave up on the app after five seconds (2026-12-17).
 *
 * Java because Window.Callback is an interface only Java can implement
 * (sec 5.2), and it holds no logic: a key, one native call.
 */
public final class BsshBackKey {

	private BsshBackKey() {
	}

	/* Must not wait for Qt's thread. */
	private static native void nativePressed();
	private static native void nativeMenu(boolean down, boolean repeat);

	public static void take(Context context) {
		if (!(context instanceof Activity)) {
			return;
		}

		final Activity activity = (Activity) context;
		activity.runOnUiThread(() -> {
			final Window window = activity.getWindow();
			final Window.Callback theirs = window.getCallback();
			window.setCallback((Window.Callback) Proxy.newProxyInstance(
			        BsshBackKey.class.getClassLoader(),
			        new Class<?>[] {Window.Callback.class},
			        (proxy, method, arguments) -> {
				if (method.getName().equals("dispatchKeyEvent")
				        && taken((KeyEvent) arguments[0])) {
					return true;
				}
				try {
					return method.invoke(theirs, arguments);
				} catch (InvocationTargetException e) {
					throw e.getCause();
				}
			}));
		});
	}

	/* One Back is one call, on the release; a press held down is nothing
	 * more, and a cancelled one is nothing. */
	private static boolean taken(KeyEvent event) {
		if (event.getKeyCode() == KeyEvent.KEYCODE_MENU) {
			nativeMenu(event.getAction() == KeyEvent.ACTION_DOWN, event.getRepeatCount() > 0);
			return true;
		}
		if (event.getKeyCode() != KeyEvent.KEYCODE_BACK) {
			return false;
		}
		if (event.getAction() == KeyEvent.ACTION_UP && !event.isCanceled()) {
			nativePressed();
		}
		return true;
	}
}
