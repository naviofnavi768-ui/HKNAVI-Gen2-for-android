package com.euavn.naviemu;

public class NaviEngine {
    static {
        System.loadLibrary("naviemu");
    }

    public static native void nativeInit(String dataPath);
    public static native void nativeStart(String exePath);
    public static native void nativeStop();
    public static native void nativeUpdateGps(double lat, double lon, double alt,
                                               float speed, float bearing, float accuracy,
                                               int satellites, boolean fix);
    public static native void nativeTouchEvent(int action, float x, float y);
    public static native void nativeButtonEvent(int buttonId);
    public static native void nativeGLInit(int width, int height);
    public static native void nativeGLRender();
    public static native String nativeGetStatus();
    public static native boolean nativeHasCrashed();
}
