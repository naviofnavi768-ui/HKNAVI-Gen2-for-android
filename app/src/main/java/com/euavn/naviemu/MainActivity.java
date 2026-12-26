package com.euavn.naviemu;

import android.Manifest;
import android.app.Activity;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Point;
import android.location.GnssStatus;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.opengl.GLSurfaceView;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.util.Log;
import android.view.Display;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.core.app.ActivityCompat;

import java.io.File;
import java.util.Timer;
import java.util.TimerTask;

import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

public class MainActivity extends Activity implements LocationListener {
    private static final String TAG = "NaviEmu";
    private static final int PERM_REQUEST = 1001;

    private GLSurfaceView glSurface;
    private TextView statusText;
    private LocationManager locationManager;
    private String dataPath;
    private int satelliteCount = 0;
    private Timer statusTimer;
    private VoicePlayer voicePlayer;
    private volatile String gpsStatus = "GPS: 신호 기다리는 중";
    private long lastGpsFix = 0;
    private long keepStatusUntil = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        // Fullscreen immersive
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        useFastestDisplayMode();
        hideSystemUI();

        setContentView(R.layout.activity_main);
        final View splash = findViewById(R.id.splash);
        splash.postDelayed(() -> splash.animate().alpha(0f).setDuration(500)
                .withEndAction(() -> splash.setVisibility(View.GONE)), 2000);

        statusText = findViewById(R.id.status_text);
        glSurface = findViewById(R.id.gl_surface);

        // Setup OpenGL ES 2.0
        glSurface.setEGLContextClientVersion(2);
        glSurface.setRenderer(new NaviRenderer());
        glSurface.setRenderMode(GLSurfaceView.RENDERMODE_CONTINUOUSLY);

        // Touch handling
        glSurface.setOnTouchListener((v, event) -> {
            float scaleX = 800f / v.getWidth();
            float scaleY = 480f / v.getHeight();
            float x = event.getX() * scaleX;
            float y = event.getY() * scaleY;
            NaviEngine.nativeTouchEvent(event.getAction(), x, y);
            return true;
        });

        // Buttons
        setupButtons();
        applyOrientation(getResources().getConfiguration().orientation);

        // Find data directory
        dataPath = findDataPath();
        statusText.setText("Data: " + dataPath);

