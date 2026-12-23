package com.euavn.naviemu;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The car's recorded phrases, in the format SAFPlayer.exe reads. NAME.sah.le is a list of
 * (id, offset, size), sorted by id. At that place in NAME.saf there is the text "SPADPCM_001",
 * the data size, the number of 4-bit codes and the number of samples, then IMA ADPCM codes,
 * high half of each byte first. The sound is 44100 Hz mono.
 */
class VoiceArchive {
    static final int RATE = 44100;
    private static final String MARKER = "SPADPCM_001";
    private static final int HEADER = 23;

    private static final int[] INDEX = {-1, -1, -1, -1, 2, 4, 6, 8};
    private static final int[] STEP = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
        88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598,
        658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
        3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289,
        16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

    private final ByteBuffer list;
    private final RandomAccessFile data;

    VoiceArchive(File dir, String name) throws IOException {
        try (RandomAccessFile in = new RandomAccessFile(new File(dir, name + ".sah.le"), "r")) {
            if (in.length() > 1 << 24 || in.length() % 12 != 0) throw new IOException("bad list size " + in.length());
            byte[] b = new byte[(int) in.length()];
            in.readFully(b);
            list = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN);
        }
        data = new RandomAccessFile(new File(dir, name + ".saf"), "r");
    }

    int count() { return list.capacity() / 12; }

    /** Adds the phrase as 16-bit little endian samples. False if there is no such phrase. */
    boolean read(int id, ByteArrayOutputStream out) throws IOException {
        int at = find(id);
        if (at < 0) return false;
        int size = list.getInt(at + 8);
        if (size < HEADER || size > 1 << 24) throw new IOException("bad phrase size " + size);
        byte[] b = new byte[size];
        data.seek(list.getInt(at + 4) & 0xFFFFFFFFL);
        data.readFully(b);
        if (!new String(b, 0, MARKER.length(), "US-ASCII").equals(MARKER)) throw new IOException("no ADPCM marker");
        int codes = Math.min(ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).getInt(15), (size - HEADER) * 2);

        byte[] pcm = new byte[Math.max(codes, 0) * 2];
        int value = 0, index = 0;
        for (int i = 0; i < codes; i++) {
            int code = b[HEADER + i / 2] >> (i % 2 == 0 ? 4 : 0) & 0xF;
            int step = STEP[index];
            int diff = step >> 3;
            if ((code & 4) != 0) diff += step;
            if ((code & 2) != 0) diff += step >> 1;
            if ((code & 1) != 0) diff += step >> 2;
            value = Math.max(-32765, Math.min(32765, (code & 8) != 0 ? value - diff : value + diff));
            index = Math.max(0, Math.min(88, index + INDEX[code & 7]));
            pcm[i * 2] = (byte) value;
            pcm[i * 2 + 1] = (byte) (value >> 8);
        }
        out.write(pcm, 0, pcm.length);
        return true;
    }

    private int find(int id) {
        int low = 0, high = count() - 1;
        while (low <= high) {
            int mid = (low + high) / 2, d = Integer.compare(list.getInt(mid * 12) ^ 0x80000000, id ^ 0x80000000);
            if (d == 0) return mid * 12;
            if (d < 0) low = mid + 1; else high = mid - 1;
        }
        return -1;
    }

    void close() {
        try { data.close(); } catch (IOException ignored) { }
    }
}
