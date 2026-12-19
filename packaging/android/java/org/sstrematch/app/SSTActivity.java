// SDL game activity: loads native libraries, runs SDL_main and records startup logs.
// Logs are accessible over USB in the app's logs/ folder:
// android_boot.txt (startup) and android_logcat.txt (system logs and crashes).

package org.sstrematch.app;

import android.content.Intent;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.io.FileWriter;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.text.SimpleDateFormat;
import java.util.Arrays;
import java.util.Date;
import java.util.Locale;

public class SSTActivity extends SDLActivity {
  private static File sLogDir;
  private static java.lang.Process sLogcat;

  // Write to the boot and system logs
  static synchronized void boot(String line) {
    android.util.Log.i("SST", line);

    if (sLogDir == null)
      return;

    try {
      FileWriter w = new FileWriter(new File(sLogDir, "android_boot.txt"), true);
      w.write(new SimpleDateFormat("HH:mm:ss.SSS", Locale.US).format(new Date()) + " " + line + "\n");
      w.close();
    } catch (Exception e) {
    }
  }

  // Record previous exit reasons and crash traces (Android 11+)
  private void writeLastExits(File out) {
    if (Build.VERSION.SDK_INT < 30)
      return;

    try {
      android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(ACTIVITY_SERVICE);
      java.util.List<android.app.ApplicationExitInfo> exits = am.getHistoricalProcessExitReasons(null, 0, 5);
      PrintWriter w = new PrintWriter(new FileWriter(out, false));
      SimpleDateFormat when = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US);
      int index = 0;

      for (android.app.ApplicationExitInfo exit : exits) {
        w.println(when.format(new Date(exit.getTimestamp())) + " process " + exit.getProcessName() + " (pid "
            + exit.getPid() + ")");
        w.println("  reason " + exitReason(exit.getReason()) + ", status " + exit.getStatus() + ", importance "
            + exit.getImportance());
        w.println("  memory: pss " + exit.getPss() + " KB, rss " + exit.getRss() + " KB");
        w.println("  description: " + exit.getDescription());

        if (exit.getReason() == android.app.ApplicationExitInfo.REASON_CRASH_NATIVE
            || exit.getReason() == android.app.ApplicationExitInfo.REASON_ANR) {
          try {
            java.io.InputStream trace = exit.getTraceInputStream();

            if (trace != null) {
              File traceFile = new File(out.getParentFile(), "android_last_exit_trace_" + index + ".bin");
              java.io.FileOutputStream f = new java.io.FileOutputStream(traceFile);
              byte[] buffer = new byte[65536];
              int n;

              while ((n = trace.read(buffer)) > 0)
                f.write(buffer, 0, n);

              f.close();
              trace.close();
              w.println("  trace: " + traceFile.getName());
            }
          } catch (Throwable t) {
            w.println("  trace unreadable: " + t);
          }
        }

        index++;
      }

      if (exits.isEmpty())
        w.println("(no earlier runs recorded)");

      w.close();
    } catch (Throwable t) {
      boot("exit reasons unreadable: " + t);
    }
  }

  private static String exitReason(int reason) {
    switch (reason) {
      case 1:
        return "EXIT_SELF";
      case 2:
        return "SIGNALED";
      case 3:
        return "LOW_MEMORY";
      case 4:
        return "CRASH (Java)";
      case 5:
        return "CRASH_NATIVE";
      case 6:
        return "ANR";
      case 7:
        return "INITIALIZATION_FAILURE";
      case 8:
        return "PERMISSION_CHANGE";
      case 9:
        return "EXCESSIVE_RESOURCE_USAGE";
      case 10:
        return "USER_REQUESTED";
      case 11:
        return "USER_STOPPED";
      case 12:
        return "DEPENDENCY_DIED";
      case 13:
        return "OTHER";
      case 14:
        return "FREEZER";
      case 15:
        return "PACKAGE_STATE_CHANGE";
      case 16:
        return "PACKAGE_UPDATED";
      default:
        return "UNKNOWN (" + reason + ")";
    }
  }

  private void startRecords() {
    try {
      File base = getExternalFilesDir(null);

      if (base == null)
        base = getFilesDir();

      sLogDir = new File(base, "logs");
      sLogDir.mkdirs();
      new File(sLogDir, "android_boot.txt").delete();

      // Preserve previous run logs and crash details
      File cat = new File(sLogDir, "android_logcat.txt");
      File lastCat = new File(sLogDir, "android_logcat_last_run.txt");
      lastCat.delete();
      cat.renameTo(lastCat);
      File lastSystem = new File(sLogDir, "android_logcat_system_after_last_run.txt");
      lastSystem.delete();
      Runtime.getRuntime().exec(new String[] { "logcat", "-d", "-v", "threadtime", "-f", lastSystem.getAbsolutePath() })
          .waitFor();
      writeLastExits(new File(sLogDir, "android_last_exits.txt"));

      // Capture the app's system logs during runtime
      sLogcat = Runtime.getRuntime().exec(new String[] { "logcat", "-v", "threadtime", "-f", cat.getAbsolutePath() });
    } catch (Throwable t) {
      boot("logcat capture failed: " + t);
    }

    boot(
        "start: " + Build.MANUFACTURER + " " + Build.MODEL + " (" + Build.DEVICE + "), Android " + Build.VERSION.RELEASE
            + " (API " + Build.VERSION.SDK_INT + "), ABIs " + Arrays.toString(Build.SUPPORTED_ABIS));

    if (Build.VERSION.SDK_INT >= 31)
      boot("SoC: " + Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL);

    boot("app folder: " + (sLogDir != null ? sLogDir.getParent() : "none"));
    String libs = getApplicationInfo().nativeLibraryDir;
    boot("native library folder: " + libs);
    File[] files = new File(libs).listFiles();

    if (files == null || files.length == 0) {
      boot("  (empty or unreadable: the libraries were not extracted)");
    } else {
      Arrays.sort(files);

      for (File f : files)
        boot("  " + f.getName() + " " + f.length() + " bytes");
    }

    // Log uncaught Java exceptions before exit
    final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
    Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
      @Override
      public void uncaughtException(Thread thread, Throwable e) {
        StringWriter s = new StringWriter();
        e.printStackTrace(new PrintWriter(s));
        boot("Java crash in thread " + thread.getName() + ":\n" + s);

        if (previous != null)
          previous.uncaughtException(thread, e);
      }
    });
  }

  @Override
  protected void onCreate(Bundle savedInstanceState) {
    startRecords();
    boot("onCreate");
    super.onCreate(savedInstanceState);
    boot("onCreate done (libraries " + (mBrokenLibraries ? "FAILED: SDL shows the error" : "loaded") + ")");
    preferSixtyHz();
  }

  // Prefer 60 Hz at the current resolution to avoid missed vblanks and uneven
  // frame pacing.
  private void preferSixtyHz() {
    try {
      android.view.Display display = getWindowManager().getDefaultDisplay();
      android.view.Display.Mode current = display.getMode();
      android.view.Display.Mode best = null;

      for (android.view.Display.Mode m : display.getSupportedModes()) {
        if (m.getPhysicalWidth() != current.getPhysicalWidth() || m.getPhysicalHeight() != current.getPhysicalHeight())
          continue;

        if (Math.abs(m.getRefreshRate() - 60f) < 1.5f
            && (best == null || Math.abs(m.getRefreshRate() - 60f) < Math.abs(best.getRefreshRate() - 60f)))
          best = m;
      }

      android.view.WindowManager.LayoutParams lp = getWindow().getAttributes();
      lp.preferredRefreshRate = 60f;

      if (best != null)
        lp.preferredDisplayModeId = best.getModeId();

      getWindow().setAttributes(lp);
      boot("display: " + current.getRefreshRate() + " Hz now; asked for "
          + (best != null ? "mode " + best.getModeId() + " (" + best.getRefreshRate() + " Hz)"
              : "60 Hz (no 60 Hz mode listed)"));
    } catch (Throwable t) {
      boot("display: asking for 60 Hz failed: " + t);
    }
  }

  @Override
  protected String[] getLibraries() {
    return new String[] { "SDL3", "main" };
  }

  // Load libraries individually to identify failures
  @Override
  public void loadLibraries() {
    for (String lib : getLibraries()) {
      boot("loading lib" + lib + ".so");
      long start = System.currentTimeMillis();

      try {
        System.loadLibrary(lib);
      } catch (Throwable t) {
        boot("lib" + lib + ".so failed: " + t);
        throw t;
      }

      boot("lib" + lib + ".so loaded in " + (System.currentTimeMillis() - start) + " ms");
    }
  }

  @Override
  protected void main() {
    boot("SDL_main starting");
    long start = System.currentTimeMillis();
    super.main();
    boot("SDL_main returned after " + (System.currentTimeMillis() - start) + " ms");
  }

  @Override
  protected void onPause() {
    boot("onPause");
    super.onPause();
  }

  @Override
  protected void onResume() {
    boot("onResume");
    super.onResume();
    preferSixtyHz();
  }

  // Native restart request (platform/android_app.cpp): relaunch after this
  // process exits
  public boolean restartApp() {
    try {
      Intent intent = new Intent(this, RestartActivity.class);
      intent.putExtra(RestartActivity.EXTRA_PID, Process.myPid());
      intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
      startActivity(intent);
      return true;
    } catch (Exception e) {
      return false;
    }
  }

  // Exit the process when the game quits to avoid reusing native state
  @Override
  protected void onDestroy() {
    boot("onDestroy (finishing: " + isFinishing() + ")");
    super.onDestroy();

    if (isFinishing()) {
      if (sLogcat != null) {
        try {
          Thread.sleep(300); // Allow final log writes
        } catch (InterruptedException e) {
        }

        sLogcat.destroy();
      }

      System.exit(0);
    }
  }
}