package com.superclone.control;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.io.IOException;
import java.io.InputStream;

/**
 * K1a persistent injection agent.
 *
 * Becomes a socket server over an abstract-namespace unix socket (reached from the
 * PC via `adb forward tcp:<p> localabstract:<socketName>`). It reads a binary
 * command stream (9 bytes, big-endian per command) and injects a continuous
 * gesture (DOWN -> MOVE* -> UP / HOVER / CANCEL) using the same reflection path
 * as K0 (see {@link InjectorCore}).
 *
 * Launch:
 *   app_process /system/bin com.superclone.control.Server \
 *       scln-control <displayW> <displayH>
 */
public final class Server {

    // Command layout (9 bytes, big-endian):
    //   [0]      type      (0 DOWN, 1 MOVE, 2 UP, 3 HOVER, 4 CANCEL, 5 SET_DISPLAY)
    //   [1..2]   nx        uint16  normalized x * 65535
    //   [3..4]   ny        uint16  normalized y * 65535
    //   [5..6]   pressure  uint16  pressure * 65535 (0..1)
    //   [7]      flags     bit0 = stylus (else touch)
    //   [8]      reserved
    //
    //   type 5 (SET_DISPLAY) reinterprets the payload:
    //     [1..2] new displayW (uint16)
    //     [3..4] new displayH (uint16)
    //   It updates the pixel-mapping size used below and injects nothing. This
    //   lets the PC keep the mapping matched to the live rotation without a
    //   reconnect (the display size changes when the tablet rotates).
    private static final int CMD_LEN = 9;

    private static final byte TYPE_DOWN = 0;
    private static final byte TYPE_MOVE = 1;
    private static final byte TYPE_UP = 2;
    private static final byte TYPE_HOVER = 3;
    private static final byte TYPE_CANCEL = 4;
    private static final byte TYPE_SET_DISPLAY = 5;

    private static final int MAX_CREATE_FAILS = 5;

    // Ready handshake byte sent to the PC immediately after accept() so the
    // PC knows the end-to-end adb bridge is live (guards against the
    // half-open connect race where adb accepts the TCP side before the
    // device-side abstract socket is wired through).
    private static final byte READY_BYTE = (byte) 0xAA;

    // Live display size used for normalized->pixel mapping. volatile so a
    // SET_DISPLAY update from the command loop is immediately visible to the
    // injection path (both run on the same thread, but the value must not be
    // cached/stale across commands).
    private static volatile int sDisplayW;
    private static volatile int sDisplayH;

    public static void main(String[] args) {
        if (args.length < 4 || !"server".equals(args[0])) {
            System.err.println("usage: Server server <socketName> <displayW> <displayH>");
            System.exit(2);
            return;
        }

        final String socketName = args[1];
        sDisplayW = Integer.parseInt(args[2]);
        sDisplayH = Integer.parseInt(args[3]);

        final InjectorCore.EventInjector ei = InjectorCore.getEventInjector();
        if (ei == null) {
            System.err.println("FAILED to obtain an input injector");
            System.exit(3);
            return;
        }

        int consecutiveFails = 0;
        // Accept ONE client; re-accept if it drops. Exit only when the socket
        // cannot be (re)created after a bounded number of attempts.
        while (true) {
            LocalServerSocket server;
            try {
                server = new LocalServerSocket(socketName);
            } catch (IOException e) {
                System.err.println("create LocalServerSocket failed: " + e);
                if (++consecutiveFails >= MAX_CREATE_FAILS) {
                    System.err.println("cannot re-accept - exiting");
                    System.exit(1);
                    return;
                }
                try { Thread.sleep(1000); } catch (InterruptedException ie) { /* ignore */ }
                continue;
            }
            consecutiveFails = 0;

            try {
                System.out.println("LISTENING " + socketName);
                final LocalSocket client = server.accept();
                if (client == null) {
                    safeClose(server);
                    continue;
                }
                System.out.println("CLIENT CONNECTED");
                // Ready-byte handshake: prove the device-side socket is wired
                // through before the PC sends any pointer. If the write fails the
                // client will not see 0xAA and will retry its connect.
                try {
                    client.getOutputStream().write(READY_BYTE);
                    client.getOutputStream().flush();
                } catch (IOException e) {
                    System.err.println("ready-byte write failed: " + e);
                    safeClose(client);
                    safeClose(server);
                    continue;
                }
                handleClient(client, ei);
            } catch (IOException e) {
                System.err.println("accept failed: " + e);
            } finally {
                safeClose(server);
            }
        }
    }

