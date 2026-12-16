#pragma once
// Subtitles in files of their own: .srt, .vtt, .ass/.ssa and the older Korean .smi, in
// UTF-8, UTF-16 or the Korean encodings from before them.

#include <string>
#include <string_view>
#include <vector>

namespace video {

struct Cue {
    double from = 0, to = 0;
    std::string text;          // lines apart by '\n', no marks left in it
    bool operator==(const Cue&) const = default;
};

// Before the sandbox: what reading the old encodings needs from the disk.
void prepareEncodings() noexcept;

// A whole file's, in order; empty if there are none to be read in it.
std::vector<Cue> parseSubtitles(std::string_view bytes);

// A line as a file has it, without its marks (<i>, {\an8}, \N, &nbsp;).
std::string plainText(std::string_view marked);
std::string toUtf8(std::string_view bytes);

// What to show at that time ("" for nothing).
std::string shownAt(const std::vector<Cue>& cues, double seconds);

// One that came by itself (from inside the video): kept in order, once.
void addCue(std::vector<Cue>& cues, Cue cue);

bool isSubtitle(std::string_view name) noexcept;
bool isVideo(std::string_view name) noexcept;

// Of a folder's files, the subtitles for that video: its name, or its name and a language
// ("Film.ko.srt"); the plain one first.
std::vector<std::string> subtitlesFor(const std::string& video, const std::vector<std::string>& names);

}  // namespace video