        // Request permissions
        requestPermissions();
    }

    /** Phones with a 90 or 120 Hz display often run apps at 60 Hz unless asked. */
    private void useFastestDisplayMode() {
        Display display = getWindowManager().getDefaultDisplay();
        Display.Mode best = display.getMode();
        for (Display.Mode mode : display.getSupportedModes()) {
            if (mode.getPhysicalWidth() == best.getPhysicalWidth()
                    && mode.getPhysicalHeight() == best.getPhysicalHeight()
                    && mode.getRefreshRate() > best.getRefreshRate()) best = mode;
        }
        WindowManager.LayoutParams params = getWindow().getAttributes();
        params.preferredDisplayModeId = best.getModeId();
        getWindow().setAttributes(params);
        Log.i("NaviEmu", "Display: " + best.getRefreshRate() + " Hz");
    }

    private void setupButtons() {
        Button btnCurrent = findViewById(R.id.btn_current);
        Button btnDest = findViewById(R.id.btn_dest);
        Button btnMenu = findViewById(R.id.btn_menu);

        btnCurrent.setOnClickListener(v -> NaviEngine.nativeButtonEvent(0x10015));
        btnDest.setOnClickListener(v -> NaviEngine.nativeButtonEvent(0x10016));
        btnMenu.setOnClickListener(v -> NaviEngine.nativeButtonEvent(0x10017));

        Button btnLog = findViewById(R.id.btn_log);
        btnLog.setOnClickListener(v -> new Thread(() -> {
            String saved = saveLog("naviemu_log.txt");
            runOnUiThread(() -> {
                keepStatusUntil = System.currentTimeMillis() + 5000;
                statusText.setText(saved != null ? "로그 저장됨: " + saved : "로그 저장 실패");
            });
        }).start());

        Button btnRotate = findViewById(R.id.btn_rotate);
        applyRotation(btnRotate, getPreferences(MODE_PRIVATE).getInt("rotation", 0));
        btnRotate.setOnClickListener(v -> {
            int next = (getPreferences(MODE_PRIVATE).getInt("rotation", 0) + 1) % 3;
            getPreferences(MODE_PRIVATE).edit().putInt("rotation", next).apply();
            applyRotation(btnRotate, next);
        });

        // Show button bar
        findViewById(R.id.button_bar).setVisibility(View.VISIBLE);
    }

    private void applyRotation(Button button, int mode) {
        final String[] names = {"회전:자동", "회전:가로", "회전:세로"};
        final int[] orientations = {
            ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR,
            ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE,
            ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT,
        };
        button.setText(names[mode]);
        setRequestedOrientation(orientations[mode]);
    }

    // The activity handles rotation itself: recreating it would restart the navigation program
    @Override
    public void onConfigurationChanged(Configuration config) {
        super.onConfigurationChanged(config);
        applyOrientation(config.orientation);
        hideSystemUI();
    }

    private void applyOrientation(int orientation) {
        final boolean portrait = orientation == Configuration.ORIENTATION_PORTRAIT;
        final int match = ViewGroup.LayoutParams.MATCH_PARENT;
        final float density = getResources().getDisplayMetrics().density;
        LinearLayout root = findViewById(R.id.root);
        LinearLayout bar = findViewById(R.id.button_bar);
        root.setOrientation(portrait ? LinearLayout.VERTICAL : LinearLayout.HORIZONTAL);
        if (portrait) {
            // Full width in the navigation screen's own shape, large buttons in the rest
            Point real = new Point();
            getWindowManager().getDefaultDisplay().getRealSize(real);
            glSurface.setLayoutParams(new LinearLayout.LayoutParams(match, Math.min(real.x, real.y) * 480 / 800));
            bar.setLayoutParams(new LinearLayout.LayoutParams(match, 0, 1));
        } else {
            glSurface.setLayoutParams(new LinearLayout.LayoutParams(0, match, 1));
            bar.setLayoutParams(new LinearLayout.LayoutParams((int) (92 * density), match));
        }
    }

    // Apps may read their own logcat without any permission or PC.
    private synchronized String saveLog(String fileName) {
        String[] dirs = {
            dataPath,
            Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS).getPath(),
            String.valueOf(getExternalFilesDir(null)),
        };
        for (String dir : dirs) {
            if (dir == null) continue;
            File out = new File(dir, fileName);
            out.delete(); // logcat -f appends
            try {
                Process p = Runtime.getRuntime().exec(new String[]{
                    "logcat", "-d", "-v", "time", "-f", out.getAbsolutePath()});
                p.waitFor();
                if (out.exists() && out.length() > 0) return out.getAbsolutePath();
            } catch (Exception e) {
                Log.w(TAG, "Log save failed at " + dir, e);
            }
        }
        return null;
    }

    private String findDataPath() {
        // Look for EUAVN data in common locations
        String[] candidates = {
            Environment.getExternalStorageDirectory() + "/euavn",
            Environment.getExternalStorageDirectory() + "/Download/euavn",
            Environment.getExternalStorageDirectory() + "/WinCENav",
            getExternalFilesDir(null) + "/euavn",
        };

        for (String path : candidates) {
            File dir = new File(path);
            if (dir.exists() && new File(dir, "DiskA").exists()) {
                return path;
            }
        }

        // Default - user needs to create this
        String defaultPath = Environment.getExternalStorageDirectory() + "/euavn";
        new File(defaultPath).mkdirs();
        new File(defaultPath + "/DiskA/Application/Navi").mkdirs();
        new File(defaultPath + "/DiskA/Shared").mkdirs();
        new File(defaultPath + "/DiskA2").mkdirs();
        new File(defaultPath + "/DiskA3").mkdirs();
        new File(defaultPath + "/USER/System/Data").mkdirs();
        return defaultPath;
    }

    private void requestPermissions() {
        String[] perms = {
            Manifest.permission.ACCESS_FINE_LOCATION,
            Manifest.permission.READ_EXTERNAL_STORAGE,
        };

        boolean needRequest = false;
        for (String p : perms) {
            if (checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) {
                needRequest = true;
                break;
            }
        }

        if (needRequest) {
            ActivityCompat.requestPermissions(this, perms, PERM_REQUEST);
        } else {
            initEngine();
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        if (requestCode == PERM_REQUEST) {
            initEngine();
        }
    }

    private void initEngine() {
        if (!NaviEngine.isLoaded()) {
            statusText.setText("FATAL: Native library failed to load. Check logcat.");
            Log.e(TAG, "Cannot init engine - native lib not loaded");
            return;
        }
        Log.i(TAG, "Initializing engine with path: " + dataPath);

        NaviEngine.nativeInit(dataPath);

        // Start GPS
        startGps();

        // Find and start the navigation executable
        String exePath = findNaviExe();
        if (exePath != null) {
            statusText.setText("Starting: " + exePath);
            NaviEngine.nativeStart(exePath);
            voicePlayer = new VoicePlayer(this, dataPath);
            startStatusPolling();
        } else {
            statusText.setText("Put navi files in: " + dataPath + "/DiskA/");
        }
    }

    private void startStatusPolling() {
        statusTimer = new Timer();
        statusTimer.scheduleAtFixedRate(new TimerTask() {
            @Override
            public void run() {
                String status = NaviEngine.nativeGetStatus();
                runOnUiThread(() -> {
                    // A saved-log message stays for a while
                    if (System.currentTimeMillis() < keepStatusUntil) return;
                    statusText.setText(gpsStatus + (status == null || status.startsWith("Running") ? "" : "\n" + status));
                });
            }
        }, 1000, 1000);

        statusTimer.scheduleAtFixedRate(new TimerTask() {
            @Override
            public void run() {
                saveLog("naviemu_log.txt");
            }
        }, 5000, 30000); // copying the whole log is slow, so not too often
    }

    private String findNaviExe() {
        // Look for navigation executable per speednavi.ini config
        String[] candidates = {
            dataPath + "/DiskA/Application/Navi/HGdNavi.exe",
            dataPath + "/DiskA/Application/Navi/Scratchy.exe",
            dataPath + "/DiskA/windows/MyShell.exe",
        };

        for (String path : candidates) {
            if (new File(path).exists()) {
                return path;
            }
        }
        return null;
    }

    private void startGps() {
        locationManager = (LocationManager) getSystemService(LOCATION_SERVICE);
        if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                == PackageManager.PERMISSION_GRANTED) {
            // The network position is rough but works indoors; it only fills in until GPS has a fix
            Location last = null;
            for (String provider : new String[]{LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER}) {
                try {
                    Location known = locationManager.getLastKnownLocation(provider);
                    if (known != null && (last == null || known.getTime() > last.getTime())) last = known;
                    locationManager.requestLocationUpdates(provider, 1000, 0, this);
                    Log.i(TAG, "Location provider " + provider + " enabled=" + locationManager.isProviderEnabled(provider));
                } catch (Exception e) {
                    Log.w(TAG, "No location provider " + provider, e);
                }
            }
            if (last != null) sendLocation(last);
            if (!locationManager.isProviderEnabled(LocationManager.GPS_PROVIDER))
                gpsStatus = "GPS: 휴대폰 위치 기능이 꺼져 있음";

            // Track satellite count
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.N) {
                locationManager.registerGnssStatusCallback(new GnssStatus.Callback() {
                    @Override
                    public void onSatelliteStatusChanged(GnssStatus status) {
                        int used = 0;
                        for (int i = 0; i < status.getSatelliteCount(); i++) {
                            if (status.usedInFix(i)) used++;
                        }
                        satelliteCount = used;
                    }
                });
            }

            Log.i(TAG, "GPS started");
        } else {
            gpsStatus = "GPS: 위치 권한이 없음";
            Log.w(TAG, "No location permission");
        }
    }

    @Override
    public void onLocationChanged(Location loc) {
        final long now = System.currentTimeMillis();
        final boolean gps = LocationManager.GPS_PROVIDER.equals(loc.getProvider());
        if (gps) lastGpsFix = now;
        else if (now - lastGpsFix < 10000) return;
        sendLocation(loc);
        gpsStatus = String.format("%s: %.5f, %.5f\n%.0f km/h 위성 %d", gps ? "GPS" : "대략 위치",
            loc.getLatitude(), loc.getLongitude(), loc.getSpeed() * 3.6f, satelliteCount);
    }

    private void sendLocation(Location loc) {
        NaviEngine.nativeUpdateGps(
            loc.getLatitude(), loc.getLongitude(), loc.getAltitude(),
            loc.getSpeed(), loc.getBearing(), loc.getAccuracy(),
            satelliteCount, true
        );
    }

    // The base class has no body for this on older versions of Android
    @Override
    public void onStatusChanged(String provider, int status, Bundle extras) {}

    @Override
    public void onProviderEnabled(String provider) {}
    @Override
    public void onProviderDisabled(String provider) {}

    private void hideSystemUI() {
        getWindow().getDecorView().setSystemUiVisibility(
            View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
            | View.SYSTEM_UI_FLAG_FULLSCREEN
            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
        );
    }

    @Override
    protected void onResume() {
        super.onResume();
        glSurface.onResume();
        hideSystemUI();
    }

    @Override
    protected void onPause() {
        super.onPause();
        glSurface.onPause();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        if (statusTimer != null) statusTimer.cancel();
        if (voicePlayer != null) voicePlayer.close();
        if (locationManager != null) locationManager.removeUpdates(this);
        NaviEngine.nativeStop();
    }

    private class NaviRenderer implements GLSurfaceView.Renderer {
        @Override
        public void onSurfaceCreated(GL10 gl, EGLConfig config) {
            NaviEngine.nativeGLInit(800, 480);
        }

        @Override
        public void onSurfaceChanged(GL10 gl, int width, int height) {
            NaviEngine.nativeGLResize(width, height);
        }

        @Override
        public void onDrawFrame(GL10 gl) {
            NaviEngine.nativeGLRender();
        }
    }
}
