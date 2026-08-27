package com.superclone.control;

import android.view.InputEvent;

import java.lang.reflect.Method;

/**
 * Shared injection core. Holds the single reflection-based EventInjector so that
 * both the standalone {@link Injector} (tap test) and the persistent {@link Server}
 * (K1 socket stream) reuse the exact same InputManager path without duplicating
 * the reflection.
 */
public final class InjectorCore {

    public static final int INJECT_INPUT_EVENT_MODE_ASYNC = 0;

    public interface EventInjector {
        boolean inject(InputEvent event, int mode) throws Exception;
    }

    private InjectorCore() {}

    public static EventInjector getEventInjector() {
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
}
