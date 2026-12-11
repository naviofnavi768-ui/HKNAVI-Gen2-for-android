# EUAVN WinCE Navigation Emulator for Android

Hyundai/Kia 2nd Gen Standard Navigation (WinCE 6.0) emulator for Android.

## Architecture
- **PE Loader**: Loads WinCE ARM PE executables directly on Android ARM
- **COREDLL Emulation**: WinCE API → Android API translation layer
- **GPS Bridge**: Android LocationManager → NMEA (GPRMC/GPGGA) on virtual COM1
- **Virtual FS**: WinCE paths (\DiskA\) → Android storage (/sdcard/euavn/)
- **OpenGL ES**: Passthrough from WinCE GLES to Android GLES2

## Setup
1. Build the APK with Android Studio or command line
2. Create folder: /sdcard/euavn/DiskA/
3. Copy the unpacked firmware filesystem into DiskA/
4. Ensure DiskA/Application/Navi/HGdNavi.exe exists
5. Launch the app

## Folder Structure
```
/sdcard/euavn/
├── DiskA/
│   ├── Application/
│   │   └── Navi/
│   │       └── HGdNavi.exe  (main navigation executable)
│   ├── Shared/               (shared DLLs)
│   └── windows/              (WinCE system files)
├── DiskA2/
├── DiskA3/
└── USER/
    └── System/Data/
```

## GPS
Android GPS is automatically bridged to the WinCE navigation via NMEA protocol.
The app generates GPRMC and GPGGA sentences from Android LocationManager updates.

## Building
```bash
./gradlew assembleDebug
# APK at: app/build/outputs/apk/debug/app-debug.apk
```