    private static void handleClient(LocalSocket client, InjectorCore.EventInjector ei) {
        InputStream in = null;
        try {
            in = client.getInputStream();
        } catch (IOException e) {
            System.err.println("getInputStream failed: " + e);
            safeClose(client);
            return;
        }

        final byte[] buf = new byte[CMD_LEN];
        long downTime = 0;
        boolean gestureActive = false;
        // One gesture is maintained across commands; downTime is captured on DOWN
        // and reused for every MOVE/UP so the framework sees a single stroke.
        while (true) {
            try {
                readFully(in, buf, CMD_LEN);
            } catch (IOException e) {
                System.err.println("client stream closed: " + e);
                break;
            }

            final int type = buf[0] & 0xFF;
            final int nx = ((buf[1] & 0xFF) << 8) | (buf[2] & 0xFF);
            final int ny = ((buf[3] & 0xFF) << 8) | (buf[4] & 0xFF);
            final int pressureRaw = ((buf[5] & 0xFF) << 8) | (buf[6] & 0xFF);
            final int flags = buf[7] & 0xFF;
            // buf[8] reserved

            // SET_DISPLAY: update the live mapping size from the reinterpreted
            // payload and inject nothing. This must be handled before the
            // normalized->pixel math below, which depends on sDisplayW/H.
            if (type == TYPE_SET_DISPLAY) {
                final int newW = ((buf[1] & 0xFF) << 8) | (buf[2] & 0xFF);
                final int newH = ((buf[3] & 0xFF) << 8) | (buf[4] & 0xFF);
                if (newW > 0 && newH > 0) {
                    sDisplayW = newW;
                    sDisplayH = newH;
                    System.out.println("DISPLAY UPDATED " + sDisplayW + "x" + sDisplayH);
                }
                continue;
            }

            final boolean stylus = (flags & 0x01) != 0;
            final float pressure = pressureRaw / 65535.0f;
            final float pixelX = (nx / 65535.0f) * sDisplayW;
            final float pixelY = (ny / 65535.0f) * sDisplayH;

            final int action;
            switch (type) {
                case TYPE_DOWN:    action = MotionEvent.ACTION_DOWN; break;
                case TYPE_MOVE:    action = MotionEvent.ACTION_MOVE; break;
                case TYPE_UP:      action = MotionEvent.ACTION_UP; break;
                case TYPE_HOVER:   action = MotionEvent.ACTION_HOVER_MOVE; break;
                case TYPE_CANCEL:  action = MotionEvent.ACTION_CANCEL; break;
                default:
                    System.err.println("unknown command type " + type + " - skipping");
                    continue;
            }

            final long now = SystemClock.uptimeMillis();
            if (type == TYPE_DOWN) {
                downTime = now;
                gestureActive = true;
            } else if (!gestureActive) {
                // Stray MOVE/UP/HOVER before a DOWN - ignore so we never build a
                // broken event with a zero downTime.
                continue;
            }

            try {
                final MotionEvent event;
                // HOVER is always a pen-hover event (source stylus); otherwise the
                // per-command stylus flag selects the source/tool type.
                final boolean useStylus = stylus || (action == MotionEvent.ACTION_HOVER_MOVE);
                if (useStylus) {
                    final int source = InputDevice.SOURCE_STYLUS;
                    final MotionEvent.PointerProperties[] props =
                            new MotionEvent.PointerProperties[1];
                    props[0] = new MotionEvent.PointerProperties();
                    props[0].id = 0;
                    props[0].toolType = MotionEvent.TOOL_TYPE_STYLUS;

                    final MotionEvent.PointerCoords[] coords =
                            new MotionEvent.PointerCoords[1];
                    coords[0] = new MotionEvent.PointerCoords();
                    coords[0].x = pixelX;
                    coords[0].y = pixelY;
                    coords[0].pressure = pressure;
                    coords[0].size = 1.0f;

                    event = MotionEvent.obtain(
                            downTime, now, action, 1, props, coords,
                            0 /*metaState*/, 0 /*buttonState*/,
                            1.0f /*xPrecision*/, 1.0f /*yPrecision*/,
                            0 /*deviceId*/, 0 /*edgeFlags*/, source, 0 /*flags*/);
                } else {
                    event = MotionEvent.obtain(
                            downTime, now, action, pixelX, pixelY,
                            pressure, 1.0f, 0 /*metaState*/,
                            1.0f /*xPrecision*/, 1.0f /*yPrecision*/,
                            0 /*deviceId*/, 0 /*edgeFlags*/);
                    event.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                }

                ei.inject(event, InjectorCore.INJECT_INPUT_EVENT_MODE_ASYNC);
                event.recycle();

                if (type == TYPE_UP || type == TYPE_CANCEL) {
                    gestureActive = false;
                }
            } catch (Exception e) {
                System.err.println("inject failed (type=" + type + "): " + e);
            }
        }

        safeClose(client);
    }

    private static void readFully(InputStream in, byte[] buf, int len) throws IOException {
        int total = 0;
        while (total < len) {
            final int n = in.read(buf, total, len - total);
            if (n < 0) throw new IOException("stream closed");
            total += n;
        }
    }

    private static void safeClose(LocalServerSocket s) {
        if (s == null) return;
        try { s.close(); } catch (IOException ignore) { /* ignore */ }
    }

    private static void safeClose(LocalSocket s) {
        if (s == null) return;
        try { s.close(); } catch (IOException ignore) { /* ignore */ }
    }
}
