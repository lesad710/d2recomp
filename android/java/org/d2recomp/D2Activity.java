package org.d2recomp;

import java.io.File;
import android.content.pm.ActivityInfo;
import android.os.Bundle;
import android.view.View;
import org.libsdl2.app.SDLActivity;

/**
 * Diablo II (statically recompiled 1.13c, libd2recomp.so) on the launcher's SDL2. Arguments: the
 * player's game folder (MPQs + 1.13c DLLs) and a save/log folder, then the game's own switches.
 * Runs in its own process (:d2): the native game can start only once per process.
 */
public class D2Activity extends SDLActivity {
    private String[] args;

    @Override protected String[] getLibraries() { return new String[] {"SDL2", "d2recomp"}; }

    // SDLMain calls this from its own thread. Return the arguments prepared on the UI thread in
    // onCreate: display metrics there used to be able to throw and kill the process with no reason.
    @Override protected String[] getArguments() { return args != null ? args : buildArguments(); }

    private String[] buildArguments() {
        String dir = getIntent().getStringExtra("dir");
        if (dir == null || dir.isEmpty()) dir = "/storage/emulated/0/Diablo2";
        File save = new File(getExternalFilesDir(null), "d2");
        save.mkdirs();
        String lang = getIntent().getStringExtra("lang");
        int big = 0, small = 0;
        try {
            android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
            getWindowManager().getDefaultDisplay().getRealMetrics(dm);
            big = Math.max(dm.widthPixels, dm.heightPixels);
            small = Math.min(dm.widthPixels, dm.heightPixels);
        } catch (Exception ignored) { }
        String wide = "--wide=" + (small > 0 ? 600 * big / small : 1068);
        String pad = String.format(java.util.Locale.ROOT, "--padspeed=%.2f", getIntent().getFloatExtra("padspeed", 1f));
        java.util.ArrayList<String> a = new java.util.ArrayList<String>();
        a.add(dir); a.add(save.getAbsolutePath()); a.add(wide); a.add(pad);
        String layout = getIntent().getStringExtra("d2_touch_layout");
        if (layout != null && !layout.isEmpty()) a.add("--touch=" + layout);
        if (getIntent().getBooleanExtra("d2_autopick", true)) a.add("--autopick");
        if (lang != null && !lang.equals("en")) {
            a.add("--lang");
            a.add(lang.equals("ru") ? "rus" : lang);
        }
        a.add("--"); a.add("-3dfx");
        return a.toArray(new String[0]);
    }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        args = buildArguments();
        installCrashHandler();
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    /** Native fatal paths write d2recomp.crash; catch Java exceptions too and use the same file. */
    private void installCrashHandler() {
        final File crash = new File(new File(getExternalFilesDir(null), "d2"), "d2recomp.crash");
        final Thread.UncaughtExceptionHandler prev = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
            @Override public void uncaughtException(Thread t, Throwable e) {
                try {
                    java.io.FileWriter w = new java.io.FileWriter(crash, false);
                    w.write("Java: " + e + "\n");
                    writeTrace(w, e);
                    Throwable c = e.getCause();
                    while (c != null) {
                        w.write("Caused by: " + c + "\n");
                        writeTrace(w, c);
                        c = c.getCause();
                    }
                    w.close();
                } catch (Exception ignored) { }
                if (prev != null) prev.uncaughtException(t, e);
                else android.os.Process.killProcess(android.os.Process.myPid());
            }
        });
    }

    private static void writeTrace(java.io.Writer w, Throwable e) throws java.io.IOException {
        for (StackTraceElement s : e.getStackTrace()) w.write("  at " + s + "\n");
    }

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused) getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN
            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
    }

    @Override protected void onDestroy() {
        super.onDestroy();
        if (isFinishing()) android.os.Process.killProcess(android.os.Process.myPid());
    }
}
