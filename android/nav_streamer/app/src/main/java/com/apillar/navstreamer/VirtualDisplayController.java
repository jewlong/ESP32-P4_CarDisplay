package com.apillar.navstreamer;

import android.content.Context;
import android.content.ContextWrapper;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.os.IBinder;
import android.util.Log;
import android.view.Surface;

import java.lang.reflect.Method;

/**
 * Privileged (Shizuku UID 2000) controller for:
 *  - Creating a native 1024x600 VirtualDisplay with touch + system decorations
 *  - Launching Google Maps onto that VirtualDisplay
 *  - Toggling Note 20 physical OLED panel power (SurfaceControl.setDisplayPowerMode)
 */
public class VirtualDisplayController {
    private static final String TAG = "VirtualDisplayCtrl";

    private static final int VIRTUAL_DISPLAY_FLAG_PUBLIC = 1 << 0;
    private static final int VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY = 1 << 3;
    private static final int VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH = 1 << 6;
    private static final int VIRTUAL_DISPLAY_FLAG_ROTATES_WITH_CONTENT = 1 << 7;
    private static final int VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL = 1 << 8;
    private static final int VIRTUAL_DISPLAY_FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS = 1 << 9;
    private static final int VIRTUAL_DISPLAY_FLAG_TRUSTED = 1 << 10;
    private static final int VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP = 1 << 11;
    private static final int VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED = 1 << 12;

    private static final int POWER_MODE_OFF = 0;
    private static final int POWER_MODE_NORMAL = 2;

    private VirtualDisplay virtualDisplay;
    private int displayId = -1;
    private boolean physicalOff = false;

    public int createVirtualDisplay(int width, int height, int dpi, Surface surface) throws Exception {
        Context sysCtx = getSystemContext();
        Context shellCtx;
        try {
            shellCtx = sysCtx.createPackageContext("com.android.shell", Context.CONTEXT_IGNORE_SECURITY);
        } catch (Exception e) {
            Log.w(TAG, "createPackageContext(com.android.shell) failed, using ContextWrapper: " + e.getMessage());
            shellCtx = new ContextWrapper(sysCtx) {
                @Override
                public String getPackageName() {
                    return "com.android.shell";
                }

                @Override
                public String getOpPackageName() {
                    return "com.android.shell";
                }
            };
        }

        DisplayManager dm = (DisplayManager) shellCtx.getSystemService(Context.DISPLAY_SERVICE);
        if (dm == null) {
            throw new IllegalStateException("DisplayManager unavailable");
        }

        /*
         * Do NOT set VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP: on Android 13 / One UI 5.1,
         * an isolated DisplayGroup can go idle/unfocusable on its own, marking MapsActivity
         * NOT_FOCUSABLE (dropping injected touch) and blanking the VirtualDisplay to black.
         * Sharing the default DisplayGroup keeps the VirtualDisplay awake & focusable whenever
         * the phone (or BlackoutActivity with FLAG_KEEP_SCREEN_ON) is awake.
         */
        int fullFlags = VIRTUAL_DISPLAY_FLAG_PUBLIC
                | VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
                | VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH
                | VIRTUAL_DISPLAY_FLAG_ROTATES_WITH_CONTENT
                | VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL
                | VIRTUAL_DISPLAY_FLAG_TRUSTED;

        int fallbackFlags = VIRTUAL_DISPLAY_FLAG_PUBLIC
                | VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
                | VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH
                | VIRTUAL_DISPLAY_FLAG_TRUSTED;

        try {
            virtualDisplay = dm.createVirtualDisplay(
                    "APillarNav", width, height, dpi, surface, fullFlags);
        } catch (SecurityException se) {
            Log.w(TAG, "Full VirtualDisplay flags rejected (" + se.getMessage() + "), trying fallback");
            virtualDisplay = dm.createVirtualDisplay(
                    "APillarNav", width, height, dpi, surface, fallbackFlags);
        }

        if (virtualDisplay == null || virtualDisplay.getDisplay() == null) {
            throw new IllegalStateException("createVirtualDisplay returned null");
        }

        displayId = virtualDisplay.getDisplay().getDisplayId();
        Log.i(TAG, "Created VirtualDisplay id=" + displayId + " (" + width + "x" + height + " @ " + dpi + " dpi)");
        return displayId;
    }

    public int getDisplayId() {
        return displayId;
    }

    public void launchGoogleMaps() {
        if (displayId < 0) {
            return;
        }
        try {
            String cmd = "am start --display " + displayId
                    + " -a android.intent.action.MAIN -c android.intent.category.LAUNCHER"
                    + " -n com.google.android.apps.maps/com.google.android.maps.MapsActivity";
            Process p = Runtime.getRuntime().exec(new String[]{"sh", "-c", cmd});
            int rc = p.waitFor();
            if (rc != 0) {
                String fallback = "am start --display " + displayId + " -d geo:0,0 com.google.android.apps.maps";
                Runtime.getRuntime().exec(new String[]{"sh", "-c", fallback}).waitFor();
            }
            Log.i(TAG, "Launched Google Maps on display " + displayId);
        } catch (Exception e) {
            Log.e(TAG, "Failed to launch Google Maps: " + e.getMessage());
        }
    }

    public void setPhysicalScreenOff(boolean off) {
        try {
            Class<?> scClass = Class.forName("android.view.SurfaceControl");
            Method getPhysicalIds = scClass.getMethod("getPhysicalDisplayIds");
            Method getPhysicalToken = scClass.getMethod("getPhysicalDisplayToken", long.class);
            Method setPowerMode = scClass.getMethod("setDisplayPowerMode", IBinder.class, int.class);

            long[] ids = (long[]) getPhysicalIds.invoke(null);
            if (ids != null && ids.length > 0) {
                int mode = off ? POWER_MODE_OFF : POWER_MODE_NORMAL;
                for (long id : ids) {
                    IBinder token = (IBinder) getPhysicalToken.invoke(null, id);
                    if (token != null) {
                        setPowerMode.invoke(null, token, mode);
                    }
                }
                physicalOff = off;
                Log.i(TAG, "Physical OLED display power -> " + (off ? "OFF" : "NORMAL"));
            }
        } catch (Exception e) {
            Log.e(TAG, "setPhysicalScreenOff(" + off + ") failed: " + e.getMessage());
        }
    }

    public boolean isPhysicalOff() {
        return physicalOff;
    }

    public void release() {
        if (physicalOff) {
            setPhysicalScreenOff(false);
        }
        if (virtualDisplay != null) {
            try {
                virtualDisplay.release();
            } catch (Exception ignored) {
            }
            virtualDisplay = null;
        }
        displayId = -1;
    }

    private static Context getSystemContext() throws Exception {
        Class<?> atClass = Class.forName("android.app.ActivityThread");
        Method currentAt = atClass.getMethod("currentActivityThread");
        Object at = currentAt.invoke(null);
        if (at == null) {
            Method systemMain = atClass.getMethod("systemMain");
            at = systemMain.invoke(null);
        }
        Method getSysCtx = atClass.getMethod("getSystemContext");
        return (Context) getSysCtx.invoke(at);
    }
}
