package se.vibes.beersshd;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.util.Log;

/*
 * Which network is the phone's default, told to the keeper when it
 * changes (project.md sec 19.9): the way in from home dials again at once
 * rather than at the end of its wait, which is up to a minute. Moving
 * from one mobile network to another, or from Wi-Fi to mobile data with
 * Wi-Fi still connected, changes nothing the Wi-Fi address shows.
 *
 * Watched from the :server process while the server serves, which is
 * where the keeper calls watch and unwatch. Only a new network handle is
 * a change: onCapabilitiesChanged comes for every tick of signal strength
 * and every validation, and is used only to catch a default network that
 * arrived without onAvailable. The network there when watching began is
 * the start, not a change, and is logged and not told: a nudge during the
 * link's first dial would abandon it.
 */
public final class SshdNetwork {

	private static final String TAG = "beersshd";

	private static ConnectivityManager s_manager;
	private static ConnectivityManager.NetworkCallback s_callback;
	private static Network s_current;
	private static boolean s_started;

	/* Registered from C++; an empty description is no network. */
	private static native void nativeDefaultNetworkChanged(String network);

	private SshdNetwork() {
	}

	public static synchronized void watch(Context context) {
		if (s_callback != null) {
			return;
		}
		ConnectivityManager manager = context.getSystemService(ConnectivityManager.class);
		if (manager == null) {
			Log.w(TAG, "No ConnectivityManager: network changes are not watched");
			return;
		}
		ConnectivityManager.NetworkCallback callback = new ConnectivityManager.NetworkCallback() {
			@Override
			public void onAvailable(Network network) {
				changed(this, network, null);
			}

			@Override
			public void onCapabilitiesChanged(Network network, NetworkCapabilities capabilities) {
				changed(this, network, capabilities);
			}

			@Override
			public void onLost(Network network) {
				lost(this, network);
			}
		};
		s_current = null;
		s_started = false;
		try {
			manager.registerDefaultNetworkCallback(callback);
		} catch (RuntimeException refused) {
			/* SecurityException without ACCESS_NETWORK_STATE, or too many callbacks. */
			Log.w(TAG, "Could not watch the default network: " + refused);
			return;
		}
		s_manager = manager;
		s_callback = callback;
		Log.i(TAG, "Watching the default network");
	}

	public static synchronized void unwatch(Context context) {
		if (s_callback == null) {
			return;
		}
		try {
			s_manager.unregisterNetworkCallback(s_callback);
		} catch (RuntimeException refused) {
			Log.w(TAG, "Could not stop watching the default network: " + refused);
		}
		s_manager = null;
		s_callback = null;
		s_current = null;
		Log.i(TAG, "Stopped watching the default network");
	}

	private static synchronized void changed(ConnectivityManager.NetworkCallback from,
			Network network, NetworkCapabilities capabilities) {
		/* A callback unregistered may still deliver what was already queued. */
		if (from != s_callback || network.equals(s_current)) {
			return;
		}
		s_current = network;
		if (capabilities == null) {
			capabilities = s_manager.getNetworkCapabilities(network);
		}
		String description = describe(network, capabilities);
		if (!s_started) {
			s_started = true;
			Log.i(TAG, "Default network at the start: " + description);
			return;
		}
		Log.i(TAG, "Default network is now " + description);
		tell(description);
	}

	private static synchronized void lost(ConnectivityManager.NetworkCallback from, Network network) {
		if (from != s_callback || !network.equals(s_current)) {
			return;
		}
		s_current = null;
		s_started = true;
		Log.i(TAG, "Default network lost: network " + network);
		tell("");
	}

	private static String describe(Network network, NetworkCapabilities capabilities) {
		String kind = "a network";
		if (capabilities != null) {
			if (capabilities.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) {
				kind = "a VPN";
			} else if (capabilities.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)) {
				kind = "Wi-Fi";
			} else if (capabilities.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)) {
				kind = "mobile data";
			} else if (capabilities.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) {
				kind = "Ethernet";
			}
		}
		return kind + ", network " + network;
	}

	private static void tell(String network) {
		try {
			nativeDefaultNetworkChanged(network);
		} catch (UnsatisfiedLinkError error) {
			/* No native side yet: the keeper's own poll still follows Wi-Fi. */
			Log.w(TAG, "Default network change not told: no native side");
		}
	}
}
