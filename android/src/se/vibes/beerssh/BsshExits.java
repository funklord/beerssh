package se.vibes.beerssh;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.Environment;

import java.io.File;
import java.io.FileOutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/*
 * Why BeerSSH last ended, written where it can be read without adb
 * (project.md sec 5.4, the holder 2026-12-12: "when terminal is in the bg
 * it often resets on mobile"). Android keeps every app's own exit reasons
 * -- killed for memory, by a battery manager, a crash, the user -- and
 * hands them to the app alone, from Android 11. At each start the ones not
 * yet written go to Documents/BeerSSH/exits.txt, a file this app may make
 * without a permission and beersshd, with all-files access, can serve. The
 * process ending itself when its activity is gone says so there too, since
 * Android records that only as a signal.
 */
public class BsshExits {
	private static final String PREFERENCES = "bssh_exits";
	private static final String LAST = "last_timestamp";
	private static final long LIMIT_BYTES = 64 * 1024;

	public static void record(final Context context) {
		new Thread(() -> {
			try {
				write_new(context.getApplicationContext());
			} catch (Throwable ignored) {
				/* A diagnostic: nothing here may stop BeerSSH starting. */
			}
		}, "bssh-exits").start();
	}

	/* BeerSSH ending itself, written before it does. */
	public static void note(String why) {
		try {
			append(stamp(System.currentTimeMillis()) + "  ended itself: " + why + "\n");
		} catch (Throwable ignored) {
		}
	}

	private static void write_new(Context context) throws Exception {
		if (Build.VERSION.SDK_INT < 30) return;
		ActivityManager manager = (ActivityManager) context.getSystemService(Context.ACTIVITY_SERVICE);
		if (manager == null) return;
		List<ApplicationExitInfo> exits =
		        manager.getHistoricalProcessExitReasons(context.getPackageName(), 0, 16);
		SharedPreferences seen = context.getSharedPreferences(PREFERENCES, Context.MODE_PRIVATE);
		final long last = seen.getLong(LAST, 0);
		long newest = last;
		StringBuilder lines = new StringBuilder();
		/* Newest first as Android lists them; written oldest first. */
		for (int i = exits.size() - 1; i >= 0; --i) {
			ApplicationExitInfo exit = exits.get(i);
			if (exit.getTimestamp() <= last) continue;
			newest = Math.max(newest, exit.getTimestamp());
			lines.append(stamp(exit.getTimestamp()))
			     .append("  ").append(reason(exit.getReason()))
			     .append("  status=").append(exit.getStatus())
			     .append("  importance=").append(exit.getImportance())
			     .append("  pss=").append(exit.getPss()).append("k")
			     .append("  process=").append(exit.getProcessName());
			if (exit.getDescription() != null) lines.append("  \"").append(exit.getDescription()).append('"');
			lines.append('\n');
		}
		if (lines.length() == 0) return;
		append(lines.toString());
		seen.edit().putLong(LAST, newest).apply();
	}

	private static String stamp(long when) {
		return new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.ROOT).format(new Date(when));
	}

	private static String reason(int reason) {
		switch (reason) {
		case ApplicationExitInfo.REASON_EXIT_SELF:                return "exit-self";
		case ApplicationExitInfo.REASON_SIGNALED:                 return "signaled";
		case ApplicationExitInfo.REASON_LOW_MEMORY:               return "low-memory";
		case ApplicationExitInfo.REASON_CRASH:                    return "crash";
		case ApplicationExitInfo.REASON_CRASH_NATIVE:             return "crash-native";
		case ApplicationExitInfo.REASON_ANR:                      return "anr";
		case ApplicationExitInfo.REASON_INITIALIZATION_FAILURE:   return "initialization-failure";
		case ApplicationExitInfo.REASON_PERMISSION_CHANGE:        return "permission-change";
		case ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE: return "excessive-resource-usage";
		case ApplicationExitInfo.REASON_USER_REQUESTED:           return "user-requested";
		case ApplicationExitInfo.REASON_USER_STOPPED:             return "user-stopped";
		case ApplicationExitInfo.REASON_DEPENDENCY_DIED:          return "dependency-died";
		case ApplicationExitInfo.REASON_OTHER:                    return "other";
		/* Named by number: their constants arrived after Android 11. */
		case 14:                                                  return "freezer";
		case 15:                                                  return "package-state-change";
		case 16:                                                  return "package-updated";
		default:                                                  return "reason-" + reason;
		}
	}

	private static synchronized void append(String text) throws Exception {
		File directory = new File(Environment.getExternalStoragePublicDirectory(
		        Environment.DIRECTORY_DOCUMENTS), "BeerSSH");
		if (!directory.isDirectory() && !directory.mkdirs()) return;
		File file = new File(directory, "exits.txt");

		/* Bounded: past the limit, the older half goes. */
		if (file.length() > LIMIT_BYTES) {
			byte[] kept = new byte[(int) (LIMIT_BYTES / 2)];
			try (RandomAccessFile old = new RandomAccessFile(file, "r")) {
				old.seek(file.length() - kept.length);
				old.readFully(kept);
			}
			try (FileOutputStream out = new FileOutputStream(file, false)) {
				out.write(kept);
			}
		}
		try (FileOutputStream out = new FileOutputStream(file, true)) {
			out.write(text.getBytes(StandardCharsets.UTF_8));
		}
	}
}
