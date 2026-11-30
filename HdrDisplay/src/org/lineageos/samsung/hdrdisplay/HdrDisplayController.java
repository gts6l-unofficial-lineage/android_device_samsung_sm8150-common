/*
 * SPDX-FileCopyrightText: 2026 lunar-seal
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.samsung.hdrdisplay;

import android.app.ActivityManager;
import android.app.ActivityTaskManager;
import android.app.TaskStackListener;
import android.app.WindowConfiguration;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.hardware.display.BrightnessInfo;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;
import android.view.Display;
import android.view.DisplayAddress;
import android.view.SurfaceControlHdrLayerInfoListener;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.List;

/**
 * Switches the panel to its HDR mode while HDR content is shown, like Samsung's
 * HdrDisplayController on stock: the mDNIe HDR table on and ACL (the panel's current
 * limiting) off, whenever SurfaceFlinger reports an HDR layer on the built-in display,
 * whatever its size. As on stock, Netflix and Prime Video get their own mDNIe tables, and the
 * panel stays in its normal mode while a split-screen, freeform or picture-in-picture
 * window is shown. The brightness boost for HDR stays with the framework.
 *
 * Should the SurfaceFlinger listener be unavailable, the framework's HDR high brightness
 * mode serves as the trigger instead, which needs HDR on at least half of the screen.
 */
class HdrDisplayController {
    private static final String TAG = "SamsungHdrDisplay";

    // mDNIe HDR table: 0 = off, 1 = HDR_VIDEO_1 (stock's default for HDR video),
    // 2 = HDR_VIDEO_2 (Prime Video), 3 = HDR_VIDEO_3 (Netflix).
    private static final String HDR_PATH = "/sys/class/mdnie/mdnie/hdr";
    private static final String HDR_OFF = "0";
    private static final String HDR_ON = "1";
    private static final String HDR_AMAZON = "2";
    private static final String HDR_NETFLIX = "3";
    private static final String PKG_NETFLIX = "com.netflix.mediaclient";
    private static final String PKG_AMAZON = "com.amazon.avod.thirdpartyclient";

    // ACL: 1 = on, 0 = off. LiveDisplay "Adaptive backlight" sets it. It only covers the
    // normal range; in high brightness mode the panel driver applies ACL whenever its
    // strength (adaptive_control, write only, driver default 18 = 15 %) is not 0, so stock
    // writes 0 there too. Writing adaptive_control also sets the on/off state, so restore
    // the strength first and power_reduce after it.
    private static final String ACL_PATH = "/sys/class/lcd/panel/power_reduce";
    private static final String ACL_OFF = "0";
    private static final String ACL_STRENGTH_PATH = "/sys/class/lcd/panel/adaptive_control";
    private static final String ACL_STRENGTH_OFF = "0";
    private static final String ACL_STRENGTH_DEFAULT = "18";

    // HDR layers come and go while a player starts; only switch on once that settles.
    private static final long ON_DEBOUNCE_MS = 300;

    // ACL value to restore, kept on disk so that a restart while HDR is on can restore it.
    private static final String PREFS = "hdr_display";
    private static final String KEY_SAVED_ACL = "saved_acl";

    private static native IBinder nativeGetPhysicalDisplayToken(long physicalDisplayId);

    private final Context mContext;
    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final DisplayManager mDisplayManager;
    private final PowerManager mPowerManager;
    private final SharedPreferences mPrefs;

    private int mHdrLayers;
    private boolean mUseHbmMode;
    private boolean mHdrActive;

    private final Runnable mSwitchOn = () -> {
        if (shouldBeOn()) {
            switchOn();
        }
    };

    // Called on a binder thread.
    private final SurfaceControlHdrLayerInfoListener mHdrListener =
            new SurfaceControlHdrLayerInfoListener() {
        @Override
        public void onHdrInfoChanged(IBinder displayToken, int numberOfHdrLayers,
                int maxW, int maxH, int flags, float maxDesiredHdrSdrRatio) {
            mHandler.post(() -> {
                mHdrLayers = numberOfHdrLayers;
                update();
            });
        }
    };

    private final DisplayManager.DisplayListener mDisplayListener =
            new DisplayManager.DisplayListener() {
        @Override
        public void onDisplayAdded(int displayId) {}

        @Override
        public void onDisplayRemoved(int displayId) {}

        @Override
        public void onDisplayChanged(int displayId) {
            if (displayId == Display.DEFAULT_DISPLAY) {
                update();
            }
        }
    };

    // Windows come and go in split screen, freeform and picture-in-picture.
    private final TaskStackListener mTaskListener = new TaskStackListener() {
        @Override
        public void onTaskStackChanged() {
            mHandler.post(HdrDisplayController.this::update);
        }
    };

