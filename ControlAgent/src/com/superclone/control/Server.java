package com.superclone.control;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.nio.charset.StandardCharsets;

import java.io.IOException;
import java.io.InputStream;

/**
 * K1a persistent injection agent.
 *
 * Becomes a socket server over an abstract-namespace unix socket (reached from the
 * PC via `adb forward tcp:<p> localabstract:<socketName>`). It reads a binary
 * command stream (9 bytes, big-endian per command for types 0..6; type 7 TEXT
 * is variable length) and injects a continuous
 * gesture (DOWN -> MOVE* -> UP / HOVER / CANCEL) using the same reflection path
 * as K0 (see {@link InjectorCore}).
 *
 * Launch:
 *   app_process /system/bin com.superclone.control.Server \
 *       scln-control <displayW> <displayH>
 */
public final class Server {

    // Command layout (9 bytes, big-endian):
    //   [0]      type      (0 DOWN, 1 MOVE, 2 UP, 3 HOVER, 4 CANCEL, 5 SET_DISPLAY,
    //                        6 KEY, 7 TEXT)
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
    //
    //   type 6 (KEY) - 9 bytes:
    //     [1..2] keyCode  uint16  Android keyCode (e.g. 66 ENTER)
    //     [3]    action   0 = down, 1 = up
    //     [4]    meta     bit0 shift, bit1 ctrl, bit2 alt (-> KeyEvent meta)
    //     [5..8] reserved
    //
    //   type 7 (TEXT) - variable length:
    //     [1..2] length  uint16  number of UTF-8 bytes that follow
    //     [3..]  utf8    that many UTF-8 bytes (a character sequence)
    //   Each character is injected via KeyCharacterMap.getEvents() on the virtual
    //   keyboard, so ASCII/Latin letters, digits and symbols work. Characters the
    //   keymap cannot produce (e.g. Arabic) are skipped - full Unicode/Arabic
    //   requires the tablet app's ClipboardManager paste path (follow-up).
    private static final int CMD_LEN = 9;

    private static final byte TYPE_DOWN = 0;
    private static final byte TYPE_MOVE = 1;
    private static final byte TYPE_UP = 2;
    private static final byte TYPE_HOVER = 3;
    private static final byte TYPE_CANCEL = 4;
    private static final byte TYPE_SET_DISPLAY = 5;
    private static final byte TYPE_KEY = 6;
    private static final byte TYPE_TEXT = 7;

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

