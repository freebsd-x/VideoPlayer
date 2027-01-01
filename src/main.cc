// VideoPlayer.xapp — films and clips.
//
// Opens what the user picks, drops on it or opens from Files, and, once they've chosen the
// folder their videos are in, lists those and goes on to the next one. Subtitles from
// inside the video or a file beside it, its sound tracks, other speeds (the sound at its
// own pitch), full screen, and each video carried on with where it was left.

#include "shared/aside.h"
#include "subtitles.h"
#include "video_view.h"
#include "shared/icons.h"

#include "shared/protocol.h"
#include "xkit/app_settings.h"
#include "xkit/application.h"
#include "xkit/translator.h"
#include "xkit/file_dialog.h"
#include "xkit/folder_walk.h"
#include "xkit/list_view.h"
#include "xkit/media_file.h"
#include "xkit/media_folder.h"
#include "xkit/overlay.h"
#include "xkit/video_decoder.h"
#include "xkit/widget.h"
#include "xkit/xbus_client.h"
#include "xkit/open_files.h"
#include "xrender/font_manager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace fbx::xkit;
using namespace fbx::shared;
using Clock = std::chrono::steady_clock;
using fbx::xserver::UniqueFd;

namespace {

constexpr float kTopH = 34, kControlsH = 96, kListW = 380;
constexpr double kSpeeds[] = {0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0};
// The bars and the list lie over the picture, so they stay dark in either theme (as every
// player's do), with light words on them.
constexpr Color kBar = fbx::xkit::media::bar, kDim = fbx::xkit::media::onMediaDim, kBright = fbx::xkit::media::onMedia;

std::string fmtTime(double secs) {
    const int s = static_cast<int>(std::max(0.0, secs)), h = s / 3600, m = s / 60 % 60;
    return h > 0 ? std::format("{:d}:{:02d}:{:02d}", h, m, s % 60) : std::format("{:d}:{:02d}", m, s % 60);
}
std::string nameOf(const std::string& path) { return path.substr(path.rfind('/') + 1); }
std::string folderOf(const std::string& path) {
    const size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string{} : path.substr(0, slash);
}
// A file's name, short enough for a button: its end is what tells them apart.
std::string brief(const std::string& name) {
    size_t from = name.size() > 22 ? name.size() - 20 : 0;
    while (from > 0 && from < name.size() && (static_cast<unsigned char>(name[from]) & 0xC0) == 0x80) ++from;
    return from ? "…" + name.substr(from) : name;
}
std::string uriToPath(std::string p) {
    if (p.starts_with("file://")) p = p.substr(7);
    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' ')) p.pop_back();
    return p;
}
std::string trackName(const VideoDecoder::Track& t, size_t number, const char* what) {
    static constexpr std::pair<const char*, const char*> kLanguages[] = {
        {"kor", "한국어"}, {"ko", "한국어"}, {"eng", "English"}, {"en", "English"}, {"jpn", "日本語"}, {"ja", "日本語"},
        {"chi", "中文"}, {"zho", "中文"}, {"zh", "中文"}, {"fre", "Français"}, {"fra", "Français"}, {"ger", "Deutsch"},
        {"deu", "Deutsch"}, {"spa", "Español"}, {"ita", "Italiano"}, {"por", "Português"}, {"rus", "Русский"}};
    std::string lang = t.language;
    for (const auto& [code, name] : kLanguages) if (lang == code) { lang = name; break; }
    if (!lang.empty() && !t.title.empty()) return lang + " (" + t.title + ")";
    if (!lang.empty()) return lang;
    return t.title.empty() ? fbx::xkit::tr(what) + " " + std::to_string(number) : t.title;
}

class App {
public:
    std::shared_ptr<Widget> build();
    void start(XBusClient& bus, const std::string& first, bool again);
    void frame();

private:
    // Playing
    bool openFd(int fd, const std::string& name, const std::string& in_folder);
    void openPicked(const std::string& dir);
    void openFromFolder(const std::string& path);
    void closeVideo();
    void openSound();
    void setPlaying(bool on);
    void seekTo(double seconds, bool say = false);
    void seekBy(double seconds) { if (decoder_) seekTo(decoder_->position() + seconds, true); }
    void setVolume(float v);
    void setSpeed(int which);
    void step(int by);
    void ended();
    void report();
    void note(const std::string& text) { note_->setText(fbx::xkit::tr(text)); note_until_ = Clock::now() + std::chrono::seconds(3); XApplication::requestFrame(); XApplication::wakeIn(3100); }
    bool key(const InputMessage& m);

    // Where each was left
    std::string placeName() const;
    void rememberPlace();
    void findPlace();

    // Subtitles
    struct Choice { enum Kind { Off, Inside, Beside, Picked, Pick } kind; int stream = -1; std::string file; std::vector<video::Cue> cues; };
    void offerSubtitles();
    void chooseSubtitles(int which);
    bool readSubtitles(int fd, const std::string& name);
    void subtitlesFrom(int fd, const std::string& name);
    void showSubtitle(const std::string& text);

    // The folder
    void haveFolder(MediaFolder::Got got, bool asked);
    void scan();
    void showList();

    void layout(int w, int h);
    void offerTracks();

    XBusClient* bus_ = nullptr;
    std::unique_ptr<VideoDecoder> decoder_;
    std::string name_, path_;     // path_: in the folder, if it's from there
    OpenFilesNow open_now_;
    std::string opened_path_;     // its whole path, to tell that by
    int64_t size_ = 0;
    uint32_t stream_ = 0;         // the audio service's
    uint64_t opened_ = 0;         // counts them, for answers that come late
    bool holding_ = false;
    bool ours_ = false;           // the desktop's media keys are for whoever played last
    MediaPlayerState reported_{};
    std::atomic<bool> ended_{false};
    float volume_ = 1;
    bool muted_ = false, play_next_ = false, want_subtitles_ = true;
    int speed_ = 2;
    Clock::time_point remembered_at_{}, reported_at_{}, moved_{}, note_until_{}, tapped_{};
    float mouse_x_ = -1, mouse_y_ = -1;
    std::vector<std::string> recent_;
    bool list_open_ = true, controls_shown_ = true;

