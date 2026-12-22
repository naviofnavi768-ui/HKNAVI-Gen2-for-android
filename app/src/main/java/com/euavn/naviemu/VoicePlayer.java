package com.euavn.naviemu;

import android.media.AudioManager;
import android.media.MediaPlayer;
import android.media.ToneGenerator;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.util.ArrayDeque;
import java.util.Timer;
import java.util.TimerTask;

/**
 * Stands in for the car's SAFPlayer.exe, which plays recorded phrases by number.
 * Plays voice/XXXXXXXX.wav (or .mp3, .ogg) from the data folder. A phrase without a file
 * becomes one short beep per announcement, so that at least the moment can be heard.
 */
class VoicePlayer {
    private static final String TAG = "NaviEmu";

    private final String dataPath;
    private final Timer timer = new Timer("voice");
    private final ArrayDeque<File> queue = new ArrayDeque<>();
    private MediaPlayer player;
    private ToneGenerator tone;

    VoicePlayer(String dataPath) {
        this.dataPath = dataPath;
        try {
            tone = new ToneGenerator(AudioManager.STREAM_MUSIC, 80);
        } catch (RuntimeException e) {
            Log.w(TAG, "No tone generator", e);
        }
        timer.schedule(new TimerTask() {
            @Override
            public void run() { listVoiceFiles(); }
        }, 3000);
        timer.schedule(new TimerTask() {
            @Override
            public void run() { poll(); }
        }, 1000, 100);
    }

    private synchronized void poll() {
        int[] ids = NaviEngine.nativeTakeVoice();
        if (ids != null) {
            boolean missing = false;
            for (int id : ids) {
                if (id == 0) { queue.clear(); stop(); missing = false; continue; }
                File file = find(id);
                if (file != null) queue.add(file);
                else missing = true;
            }
            if (missing && tone != null) tone.startTone(ToneGenerator.TONE_PROP_BEEP2, 250);
        }
        if (player == null && !queue.isEmpty()) play(queue.poll());
    }

    private File find(int id) {
        for (String ext : new String[]{".wav", ".mp3", ".ogg"}) {
            File file = new File(dataPath, "voice/" + String.format("%08X", id) + ext);
            if (file.exists()) return file;
        }
        return null;
    }

    private void play(File file) {
        try {
            player = new MediaPlayer();
            player.setAudioStreamType(AudioManager.STREAM_MUSIC);
            player.setOnCompletionListener(p -> finished());
            player.setOnErrorListener((p, what, extra) -> { finished(); return true; });
            player.setDataSource(file.getPath());
            player.prepare();
            player.start();
        } catch (Exception e) {
            Log.w(TAG, "Cannot play " + file, e);
            stop();
        }
    }

    private synchronized void finished() {
        stop();
        if (!queue.isEmpty()) play(queue.poll());
    }

    private void stop() {
        if (player != null) player.release();
        player = null;
    }

    synchronized void close() {
        timer.cancel();
        stop();
        if (tone != null) tone.release();
        tone = null;
    }

    // Writes to the log which files may hold the recorded phrases, to find out their format
    private void listVoiceFiles() {
        int[] left = {150};
        list(new File(dataPath), 0, false, left);
    }

    private void list(File dir, int depth, boolean all, int[] left) {
        File[] files = dir.listFiles();
        if (files == null || depth > 7) return;
        for (File f : files) {
            if (left[0] <= 0) return;
            String name = f.getName().toLowerCase();
            boolean match = all || name.matches(".*(saf|voice|sound|guid|speech|tts).*|.*[.](wav|pcm|snd|adp|mp3|ogg)");
            if (f.isDirectory()) {
                list(f, depth + 1, match, left);
            } else if (match) {
                left[0]--;
                StringBuilder head = new StringBuilder();
                try (FileInputStream in = new FileInputStream(f)) {
                    byte[] b = new byte[16];
                    int n = in.read(b);
                    for (int i = 0; i < n; i++) head.append(String.format("%02X ", b[i]));
                } catch (Exception e) {
                    head.append(e.getMessage());
                }
                Log.i(TAG, "Voice file? " + f.getPath() + " " + f.length() + " bytes: " + head);
            }
        }
    }
}
