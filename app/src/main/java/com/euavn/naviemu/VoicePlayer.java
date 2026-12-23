package com.euavn.naviemu;

import android.content.Context;
import android.media.AudioManager;
import android.media.MediaPlayer;
import android.media.ToneGenerator;
import android.os.SystemClock;
import android.speech.tts.TextToSpeech;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.Locale;
import java.util.Timer;
import java.util.TimerTask;

/**
 * Stands in for the car's SAFPlayer.exe, which plays recorded phrases by number.
 * Plays voice/XXXXXXXX.wav (or .mp3, .ogg) from the data folder. A phrase without a file
 * is spoken by the phone's text-to-speech voice as far as its meaning is known. When nothing in
 * an announcement can be played or spoken there is a short beep, at most one in five seconds.
 */
class VoicePlayer {
    private static final String TAG = "NaviEmu";

    private final String dataPath;
    private final Timer timer = new Timer("voice");
    private final ArrayDeque<File> queue = new ArrayDeque<>();
    private MediaPlayer player;
    private ToneGenerator tone;

    private TextToSpeech speech;
    private boolean speechReady; // a Korean voice is available
    private long lastBeep;

    VoicePlayer(Context context, String dataPath) {
        this.dataPath = dataPath;
        speech = new TextToSpeech(context.getApplicationContext(), this::speechStarted);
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

    private synchronized void speechStarted(int status) {
        if (speech == null) return;
        int korean = status == TextToSpeech.SUCCESS ? speech.setLanguage(Locale.KOREAN) : status;
        speechReady = status == TextToSpeech.SUCCESS && korean >= TextToSpeech.LANG_AVAILABLE;
        Log.i(TAG, "Voice: text to speech status " + status + ", Korean " + korean
                + ", engine " + speech.getDefaultEngine());
    }

    // 0: stop, 1: the ids of a new announcement follow
    private synchronized void poll() {
        int[] ids = NaviEngine.nativeTakeVoice();
        for (int i = 0; ids != null && i < ids.length; ) {
            int end = i + 1;
            while (end < ids.length && ids[end] != 0 && ids[end] != 1) end++;
            if (ids[i] == 0) silence();
            int from = ids[i] == 0 || ids[i] == 1 ? i + 1 : i;
            if (end > from) announce(Arrays.copyOfRange(ids, from, end));
            i = end;
        }
        if (player == null && !queue.isEmpty()) play(queue.poll());
    }

    private void announce(int[] ids) {
        int files = queue.size();
        for (int id : ids) {
            File file = find(id);
            if (file != null) queue.add(file);
        }
        if (queue.size() > files) return;
        String text = VoicePhrases.sentence(ids);
        Log.i(TAG, "Voice: say \"" + text + "\"" + (speechReady ? "" : " (no Korean voice)"));
        if (speechReady && !text.isEmpty()
                && speech.speak(text, TextToSpeech.QUEUE_ADD, null, "navi") == TextToSpeech.SUCCESS) return;
        long now = SystemClock.elapsedRealtime();
        if (tone != null && now - lastBeep > 5000) {
            lastBeep = now;
            tone.startTone(ToneGenerator.TONE_PROP_BEEP2, 250);
        }
    }

    private void silence() {
        queue.clear();
        stop();
        if (speechReady) speech.stop();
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
        if (speech != null) speech.shutdown();
        speech = null;
        speechReady = false;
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
