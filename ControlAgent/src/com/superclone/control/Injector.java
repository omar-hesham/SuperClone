package com.superclone.control;

import android.os.SystemClock;
import android.view.InputDevice;
import android.view.MotionEvent;

public final class Injector {

    public static void main(String[] args) {
        if (args.length < 3 || !"tap".equals(args[0])) {
            System.err.println("usage: Injector tap <x> <y>");
            System.exit(2);
            return;
        }

        try {
            int x = Integer.parseInt(args[1]);
            int y = Integer.parseInt(args[2]);

            InjectorCore.EventInjector ei = InjectorCore.getEventInjector();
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

    private static void injectTap(InjectorCore.EventInjector ei, int x, int y) throws Exception {
        long now = SystemClock.uptimeMillis();

        MotionEvent down = MotionEvent.obtain(
                now, now, MotionEvent.ACTION_DOWN, x, y, 0);
        down.setSource(InputDevice.SOURCE_TOUCHSCREEN);

        MotionEvent up = MotionEvent.obtain(
                now, now + 1, MotionEvent.ACTION_UP, x, y, 0);
        up.setSource(InputDevice.SOURCE_TOUCHSCREEN);

        ei.inject(down, InjectorCore.INJECT_INPUT_EVENT_MODE_ASYNC);
        Thread.sleep(20);
        ei.inject(up, InjectorCore.INJECT_INPUT_EVENT_MODE_ASYNC);

        down.recycle();
        up.recycle();
    }
}
