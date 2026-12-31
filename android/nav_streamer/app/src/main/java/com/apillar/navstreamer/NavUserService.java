package com.apillar.navstreamer;

import android.util.Log;
import android.view.Surface;

import java.util.Locale;

/**
 * Shizuku UserService running as privileged shell (UID 2000).
 * Owns VirtualDisplayController, AdaptiveJpegStreamer (:5000), and UdpTouchInjector (:5001).
 */
public class NavUserService extends INavUserService.Stub {
    private static final String TAG = "NavUserService";

    private VirtualDisplayController vdCtrl;
    private AdaptiveJpegStreamer streamer;
    private UdpTouchInjector touchInjector;
    private volatile String lastError = "";
    private volatile boolean active = false;

    public NavUserService() {
        Log.i(TAG, "NavUserService created (uid=" + android.os.Process.myUid() + ")");
    }

    @Override
    public synchronized void startSession(int width, int height, int dpi, boolean screenOff) {
        stopSession();
        lastError = "";
        try {
            streamer = new AdaptiveJpegStreamer(width, height);
            Surface surface = streamer.start();

            vdCtrl = new VirtualDisplayController();
            int displayId = vdCtrl.createVirtualDisplay(width, height, dpi, surface);

            touchInjector = new UdpTouchInjector(displayId, width, height, streamer::onTouchActivity);
            touchInjector.start();

            vdCtrl.launchGoogleMaps();
            if (screenOff) {
                vdCtrl.setPhysicalScreenOff(true);
            }
            active = true;
            Log.i(TAG, "Shizuku Phase 2 session ACTIVE on displayId=" + displayId);
        } catch (Exception e) {
            lastError = e.getClass().getSimpleName() + ": " + e.getMessage();
            Log.e(TAG, "startSession failed: " + lastError, e);
            stopSession();
        }
    }

    @Override
    public synchronized void setPhysicalScreenOff(boolean off) {
        if (vdCtrl != null) {
            vdCtrl.setPhysicalScreenOff(off);
        }
    }

    @Override
    public synchronized void launchGoogleMaps() {
        if (vdCtrl != null) {
            vdCtrl.launchGoogleMaps();
        }
    }

    @Override
    public synchronized void stopSession() {
        active = false;
        if (touchInjector != null) {
            touchInjector.stop();
            touchInjector = null;
        }
        if (vdCtrl != null) {
            vdCtrl.release();
            vdCtrl = null;
        }
        if (streamer != null) {
            streamer.stop();
            streamer = null;
        }
    }

    @Override
    public String getStatusJson() {
        int dispId = (vdCtrl != null) ? vdCtrl.getDisplayId() : -1;
        boolean pOff = (vdCtrl != null) && vdCtrl.isPhysicalOff();
        boolean conn = (streamer != null) && streamer.isClientConnected();
        String ip = (streamer != null) ? streamer.getClientIp() : "";
        int fps = (streamer != null) ? streamer.getFps() : 0;
        int kbps = (streamer != null) ? streamer.getKbps() : 0;
        int q = (streamer != null) ? streamer.getLastQuality() : 0;
        String errSafe = lastError.replace("\"", "'");
        return String.format(Locale.US,
                "{\"active\":%b,\"displayId\":%d,\"screenOff\":%b,\"connected\":%b,\"ip\":\"%s\",\"fps\":%d,\"kbps\":%d,\"q\":%d,\"err\":\"%s\"}",
                active, dispId, pOff, conn, ip, fps, kbps, q, errSafe);
    }

    @Override
    public void destroy() {
        stopSession();
        System.exit(0);
    }
}
