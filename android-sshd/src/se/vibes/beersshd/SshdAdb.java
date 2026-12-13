package se.vibes.beersshd;

import android.content.Context;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.os.Handler;
import android.os.Looper;

import java.net.InetAddress;
import java.net.NetworkInterface;
import java.util.ArrayDeque;
import java.util.Collections;

/*
 * Where this phone's adbd listens for wireless debugging (project.md sec
 * 19.8, the tunnel to adb): a login's `ssh -L 5555:adb:5555` reaches it, so a
 * computer's adb works over the SSH connection. The port is new each time
 * wireless debugging is switched on, and an app may not read the property
 * adbd keeps it in (adbd_prop: refused even to Google's own services on the
 * API 36 emulator), so it is read the way adb itself finds a phone: adbd's
 * mDNS advertisements, _adb-tls-connect for connecting and _adb-tls-pairing
 * while "Pair device with pairing code" is open.
 *
 * Every phone on the network with wireless debugging on advertises too, so
 * only an advertisement whose address is one of this phone's own is taken.
 * Resolved one at a time: before Android 14 a second resolve while one is
 * running fails outright.
 */
public class SshdAdb {
	private static final String CONNECT = "_adb-tls-connect._tcp";
	private static final String PAIRING = "_adb-tls-pairing._tcp";

	private static NsdManager nsd;
	private static Handler handler;
	private static volatile int connect_port = -1;
	private static volatile int pairing_port = -1;
	private static String connect_name;
	private static String pairing_name;
	private static final ArrayDeque<NsdServiceInfo> waiting = new ArrayDeque<>();
	private static boolean resolving;

	/* Started once, and kept for the life of the process. */
	public static synchronized void watch(Context context) {
		if (nsd != null) return;
		nsd = (NsdManager) context.getApplicationContext().getSystemService(Context.NSD_SERVICE);
		if (nsd == null) return;
		handler = new Handler(Looper.getMainLooper());
		handler.post(() -> {
			discover(CONNECT);
			discover(PAIRING);
		});
	}

	/* The port, or -1 while none of this phone's is known. */
	public static int port(boolean pairing) {
		return pairing ? pairing_port : connect_port;
	}

	private static void discover(String type) {
		try {
			nsd.discoverServices(type, NsdManager.PROTOCOL_DNS_SD, new NsdManager.DiscoveryListener() {
				@Override public void onServiceFound(NsdServiceInfo info) {
					handler.post(() -> {
						waiting.add(info);
						resolve_next();
					});
				}
				@Override public void onServiceLost(NsdServiceInfo info) {
					handler.post(() -> lost(type, info.getServiceName()));
				}
				@Override public void onDiscoveryStarted(String serviceType) {}
				@Override public void onDiscoveryStopped(String serviceType) {}
				@Override public void onStartDiscoveryFailed(String serviceType, int error) {}
				@Override public void onStopDiscoveryFailed(String serviceType, int error) {}
			});
		} catch (RuntimeException e) {
			/* No discovery, no tunnel to wireless debugging; adb tcpip's 5555 still works. */
		}
	}

	private static void lost(String type, String name) {
		if (name == null) return;
		if (type.equals(CONNECT) && name.equals(connect_name)) {
			connect_port = -1;
			connect_name = null;
		} else if (type.equals(PAIRING) && name.equals(pairing_name)) {
			pairing_port = -1;
			pairing_name = null;
		}
	}

	private static String trim(String type) {
		return type.endsWith(".") ? type.substring(0, type.length() - 1) : type;
	}

	@SuppressWarnings("deprecation")
	private static void resolve_next() {
		if (resolving || waiting.isEmpty()) return;
		final NsdServiceInfo info = waiting.poll();
		resolving = true;
		try {
			nsd.resolveService(info, new NsdManager.ResolveListener() {
				@Override public void onServiceResolved(NsdServiceInfo found) {
					handler.post(() -> {
						take(found);
						resolving = false;
						resolve_next();
					});
				}
				@Override public void onResolveFailed(NsdServiceInfo failed, int error) {
					handler.post(() -> {
						resolving = false;
						/* Busy with another resolve: once more, after a moment. */
						if (error == NsdManager.FAILURE_ALREADY_ACTIVE) {
							waiting.add(failed);
							handler.postDelayed(SshdAdb::resolve_next, 500);
						} else {
							resolve_next();
						}
					});
				}
			});
		} catch (RuntimeException e) {
			resolving = false;
		}
	}

	@SuppressWarnings("deprecation")
	private static void take(NsdServiceInfo found) {
		final InetAddress host = found.getHost();
		if (host == null || !own(host)) return;
		final String type = trim(found.getServiceType());
		final String name = found.getServiceName();
		if (type.contains("adb-tls-connect")) {
			connect_port = found.getPort();
			connect_name = name;
		} else if (type.contains("adb-tls-pairing")) {
			pairing_port = found.getPort();
			pairing_name = name;
		}
	}

	private static boolean own(InetAddress address) {
		if (address.isLoopbackAddress()) return true;
		try {
			for (NetworkInterface each : Collections.list(NetworkInterface.getNetworkInterfaces())) {
				for (InetAddress mine : Collections.list(each.getInetAddresses())) {
					if (mine.equals(address)) return true;
				}
			}
		} catch (Exception e) {
			return false;
		}
		return false;
	}
}
