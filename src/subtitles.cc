#include "subtitles.h"

#include "shared/hangul_names.h"
#include "xkit/natural_order.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#define LIBICONV_PLUG   // the system's own, whatever other header is found first
#include <iconv.h>
#include <map>

namespace video {

namespace {
const iconv_t kNone = reinterpret_cast<iconv_t>(-1);
iconv_t g_korean = kNone, g_utf16le = kNone, g_utf16be = kNone;

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}

// The bytes of the character at `i`; 0: that's none in UTF-8.
size_t characterAt(std::string_view s, size_t i) noexcept {
    const auto c = static_cast<unsigned char>(s[i]);
    const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
    if (!n || i + n > s.size()) return 0;
    for (size_t k = 1; k < n; ++k) if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return 0;
    return n;
}

// UTF-8 with a slip or two is still UTF-8: a file cut short, a byte lost. In the older
// Korean encoding hardly a letter is a character here.
bool isUtf8(std::string_view s) noexcept {
    size_t good = 0, bad = 0;
    bool slipped = false;                       // (the bytes left of one character: one slip)
    for (size_t i = 0; i < s.size();) {
        const size_t n = characterAt(s, i);
        good += n > 1;
        bad += n == 0 && !slipped;
        slipped = n == 0;
        i += std::max<size_t>(n, 1);
    }
    return bad * 20 <= good;
}
std::string withoutSlips(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const size_t n = characterAt(s, i);
        if (n) out += s.substr(i, n);
        else if (!out.ends_with("\xEF\xBF\xBD")) out += "\xEF\xBF\xBD";
        i += std::max<size_t>(n, 1);
    }
    return out;
}
void addCharacter(std::string& out, unsigned long c) {
    if (c < 0x20 || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) { out += ' '; return; }
    if (c < 0x80) { out += static_cast<char>(c); return; }
    if (c >= 0x10000) { out += static_cast<char>(0xF0 | c >> 18); out += static_cast<char>(0x80 | (c >> 12 & 0x3F)); out += static_cast<char>(0x80 | (c >> 6 & 0x3F)); }
    else if (c >= 0x800) { out += static_cast<char>(0xE0 | c >> 12); out += static_cast<char>(0x80 | (c >> 6 & 0x3F)); }
    else out += static_cast<char>(0xC0 | c >> 6);
    out += static_cast<char>(0x80 | (c & 0x3F));
}

std::string convert(iconv_t cd, std::string_view s) {
    std::string out;
    if (cd == kNone) return out;
    (void)::iconv(cd, nullptr, nullptr, nullptr, nullptr);
    std::string copy(s);
    char* in = copy.data();
    size_t left = copy.size();
    while (left > 0) {
        char buf[4096];
        char* to = buf;
        size_t room = sizeof(buf);
        const size_t r = ::iconv(cd, &in, &left, &to, &room);
        out.append(buf, sizeof(buf) - room);
        if (r == static_cast<size_t>(-1) && room == sizeof(buf) && left > 0) {   // not one of its: passed over
            out += "\xEF\xBF\xBD";
            ++in;
            --left;
        }
    }
    return out;
}

// Where the next `what` is, for places asked one after the other: it's looked for once, not
// to the end of the file each time (a long .smi took minutes, its </body> being at the end).
class Next {
public:
    Next(std::string_view in, std::string_view what) : in_(in), what_(what) {}
    size_t operator()(size_t from) {
        if (from < asked_ || at_ < from || !looked_) at_ = in_.find(what_, from);
        looked_ = true;
        asked_ = from;
        return at_;
    }

private:
    std::string_view in_, what_;
    size_t at_ = 0, asked_ = 0;
    bool looked_ = false;
};

