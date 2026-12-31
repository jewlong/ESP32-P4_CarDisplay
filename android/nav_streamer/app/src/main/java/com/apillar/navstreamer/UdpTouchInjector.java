package com.apillar.navstreamer;

import android.hardware.input.InputManager;
import android.os.SystemClock;
import android.util.Log;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.lang.reflect.Method;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetSocketAddress;
import java.net.SocketTimeoutException;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * UDP (:5001) multi-touch injector matching ESP32-P4 nav_touch_tx.c wire format:
 *   [magic:2 LE = 0x4354 ("TC")][flags:1][count:1][seq:4 LE][count * 6B: id:1, pad:1, x:2 LE, y:2 LE]
 *
 * Synthesizes exact Android MotionEvent sequences (DOWN, POINTER_DOWN, MOVE, POINTER_UP, UP, CANCEL)
 * targeting the Shizuku VirtualDisplay ID, with a 300 ms stuck-finger ACTION_CANCEL watchdog.
 */
public class UdpTouchInjector {
    private static final String TAG = "UdpTouchInjector";

    public static final int UDP_PORT = 5001;
    private static final int MAGIC_TC = 0x4354;
    private static final int FLAG_CANCEL = 1 << 0;
    private static final long WATCHDOG_TIMEOUT_MS = 300;
    private static final int INJECT_INPUT_EVENT_MODE_ASYNC = 0;

    public interface TouchActivityListener {
        void onTouchActivity(boolean isDown);
    }

    private static final class PointerPos {
        float x;
        float y;

        PointerPos(float x, float y) {
            this.x = x;
            this.y = y;
        }
    }

    private final int displayId;
    private final int screenWidth;
    private final int screenHeight;
    private final TouchActivityListener listener;

    private final AtomicBoolean running = new AtomicBoolean(false);
    private DatagramSocket socket;
    private Thread rxThread;

    // Reflection handles for InputManager.injectInputEvent & MotionEvent.setDisplayId
    private Object inputManagerInstance;
    private Method injectInputEventMethod;
    private Method setDisplayIdMethod;

    // Active pointer map keyed by GT911 hardware track_id (ordered)
    private final LinkedHashMap<Integer, PointerPos> activePointers = new LinkedHashMap<>();
    private long downTimeMs = 0;
    private long lastPacketMs = 0;
    private boolean hasSeq = false;
    private int lastSeq = 0;

    public UdpTouchInjector(int displayId, int screenWidth, int screenHeight, TouchActivityListener listener) {
        this.displayId = displayId;
        this.screenWidth = screenWidth;
        this.screenHeight = screenHeight;
        this.listener = listener;
    }

    public void start() throws Exception {
        if (running.getAndSet(true)) {
            return;
        }
        initReflection();

        socket = new DatagramSocket(null);
        socket.setReuseAddress(true);
        socket.bind(new InetSocketAddress(UDP_PORT));
        socket.setSoTimeout(50);

        rxThread = new Thread(this::rxLoop, "NavUdpTouch");
        rxThread.setDaemon(true);
        rxThread.start();
        Log.i(TAG, "UDP multi-touch injector listening on :" + UDP_PORT + " -> displayId=" + displayId);
    }

    public void stop() {
        if (!running.getAndSet(false)) {
            return;
        }
        if (socket != null) {
            socket.close();
            socket = null;
        }
        if (!activePointers.isEmpty()) {
            cancelAllPointers();
        }
        Log.i(TAG, "UDP touch injector stopped");
    }

    private void initReflection() throws Exception {
        Method getInstance = InputManager.class.getMethod("getInstance");
        inputManagerInstance = getInstance.invoke(null);
        injectInputEventMethod = InputManager.class.getMethod("injectInputEvent", InputEvent.class, int.class);
        setDisplayIdMethod = MotionEvent.class.getMethod("setDisplayId", int.class);
    }

    private void rxLoop() {
        byte[] buf = new byte[64];
        DatagramPacket pkt = new DatagramPacket(buf, buf.length);

        while (running.get()) {
            try {
                socket.receive(pkt);
                handlePacket(buf, pkt.getLength());
            } catch (SocketTimeoutException timeout) {
                // Watchdog: if fingers are held down and no UDP packet arrives for 300ms, inject CANCEL
                if (!activePointers.isEmpty() && (SystemClock.uptimeMillis() - lastPacketMs) >= WATCHDOG_TIMEOUT_MS) {
                    Log.w(TAG, "Touch UDP watchdog timeout (300ms); injecting ACTION_CANCEL");
                    cancelAllPointers();
                }
            } catch (Exception e) {
                if (running.get()) {
                    Log.w(TAG, "UDP receive error: " + e.getMessage());
                }
            }
        }
    }