    private final BroadcastReceiver mScreenReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            update();
        }
    };

    HdrDisplayController(Context context) {
        mContext = context;
        mDisplayManager = context.getSystemService(DisplayManager.class);
        mPowerManager = context.getSystemService(PowerManager.class);
        mPrefs = context.createDeviceProtectedStorageContext()
                .getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    void start() {
        File hdr = new File(HDR_PATH);
        if (!hdr.exists() || !hdr.canWrite()) {
            Log.i(TAG, HDR_PATH + " not writable, nothing to do");
            return;
        }

        // Never leave the panel in HDR mode from an earlier run that ended while HDR was on.
        write(HDR_PATH, HDR_OFF);
        restoreAcl();

        if (!registerHdrListener()) {
            Log.w(TAG, "No HDR layer info, following the HDR high brightness mode");
            mUseHbmMode = true;
            mDisplayManager.registerDisplayListener(mDisplayListener, mHandler,
                    DisplayManager.EVENT_TYPE_DISPLAY_BRIGHTNESS);
        }

        IntentFilter filter = new IntentFilter();
        filter.addAction(Intent.ACTION_SCREEN_ON);
        filter.addAction(Intent.ACTION_SCREEN_OFF);
        mContext.registerReceiver(mScreenReceiver, filter, null, mHandler,
                Context.RECEIVER_NOT_EXPORTED);
        try {
            ActivityTaskManager.getInstance().registerTaskStackListener(mTaskListener);
        } catch (RuntimeException e) {
            Log.w(TAG, "No task stack updates, multi-window is not detected", e);
        }

        update();
    }

    private boolean registerHdrListener() {
        Display display = mDisplayManager.getDisplay(Display.DEFAULT_DISPLAY);
        DisplayAddress address = display != null ? display.getAddress() : null;
        long physicalDisplayId = address != null
                ? address.getPhysicalDisplayId() : DisplayAddress.INVALID_DISPLAY_ID;
        if (physicalDisplayId == DisplayAddress.INVALID_DISPLAY_ID) {
            Log.e(TAG, "No physical display ID for the default display");
            return false;
        }
        try {
            System.loadLibrary("samsunghdrdisplay_jni");
            IBinder token = nativeGetPhysicalDisplayToken(physicalDisplayId);
            if (token == null) {
                Log.e(TAG, "No display token for " + physicalDisplayId);
                return false;
            }
            mHdrListener.register(token);
            return true;
        } catch (RuntimeException | UnsatisfiedLinkError e) {
            Log.e(TAG, "Failed to register the HDR layer listener", e);
            return false;
        }
    }

    private boolean shouldBeOn() {
        if (!mPowerManager.isInteractive()) {
            return false;
        }
        Display display = mDisplayManager.getDisplay(Display.DEFAULT_DISPLAY);
        if (display == null || display.getState() != Display.STATE_ON) {
            return false;
        }
        if (hasMultiWindow()) {
            return false;
        }
        if (mUseHbmMode) {
            BrightnessInfo info = display.getBrightnessInfo();
            return info != null
                    && info.highBrightnessMode == BrightnessInfo.HIGH_BRIGHTNESS_MODE_HDR;
        }
        return mHdrLayers > 0;
    }

    private static List<ActivityManager.RunningTaskInfo> visibleTasks() {
        try {
            List<ActivityManager.RunningTaskInfo> tasks =
                    ActivityTaskManager.getInstance().getTasks(10);
            tasks.removeIf(t -> !t.isVisible || t.displayId != Display.DEFAULT_DISPLAY);
            return tasks;
        } catch (RuntimeException e) {
            Log.w(TAG, "Failed to get the running tasks", e);
            return List.of();
        }
    }

    // Stock leaves the panel in its normal mode while windows share the screen.
    private static boolean hasMultiWindow() {
        for (ActivityManager.RunningTaskInfo task : visibleTasks()) {
            int mode = task.getWindowingMode();
            if (mode == WindowConfiguration.WINDOWING_MODE_PINNED
                    || mode == WindowConfiguration.WINDOWING_MODE_FREEFORM
                    || mode == WindowConfiguration.WINDOWING_MODE_MULTI_WINDOW) {
                return true;
            }
        }
        return false;
    }

    // The mDNIe table for the app in front when HDR starts, as on stock.
    private static String hdrTable() {
        List<ActivityManager.RunningTaskInfo> tasks = visibleTasks();
        String pkg = tasks.isEmpty() || tasks.get(0).topActivity == null
                ? null : tasks.get(0).topActivity.getPackageName();
        if (PKG_NETFLIX.equals(pkg)) {
            return HDR_NETFLIX;
        }
        if (PKG_AMAZON.equals(pkg)) {
            return HDR_AMAZON;
        }
        return HDR_ON;
    }

    private void update() {
        if (shouldBeOn()) {
            if (!mHdrActive && !mHandler.hasCallbacks(mSwitchOn)) {
                mHandler.postDelayed(mSwitchOn, ON_DEBOUNCE_MS);
            }
        } else {
            mHandler.removeCallbacks(mSwitchOn);
            if (mHdrActive) {
                switchOff();
            }
        }
    }

    private void switchOn() {
        if (mHdrActive) {
            return;
        }
        String acl = read(ACL_PATH);
        if (acl != null) {
            mPrefs.edit().putString(KEY_SAVED_ACL, acl).commit();
            write(ACL_STRENGTH_PATH, ACL_STRENGTH_OFF);
            write(ACL_PATH, ACL_OFF);
        }
        String table = hdrTable();
        write(HDR_PATH, table);
        mHdrActive = true;
        Log.i(TAG, "HDR on (" + (mUseHbmMode ? "HDR brightness mode" : mHdrLayers + " HDR layers")
                + ", table " + table + ", ACL was " + acl + ")");
    }

    private void switchOff() {
        write(HDR_PATH, HDR_OFF);
        restoreAcl();
        mHdrActive = false;
        Log.i(TAG, "HDR off");
    }

    private void restoreAcl() {
        String acl = mPrefs.getString(KEY_SAVED_ACL, null);
        if (acl != null) {
            write(ACL_STRENGTH_PATH, ACL_STRENGTH_DEFAULT);
            write(ACL_PATH, acl);
            mPrefs.edit().remove(KEY_SAVED_ACL).commit();
        }
    }

    private static String read(String path) {
        try {
            return new String(Files.readAllBytes(new File(path).toPath()),
                    StandardCharsets.UTF_8).trim();
        } catch (IOException e) {
            Log.w(TAG, "Failed to read " + path, e);
            return null;
        }
    }

    private static void write(String path, String value) {
        try (FileOutputStream out = new FileOutputStream(path)) {
            out.write(value.getBytes(StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "Failed to write " + value + " to " + path, e);
        }
    }
}
