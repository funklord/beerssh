package se.vibes.beerssh;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

/*
 * A tap on a program's notification: told to the native side, then BeerSSH
 * brought to the front, and this gone. An activity of its own because from
 * Android 12 a notification's broadcast may not open one.
 */
public class BsshNotifyActivity extends Activity {
	@Override
	protected void onCreate(Bundle state) {
		super.onCreate(state);
		int handle = getIntent().getIntExtra("handle", 0);
		BsshNotify.report(handle, 0, false);
		BsshNotify.report(handle, 0, true);
		Intent app = new Intent(this, org.qtproject.qt.android.bindings.QtActivity.class)
			.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
		startActivity(app);
		finish();
	}
}