    UniqueFd folder_;
    std::string folder_name_;
    std::vector<FoundFile> files_;
    std::vector<std::string> beside_;   // subtitle files in the folder
    std::atomic<bool> stop_scan_{false};
    uint64_t scans_ = 0;

    std::vector<Choice> choices_;
    int chosen_ = 0;
    std::vector<video::Cue> cues_;
    std::mutex cue_mutex_;
    std::vector<video::Cue> new_cues_;
    std::string shown_;
    float shown_at_w_ = 0;

    std::shared_ptr<video::VideoView> view_;
    std::shared_ptr<TextWidget> title_, now_, length_, note_, list_note_, vol_icon_, play_label_;
    std::shared_ptr<SliderWidget> seek_, volume_slider_;
    std::shared_ptr<ButtonWidget> prev_, next_, full_, choose_;
    std::shared_ptr<FlexRow> subs_box_, sound_box_, speed_box_, volume_box_, top_bar_;
    std::shared_ptr<DropdownWidget> subs_;
    std::shared_ptr<FlexColumn> controls_, subtitle_, list_panel_;
    std::shared_ptr<ContainerWidget> note_box_;
    std::shared_ptr<ScrollViewWidget> list_scroll_;
    std::shared_ptr<ListViewWidget> list_;
    std::shared_ptr<SwitchWidget> next_switch_;
};

// ── Playing ─────────────────────────────────────────────────────────────────────

void App::closeVideo() {
    if (!decoder_) return;
    rememberPlace();
    setPlaying(false);
    if (stream_ && bus_)
        bus_->Call("com.freebsdx.Audio", static_cast<uint32_t>(AudioOpcode::CloseStream),
                   {reinterpret_cast<const uint8_t*>(&stream_), sizeof(stream_)}, nullptr);
    stream_ = 0;
    decoder_.reset();
    ++opened_;
    { std::lock_guard lk(cue_mutex_); new_cues_.clear(); }
    cues_.clear();
    view_->rgba.clear();
    showSubtitle("");
    now_->setText("0:00");
    length_->setText("0:00");
    seek_->setValue(0);
}

bool App::openFd(int fd, const std::string& name, const std::string& in_folder) {
    closeVideo();
    auto d = std::make_unique<VideoDecoder>();
    // (Both on the decoding thread.)
    d->on_frame = [] { XApplication::requestFrame(); };
    d->on_ended = [this] { ended_ = true; XApplication::requestFrame(); };
    d->on_subtitle = [this](double from, double to, const std::string& text) {
        std::lock_guard lk(cue_mutex_);
        new_cues_.push_back({from, to, video::plainText(text)});
    };
    struct stat st{};
    size_ = ::fstat(fd, &st) == 0 ? static_cast<int64_t>(st.st_size) : 0;
    name_ = nameOf(name);
    path_ = in_folder;
    ended_ = false;
    if (!d->open(fd, name_)) {
        title_->setText(fbx::xkit::trf("Can't play {0}", {name_}));
        note(fbx::xkit::trf("Can't play {0}", {name_}));
        XApplication::setTitle(fbx::xkit::tr("Video Player"));
        name_.clear();
        showList();
        return false;
    }
    decoder_ = std::move(d);
    ++opened_;
    title_->setText(name_);
    XApplication::setTitle(name_);
    length_->setText(fmtTime(decoder_->duration()));
    seek_->setValue(0);
    decoder_->setRate(kSpeeds[speed_]);
    decoder_->setVolume(muted_ ? 0 : volume_);
    openSound();
    offerTracks();
    offerSubtitles();
    list_open_ = false;
    showList();
    findPlace();
    setPlaying(true);
    return true;
}

