package org.qtproject.qt.android;

import android.app.Activity;

/*
 * In Qt's package for the reason BsshSurfaceFeed is: what it calls is
 * package private. See BsshLifecycle.scale_watch() for why.
 */
public final class BsshDisplayScale {
	private BsshDisplayScale() {}

	/* Qt's own activity, or null before there is one. */
	public static Activity activity() {
		return QtNative.activity();
	}

	/*
	 * Has Qt read the density again, from the activity as it is now. Called
	 * on Qt's thread, never Android's: see scale_changed() in
	 * platform_android.cpp.
	 */
	public static void read_again() {
		final Activity activity = activity();
		if (activity != null) QtDisplayManager.updateScreenDensity(activity);
	}
}
