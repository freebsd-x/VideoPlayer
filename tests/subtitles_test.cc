#include "../src/subtitles.h"
#include "xkit/natural_order.h"
#include <algorithm>
#include <gtest/gtest.h>
#include <chrono>

using namespace video;
using Cues = std::vector<Cue>;

struct Subtitles : ::testing::Test { static void SetUpTestSuite() { prepareEncodings(); } };

TEST_F(Subtitles, Srt) {
    const auto c = parseSubtitles("\xEF\xBB\xBF" "1\r\n00:00:01,500 --> 00:00:03,000\r\n<i>Hello</i>, {\\an8}you\r\nthere\r\n\r\n"
                                  "2\r\n01:00:00,000 --> 01:00:02,000\r\n3 < 4 &amp; 5\r\n");
    EXPECT_EQ((Cues{{1.5, 3, "Hello, you\nthere"}, {3600, 3602, "3 < 4 & 5"}}), c);
}

TEST_F(Subtitles, Vtt) {
    const auto c = parseSubtitles("WEBVTT\n\nNOTE x\n\nid\n00:01.000 --> 00:02.250 align:start\n<v Ann>Hi</v>\n\n00:03.000 --> 00:04.000\n<00:03.500>later\n");
    EXPECT_EQ((Cues{{1, 2.25, "Hi"}, {3, 4, "later"}}), c);
}

TEST_F(Subtitles, Ass) {
    const auto c = parseSubtitles("[Script Info]\nTitle: x\n[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                                  "Dialogue: 0,0:00:05.00,0:00:06.50,Default,,0,0,0,,Second, with {\\b1}commas{\\b0}\\Nand lines\n"
                                  "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,First\n"
                                  "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,{\\p1}m 0 0 l 1 1\n");
    EXPECT_EQ((Cues{{1, 2, "First"}, {5, 6.5, "Second, with commas\nand lines"}}), c);
}

TEST_F(Subtitles, Smi) {
    const std::string file = "<SAMI>\n<HEAD><STYLE>.KRCC {Name:한국어;}</STYLE></HEAD>\n<BODY>\n"
        "<SYNC Start=1000><P Class=KRCC>\n안녕<br>하세요\n<SYNC Start=2500><P Class=KRCC>&nbsp;\n"
        "<SYNC Start=4000><P Class=ENCC>Hello\n<SYNC Start=4000><P Class='KRCC'><font color=red>잘 가</font>\n</BODY></SAMI>";
    const Cues want{{1, 2.5, "안녕\n하세요"}, {4, 9, "잘 가"}};
    EXPECT_EQ(want, parseSubtitles(file));
}

TEST_F(Subtitles, SmiWithoutParagraphs) {
    EXPECT_EQ((Cues{{1, 2, "안녕"}, {3, 8, "잘 가"}}),
              parseSubtitles("<SAMI><BODY>\n<SYNC Start=1000>안녕\n<SYNC Start=2000>&nbsp;\n<SYNC Start=3000><font color=red>잘 가</font>\n</BODY></SAMI>"));
    // Only where it's cleared: that ends the text before.
    EXPECT_EQ((Cues{{1, 2, "안녕"}, {3, 8, "잘 가"}}),
              parseSubtitles("<SAMI><BODY><SYNC Start=1000><P Class=KRCC>안녕<SYNC Start=2000>&nbsp;<SYNC Start=3000><P Class=KRCC>잘 가</BODY></SAMI>"));
    // Two without a class, or with the class on the next line.
    EXPECT_EQ((Cues{{1, 6, "안녕"}}), parseSubtitles("<SAMI><BODY><SYNC Start=1000><P\nClass=ENCC>Hello<P\nClass=KRCC>안녕</BODY></SAMI>"));
}