        final byte[] typeBuf = new byte[1];
        final byte[] cmdBuf = new byte[8];   // fixed 9-byte commands: bytes 1..8
        final byte[] lenBuf = new byte[2];   // TYPE_TEXT length prefix
        long downTime = 0;
        boolean gestureActive = false;
        // Last injected position. If the PC vanishes mid-stroke we have to
        // finish the gesture ourselves, and a cancel has to land somewhere.
        float lastX = 0;
        float lastY = 0;
        // One gesture is maintained across commands; downTime is captured on DOWN
        // and reused for every MOVE/UP so the framework sees a single stroke.
        while (true) {
            // Read the type byte first. Types 0..6 are fixed 9-byte commands
            // (type + 8 payload bytes); type 7 (TEXT) is variable length.
            try {
                readFully(in, typeBuf, 1);
            } catch (IOException e) {
                System.err.println("client stream closed: " + e);
                break;
            }
            final int type = typeBuf[0] & 0xFF;

            // TYPE_TEXT: read the 2-byte length, then that many UTF-8 bytes, and
            // inject each character via the virtual keyboard keymap. Kept out of
            // the fixed 9-byte path entirely so the agent read loop handles both
            // fixed and variable commands.
            if (type == TYPE_TEXT) {
                try {
                    readFully(in, lenBuf, 2);
                } catch (IOException e) {
                    System.err.println("client stream closed (text len): " + e);
                    break;
                }
                final int tlen = ((lenBuf[0] & 0xFF) << 8) | (lenBuf[1] & 0xFF);
                final byte[] textBytes = new byte[tlen];
                try {
                    readFully(in, textBytes, tlen);
                } catch (IOException e) {
                    System.err.println("client stream closed (text body): " + e);
                    break;
                }
                injectText(textBytes, ei);
                continue;
            }

            // Fixed 9-byte command: read the remaining 8 payload bytes.
            try {
                readFully(in, cmdBuf, 8);
            } catch (IOException e) {
                System.err.println("client stream closed: " + e);
                break;
            }

            // SET_DISPLAY: update the live mapping size from the reinterpreted
            // payload and inject nothing. This must be handled before the
            // normalized->pixel math below, which depends on sDisplayW/H.
            if (type == TYPE_SET_DISPLAY) {
                final int newW = ((cmdBuf[0] & 0xFF) << 8) | (cmdBuf[1] & 0xFF);
                final int newH = ((cmdBuf[2] & 0xFF) << 8) | (cmdBuf[3] & 0xFF);
                if (newW > 0 && newH > 0) {
                    sDisplayW = newW;
                    sDisplayH = newH;
                    System.out.println("DISPLAY UPDATED " + sDisplayW + "x" + sDisplayH);
                }
                continue;
            }

            // TYPE_KEY: build a single KeyEvent and inject it through the SAME
            // InjectorCore (injectInputEvent accepts InputEvent; KeyEvent IS one).
            if (type == TYPE_KEY) {
                final int keyCode = ((cmdBuf[0] & 0xFF) << 8) | (cmdBuf[1] & 0xFF);
                final int action = cmdBuf[2] & 0xFF;
                final int metaFlags = cmdBuf[3] & 0xFF;
                final int metaState = metaFromFlags(metaFlags);
                final long now = SystemClock.uptimeMillis();
                try {
                    final KeyEvent event = new KeyEvent(
                            now, now, action, keyCode, 0 /*repeat*/, metaState,
                            -1 /*deviceId*/, 0 /*scanCode*/, 0 /*flags*/,
                            InputDevice.SOURCE_KEYBOARD);
                    ei.inject(event, InjectorCore.INJECT_INPUT_EVENT_MODE_ASYNC);
                } catch (Exception e) {
                    System.err.println("key inject failed (code=" + keyCode
                            + " action=" + action + "): " + e);
                }
                continue;
            }

            final int nx = ((cmdBuf[0] & 0xFF) << 8) | (cmdBuf[1] & 0xFF);
            final int ny = ((cmdBuf[2] & 0xFF) << 8) | (cmdBuf[3] & 0xFF);
            final int pressureRaw = ((cmdBuf[4] & 0xFF) << 8) | (cmdBuf[5] & 0xFF);
            final int flags = cmdBuf[6] & 0xFF;
            // cmdBuf[7] reserved

            final boolean stylus = (flags & 0x01) != 0;
            final float pressure = pressureRaw / 65535.0f;
            // Scale onto the last addressable pixel, not the pixel count: a
            // fully-right normalized 1.0 multiplied by the width lands one past
            // the edge, so the rightmost and bottom columns were unreachable.
            final float pixelX = (nx / 65535.0f) * (sDisplayW - 1);
            final float pixelY = (ny / 65535.0f) * (sDisplayH - 1);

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
                lastX = pixelX;
                lastY = pixelY;

                if (type == TYPE_UP || type == TYPE_CANCEL) {
                    gestureActive = false;
                }
            } catch (Exception e) {
                System.err.println("inject failed (type=" + type + "): " + e);
            }
        }

        // Every exit above is a break out of the read loop, which happens when
        // the PC goes away - and it can go away between a DOWN and its UP. The
        // device would then be left holding a touch nothing will ever release,
        // which locks whatever was under the pointer. Finish the stroke.
        if (gestureActive) {
            try {
                final long now = SystemClock.uptimeMillis();
                final MotionEvent cancel = MotionEvent.obtain(
                        downTime, now, MotionEvent.ACTION_CANCEL, lastX, lastY, 0);
                cancel.setSource(InputDevice.SOURCE_TOUCHSCREEN);
                ei.inject(cancel, InjectorCore.INJECT_INPUT_EVENT_MODE_ASYNC);
                cancel.recycle();
                System.err.println("client vanished mid-gesture - injected CANCEL");
            } catch (Exception e) {
                System.err.println("cancel-on-disconnect failed: " + e);
            }
        }

        safeClose(client);
    }

    // Map the PC's compact meta flags (bit0 shift, bit1 ctrl, bit2 alt) to the
    // KeyEvent META_* constants the framework expects.
    private static int metaFromFlags(int f) {
        int m = 0;
        if ((f & 0x01) != 0) m |= KeyEvent.META_SHIFT_ON;
        if ((f & 0x02) != 0) m |= KeyEvent.META_CTRL_ON;
        if ((f & 0x04) != 0) m |= KeyEvent.META_ALT_ON;
        return m;
    }

    // Inject a UTF-8 text payload character by character. The virtual keyboard
    // keymap covers the characters getEvents() can produce (ASCII/Latin letters,
    // digits, symbols, punctuation). Characters it cannot produce (e.g. Arabic)
    // are skipped here - full Unicode/Arabic needs the tablet app's clipboard
    // paste path, which is a follow-up and intentionally deferred.
    private static void injectText(byte[] utf8, InjectorCore.EventInjector ei) {
        final String s = new String(utf8, StandardCharsets.UTF_8);
        final KeyCharacterMap kcm = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD);
        int i = 0;
        while (i < s.length()) {
            final int cp = s.codePointAt(i);
            final char[] chars = Character.toChars(cp);
            final KeyEvent[] events = kcm.getEvents(chars);
            if (events == null) {
                System.out.println("TEXT skip unmapped cp=0x" + Integer.toHexString(cp));
            } else {
                for (KeyEvent ev : events) {
                    try {
                        ei.inject(ev, InjectorCore.INJECT_INPUT_EVENT_MODE_ASYNC);
                    } catch (Exception e) {
                        System.err.println("text inject failed: " + e);
                    }
                }
            }
            i += chars.length;
        }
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