std::string_view trimmed(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::vector<std::string_view> linesOf(std::string_view s) {
    std::vector<std::string_view> out;
    while (!s.empty()) {
        const size_t end = std::min(s.find_first_of("\r\n"), s.size());
        out.push_back(s.substr(0, end));
        size_t next = end;
        if (next < s.size()) next += s[next] == '\r' && next + 1 < s.size() && s[next + 1] == '\n' ? 2 : 1;
        s.remove_prefix(next);
    }
    return out;
}

// "01:02:03,450", "02:03.45", "1:02:03.45": seconds, or below 0.
double timeOf(std::string_view s) noexcept {
    s = trimmed(s);
    double part = 0, all = 0, fraction = 0, place = 0.1;
    bool any = false, in_fraction = false;
    for (const char c : s) {
        if (c >= '0' && c <= '9') {
            any = true;
            if (in_fraction) { fraction += (c - '0') * place; place /= 10; }
            else part = part * 10 + (c - '0');
        } else if (c == ':' && !in_fraction) { all = (all + part) * 60; part = 0; }
        else if ((c == ',' || c == '.') && !in_fraction) in_fraction = true;
        else break;
    }
    return any ? all + part + fraction : -1;
}

void keep(std::vector<Cue>& cues, double from, double to, std::string text) {
    if (from >= 0 && to > from && !text.empty()) cues.push_back({from, to, std::move(text)});
}

// .srt and .vtt: a line with "-->", then its text up to an empty line.
std::vector<Cue> parseArrows(std::string_view s) {
    std::vector<Cue> cues;
    const auto lines = linesOf(s);
    for (size_t i = 0; i < lines.size(); ++i) {
        const size_t arrow = lines[i].find("-->");
        if (arrow == std::string_view::npos) continue;
        const double from = timeOf(lines[i].substr(0, arrow)), to = timeOf(lines[i].substr(arrow + 3));
        std::string text;
        while (i + 1 < lines.size() && !trimmed(lines[i + 1]).empty()) {
            if (lines[i + 1].find("-->") != std::string_view::npos) break;   // (no empty line between)
            if (!text.empty()) text += '\n';
            text += lines[++i];
        }
        keep(cues, from, to, plainText(text));
    }
    return cues;
}

// .ass: "Dialogue: 0,0:00:01.00,0:00:02.50,Default,,0,0,0,,Text, with commas".
std::vector<Cue> parseAss(std::string_view s) {
    std::vector<Cue> cues;
    for (const auto line : linesOf(s)) {
        if (!line.starts_with("Dialogue:")) continue;
        std::string_view rest = line.substr(9), parts[10];
        size_t n = 0;
        for (; n < 9; ++n) {
            const size_t comma = rest.find(',');
            if (comma == std::string_view::npos) break;
            parts[n] = rest.substr(0, comma);
            rest.remove_prefix(comma + 1);
        }
        if (n < 9 || rest.find("\\p1") != std::string_view::npos) continue;   // (\p: a drawing, not text)
        keep(cues, timeOf(parts[1]), timeOf(parts[2]), plainText(rest));
    }
    return cues;
}

// .smi: <SYNC Start=1200><P Class=KRCC>Text — until the next <SYNC>, an &nbsp; clearing it.
// A file may hold several languages, each its class: the Korean one if there is one, else
// the one with the most.
std::vector<Cue> parseSami(std::string_view s) {
    const std::string low = lower(s);
    std::map<std::string, std::vector<Cue>> by_class;
    std::string cls;
    const auto attribute = [](std::string_view tag, std::string_view name) -> std::string_view {
        const size_t at = tag.find(name);
        if (at == std::string_view::npos) return {};
        std::string_view v = trimmed(tag.substr(at + name.size()));
        if (v.empty() || v.front() != '=') return {};
        v = trimmed(v.substr(1));
        if (!v.empty() && (v.front() == '"' || v.front() == '\'')) v.remove_prefix(1);
        return v.substr(0, v.find_first_of("\"' \t\r\n>"));
    };
    Next body(low, "</body"), p_tag(low, "<p");
    for (size_t at = low.find("<sync"); at != std::string::npos;) {
        const size_t next = low.find("<sync", at + 5);
        const size_t close = low.find('>', at);
        if (close == std::string::npos) break;
        const double from = std::atof(std::string(attribute(std::string_view(low).substr(at, close - at), "start")).c_str()) / 1000.0;
        const size_t end = std::min({next, body(close), low.size()});
        const auto paragraph = [&](size_t p) {
            size_t tag = p_tag(p);
            while (tag < end && low[tag + 2] != '>' && !std::isspace(static_cast<unsigned char>(low[tag + 2]))) tag = p_tag(tag + 2);
            return std::min(tag, end);
        };
        for (size_t p = close + 1; p < end;) {
            const size_t tag = paragraph(p);
            // (Some leave the <P> out: then it's all of it, in the language before.)
            if (tag == end && (p != close + 1 || p_tag(p) < end)) break;
            const size_t tag_end = tag == end ? close : low.find('>', tag);
            if (tag_end == std::string::npos || tag_end >= end) break;
            if (tag != end) cls = attribute(std::string_view(low).substr(tag, tag_end - tag), "class");
            const size_t stop = tag == end ? end : paragraph(tag_end);
            auto& cues = by_class[cls];
            // (The time one ends is the time the next begins, whatever that says.)
            if (!cues.empty() && cues.back().to < 0) cues.back().to = from;
            cues.push_back({from, -1, plainText(s.substr(tag_end + 1, stop - tag_end - 1))});
            p = stop;
        }
        at = next;
    }
    std::vector<Cue>* best = nullptr;
    size_t most = 0;
    for (auto& [cls, cues] : by_class) {
        if (!cues.empty() && cues.back().to < 0) cues.back().to = cues.back().from + 5;
        std::erase_if(cues, [](const Cue& c) { return c.text.empty() || c.to <= c.from; });
        const size_t worth = cues.size() + (!cues.empty() && (cls.starts_with("kr") || cls.starts_with("ko")) ? 1'000'000 : 0);
        if (worth > most) { most = worth; best = &cues; }
    }
    return best ? std::move(*best) : std::vector<Cue>{};
}
}  // namespace