void App::openSound() {
    if (!bus_ || !decoder_->hasAudio()) return;
    const int fd = decoder_->attachAudio();
    if (fd < 0) return;
    AudioStreamRequest req{};
    req.sample_rate_ = 44100;
    req.channels_ = 2;
    req.bit_depth_ = 16;
    req.buffer_size_ = static_cast<uint32_t>(decoder_->audioRingBytes());
    req.flags_ = kAudioStreamClocked;
    bus_->Call("com.freebsdx.Audio", static_cast<uint32_t>(AudioOpcode::OpenStream), {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
               [this, mine = opened_](const XBusMessage& m) {
                   uint32_t id = 0;
                   std::memcpy(&id, m.payload_, sizeof(id));
                   if (mine == opened_) stream_ = id;
                   else if (id)   // (another was opened meanwhile)
                       bus_->Call("com.freebsdx.Audio", static_cast<uint32_t>(AudioOpcode::CloseStream), {reinterpret_cast<const uint8_t*>(&id), sizeof(id)}, nullptr);
               }, UniqueFd(fd));
    decoder_->setMuted(false);
}

void App::setPlaying(bool on) {
    if (!decoder_) return;
    if (on) decoder_->play(); else decoder_->pause();
    play_label_->setText(on ? ICON_PAUSE : ICON_PLAY);
    if (on != holding_ && bus_) {   // (the screen stays on while it plays)
        holding_ = on;
        bus_->Call("com.freebsdx.Idle", static_cast<uint32_t>(on ? IdleOpcode::Hold : IdleOpcode::Release), {}, nullptr);
    }
    if (!on) rememberPlace();
    report();
}

// For the desktop's media panel, and so that its keys come here and not to the music.
void App::report() {
    if (!bus_ || !decoder_) return;
    MediaPlayerState s{};
    size_t n = std::min(name_.size(), sizeof(s.title_) - 1);
    while (n > 0 && n < name_.size() && (static_cast<unsigned char>(name_[n]) & 0xC0) == 0x80) --n;
    std::memcpy(s.title_, name_.data(), n);
    s.position_ms_ = static_cast<uint32_t>(std::max(0.0, decoder_->position()) * 1000);
    s.duration_ms_ = static_cast<uint32_t>(std::max(0.0, decoder_->duration()) * 1000);
    s.volume_ = static_cast<uint32_t>(std::lround(volume_ * 100));
    s.is_playing_ = decoder_->playing() ? 1 : 0;
    reported_ = s;
    reported_at_ = Clock::now();
    bus_->Call("com.freebsdx.MediaPlayer", static_cast<uint32_t>(MediaPlayerOpcode::ReportState), {reinterpret_cast<const uint8_t*>(&s), sizeof(s)}, nullptr);
}

void App::seekTo(double s, bool say) {
    if (!decoder_) return;
    const double d = decoder_->duration();
    s = std::clamp(s, 0.0, d > 0 ? std::max(0.0, d - 0.05) : 1e9);
    decoder_->seek(s);
    ended_ = false;
    now_->setText(fmtTime(s));
    if (d > 0) seek_->setValue(static_cast<float>(s / d));
    if (say) note(fmtTime(s) + (d > 0 ? " / " + fmtTime(d) : ""));
}

void App::setVolume(float v) {
    volume_ = std::clamp(v, 0.0f, 1.0f);
    muted_ = false;
    vol_icon_->setText(volume_ > 0 ? ICON_VOLUME : ICON_MUTE);
    volume_slider_->setValue(volume_);
    if (decoder_) decoder_->setVolume(volume_);
    AppSettings::save("volume", std::to_string(std::lround(volume_ * 100)));
}

void App::setSpeed(int which) {
    speed_ = std::clamp(which, 0, static_cast<int>(std::size(kSpeeds)) - 1);
    if (decoder_) decoder_->setRate(kSpeeds[speed_]);
}

// The next one, or the one before, of those in the same folder.
void App::step(int by) {
    if (path_.empty()) return;
    const auto at = std::find_if(files_.begin(), files_.end(), [&](const FoundFile& f) { return f.path == path_; });
    if (at == files_.end()) return;
    const auto i = (at - files_.begin()) + by;
    if (i < 0 || i >= static_cast<std::ptrdiff_t>(files_.size())) return;
    const auto& to = files_[static_cast<size_t>(i)];
    if (folderOf(to.path) == folderOf(path_)) openFromFolder(to.path);
}

void App::ended() {
    setPlaying(false);
    AppSettings::save(placeName(), "");
    seek_->setValue(1);
    if (play_next_) step(1);
}

// ── Where each was left ─────────────────────────────────────────────────────────
// By its name and size, so it's found again wherever it's opened from; of the last twenty.

std::string App::placeName() const {
    uint64_t h = 14695981039346656037ull;
    for (const char c : name_ + "/" + std::to_string(size_)) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return std::format("at.{:08x}", static_cast<uint32_t>(h ^ (h >> 32)));
}

void App::rememberPlace() {
    if (!decoder_ || name_.empty()) return;
    remembered_at_ = Clock::now();
    const double at = decoder_->position(), all = decoder_->duration();
    const std::string key = placeName();
    const bool worth = all > 120 && at > 20 && at < all - std::max(20.0, all * 0.04);
    if (!worth) { AppSettings::save(key, ""); return; }
    AppSettings::save(key, std::to_string(static_cast<int>(at)));
    if (!recent_.empty() && recent_.front() == key) return;
    std::erase(recent_, key);
    recent_.insert(recent_.begin(), key);
    while (recent_.size() > 18) { AppSettings::save(recent_.back(), ""); recent_.pop_back(); }
    std::string all_keys;
    for (const auto& k : recent_) all_keys += (all_keys.empty() ? "" : " ") + k.substr(3);
    AppSettings::save("recent", all_keys);
}

void App::findPlace() {
    AppSettings::load(placeName(), [this, mine = opened_](const std::string& v) {
        const int at = std::atoi(v.c_str());
        if (mine != opened_ || !decoder_ || at <= 0 || at >= decoder_->duration()) return;
        seekTo(at);
        note(fbx::xkit::trf("Going on from {0}. Press 0 to start over.", {fmtTime(at)}));
    });
}

// ── Subtitles and tracks ────────────────────────────────────────────────────────

void App::offerTracks() {
    sound_box_->clearChildren();
    const auto& tracks = decoder_->audioTracks();
    if (tracks.size() < 2) return;
    std::vector<std::string> names;
    int at = 0;
    for (size_t i = 0; i < tracks.size(); ++i) {
        names.push_back(trackName(tracks[i], i + 1, "Sound"));
        if (tracks[i].stream == decoder_->audioTrack()) at = static_cast<int>(i);
    }
    auto d = std::make_shared<DropdownWidget>(names, at, [this](int i) {
        if (decoder_ && i >= 0 && static_cast<size_t>(i) < decoder_->audioTracks().size()) decoder_->setAudioTrack(decoder_->audioTracks()[static_cast<size_t>(i)].stream);
    });
    d->setAccessibilityLabel(fbx::xkit::tr("Sound track"));
    sound_box_->addChild(d);
}

void App::offerSubtitles() {
    choices_ = {{Choice::Off}};
    std::vector<std::string> names{fbx::xkit::tr("No Subtitles")};
    if (!path_.empty()) {
        std::vector<std::string> here;
        const std::string dir = folderOf(path_);
        for (const auto& b : beside_) if (folderOf(b) == dir) here.push_back(nameOf(b));
        for (const auto& n : video::subtitlesFor(name_, here)) {
            choices_.push_back({Choice::Beside, -1, dir.empty() ? n : dir + "/" + n});
            names.push_back(brief(n));
        }
    }
    size_t k = 0;
    for (const auto& t : decoder_->subtitleTracks()) {
        choices_.push_back({Choice::Inside, t.stream, {}});
        names.push_back(trackName(t, ++k, "Subtitles"));
    }
    choices_.push_back({Choice::Pick});
    names.push_back(fbx::xkit::tr("Open a File…"));
    chosen_ = 0;
    subs_box_->clearChildren();
    subs_ = std::make_shared<DropdownWidget>(names, 0, [this](int i) {
        chooseSubtitles(i);
        if (i >= 0 && static_cast<size_t>(i) < choices_.size() && choices_[static_cast<size_t>(i)].kind != Choice::Pick) {
            want_subtitles_ = i != 0;
            AppSettings::save("subtitles", want_subtitles_ ? "1" : "0");
        }
    });
    subs_->setAccessibilityLabel(fbx::xkit::tr("Subtitles"));
    subs_box_->addChild(subs_);
    if (want_subtitles_ && choices_.size() > 2) chooseSubtitles(1);
}

void App::chooseSubtitles(int which) {
    if (!decoder_ || which < 0 || static_cast<size_t>(which) >= choices_.size()) return;
    const Choice c = choices_[static_cast<size_t>(which)];
    if (c.kind == Choice::Pick) {
        subs_->setSelected(chosen_);
        XFileDialog::pickToOpen(*bus_, "Open Subtitles", path_.empty() || folder_name_.empty() ? "" : folder_name_ + "/" + folderOf(path_),
            [this, mine = opened_](XFileDialog::Picked p) {
                if (p.cancelled || mine != opened_) return;
                if (!p.fd) return note(fbx::xkit::trf("Couldn't open that file: {0}", {p.error}));
                subtitlesFrom(p.fd.get(), nameOf(p.path));
            });
        return;
    }
    decoder_->setSubtitleTrack(c.kind == Choice::Inside ? c.stream : -1);
    { std::lock_guard lk(cue_mutex_); new_cues_.clear(); }
    cues_.clear();
    if (c.kind == Choice::Beside) {
        const UniqueFd fd(folder_ ? ::openat(folder_.get(), c.file.c_str(), O_RDONLY | O_CLOEXEC) : -1);
        if (!fd) { note(fbx::xkit::trf("Couldn't open {0}", {nameOf(c.file)})); which = 0; }
        else if (!readSubtitles(fd.get(), nameOf(c.file))) which = 0;
    } else if (c.kind == Choice::Picked) cues_ = c.cues;
    chosen_ = which;
    subs_->setSelected(which);
}

bool App::readSubtitles(int fd, const std::string& name) {
    std::string bytes;
    if (!readAllFd(fd, bytes, 8u << 20)) { note(fbx::xkit::trf("Couldn't read {0}", {name})); return false; }
    auto cues = video::parseSubtitles(bytes);
    if (cues.empty()) { note(fbx::xkit::trf("There are no subtitles to be read in {0}", {name})); return false; }
    cues_ = std::move(cues);
    return true;
}

// Of a file the user picked or dropped here: it's one of the choices from now on.
void App::subtitlesFrom(int fd, const std::string& name) {
    if (!readSubtitles(fd, name)) return;
    decoder_->setSubtitleTrack(-1);
    { std::lock_guard lk(cue_mutex_); new_cues_.clear(); }
    auto names = subs_->options();
    names.insert(names.end() - 1, brief(name));
    choices_.insert(choices_.end() - 1, Choice{Choice::Picked, -1, {}, cues_});
    chosen_ = static_cast<int>(choices_.size()) - 2;
    auto again = std::make_shared<DropdownWidget>(names, chosen_, subs_->onChange());
    again->setAccessibilityLabel(fbx::xkit::tr("Subtitles"));
    subs_box_->clearChildren();
    subs_ = again;
    subs_box_->addChild(subs_);
}

void App::showSubtitle(const std::string& text) {
    int w = 0, h = 0;
    XApplication::windowSize(w, h);
    if (text == shown_ && shown_at_w_ == static_cast<float>(w)) return;
    shown_ = text;
    shown_at_w_ = static_cast<float>(w);
    subtitle_->clearChildren();
    if (text.empty()) return;
    const float size = std::clamp(static_cast<float>(h) / 24.0f, 16.0f, 48.0f), room = static_cast<float>(w) * 0.86f;
    auto line = [&](const std::string& s) {
        auto t = std::make_shared<TextWidget>(s, size);
        t->setColor(fbx::xkit::media::onMedia);
        t->setPadding(4);
        t->setBackgroundColor(fbx::xkit::media::scrim);
        t->setKeepColors(true);
        subtitle_->addChild(t);
    };
    for (size_t at = 0; at <= text.size();) {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string rest = text.substr(at, end - at);
        at = end + 1;
        // One too long for the window: over several lines, at its spaces.
        while (!rest.empty()) {
            size_t fit = rest.size();
            while (fbx::xrender::FontManager::measureText(rest.substr(0, fit), size) > room) {
                const size_t space = rest.rfind(' ', fit - 1);
                if (space != std::string::npos && space > 0 && space < fit) { fit = space; continue; }
                fit = fit * 3 / 4;
                while (fit > 1 && (static_cast<unsigned char>(rest[fit]) & 0xC0) == 0x80) --fit;
                if (fit <= 1) break;
            }
            line(rest.substr(0, std::max<size_t>(fit, 1)));
            rest.erase(0, std::max<size_t>(fit, 1));
            while (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
        }
    }
}

// ── The folder ──────────────────────────────────────────────────────────────────

void App::haveFolder(MediaFolder::Got got, bool asked) {
    if (got.cancelled) return;
    if (!got.fd) {
        if (!got.error.empty()) { if (asked) note(got.error); list_note_->setText(got.error); }
        showList();
        return;
    }
    folder_ = std::move(got.fd);
    folder_name_ = got.folder;
    scan();
}

void App::scan() {
    const int fd = ::openat(folder_.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    list_note_->setText(fbx::xkit::tr("Looking for videos…"));
    fbx::aside([this, fd, mine = ++scans_] {
        const UniqueFd dir(fd);
        auto found = std::make_shared<std::vector<FoundFile>>(walkFolder(dir.get(), [](std::string_view n) { return video::isVideo(n) || video::isSubtitle(n); }, 20000, &stop_scan_));
        XApplication::post([this, found, mine] {
            if (mine != scans_) return;
            files_.clear();
            beside_.clear();
            for (auto& f : *found) {
                if (video::isVideo(f.path)) files_.push_back(std::move(f));
                else beside_.push_back(std::move(f.path));
            }
            // One opened from Files or the picker that's in here: it has neighbours.
            if (decoder_ && path_.empty() && opened_path_.starts_with(folder_name_ + "/")) {
                const std::string rel = opened_path_.substr(folder_name_.size() + 1);
                if (std::any_of(files_.begin(), files_.end(), [&](const FoundFile& f) { return f.path == rel; })) {
                    path_ = rel;
                    if (chosen_ == 0) offerSubtitles();
                }
            }
            std::vector<ListRow> rows;
            for (const auto& f : files_) rows.push_back({nameOf(f.path), ListRow::Icon::File, folderOf(f.path)});
            list_->setRows(std::move(rows));
            showList();
        });
    });
}

void App::showList() {
    const bool none = !folder_;
    if (none && list_note_->text().empty()) list_note_->setText(fbx::xkit::tr("Choose the folder your videos are in to see them here. This app may then read that folder, and change nothing in it."));
    else if (!none) list_note_->setText(files_.empty() ? fbx::xkit::trf("No videos in {0}", {folder_name_}) : nameOf(folder_name_) + ": " + fbx::xkit::trf(files_.size() == 1 ? "{0} video" : "{0} videos", {std::to_string(files_.size())}));
    choose_->setText(fbx::xkit::tr(none ? "Choose Folder…" : "Change Folder…"));
    list_panel_->setVisibility(list_open_ && !XApplication::isFullscreen());
    const bool can = !path_.empty();
    prev_->setDisabled(!can);
    next_->setDisabled(!can);
    size_t at = ListViewWidget::kNone;
    for (size_t i = 0; i < files_.size(); ++i) if (files_[i].path == path_) at = i;
    list_->setCurrent(at);
    XApplication::requestFrame();
}

void App::openFromFolder(const std::string& path) {
    const UniqueFd fd(folder_ ? ::openat(folder_.get(), path.c_str(), O_RDONLY | O_CLOEXEC) : -1);
    if (!fd) { note(fbx::xkit::trf("Couldn't open {0}", {nameOf(path)})); return; }
    opened_path_ = folder_name_ + "/" + path;
    openFd(fd.get(), path, path);
}

void App::openPicked(const std::string& dir) {
    if (!bus_) return;
    XFileDialog::pickToOpen(*bus_, fbx::xkit::tr("Open Video"), dir, [this](XFileDialog::Picked p) {
        if (p.cancelled) return;
        if (!p.fd) return note(fbx::xkit::trf("Couldn't open that file: {0}", {p.error}));
        opened_path_ = p.path;
        const bool ours = folder_ && p.path.starts_with(folder_name_ + "/");
        openFd(p.fd.get(), p.path, ours ? p.path.substr(folder_name_.size() + 1) : "");
    });
}

// ── Keys, the pointer, and what's shown when ────────────────────────────────────

bool App::key(const InputMessage& m) {
    if (m.type_ != InputEventType::KeyPress || m.value_b_ == 0 || (m.modifiers_ & (2u | 4u | 8u)) || !OverlayManager::instance().empty()) return false;
    std::string role;
    if (const auto f = XApplication::getFocusedElement()) role = f->getSemanticTree().role;
    // In full screen Tab brings the controls, and goes on in them. (While they're away none is used.)
    if (XApplication::isFullscreen()) {
        if (!controls_shown_) role.clear();
        if (m.value_a_ == 15 || !role.empty()) { moved_ = Clock::now(); XApplication::wakeIn(3100); }
        if (m.value_a_ == 15 && !controls_shown_) {
            // (Once they're there: what's posted runs before a frame, and posted again after it.)
            XApplication::post([this, on = (m.modifiers_ & 1u) == 0] { XApplication::post([this, on] { (void)XApplication::moveFocusWithin(controls_, on); }); });
            XApplication::requestFrame();
            return true;
        }
    }
    const bool arrows = role != "Slider" && !(list_panel_->isVisible() && !decoder_);
    switch (m.value_a_) {
    case 57: case 25: if (m.value_a_ == 57 && (role == "Button" || role == "Switch" || role == "Dropdown")) return false; setPlaying(decoder_ && !decoder_->playing()); return true;   // Space, P
    case 105: if (!arrows) return false; seekBy(m.modifiers_ & 1u ? -60 : -10); return true;
    case 106: if (!arrows) return false; seekBy(m.modifiers_ & 1u ? 60 : 10); return true;
    case 103: if (!arrows) return false; setVolume(volume_ + 0.05f); note(fbx::xkit::trf("Volume {0}%", {std::to_string(std::lround(volume_ * 100))})); return true;
    case 108: if (!arrows) return false; setVolume(volume_ - 0.05f); note(fbx::xkit::trf("Volume {0}%", {std::to_string(std::lround(volume_ * 100))})); return true;
    case 11: seekTo(0, true); return true;                                                  // 0
    case 33: XApplication::setFullscreen(!XApplication::isFullscreen()); return true;       // F
    case 1:                                                                                 // Esc
        if (!XApplication::isFullscreen()) return false;
        XApplication::setFullscreen(false);
        return true;
    case 50:                                                                                // M
        muted_ = !muted_;
        if (decoder_) decoder_->setVolume(muted_ ? 0 : volume_);
        vol_icon_->setText(muted_ ? ICON_MUTE : ICON_VOLUME);
        note(fbx::xkit::tr(muted_ ? "Sound off" : "Sound on"));
        return true;
    case 49: step(1); return true;                                                          // N
    case 48: step(-1); return true;                                                         // B
    case 31:                                                                                // S
        if (!decoder_ || choices_.size() < 3) return true;
        chooseSubtitles(chosen_ == 0 ? 1 : 0);
        note(chosen_ == 0 ? "No subtitles" : subs_->selectedLabel());
        return true;
    default: return false;
    }
}

void App::layout(int w, int h) {
    const auto width = static_cast<float>(w), height = static_cast<float>(h);
    const bool full = XApplication::isFullscreen();
    // In full screen the controls come with the pointer, and go when it's left alone.
    float x = 0, y = 0;
    XApplication::cursorPosition(x, y);
    const auto now = Clock::now();
    if (x != mouse_x_ || y != mouse_y_) { mouse_x_ = x; mouse_y_ = y; moved_ = now; if (full) XApplication::wakeIn(3100); }
    const bool paused = !decoder_ || !decoder_->playing();
    controls_shown_ = !full || paused || !OverlayManager::instance().empty() || now - moved_ < std::chrono::seconds(3);
    controls_->setVisibility(controls_shown_);
    top_bar_->setVisibility(!full);
    controls_->setFixedSize(width, kControlsH);
    top_bar_->setFixedSize(width, kTopH);
    view_->clear_top = full ? 0 : kTopH;
    view_->clear_bottom = full ? 0 : kControlsH;
    subtitle_->setFixedSize(width, 0);
    subtitle_->setMargin(0, 0, controls_shown_ ? kControlsH + 14 : height * 0.045f, 0);
    list_panel_->setFixedSize(std::min(kListW, width), std::max(60.0f, height - kTopH - kControlsH));
    list_panel_->setMargin(kTopH, 0, 0, 0);
    note_box_->setMargin(full ? 24 : kTopH + 14, 0, 0, list_panel_->isVisible() ? std::min(kListW, width) + 16 : 20);
    note_box_->setVisibility(!note_->text().empty() && now < note_until_);
    if (const bool room = width >= 900; room == volume_box_->children().empty()) {   // (the arrow keys still do it)
        if (room) volume_box_->addChild(volume_slider_); else volume_box_->clearChildren();
    }
    full_->setText(fbx::xkit::tr(full ? "Leave" : "Full Screen"));
}

void App::frame() {
    int w = 0, h = 0;
    XApplication::windowSize(w, h);
    layout(w, h);
    if (!decoder_) return;
    (void)decoder_->frame(view_->version, view_->rgba, view_->width, view_->height);
    if (ended_.exchange(false)) { ended(); if (!decoder_) return; }
    {
        std::lock_guard lk(cue_mutex_);
        for (auto& c : new_cues_) video::addCue(cues_, std::move(c));
        new_cues_.clear();
    }
    const double at = decoder_->position(), all = decoder_->duration();
    if (decoder_->playing()) {
        now_->setText(fmtTime(at));
        if (all > 0) seek_->setValue(static_cast<float>(std::min(1.0, at / all)));
        if (Clock::now() - remembered_at_ > std::chrono::seconds(10)) rememberPlace();
    }
    // (The desktop's panel shows how far it is, and knows only what it's told.)
    if (Clock::now() - reported_at_ >= std::chrono::seconds(1) && (decoder_->playing() || static_cast<uint32_t>(at * 1000) != reported_.position_ms_)) report();
    showSubtitle(cues_.empty() ? std::string{} : video::shownAt(cues_, at));
}

// ── The window ──────────────────────────────────────────────────────────────────

std::shared_ptr<Widget> App::build() {
    const auto text = [](const char* s, float size, Color c) {
        auto t = std::make_shared<TextWidget>(fbx::xkit::tr(s), size);
        t->setColor(c);
        return t;
    };
    const auto button = [](const char* label, const char* name, std::function<void()> press) {
        auto b = std::make_shared<ButtonWidget>(fbx::xkit::tr(label), std::move(press));
        b->setPadding(9);
        b->setBorderRadius(radius::control);
        if (name) b->setAccessibilityLabel(fbx::xkit::tr(name));   // (its symbol says nothing to a screen reader)
        return b;
    };

    view_ = std::make_shared<video::VideoView>();
    auto tap = std::make_shared<GestureDetectorWidget>(view_, [this](float, float) {
        if (!decoder_) return;
        // Twice: full screen (and playing, or not, as it was).
        const auto now = Clock::now();
        const bool twice = now - tapped_ < std::chrono::milliseconds(350);
        tapped_ = twice ? Clock::time_point{} : now;
        setPlaying(!decoder_->playing());
        if (twice) XApplication::setFullscreen(!XApplication::isFullscreen());
    });

    title_ = text("No video open", textSize(TextRole::Body), kDim);
    auto videos = button("Videos", "Show or hide the list of videos", [this] { list_open_ = !list_open_; showList(); });
    videos->setPadding(6);
    top_bar_ = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{videos, title_});
    top_bar_->setGap(12);
    top_bar_->setPadding(4);
    top_bar_->setCrossAxisAlignment(CrossAxisAlignment::Center);
    top_bar_->setBackgroundColor(fbx::xkit::media::stage);
    XApplication::setTabFirst(top_bar_);

    now_ = text("0:00", textSize(TextRole::Body), kBright);
    length_ = text("0:00", textSize(TextRole::Body), kBright);
    seek_ = std::make_shared<SliderWidget>(0.0f, 0.0f, 1.0f);
    seek_->setFlexGrow(1);
    seek_->setAccessibilityLabel(fbx::xkit::tr("Position"));
    seek_->setOnChanged([this](float f) { if (decoder_) seekTo(f * decoder_->duration()); });
    auto line = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{now_, seek_, length_});
    line->setGap(10);
    line->setCrossAxisAlignment(CrossAxisAlignment::Center);

    play_label_ = std::make_shared<TextWidget>(ICON_PLAY, textSize(TextRole::Title));
    auto play = std::make_shared<ButtonWidget>(play_label_, [this] { if (decoder_) setPlaying(!decoder_->playing()); else openPicked(""); });
    play->setAccessibilityLabel(fbx::xkit::tr("Play or pause"));
    prev_ = button(ICON_SKIP_BACK, "The video before this one", [this] { step(-1); });
    next_ = button(ICON_SKIP_NEXT, "The next video", [this] { step(1); });
    vol_icon_ = std::make_shared<TextWidget>(ICON_VOLUME, textSize(TextRole::Subtitle));
    volume_slider_ = std::make_shared<SliderWidget>(1.0f, 0.0f, 1.0f);
    volume_slider_->setFixedSize(90, 20);
    volume_slider_->setAccessibilityLabel(fbx::xkit::tr("Volume"));
    volume_slider_->setOnChanged([this](float v) { setVolume(v); });
    volume_box_ = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{volume_slider_});
    std::vector<std::string> speeds;
    for (const double s : kSpeeds) speeds.push_back(std::format("{:g}×", s));
    auto speed = std::make_shared<DropdownWidget>(speeds, speed_, [this](int i) { setSpeed(i); });
    speed->setAccessibilityLabel(fbx::xkit::tr("Speed"));
    speed_box_ = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{speed});
    subs_box_ = std::make_shared<FlexRow>();
    sound_box_ = std::make_shared<FlexRow>();
    full_ = button("Full Screen", nullptr, [] { XApplication::setFullscreen(!XApplication::isFullscreen()); });
    auto space = std::make_shared<Spacer>(0, 0, true);
    auto row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        button("Open…", nullptr, [this] { openPicked(""); }), prev_, button("−10", "Back ten seconds", [this] { seekBy(-10); }), play,
        button("+10", "On ten seconds", [this] { seekBy(10); }), next_, vol_icon_, volume_box_, space, speed_box_, sound_box_, subs_box_, full_});
    row->setGap(8);
    row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    controls_ = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{line, row});
    controls_->setGap(6);
    controls_->setPadding(10);
    controls_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    controls_->setBackgroundColor(Color{kBar.r, kBar.g, kBar.b, 0.94f});
    controls_->setStackAnchor(StackAnchor::BottomLeft);

    subtitle_ = std::make_shared<FlexColumn>();
    subtitle_->setCrossAxisAlignment(CrossAxisAlignment::Center);
    subtitle_->setGap(1);
    subtitle_->setStackAnchor(StackAnchor::BottomLeft);

    note_ = text("", textSize(TextRole::Subtitle), kBright);
    note_box_ = std::make_shared<ContainerWidget>(note_);
    note_box_->setPadding(10);
    note_box_->setBorderRadius(radius::control);
    note_box_->setBackgroundColor(fbx::xkit::media::scrim);
    note_box_->setKeepColors(true);
    note_box_->setVisibility(false);

    list_ = std::make_shared<ListViewWidget>();
    list_->setPlain(true);
    list_->setAccessibilityLabel(fbx::xkit::tr("Videos"));
    list_->setOnOpen([this](size_t i) { if (i < files_.size()) openFromFolder(files_[i].path); });
    list_scroll_ = std::make_shared<ScrollViewWidget>(list_);
    list_scroll_->setFlexGrow(1);
    list_note_ = text("", textSize(TextRole::Body), kDim);
    list_note_->setWrap(true);   // (a sentence: on more lines when the list is narrow)
    choose_ = button("Choose Folder…", nullptr, [this] { if (bus_) MediaFolder::choose(*bus_, [this](MediaFolder::Got g) { haveFolder(std::move(g), true); }); });
    auto next_switch = std::make_shared<SwitchWidget>(false, [this](bool on) { play_next_ = on; AppSettings::save("next", on ? "1" : "0"); });
    next_switch->setAccessibilityLabel(fbx::xkit::tr("Go on to the next video by itself"));
    next_switch_ = next_switch;
    auto next_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{next_switch, text("Go on to the next by itself", textSize(TextRole::Body), kDim)});
    next_row->setGap(8);
    next_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    list_panel_ = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{choose_, list_note_, list_scroll_, next_row});
    list_panel_->setGap(8);
    list_panel_->setPadding(10);
    list_panel_->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    list_panel_->setBackgroundColor(fbx::xkit::withAlpha(fbx::xkit::media::bar, 0.97f));

    auto root = std::make_shared<StackWidget>(std::vector<std::shared_ptr<Widget>>{tap, subtitle_, list_panel_, note_box_, controls_, top_bar_});
    prev_->setDisabled(true);
    next_->setDisabled(true);
    XApplication::setOnShortcut([this](const InputMessage& m) { return key(m); });
    XApplication::setOnFrame([this] {
        open_now_.say({decoder_ ? opened_path_ : ""});
        frame();
    });
    XApplication::setOnEnding([this] { rememberPlace(); AppSettings::flush(); });
    XApplication::setOnCloseRequest([this] {
        closeVideo();
        AppSettings::flush();
        XApplication::closeWindow();
    });
    return root;
}

