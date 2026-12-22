package com.euavn.naviemu;

import android.util.Log;

public class NaviEngine {
    private static boolean loaded = false;

    static {
        try {
            System.loadLibrary("naviemu");
            loaded = true;
            Log.i("NaviEmu", "Native library loaded successfully");
        } catch (UnsatisfiedLinkError e) {
            Log.e("NaviEmu", "Failed to load native library: " + e.getMessage(), e);
        }
    }

    public static boolean isLoaded() { return loaded; }

    public static native void nativeInit(String dataPath);
    public static native void nativeStart(String exePath);
    public static native void nativeStop();
    public static native void nativeUpdateGps(double lat, double lon, double alt,
                                               float speed, float bearing, float accuracy,
                                               int satellites, boolean fix);
    public static native void nativeTouchEvent(int action, float x, float y);
    public static native void nativeButtonEvent(int buttonId);
    /** Ids of voice phrases to play, 0 to stop, or null. */
    public static native int[] nativeTakeVoice();
    public static native void nativeGLInit(int width, int height);
    public static native void nativeGLResize(int width, int height);
    public static native void nativeGLRender();
    public static native String nativeGetStatus();
    public static native boolean nativeHasCrashed();
}