void prepareEncodings() noexcept {
    if (g_korean != kNone) return;
    g_korean = ::iconv_open("UTF-8", "CP949");
    g_utf16le = ::iconv_open("UTF-8", "UTF-16LE");
    g_utf16be = ::iconv_open("UTF-8", "UTF-16BE");
    // (The first use reads the rest of the tables.)
    (void)convert(g_korean, "\xB0\xA1");
    (void)convert(g_utf16le, std::string_view("a\0", 2));
    (void)convert(g_utf16be, std::string_view("\0a", 2));
}

std::string toUtf8(std::string_view s) {
    if (s.starts_with("\xEF\xBB\xBF")) return withoutSlips(s.substr(3));
    if (s.starts_with("\xFF\xFE")) return convert(g_utf16le, s.substr(2));
    if (s.starts_with("\xFE\xFF")) return convert(g_utf16be, s.substr(2));
    return isUtf8(s) ? withoutSlips(s) : convert(g_korean, s);
}

std::string plainText(std::string_view s) {
    std::string out;
    Next mark_end(s, ">"), brace_end(s, "}");
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '<') {
            const size_t end = mark_end(i);
            // (A "<" that's no mark: "3 < 4".)
            if (end != std::string_view::npos && i + 1 < s.size() && (std::isalpha(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '/' || s[i + 1] == '!' || std::isdigit(static_cast<unsigned char>(s[i + 1])))) {
                const std::string tag = lower(s.substr(i + 1, 2));
                if (tag == "br") out += '\n';
                i = end;
                continue;
            }
        } else if (c == '{' && i + 1 < s.size() && s[i + 1] == '\\') {
            const size_t end = brace_end(i);
            if (end != std::string_view::npos) { i = end; continue; }
        } else if (c == '\\' && i + 1 < s.size() && (s[i + 1] == 'N' || s[i + 1] == 'n' || s[i + 1] == 'h')) {
            out += s[i + 1] == 'h' ? ' ' : '\n';
            ++i;
            continue;
        } else if (c == '&') {
            static constexpr std::pair<std::string_view, std::string_view> kNamed[] = {
                {"&nbsp;", " "}, {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&apos;", "'"},
                {"&lrm;", ""}, {"&rlm;", ""}, {"&nbsp", " "}};
            const auto it = std::find_if(std::begin(kNamed), std::end(kNamed), [&](const auto& n) {
                return s.size() - i >= n.first.size() && lower(s.substr(i, n.first.size())) == n.first;
            });
            if (it != std::end(kNamed)) { out += it->second; i += it->first.size() - 1; continue; }
            if (i + 2 < s.size() && s[i + 1] == '#') {      // &#8217; &#x2019;
                const bool hex = (s[i + 2] | 32) == 'x';
                const size_t from = i + (hex ? 3 : 2), end = std::min(s.find_first_of(";&", from), s.size());
                if (end < s.size() && s[end] == ';' && end > from && end - from <= 7) {
                    const std::string number(s.substr(from, end - from));
                    if (number.find_first_not_of(hex ? "0123456789abcdefABCDEF" : "0123456789") == std::string::npos) {
                        addCharacter(out, std::strtoul(number.c_str(), nullptr, hex ? 16 : 10));
                        i = end;
                        continue;
                    }
                }
            }
        }
        out += c;
    }
    // Each line without the space around it; no empty ones.
    std::string tidy;
    for (const auto line : linesOf(out)) {
        const auto t = trimmed(line);
        if (t.empty()) continue;
        if (!tidy.empty()) tidy += '\n';
        tidy += t;
    }
    return tidy;
}

