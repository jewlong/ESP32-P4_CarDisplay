package com.apillar.navstreamer;

import android.graphics.Bitmap;
import android.graphics.PixelFormat;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Binary TCP (:5000) MJPEG streamer matching ESP32-P4 nav_stream.c wire format:
 *   [magic:4 LE = 0x47504A4D ("MJPG")][seq:4 LE][payload_len:4 LE][Baseline JPEG bytes]
 *
 * Adaptive quality / FPS state machine:
 *   - CRUISE (idle):        Q=88, max 8 fps (plus 1s heartbeat to keep link fresh)
 *   - INTERACTIVE (touch):  Q=62, max 24 fps for low-latency pan/pinch
 *   - SETTLE (400ms after): 1 crisp Q=90 keyframe
 */
public class AdaptiveJpegStreamer {
    private static final String TAG = "AdaptiveJpegStreamer";

    public static final int TCP_PORT = 5000;
    private static final int MAGIC_MJPG = 0x47504A4D; // "MJPG" little-endian
    private static final int MAX_JPEG_BYTES = 250 * 1024;

    private static final int Q_CRUISE = 88;
    private static final int Q_INTERACTIVE = 62;
    private static final int Q_SETTLE = 90;

    private static final long CRUISE_MIN_INTERVAL_MS = 125;      // ~8 fps
    private static final long INTERACTIVE_MIN_INTERVAL_MS = 40;  // ~25 fps
    private static final long SETTLE_DELAY_MS = 400;
    private static final long HEARTBEAT_INTERVAL_MS = 1000;

    private final int width;
    private final int height;

    private ImageReader imageReader;
    private HandlerThread captureThread;
    private Handler captureHandler;

    private Bitmap reusableBitmap;
    private ByteBuffer packedBuffer;
    private byte[] rowScratch;
    private final ReusableBaos jpegBaos = new ReusableBaos(256 * 1024);
    private final byte[] headerBuf = new byte[12];
    private final Object encodeLock = new Object();

    private ServerSocket serverSocket;
    private volatile Socket clientSocket;
    private volatile OutputStream clientOut;
    private Thread acceptThread;
    private Thread heartbeatThread;

    private final AtomicBoolean running = new AtomicBoolean(false);
    private final AtomicBoolean touchDown = new AtomicBoolean(false);
    private final AtomicLong lastTouchEndMs = new AtomicLong(0);
    private final AtomicBoolean settlePending = new AtomicBoolean(false);
    private final AtomicBoolean hasValidBitmap = new AtomicBoolean(false);

    private final AtomicInteger seqCounter = new AtomicInteger(0);
    private final AtomicLong lastSentMs = new AtomicLong(0);
    private final AtomicInteger framesSentWindow = new AtomicInteger(0);
    private final AtomicLong bytesSentWindow = new AtomicLong(0);
    private volatile int lastFps = 0;
    private volatile int lastKbps = 0;
    private volatile int lastQuality = Q_CRUISE;
    private volatile String lastClientIp = "";
    private long statsWindowStartMs = System.currentTimeMillis();

    public AdaptiveJpegStreamer(int width, int height) {
        this.width = width;
        this.height = height;
    }

    public Surface start() throws IOException {
        if (running.getAndSet(true)) {
            return imageReader.getSurface();
        }

        reusableBitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888);
        packedBuffer = ByteBuffer.allocateDirect(width * height * 4);
        rowScratch = new byte[width * 4];

        captureThread = new HandlerThread("NavCapture");
        captureThread.start();
        captureHandler = new Handler(captureThread.getLooper());

