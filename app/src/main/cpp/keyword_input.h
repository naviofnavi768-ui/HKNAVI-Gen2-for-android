#pragma once
// Text typed on the destination keyboard, composed the way MNSearch_DLL.dll is asked to do it:
// jamo keys (U+3131..U+3163) join into syllables, any other character is taken as it is.
#include <string>

class KeywordInput {
public:
    static constexpr size_t kMax = 16;       // the program refuses keys beyond this length
    static constexpr char16_t kNext = 0x2192; // the "→" key: finish the current syllable

    // The text before the last key, to tell a cleared text field from a continued one
    const std::u16string& before() const { return before_; }

    void key(char16_t c) {
        before_ = text();
        keys_ += c;
        if (text().size() > kMax) keys_.pop_back();
    }
    void erase() {
        while (!keys_.empty() && keys_.back() == kNext) keys_.pop_back();
        if (!keys_.empty()) keys_.pop_back();
    }
    void set(const std::u16string& s) { keys_ = s.substr(0, kMax); before_.clear(); }
    void keepLastKey() {
        if (keys_.size() > 1) keys_.erase(0, keys_.size() - 1);
        before_.clear();
    }

    std::u16string text() const {
        static constexpr char16_t kLead[] = u"ㄱㄲㄴㄷㄸㄹㅁㅂㅃㅅㅆㅇㅈㅉㅊㅋㅌㅍㅎ";
        static constexpr char16_t kTail[] = u"ㄱㄲㄳㄴㄵㄶㄷㄹㄺㄻㄼㄽㄾㄿㅀㅁㅂㅄㅅㅆㅇㅈㅊㅋㅌㅍㅎ";
        auto index = [](const char16_t* set, char16_t c) {
            for (int i = 0; set[i]; i++) if (set[i] == c) return i;
            return -1;
        };
        auto vowel = [](char16_t c) { return c >= 0x314F && c <= 0x3163; };
        std::u16string out;
        char16_t l = 0, v = 0, t = 0; // syllable being built
        auto flush = [&] {
            if (l && v) out += (char16_t)(0xAC00 + (index(kLead, l) * 21 + (v - 0x314F)) * 28 + (t ? index(kTail, t) + 1 : 0));
            else if (l || v) out += l ? l : v;
            l = v = t = 0;
        };
        for (char16_t c : keys_) {
            if (vowel(c)) {
                if (t) { // the last consonant starts the next syllable
                    char16_t first = 0, second = t;
                    for (auto& p : kPairs) if (p[2] == t) { first = p[0]; second = p[1]; }
                    t = first;
                    flush();
                    l = second;
                    v = c;
                } else if (v) {
                    if (char16_t both = join(v, c)) v = both;
                    else { flush(); v = c; }
                } else {
                    v = c;
                }
            } else if (c >= 0x3131 && c < 0x314F) {
                if (l && v && !t && index(kTail, c) >= 0) t = c;
                else if (t && join(t, c)) t = join(t, c);
                else {
                    flush();
                    if (index(kLead, c) >= 0) l = c; else out += c;
                }
            } else {
                flush();
                if (c != kNext) out += c;
            }
        }
        flush();
        return out;
    }

private:
    static constexpr char16_t kPairs[18][4] = {
        u"ㄱㅅㄳ", u"ㄴㅈㄵ", u"ㄴㅎㄶ", u"ㄹㄱㄺ", u"ㄹㅁㄻ", u"ㄹㅂㄼ", u"ㄹㅅㄽ", u"ㄹㅌㄾ", u"ㄹㅍㄿ", u"ㄹㅎㅀ", u"ㅂㅅㅄ",
        u"ㅗㅏㅘ", u"ㅗㅐㅙ", u"ㅗㅣㅚ", u"ㅜㅓㅝ", u"ㅜㅔㅞ", u"ㅜㅣㅟ", u"ㅡㅣㅢ"};
    static char16_t join(char16_t a, char16_t b) {
        for (auto& p : kPairs) if (p[0] == a && p[1] == b) return p[2];
        return 0;
    }
    std::u16string keys_, before_;
};
