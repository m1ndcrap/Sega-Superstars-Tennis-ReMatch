// Restarts the game (VIDEO settings that apply at a start): runs in a process of its own (":restart"), waits for the game's process to end, then opens the game again

package org.sstrematch.app;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Process;

import java.io.File;

public class RestartActivity extends Activity {
  static final String EXTRA_PID = "org.sstrematch.app.pid";

  @Override
  protected void onCreate(Bundle state) {
    super.onCreate(state);
    final int pid = getIntent().getIntExtra(EXTRA_PID, -1);
    final Activity self = this;

    // (no lambdas: the APK's classes are compiled against android.jar alone)
    new Thread(new Runnable() {
      @Override
      public void run() {
        // (up to 10 s: the game quits, and ends itself 3 s later at the latest)
        for (int i = 0; i < 100 && pid > 0 && new File("/proc/" + pid).exists(); ++i) {
          try {
            Thread.sleep(100);
          } catch (InterruptedException e) {
            break;
          }
        }

        runOnUiThread(new Runnable() {
          @Override
          public void run() {
            Intent intent = new Intent(self, SSTActivity.class);
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(intent);
            finish();
            Process.killProcess(Process.myPid());
          }
        });
      }
    }).start();
  }
}
