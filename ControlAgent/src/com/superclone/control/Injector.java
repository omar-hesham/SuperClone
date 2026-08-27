package com.superclone.control;

import android.os.SystemClock;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.lang.reflect.Method;

public final class Injector {

    private static final int INJECT_INPUT_EVENT_MODE_ASYNC = 0;

    public static void main(String[] args) {
        if (args.length < 3 || !"tap".equals(args[0])) {
            System.err.println("usage: Injector tap <x> <y>");
            System.exit(2);
            return;
        }

        try {
            int x = Integer.parseInt(args[1]);
            int y = Integer.parseInt(args[2]);

            EventInjector ei = getEventInjector();
            if (ei == null) {
                System.err.println("FAILED to obtain an input injector");
                System.exit(3);
                return;
            }

            injectTap(ei, x, y);

            System.out.println("INJECTED tap " + x + " " + y);
            System.exit(0);
        } catch (Exception e) {
            e.printStackTrace(System.err);
            System.exit(1);
        }
    }

    private interface EventInjector {
        boolean inject(InputEvent event, int mode) throws Exception;
    }

    private static EventInjector getEventInjector() {
        // Primary path (scrcpy-proven): hidden static InputManager.getInstance().
        try {
            Class<?> imClass = Class.forName("android.hardware.input.InputManager");
            Method getInstance = imClass.getDeclaredMethod("getInstance");
            getInstance.setAccessible(true);
            final Object im = getInstance.invoke(null);
            if (im != null) {
                final Method inject = imClass.getMethod(
                        "injectInputEvent", InputEvent.class, int.class);
                inject.setAccessible(true);
                return new EventInjector() {
                    public boolean inject(InputEvent event, int mode) throws Exception {
                        Object r = inject.invoke(im, event, mode);
                        return Boolean.TRUE.equals(r);
                    }
                };
            }
        } catch (Exception e) {
            System.err.println("InputManager.getInstance() path failed: " + e);
        }

        // Fallback: reflect IInputManager via ServiceManager.getService("input").
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Method getService = sm.getDeclaredMethod("getService", String.class);
            Object binder = getService.invoke(null, "input");

            Class<?> stub = Class.forName("android.hardware.input.IInputManager$Stub");
            Method asInterface = stub.getMethod("asInterface", android.os.IBinder.class);
            final Object iInputManager = asInterface.invoke(null, binder);

            Class<?> iim = Class.forName("android.hardware.input.IInputManager");
            final Method inject = iim.getMethod(
                    "injectInputEvent", InputEvent.class, int.class);
            inject.setAccessible(true);
            return new EventInjector() {
                public boolean inject(InputEvent event, int mode) throws Exception {
                    Object r = inject.invoke(iInputManager, event, mode);
                    return Boolean.TRUE.equals(r);
                }
            };
        } catch (Exception e) {
            System.err.println("ServiceManager fallback failed: " + e);
            return null;
        }
    }

    private static void injectTap(EventInjector ei, int x, int y) throws Exception {
        long now = SystemClock.uptimeMillis();

        MotionEvent down = MotionEvent.obtain(
                now, now, MotionEvent.ACTION_DOWN, x, y, 0);
        down.setSource(InputDevice.SOURCE_TOUCHSCREEN);

        MotionEvent up = MotionEvent.obtain(
                now, now + 1, MotionEvent.ACTION_UP, x, y, 0);
        up.setSource(InputDevice.SOURCE_TOUCHSCREEN);

        ei.inject(down, INJECT_INPUT_EVENT_MODE_ASYNC);
        Thread.sleep(20);
        ei.inject(up, INJECT_INPUT_EVENT_MODE_ASYNC);

        down.recycle();
        up.recycle();
    }
}