    private void handlePacket(byte[] buf, int len) {
        if (len < 8) {
            return;
        }
        int magic = (buf[0] & 0xFF) | ((buf[1] & 0xFF) << 8);
        if (magic != MAGIC_TC) {
            return;
        }

        int flags = buf[2] & 0xFF;
        int count = buf[3] & 0xFF;
        int seq = (buf[4] & 0xFF)
                | ((buf[5] & 0xFF) << 8)
                | ((buf[6] & 0xFF) << 16)
                | ((buf[7] & 0xFF) << 24);

        if (len < 8 + count * 6) {
            return;
        }

        // Drop duplicate or out-of-order packets (signed delta handles uint32 wrap)
        if (hasSeq && (seq - lastSeq) <= 0) {
            return;
        }
        hasSeq = true;
        lastSeq = seq;
        lastPacketMs = SystemClock.uptimeMillis();

        if ((flags & FLAG_CANCEL) != 0) {
            if (!activePointers.isEmpty()) {
                cancelAllPointers();
            }
            return;
        }

        // Parse new snapshot
        LinkedHashMap<Integer, PointerPos> nextPointers = new LinkedHashMap<>();
        for (int i = 0; i < count; i++) {
            int off = 8 + i * 6;
            int id = buf[off] & 0xFF;
            int rawX = (buf[off + 2] & 0xFF) | ((buf[off + 3] & 0xFF) << 8);
            int rawY = (buf[off + 4] & 0xFF) | ((buf[off + 5] & 0xFF) << 8);
            float x = Math.max(0f, Math.min(screenWidth - 1f, rawX));
            float y = Math.max(0f, Math.min(screenHeight - 1f, rawY));
            nextPointers.put(id, new PointerPos(x, y));
        }

        long now = SystemClock.uptimeMillis();

        // 1. Emit UP / POINTER_UP for pointers that disappeared
        Integer[] prevIds = activePointers.keySet().toArray(new Integer[0]);
        for (int id : prevIds) {
            if (!nextPointers.containsKey(id)) {
                int idx = indexOfKey(activePointers, id);
                int action = (activePointers.size() == 1)
                        ? MotionEvent.ACTION_UP
                        : (MotionEvent.ACTION_POINTER_UP | (idx << MotionEvent.ACTION_POINTER_INDEX_SHIFT));
                injectCurrentState(action, now);
                activePointers.remove(id);
            }
        }

        // 2. Update coordinates of continuing pointers
        boolean moved = false;
        for (Map.Entry<Integer, PointerPos> e : activePointers.entrySet()) {
            PointerPos np = nextPointers.get(e.getKey());
            if (np != null) {
                PointerPos cur = e.getValue();
                if (cur.x != np.x || cur.y != np.y) {
                    cur.x = np.x;
                    cur.y = np.y;
                    moved = true;
                }
            }
        }

        // 3. Emit DOWN / POINTER_DOWN for newly added pointers
        for (Map.Entry<Integer, PointerPos> e : nextPointers.entrySet()) {
            if (!activePointers.containsKey(e.getKey())) {
                boolean wasEmpty = activePointers.isEmpty();
                if (wasEmpty) {
                    downTimeMs = now;
                }
                activePointers.put(e.getKey(), e.getValue());
                int idx = indexOfKey(activePointers, e.getKey());
                int action = wasEmpty
                        ? MotionEvent.ACTION_DOWN
                        : (MotionEvent.ACTION_POINTER_DOWN | (idx << MotionEvent.ACTION_POINTER_INDEX_SHIFT));
                injectCurrentState(action, now);
            }
        }

        // 4. Emit ACTION_MOVE if continuing pointers moved
        if (moved && !activePointers.isEmpty()) {
            injectCurrentState(MotionEvent.ACTION_MOVE, now);
        }

        if (listener != null) {
            listener.onTouchActivity(!activePointers.isEmpty());
        }
    }

    private void cancelAllPointers() {
        if (!activePointers.isEmpty()) {
            injectCurrentState(MotionEvent.ACTION_CANCEL, SystemClock.uptimeMillis());
            activePointers.clear();
        }
        if (listener != null) {
            listener.onTouchActivity(false);
        }
    }

    private void injectCurrentState(int action, long eventTimeMs) {
        int n = activePointers.size();
        if (n == 0) {
            return;
        }
        MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[n];
        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[n];

        int i = 0;
        for (Map.Entry<Integer, PointerPos> e : activePointers.entrySet()) {
            MotionEvent.PointerProperties p = new MotionEvent.PointerProperties();
            p.id = e.getKey();
            p.toolType = MotionEvent.TOOL_TYPE_FINGER;
            props[i] = p;

            MotionEvent.PointerCoords c = new MotionEvent.PointerCoords();
            c.x = e.getValue().x;
            c.y = e.getValue().y;
            c.pressure = (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) ? 0f : 1f;
            c.size = 0.1f;
            coords[i] = c;
            i++;
        }

        MotionEvent ev = MotionEvent.obtain(
                downTimeMs, eventTimeMs, action, n, props, coords,
                0, 0, 1.0f, 1.0f, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0);
        try {
            setDisplayIdMethod.invoke(ev, displayId);
            injectInputEventMethod.invoke(inputManagerInstance, ev, INJECT_INPUT_EVENT_MODE_ASYNC);
        } catch (Exception ex) {
            Log.e(TAG, "injectInputEvent failed: " + ex.getMessage());
        } finally {
            ev.recycle();
        }
    }

    private static int indexOfKey(LinkedHashMap<Integer, PointerPos> map, int key) {
        int idx = 0;
        for (Integer k : map.keySet()) {
            if (k == key) {
                return idx;
            }
            idx++;
        }
        return 0;
    }
}