void App::start(XBusClient& bus, const std::string& first, bool again) {
    bus_ = &bus;
    XApplication::setTitle(fbx::xkit::tr("Video Player"));
    XApplication::setOnFullscreen([this](bool) { moved_ = Clock::now(); XApplication::wakeIn(3100); showList(); });
    AppSettings::load("volume", [this](const std::string& v) { setVolume(static_cast<float>(std::clamp(std::atoi(v.c_str()), 0, 100)) / 100.0f); });
    AppSettings::load("subtitles", [this](const std::string& v) { want_subtitles_ = v != "0"; if (!want_subtitles_ && decoder_) chooseSubtitles(0); });
    AppSettings::load("next", [this](const std::string& v) { play_next_ = v == "1"; next_switch_->setValue(play_next_); });
    AppSettings::load("recent", [this](const std::string& v) {
        std::vector<std::string> keys;
        for (size_t at = 0; at < v.size(); at += 9) keys.push_back("at." + v.substr(at, 8));
        for (auto& k : keys) if (k.size() == 11 && std::find(recent_.begin(), recent_.end(), k) == recent_.end()) recent_.push_back(k);
    });

    bus.OnBroadcast([this](const XBusMessage& m) {
        if (MediaFolder::isRevoked(m)) {
            if (!path_.empty() && decoder_) {
                closeVideo();
                title_->setText(fbx::xkit::tr("No video open"));
                XApplication::setTitle(fbx::xkit::tr("Video Player"));
            }
            path_.clear();
            folder_ = UniqueFd{};
            folder_name_.clear();
            files_.clear();
            beside_.clear();
            ++scans_;
            list_->setRows({});
            list_note_->setText(fbx::xkit::tr("The folder was taken back in Settings."));
            list_open_ = true;
            showList();
        }
        // The keyboard's and the desktop's play, pause and next.
        if (std::strcmp(m.service_name_, "com.freebsdx.MediaPlayer") != 0) return;
        using Op = MediaPlayerOpcode;
        const auto op = static_cast<Op>(m.opcode_);
        if (op == Op::StateChanged) {
            MediaPlayerState s{};
            std::memcpy(&s, m.payload_, sizeof(s));
            ours_ = std::strncmp(s.title_, reported_.title_, sizeof(s.title_)) == 0 && s.duration_ms_ == reported_.duration_ms_;
            return;
        }
        if (!ours_ || !decoder_) return;
        uint32_t v = 0;
        std::memcpy(&v, m.payload_, sizeof(v));
        if (op == Op::Play) setPlaying(true);
        else if (op == Op::Pause || op == Op::Stop || (op == Op::MediaKey && v == 1)) setPlaying(false);
        else if (op == Op::MediaKey && v == 0) setPlaying(!decoder_->playing());
        else if (op == Op::Next || (op == Op::MediaKey && v == 2)) step(1);
        else if (op == Op::Previous || (op == Op::MediaKey && v == 3)) step(-1);
        else if (op == Op::Seek) seekTo(v / 1000.0);
        else if (op == Op::SetVolume) setVolume(static_cast<float>(std::min(v, 100u)) / 100.0f);
    });

    // A file dragged out of Files comes open. From elsewhere it's a path this sandbox can't
    // open: ask through the picker, starting in its folder.
    XApplication::setOnDrop("text/uri-list", [this](float, float, const std::string& data) {
        const std::string path = uriToPath(data);
        const auto fd = XApplication::takeDroppedFile();
        if (video::isSubtitle(nameOf(path)) && fd && decoder_) {
            subtitlesFrom(fd.get(), nameOf(path));
            return;
        }
        if (path.empty() || !video::isVideo(nameOf(path))) return;
        if (!fd) return openPicked(folderOf(path));
        opened_path_ = path;
        openFd(fd.get(), path, folder_ && path.starts_with(folder_name_ + "/") ? path.substr(folder_name_.size() + 1) : "");
    });

    MediaFolder::open(bus, [this](MediaFolder::Got g) { haveFolder(std::move(g), false); });
    showList();
    // (This runs before the sandbox starts, so a path still opens.)
    if (!first.empty()) {
        const UniqueFd fd(::open(first.c_str(), O_RDONLY | O_CLOEXEC));
        opened_path_ = first;
        if (fd && openFd(fd.get(), first, "") && again) setPlaying(false);      // (nothing plays by itself at sign-in)
        else note(fbx::xkit::trf("Couldn't open {0}", {nameOf(first)}));
    }
}

}  // namespace

int main(int argc, char** argv) {
    video::prepareEncodings();
    std::string first;
    // xshell opens files with "--open <path>"; a bare path works too.
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--open") { if (i + 1 < argc) first = argv[i + 1]; break; }
        if (!a.empty() && a[0] != '-') { first = a; break; }
    }
    static App app;   // (its threads may outlast main's end)
    auto root = app.build();
    return XApplication::Run(root, "/tmp/freebsdx.sock", /*sandboxed=*/false, /*is_shell=*/false,
                             [first, again = OpenFilesNow::from(argc, argv).again](XBusClient& bus) { app.start(bus, first, again); });
}