TEST_F(Subtitles, ASlipInUtf8IsOnlyThat) {
    std::string many;
    for (int i = 0; i < 30; ++i) many += "가";
    const auto file = [](const std::string& text) { return "1\n00:00:01,000 --> 00:00:02,000\n" + text + "\n"; };
    EXPECT_EQ((Cues{{1, 2, many + "\xEF\xBF\xBD나"}}), parseSubtitles(file(many + "\xEA\xB0나")));   // (a byte lost)
    EXPECT_EQ((Cues{{1, 2, many + "\xEF\xBF\xBD"}}), parseSubtitles(file(many) .substr(0, file(many).size() - 1) + "\xEB\x82"));   // (cut short)
    EXPECT_EQ((Cues{{1, 2, "\xEF\xBF\xBD나"}}), parseSubtitles("\xEF\xBB\xBF" + file("\xEA\xB0나")));
    // A long one in the older encoding is still that.
    std::string old;
    for (int i = 0; i < 200; ++i) old += "\xBE\xC8\xB3\xE7 ";
    const auto c = parseSubtitles(file(old));
    ASSERT_EQ(1u, c.size());
    EXPECT_TRUE(c[0].text.starts_with("안녕 안녕 "));
}

TEST_F(Subtitles, CharactersByNumber) {
    EXPECT_EQ("It’s … 가 😀", plainText("It&#8217;s &#x2026; &#44032; &#128512;"));
    EXPECT_EQ("&#; &#x; &#12a; R&#38", plainText("&#; &#x; &#12a; R&#38"));
    EXPECT_EQ("a b", plainText("a&#0;b"));
    EXPECT_EQ("a b", plainText("a&#xD800;b"));
}

// A long one is read at once: each line was looked past to the end of the file (minutes).
TEST_F(Subtitles, ALongOneTakesNoTime) {
    std::string smi = "<SAMI><BODY>", marks = "1\n00:00:01,000 --> 00:00:02,000\n";
    for (int i = 0; i < 45000; ++i) smi += "<SYNC Start=" + std::to_string(i * 1000) + "><P>a";
    for (int i = 0; i < 300000; ++i) marks += "<a{\\&#";
    const auto from = std::chrono::steady_clock::now();
    EXPECT_EQ(parseSubtitles(smi + "</BODY></SAMI>").size(), 45000u);
    EXPECT_EQ(parseSubtitles(marks).size(), 1u);
    EXPECT_LT(std::chrono::steady_clock::now() - from, std::chrono::seconds(8));
}

TEST_F(Subtitles, TheOldKoreanEncoding) {
    // "안녕" in CP949, and 뷁, which EUC-KR lacks.
    const auto c = parseSubtitles("<SAMI><BODY><SYNC Start=0><P Class=KRCC>\xBE\xC8\xB3\xE7 \x94\xEE<SYNC Start=1000><P Class=KRCC>&nbsp;</BODY>");
    ASSERT_EQ(1u, c.size());
    EXPECT_EQ("안녕 뷁", c[0].text);
}

TEST_F(Subtitles, Utf16) {
    const std::string s = "1\n00:00:01,000 --> 00:00:02,000\nhi\n";
    std::string le = "\xFF\xFE", be = "\xFE\xFF";
    for (char ch : s) { le += ch; le += '\0'; be += '\0'; be += ch; }
    EXPECT_EQ((Cues{{1, 2, "hi"}}), parseSubtitles(le));
    EXPECT_EQ((Cues{{1, 2, "hi"}}), parseSubtitles(be));
}

TEST_F(Subtitles, RubbishIsNothing) {
    for (const char* s : {"", "<sync", "<SAMI><SYNC Start=", "<SYNC Start=1><P", "-->", "x --> y\n", "[Script Info]\nDialogue: 1,2", "\xFF\xFE\x01", "\xFF", "{\\", "<"})
        EXPECT_TRUE(parseSubtitles(s).empty()) << s;
    std::string noise;
    unsigned x = 7;
    for (int i = 0; i < 20000; ++i) { x = x * 1103515245 + 12345; noise += static_cast<char>(x >> 16); }
    (void)parseSubtitles(noise);
    (void)parseSubtitles("<SAMI>" + noise);
    (void)parseSubtitles("[Script Info]\nDialogue:" + noise);
}