        imageReader = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, 2);
        imageReader.setOnImageAvailableListener(this::onImageAvailable, captureHandler);

        serverSocket = new ServerSocket();
        serverSocket.setReuseAddress(true);
        serverSocket.bind(new InetSocketAddress(TCP_PORT));

        acceptThread = new Thread(this::acceptLoop, "NavTcpAccept");
        acceptThread.setDaemon(true);
        acceptThread.start();

        heartbeatThread = new Thread(this::heartbeatLoop, "NavHeartbeat");
        heartbeatThread.setDaemon(true);
        heartbeatThread.start();

        Log.i(TAG, "Binary TCP MJPEG streamer listening on :" + TCP_PORT + " (" + width + "x" + height + ")");
        return imageReader.getSurface();
    }

    public void stop() {
        if (!running.getAndSet(false)) {
            return;
        }
        closeClient();
        if (serverSocket != null) {
            try {
                serverSocket.close();
            } catch (IOException ignored) {
            }
            serverSocket = null;
        }
        if (imageReader != null) {
            try {
                imageReader.close();
            } catch (Exception ignored) {
            }
            imageReader = null;
        }
        if (captureThread != null) {
            captureThread.quitSafely();
            captureThread = null;
        }
        if (reusableBitmap != null) {
            reusableBitmap.recycle();
            reusableBitmap = null;
        }
        Log.i(TAG, "Streamer stopped");
    }

    public void onTouchActivity(boolean isDown) {
        if (isDown) {
            touchDown.set(true);
            settlePending.set(false);
        } else {
            if (touchDown.getAndSet(false)) {
                lastTouchEndMs.set(System.currentTimeMillis());
                settlePending.set(true);
            }
        }
    }

    public boolean isClientConnected() {
        return clientOut != null;
    }

    public String getClientIp() {
        return lastClientIp;
    }

    public int getFps() {
        return lastFps;
    }

    public int getKbps() {
        return lastKbps;
    }

    public int getLastQuality() {
        return lastQuality;
    }

    private void acceptLoop() {
        while (running.get()) {
            try {
                Socket sock = serverSocket.accept();
                sock.setTcpNoDelay(true);
                sock.setSendBufferSize(256 * 1024);
                closeClient();
                clientSocket = sock;
                clientOut = sock.getOutputStream();
                lastClientIp = sock.getInetAddress() != null ? sock.getInetAddress().getHostAddress() : "";
                Log.i(TAG, "ESP32-P4 connected from " + lastClientIp);

                // Push the current frame immediately if available
                if (hasValidBitmap.get()) {
                    encodeAndSendLocked(Q_CRUISE);
                }
            } catch (IOException e) {
                if (running.get()) {
                    Log.w(TAG, "Accept error: " + e.getMessage());
                }
            }
        }
    }

    private void heartbeatLoop() {
        while (running.get()) {
            try {
                Thread.sleep(100);
            } catch (InterruptedException e) {
                break;
            }
            long now = System.currentTimeMillis();
            if (now - statsWindowStartMs >= 1000) {
                long dt = Math.max(1, now - statsWindowStartMs);
                int f = framesSentWindow.getAndSet(0);
                long b = bytesSentWindow.getAndSet(0);
                lastFps = (int) Math.round((f * 1000.0) / dt);
                lastKbps = (int) Math.round((b * 8.0) / dt);
                statsWindowStartMs = now;
            }

            if (clientOut == null || !hasValidBitmap.get()) {
                continue;
            }

            // Fire high-quality settle keyframe 400ms after finger lift
            if (settlePending.get() && !touchDown.get() && (now - lastTouchEndMs.get()) >= SETTLE_DELAY_MS) {
                if (settlePending.compareAndSet(true, false)) {
                    encodeAndSendLocked(Q_SETTLE);
                    continue;
                }
            }

            // Periodic heartbeat frame when screen is completely static
            if ((now - lastSentMs.get()) >= HEARTBEAT_INTERVAL_MS) {
                encodeAndSendLocked(Q_CRUISE);
            }
        }
    }

    private void onImageAvailable(ImageReader reader) {
        Image image = null;
        try {
            image = reader.acquireLatestImage();
            if (image == null || !running.get()) {
                return;
            }

            long now = System.currentTimeMillis();
            boolean interactive = touchDown.get() || (now - lastTouchEndMs.get() < SETTLE_DELAY_MS);
            long minInterval = interactive ? INTERACTIVE_MIN_INTERVAL_MS : CRUISE_MIN_INTERVAL_MS;

            // Always update reusableBitmap when client is connected or first frame arrives
            synchronized (encodeLock) {
                copyImageToBitmap(image, reusableBitmap);
                hasValidBitmap.set(true);
            }

            if (clientOut == null) {
                return;
            }
            if ((now - lastSentMs.get()) < minInterval) {
                return;
            }

            int quality = interactive ? Q_INTERACTIVE : Q_CRUISE;
            encodeAndSendLocked(quality);
        } catch (Exception e) {
            Log.w(TAG, "Frame capture error: " + e.getMessage());
        } finally {
            if (image != null) {
                image.close();
            }
        }
    }

    private void copyImageToBitmap(Image image, Bitmap dst) {
        Image.Plane plane = image.getPlanes()[0];
        ByteBuffer srcBuf = plane.getBuffer();
        int pixelStride = plane.getPixelStride();
        int rowStride = plane.getRowStride();
        int rowBytes = width * pixelStride;

        srcBuf.rewind();
        if (rowStride == rowBytes) {
            dst.copyPixelsFromBuffer(srcBuf);
        } else {
            packedBuffer.clear();
            for (int y = 0; y < height; y++) {
                srcBuf.position(y * rowStride);
                srcBuf.get(rowScratch, 0, rowBytes);
                packedBuffer.put(rowScratch, 0, rowBytes);
            }
            packedBuffer.rewind();
            dst.copyPixelsFromBuffer(packedBuffer);
        }
    }

    private void encodeAndSendLocked(int quality) {
        OutputStream out = clientOut;
        if (out == null || reusableBitmap == null) {
            return;
        }
        synchronized (encodeLock) {
            if (reusableBitmap == null || reusableBitmap.isRecycled()) {
                return;
            }
            int q = quality;
            jpegBaos.reset();
            reusableBitmap.compress(Bitmap.CompressFormat.JPEG, q, jpegBaos);
            // Guard against exceeding ESP32-P4 256KB DMA slot
            if (jpegBaos.size() > MAX_JPEG_BYTES && q > 55) {
                q = 55;
                jpegBaos.reset();
                reusableBitmap.compress(Bitmap.CompressFormat.JPEG, q, jpegBaos);
            }
            int len = jpegBaos.size();
            if (len < 4 || len > MAX_JPEG_BYTES) {
                return;
            }

            int seq = seqCounter.incrementAndGet();
            putLe32(headerBuf, 0, MAGIC_MJPG);
            putLe32(headerBuf, 4, seq);
            putLe32(headerBuf, 8, len);

            try {
                out.write(headerBuf, 0, 12);
                out.write(jpegBaos.getInternalBuffer(), 0, len);
                out.flush();
                lastSentMs.set(System.currentTimeMillis());
                lastQuality = q;
                framesSentWindow.incrementAndGet();
                bytesSentWindow.addAndGet(12L + len);
            } catch (IOException e) {
                Log.i(TAG, "ESP32-P4 disconnected: " + e.getMessage());
                closeClient();
            }
        }
    }

    private void closeClient() {
        OutputStream out = clientOut;
        clientOut = null;
        if (out != null) {
            try {
                out.close();
            } catch (IOException ignored) {
            }
        }
        Socket s = clientSocket;
        clientSocket = null;
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
        lastClientIp = "";
    }

    private static void putLe32(byte[] buf, int off, int val) {
        buf[off] = (byte) (val & 0xFF);
        buf[off + 1] = (byte) ((val >>> 8) & 0xFF);
        buf[off + 2] = (byte) ((val >>> 16) & 0xFF);
        buf[off + 3] = (byte) ((val >>> 24) & 0xFF);
    }

    private static final class ReusableBaos extends ByteArrayOutputStream {
        ReusableBaos(int size) {
            super(size);
        }

        byte[] getInternalBuffer() {
            return buf;
        }
    }
}