std::vector<Cue> parseSubtitles(std::string_view bytes) {
    const std::string s = toUtf8(bytes);
    const std::string head = lower(std::string_view(s).substr(0, 4096));
    std::vector<Cue> cues = head.find("<sami") != std::string::npos || head.find("<sync") != std::string::npos ? parseSami(s)
                          : head.find("[script info]") != std::string::npos || s.find("\nDialogue:") != std::string::npos ? parseAss(s)
                                                                                                                         : parseArrows(s);
    std::stable_sort(cues.begin(), cues.end(), [](const Cue& a, const Cue& b) { return a.from < b.from; });
    return cues;
}

std::string shownAt(const std::vector<Cue>& cues, double t) {
    std::string out;
    auto it = std::upper_bound(cues.begin(), cues.end(), t, [](double at, const Cue& c) { return at < c.from; });
    // (Several at once, the first above. None lasts longer than a few before it.)
    std::vector<const Cue*> on;
    for (int back = 0; it != cues.begin() && back < 64; ++back)
        if ((--it)->to > t) on.push_back(&*it);
    for (auto c = on.rbegin(); c != on.rend(); ++c) {
        if (!out.empty()) out += '\n';
        out += (*c)->text;
    }
    return out;
}

void addCue(std::vector<Cue>& cues, Cue cue) {
    if (cue.text.empty() || cue.to <= cue.from) return;
    const auto it = std::upper_bound(cues.begin(), cues.end(), cue.from, [](double at, const Cue& c) { return at < c.from; });
    for (auto b = it; b != cues.begin() && (--b)->from >= cue.from - 0.001;) if (*b == cue) return;
    cues.insert(it, std::move(cue));
}

static bool endsWithOne(std::string_view name, std::initializer_list<std::string_view> ends) noexcept {
    const size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || name.size() - dot > 6 || name.starts_with('.')) return false;
    char ext[8] = {};
    for (size_t i = dot + 1; i < name.size(); ++i) ext[i - dot - 1] = static_cast<char>(std::tolower(static_cast<unsigned char>(name[i])));
    return std::any_of(ends.begin(), ends.end(), [&](std::string_view e) { return e == ext; });
}
bool isSubtitle(std::string_view n) noexcept { return endsWithOne(n, {"srt", "smi", "vtt", "ass", "ssa"}); }
bool isVideo(std::string_view n) noexcept {
    return endsWithOne(n, {"mp4", "mkv", "avi", "mov", "webm", "flv", "m4v", "mpg", "mpeg", "ts", "m2ts", "wmv", "ogv", "3gp"});
}

std::vector<std::string> subtitlesFor(const std::string& video, const std::vector<std::string>& names) {
    // (Either may have come from a Mac, which writes Korean names letter by letter.)
    const auto same = [](std::string_view s) { return lower(fbx::shared::wholeSyllables(s)); };
    const std::string base = same(std::string_view(video).substr(0, video.rfind('.')));
    std::vector<std::string> out;
    for (const auto& n : names) {
        if (!isSubtitle(n)) continue;
        const std::string its = same(std::string_view(n).substr(0, n.rfind('.')));
        if (its == base || (its.starts_with(base + ".") && its.size() - base.size() <= 12)) out.push_back(n);
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return a.size() != b.size() ? a.size() < b.size() : fbx::xkit::nameBefore(a, b);
    });
    return out;
}

}  // namespace video