TEST_F(Subtitles, WhatIsShownWhen) {
    const Cues c{{1, 3, "a"}, {2, 4, "b"}, {10, 11, "c"}};
    EXPECT_EQ("", shownAt(c, 0.5));
    EXPECT_EQ("a", shownAt(c, 1));
    EXPECT_EQ("a\nb", shownAt(c, 2.5));
    EXPECT_EQ("b", shownAt(c, 3));
    EXPECT_EQ("", shownAt(c, 4));
    EXPECT_EQ("c", shownAt(c, 10.5));
}

TEST_F(Subtitles, ThoseFromInsideTheVideoComeOnceAndInOrder) {
    Cues c;
    addCue(c, {5, 6, "b"});
    addCue(c, {1, 2, "a"});
    addCue(c, {5, 6, "b"});     // sought back: read again
    addCue(c, {5, 6, "also"});
    addCue(c, {7, 7, "never"});
    EXPECT_EQ(3u, c.size());
    EXPECT_EQ("a", c[0].text);
}

TEST_F(Subtitles, TheOnesForAVideo) {
    const std::vector<std::string> names{"Film.ko.srt", "film.SMI", "Film 2.srt", "Film.mkv", "Film.srt.bak", "Filmy.srt"};
    EXPECT_EQ((std::vector<std::string>{"film.SMI", "Film.ko.srt"}), subtitlesFor("Film.mkv", names));
    EXPECT_TRUE(isVideo("a.MKV"));
    EXPECT_FALSE(isVideo(".hidden.mkv"));
    EXPECT_FALSE(isVideo("mkv"));
}

// "영화 1" as a Mac writes it, letter by letter, and as it's typed here.
constexpr const char* kMac = "\xE1\x84\x8B\xE1\x85\xA7\xE1\x86\xBC\xE1\x84\x92\xE1\x85\xAA 1";
constexpr const char* kTyped = "영화 1";

TEST_F(Subtitles, NamesFromAMacAreTheSameNames) {
    const std::string mac = kMac, typed = kTyped;
    EXPECT_EQ((std::vector<std::string>{typed + ".smi"}), subtitlesFor(mac + ".mkv", {typed + ".smi", "다른 영화.smi"}));
    EXPECT_EQ((std::vector<std::string>{mac + ".ko.srt"}), subtitlesFor(typed + ".mkv", {mac + ".ko.srt"}));
}

TEST_F(Subtitles, NamesFromAMacAreInTheirPlace) {
    using fbx::xkit::compareNames;
    const std::string mac = kMac;
    std::vector<std::string> names{"하늘", mac + "0", "영화 2", "가족", "Zoo", "영화 1"};
    std::sort(names.begin(), names.end(), fbx::xkit::nameBefore);
    EXPECT_EQ((std::vector<std::string>{"Zoo", "가족", "영화 1", "영화 2", mac + "0", "하늘"}), names);
    // The same to look at, and still two names: one order, whichever is asked first.
    EXPECT_NE(0, compareNames(mac, kTyped));
    EXPECT_EQ(compareNames(mac, kTyped) < 0, compareNames(kTyped, mac) > 0);
    EXPECT_EQ(0, compareNames(mac, mac));
    // A letter on its own is no syllable, and no reason to go on for ever.
    EXPECT_LT(compareNames("\xE1\x84\x8B", "\xE1\x84\x8B" "a"), 0);
}

TEST(NaturalOrder, NumbersCount) {
    std::vector<std::string> v{"Episode 10", "episode 2", "Episode 1", "Episode 02", "Film", "Episode"};
    std::sort(v.begin(), v.end(), fbx::xkit::nameBefore);
    EXPECT_EQ((std::vector<std::string>{"Episode", "Episode 1", "Episode 02", "episode 2", "Episode 10", "Film"}), v);
    EXPECT_EQ(0, fbx::xkit::compareNames("a1", "a1"));
}
