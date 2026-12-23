package com.euavn.naviemu;

import android.content.Context;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.media.ToneGenerator;
import android.os.SystemClock;
import android.speech.tts.TextToSpeech;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.util.Arrays;
import java.util.Locale;
import java.util.Timer;
import java.util.TimerTask;

/**
 * Stands in for the car's SAFPlayer.exe, which plays recorded phrases by number. Uses the car's
 * recordings in DiskA2/map/RG_ADPCM. Without them the phone's text-to-speech voice says the
 * announcements whose meaning is known, and a short beep marks the others.
 */
class VoicePlayer {
    private static final String TAG = "NaviEmu";
    // The program repeats a speeding alert for as long as it lasts
    private static final int ALERT_MS = 1300;

    private final Timer timer = new Timer("voice");
    private final VoiceArchive[] archives = new VoiceArchive[2];
    private volatile Playback playing;
    private ToneGenerator tone;
    private TextToSpeech speech;
    private boolean speechReady; // a Korean voice is available
    private long lastBeep, lastAlert;

    VoicePlayer(Context context, String dataPath) {
        File dir = new File(dataPath, "DiskA2/map/RG_ADPCM");
        String[] names = {"general", "unique"};
        for (int i = 0; i < 2; i++) {
            try {
                archives[i] = new VoiceArchive(dir, names[i]);
                Log.i(TAG, "Voice: " + names[i] + " has " + archives[i].count() + " phrases");
            } catch (IOException e) {
                Log.w(TAG, "Voice: no " + names[i] + " recordings: " + e.getMessage());
            }
        }
        if (archives[0] == null) {
            String[] files = dir.list();
            Log.w(TAG, "Voice: " + dir + ": " + (files == null ? "no such folder" : Arrays.toString(files)));
        }
        try {
            tone = new ToneGenerator(AudioManager.STREAM_MUSIC, 80);
        } catch (RuntimeException e) {
            Log.w(TAG, "No tone generator", e);
        }
        speech = new TextToSpeech(context.getApplicationContext(), this::speechStarted);
        timer.schedule(new TimerTask() {
            @Override
            public void run() { poll(); }
        }, 1000, 50);
    }

    private synchronized void speechStarted(int status) {
        if (speech == null) return;
        int korean = status == TextToSpeech.SUCCESS ? speech.setLanguage(Locale.KOREAN) : status;
        speechReady = status == TextToSpeech.SUCCESS && korean >= TextToSpeech.LANG_AVAILABLE;
        Log.i(TAG, "Voice: text to speech status " + status + ", Korean " + korean);
    }

    // 0: stop. 1, header, number of phrases, then archive and id of each: play.
    private synchronized void poll() {
        Playback p = playing;
        long now = SystemClock.elapsedRealtime();
        if (p != null && p.alert && now - lastAlert > ALERT_MS) p.stopPlaying();

        int[] m = NaviEngine.nativeTakeVoice();
        for (int i = 0; m != null && i < m.length; ) {
            if (m[i] != 1) { silence(); i++; continue; }
            int header = m[i + 1], count = m[i + 2];
            int[] from = new int[count], ids = new int[count];
            for (int k = 0; k < count; k++) { from[k] = m[i + 3 + k * 2] & 1; ids[k] = m[i + 4 + k * 2]; }
            i += 3 + count * 2;
            announce(header & 7, (header & 0x100) != 0, from, ids);
        }
    }

    private void announce(int priority, boolean alert, int[] from, int[] ids) {
        long now = SystemClock.elapsedRealtime();
        Playback old = playing;
        if (old != null && old.priority > priority) return;
        boolean repeated = alert && now - lastAlert <= ALERT_MS;
        if (alert) lastAlert = now;
        if (repeated && (old == null || old.alert)) return;

        ByteArrayOutputStream sound = new ByteArrayOutputStream();
        for (int i = 0; i < ids.length; i++) {
            VoiceArchive archive = archives[from[i]];
            if (archive == null) continue;
            try {
                if (!archive.read(ids[i], sound))
                    Log.w(TAG, String.format("Voice: phrase %08X is not in archive %d", ids[i], from[i]));
            } catch (IOException e) {
                Log.w(TAG, String.format("Voice: phrase %08X: ", ids[i]) + e.getMessage());
            }
        }
        if (old != null) old.stopPlaying();
        if (sound.size() > 0) {
            if (speechReady) speech.stop();
            playing = new Playback(sound.toByteArray(), priority, alert);
            playing.start();
            return;
        }

        String text = VoicePhrases.sentence(ids);
        Log.i(TAG, "Voice: say \"" + text + "\"" + (speechReady ? "" : " (no Korean voice)"));
        if (speechReady && !text.isEmpty()
                && speech.speak(text, TextToSpeech.QUEUE_ADD, null, "navi") == TextToSpeech.SUCCESS) return;
        if (tone != null && now - lastBeep > 5000) {
            lastBeep = now;
            tone.startTone(ToneGenerator.TONE_PROP_BEEP2, 250);
        }
    }

    private void silence() {
        Playback p = playing;
        if (p != null) p.stopPlaying();
        playing = null;
        lastAlert = 0;
        if (speechReady) speech.stop();
    }

    synchronized void close() {
        timer.cancel();
        silence();
        for (VoiceArchive a : archives) if (a != null) a.close();
        if (speech != null) speech.shutdown();
        speech = null;
        speechReady = false;
        if (tone != null) tone.release();
        tone = null;
    }

    /** One announcement being played. An alert starts over until it is stopped. */
    private class Playback extends Thread {
        final int priority;
        final boolean alert;
        private final byte[] sound;
        private volatile boolean stopped;

        Playback(byte[] sound, int priority, boolean alert) {
            super("voice-play");
            this.sound = sound;
            this.priority = priority;
            this.alert = alert;
        }

        void stopPlaying() { stopped = true; }

        @Override
        public void run() {
            AudioTrack track = null;
            try {
                int buffer = Math.max(16384, AudioTrack.getMinBufferSize(VoiceArchive.RATE,
                        AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT));
                track = new AudioTrack(AudioManager.STREAM_MUSIC, VoiceArchive.RATE,
                        AudioFormat.CHANNEL_OUT_MONO, AudioFormat.ENCODING_PCM_16BIT, buffer, AudioTrack.MODE_STREAM);
                track.play();
                int frames = 0;
                do {
                    for (int at = 0; at < sound.length && !stopped; ) {
                        int n = track.write(sound, at, Math.min(4096, sound.length - at));
                        if (n <= 0) throw new IllegalStateException("write: " + n);
                        at += n;
                        frames += n / 2;
                    }
                } while (alert && !stopped);
                // Wait for the rest in the buffer; short sounds start only with stop()
                if (!stopped) track.stop();
                long end = SystemClock.elapsedRealtime() + buffer * 500L / VoiceArchive.RATE + 300;
                while (!stopped && track.getPlaybackHeadPosition() < frames && SystemClock.elapsedRealtime() < end)
                    SystemClock.sleep(20);
            } catch (RuntimeException e) {
                Log.w(TAG, "Voice: cannot play", e);
            } finally {
                if (track != null) track.release();
                synchronized (VoicePlayer.this) { if (playing == this) playing = null; }
            }
        }
    }
}
