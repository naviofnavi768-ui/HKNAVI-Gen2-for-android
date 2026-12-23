package com.euavn.naviemu;

/**
 * Turns the ids of recorded phrases into a Korean sentence for the phone's own voice.
 * Holds only the ids whose meaning follows from the program's code. In particular the program
 * does not say which turn ids are left and which are right, so the sentence sends the driver to
 * the arrow on the screen instead.
 */
class VoicePhrases {
    private static final int[] SPEEDS = {30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 20};

    private final StringBuilder text = new StringBuilder();
    private int number, tenths;
    private boolean ahead, hasNumber;

    /** The sentence for one announcement, or "" when none of its ids is known. */
    static String sentence(int[] ids) {
        VoicePhrases p = new VoicePhrases();
        for (int id : ids) p.add(id);
        return p.text.toString();
    }

    private void add(int id) {
        if (id == 0x1B001000) { // a distance follows
            ahead = true;
            hasNumber = false;
            number = tenths = 0;
        } else if (id == 0x1B001001) {
            say("잠시 후");
        } else if (id >= 0x1B001121 && id <= 0x1B001129) {
            count((id & 0xF) * 100);
        } else if (id >= 0x1B001211 && id <= 0x1B001219) {
            count((id & 0xF) * 10);
        } else if (id >= 0x1B001201 && id <= 0x1B001209) {
            count(id & 0xF);
        } else if (id >= 0x1B001241 && id <= 0x1B001249) {
            tenths = id & 0xF;
        } else if (id == 0x1B001020 || id == 0x1B001021 || id == 0x1B001032 || id == 0x1B001036) {
            distance("미터");
        } else if (id == 0x1B001030 || id == 0x1B001031 || id == 0x1B001033 || id == 0x1B001037 || id == 0x1B001039) {
            distance("킬로미터");
        } else if (id == 0x1B000800 || id == 0x1B000820) {
            say("유턴입니다");
        } else if (id == 0x1B000809 || id == 0x1B000829) {
            say("직진입니다");
        } else if (id >= 0x1B000801 && id <= 0x1B000807 || id >= 0x1B000821 && id <= 0x1B000827) {
            say("화면의 화살표 방향으로 이동하세요");
        } else if (id >= 0x1B0C0500 && id <= 0x1B0C050D) {
            limit(SPEEDS[id & 0xF]);
        } else if (id >= 0x1BC00134 && id <= 0x1BC00139) {
            limit(30 + (id - 0x1BC00134) * 10);
        } else if (id >= 0x1BC00140 && id <= 0x1BC00146) {
            limit(90 + (id - 0x1BC00140) * 10);
        } else if (id == 0x1BC0014A) {
            limit(20);
        }
    }

    private void count(int n) {
        number += n;
        hasNumber = true;
    }

    private void distance(String unit) {
        if (hasNumber || tenths > 0) {
            String n = tenths > 0 ? number + "." + tenths : String.valueOf(number);
            say(n + unit + (ahead ? " 앞" : ""));
        }
        number = tenths = 0;
        ahead = hasNumber = false;
    }

    private void limit(int speed) {
        say("제한속도 " + speed + "킬로미터");
    }

    private void say(String s) {
        if (text.indexOf(s) >= 0) return;
        if (text.length() > 0) text.append(", ");
        text.append(s);
    }
}
