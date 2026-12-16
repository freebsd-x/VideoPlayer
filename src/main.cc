// VideoPlayer.xapp — Native video player for FreeBSD-X
//
// Features:
//   • FFmpeg software decode (H.264, H.265, VP9, AV1, …) via XVideoSurface
//   • Audio through AudioService SHM ring (44100 Hz stereo int16)
//   • Transport controls: play/pause, seek slider, time display, volume
//   • File open via argv[1], drag-and-drop ("text/uri-list"), or LaunchWithFile
//   • Registers as MIME handler for video/* on first launch

#include "xkit/widget.h"
#include "xkit/app_settings.h"
#include "xkit/application.h"
#include "xkit/video_surface.h"
#include "xkit/xbus_client.h"
#include "xkit/file_dialog.h"
#include "shared/protocol.h"
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <format>
#include <algorithm>

using namespace fbx::xkit;
using namespace fbx::shared;

// XBus client pointer set in on_init — used by play/stop callbacks to
// keep the screen on (no dimming, no locking) while video is playing.
static XBusClient* g_xbus = nullptr;

static void idleHold() {
    if (g_xbus)
        g_xbus->Call("com.freebsdx.Idle",
                     static_cast<uint32_t>(IdleOpcode::Hold), {}, nullptr);
}
static void idleRelease() {
    if (g_xbus)
        g_xbus->Call("com.freebsdx.Idle",
                     static_cast<uint32_t>(IdleOpcode::Release), {}, nullptr);
}

// ── Helpers ───────────────────────────────────────────────────────────────────

static std::string fmtTime(double secs) {
    int s  = static_cast<int>(secs);
    int h  = s / 3600; s %= 3600;
    int m  = s / 60;   s %= 60;
    if (h > 0)
        return std::format("{:d}:{:02d}:{:02d}", h, m, s);
    return std::format("{:d}:{:02d}", m, s);
}

// Strip "file://" prefix and trim whitespace/newlines from a URI
static std::string uriToPath(const std::string& uri) {
    std::string p = uri;
    if (p.starts_with("file://")) p = p.substr(7);
    while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' '))
        p.pop_back();
    return p;
}

static bool isVideoExtension(const std::string& path) {
    static const char* exts[] = {
        ".mp4", ".mkv", ".avi", ".mov", ".webm", ".flv",
        ".m4v", ".mpg", ".mpeg", ".ts", ".wmv", nullptr
    };
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    for (int i = 0; exts[i]; ++i)
        if (lower.ends_with(exts[i])) return true;
    return false;
}

// ── App ───────────────────────────────────────────────────────────────────────

int main(int argc, char** argv) {
    // 1024 × 640: 16:10 letterbox-friendly default
    constexpr uint32_t kVidW = 960, kVidH = 540;
    constexpr float kCtrlH = 88.0f;

    auto video = std::make_shared<XVideoSurface>(kVidW, kVidH);

    // ── Status / title label ──────────────────────────────────────────────────
    auto title_w = std::make_shared<TextWidget>("No file loaded", 13.0f);
    title_w->setColor(Color{0.7f, 0.7f, 0.7f, 1.0f});

    // ── Time labels ───────────────────────────────────────────────────────────
    auto time_cur_w = std::make_shared<TextWidget>("0:00", 12.0f);
    auto time_dur_w = std::make_shared<TextWidget>("0:00", 12.0f);
    time_cur_w->setColor(Color{0.85f, 0.85f, 0.85f, 1.0f});
    time_dur_w->setColor(Color{0.85f, 0.85f, 0.85f, 1.0f});

    // ── Seek slider ───────────────────────────────────────────────────────────
    auto seek_slider = std::make_shared<SliderWidget>(0.0f, 0.0f, 1.0f);
    seek_slider->setFlexGrow(1.0f);
    seek_slider->setAccessibilityLabel("Position");
    seek_slider->setOnChanged([&v = *video, time_cur = time_cur_w](float frac) {
        double target = frac * v.duration();
        v.seek(target);
        time_cur->setText(fmtTime(target));
    });

    // ── Play / Pause button ───────────────────────────────────────────────────
    auto play_label = std::make_shared<TextWidget>("▶", 18.0f);
    auto play_btn   = std::make_shared<ButtonWidget>(play_label,
        [&v = *video, lbl = play_label]() {
            v.togglePlayPause();
            bool now_playing = v.isPlaying();
            lbl->setText(now_playing ? "⏸" : "▶");
            if (now_playing) idleHold(); else idleRelease();
        });
    play_btn->setAccessibilityLabel("Play or pause");   // (its symbol says nothing to a screen reader)

    // ── Stop button ───────────────────────────────────────────────────────────
    auto stop_btn = std::make_shared<ButtonWidget>(
        std::make_shared<TextWidget>("⏹", 18.0f),
        [&v = *video, lbl = play_label, sl = seek_slider,
         tc = time_cur_w]() {
            v.seek(0.0);
            v.pause();
            lbl->setText("▶");
            sl->setValue(0.0f);
            tc->setText("0:00");
            idleRelease();
        });
    stop_btn->setAccessibilityLabel("Stop");

    // ── Volume slider ─────────────────────────────────────────────────────────
    auto vol_icon   = std::make_shared<TextWidget>("🔊", 14.0f);
    auto vol_slider = std::make_shared<SliderWidget>(1.0f, 0.0f, 1.0f);
    vol_slider->setFixedSize(80.0f, 20.0f);
    vol_slider->setAccessibilityLabel("Volume");
    vol_slider->setOnChanged([&v = *video](float val) {
        v.setVolume(val);
        AppSettings::save("volume", std::to_string(std::lround(val * 100.0f)));
    });

    // ── Position callback from decode thread ─────────────────────────────────
    video->setOnPositionChanged([sl = seek_slider.get(),
                                  tc = time_cur_w.get()](double pos, double dur) {
        if (dur > 0.001) sl->setValue(static_cast<float>(pos / dur));
        tc->setText(fmtTime(pos));
    });

    video->setOnEndOfStream([lbl = play_label.get()]() {
        lbl->setText("▶");
        idleRelease(); // playback ended — the screen may go dark again
    });

    video->setOnOpened([td = time_dur_w.get(), title = title_w.get(),
                         sl = seek_slider.get()](double dur) {
        td->setText(fmtTime(dur));
        sl->setValue(0.0f);
    });

    // ── Open ──────────────────────────────────────────────────────────────────
    // The app is sandboxed: past start-up it can't open a path. The user picks
    // in the shell's file picker and it receives that one file.
    auto show_opened = [&v = *video, lbl = play_label, title = title_w](bool ok, const std::string& path) {
        const auto sep = path.rfind('/');
        const std::string name = sep != std::string::npos ? path.substr(sep + 1) : path;
        if (ok) {
            v.play();
            lbl->setText("⏸");
            idleHold(); // keep the screen on while video plays
            title->setText(name);
        } else {
            title->setText("Can't play " + name);
        }
    };
    auto pick_file = [&v = *video, show_opened, title = title_w](const std::string& dir) {
        auto* bus = XApplication::getBus();
        if (!bus) return;
        XFileDialog::pickToOpen(*bus, "Open Video", dir, [&v, show_opened, title](XFileDialog::Picked p) {
            if (p.cancelled) return;
            if (!p.fd) { title->setText("Couldn't open that file: " + p.error); return; }
            show_opened(v.open(p.fd.get(), p.path), p.path);
        });
    };
    auto open_btn = std::make_shared<ButtonWidget>("Open…", [pick_file]() { pick_file(""); });

    // ── Controls bar ─────────────────────────────────────────────────────────
    auto controls_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
        open_btn,
        std::make_shared<Spacer>(8, 0),
        play_btn,
        std::make_shared<Spacer>(8, 0),
        stop_btn,
        std::make_shared<Spacer>(12, 0),
        time_cur_w,
        std::make_shared<Spacer>(6, 0),
        seek_slider,
        std::make_shared<Spacer>(6, 0),
        time_dur_w,
        std::make_shared<Spacer>(12, 0),
        vol_icon,
        std::make_shared<Spacer>(4, 0),
        vol_slider,
    });
    controls_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    controls_row->setGap(0.0f);
    controls_row->setPadding(12.0f);
    controls_row->setFixedSize(0.0f, kCtrlH);   // full window width (0 = auto), fixed height
    controls_row->setBackgroundColor(Color{0.12f, 0.12f, 0.14f, 1.0f});

    // ── Root layout ───────────────────────────────────────────────────────────
    // Title bar, the video filling the space between, the controls along the
    // bottom — all window-wide (it was a fixed 960x540 video and a 960 px
    // control bar floating in the 1200x820 window).
    auto title_bar = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{title_w});
    title_bar->setPadding(8.0f);
    title_bar->setBackgroundColor(Color{0.08f, 0.08f, 0.10f, 1.0f});
    // The surface has its own fixed size; centre it in a black area that takes
    // the window's remaining height (letterboxed), so the controls sit at the bottom.
    auto video_area = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{video});
    video_area->setFlexGrow(1.0f);
    video_area->setMainAxisAlignment(MainAxisAlignment::Center);
    video_area->setCrossAxisAlignment(CrossAxisAlignment::Center);
    video_area->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 1.0f});
    video_area->setKeepColors(true);   // the letterbox stays black in the light theme
    auto root = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{
        title_bar,
        video_area,
        controls_row,
    });
    root->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
    root->setGap(0.0f);
    root->setBackgroundColor(Color{0.0f, 0.0f, 0.0f, 1.0f});

    // ── Pre-load from command line ────────────────────────────────────────────
    std::string preload_path;
    // xshell opens files with "--open <path>"; a bare path works too.
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--open") { if (i + 1 < argc) preload_path = argv[i + 1]; break; }
        if (!a.empty() && a[0] != '-') { preload_path = a; break; }
    }

    return XApplication::Run(root, "/tmp/freebsdx.sock", /*sandboxed=*/false,
                              /*is_shell=*/false,
        [show_opened, pick_file, preload_path, video, vol_slider](XBusClient& xbus) {
            g_xbus = &xbus; // enable idleHold/idleRelease calls
            video->setBus(&xbus);   // its sound goes through the audio service
            AppSettings::load("volume", [video, vol_slider](const std::string& kept) {
                const float v = static_cast<float>(std::clamp(std::atoi(kept.c_str()), 0, 100)) / 100.0f;
                vol_slider->setValue(v);
                video->setVolume(v);
            });

            // Register as default MIME handler for video/*
            {
                MimeSetDefaultRequest req{};
                std::strncpy(req.mime_type_, "video/*", sizeof(req.mime_type_) - 1);
                std::strncpy(req.app_id_, "com.freebsdx.videoplayer",
                             sizeof(req.app_id_) - 1);
                xbus.Call("com.freebsdx.MIME",
                          static_cast<uint32_t>(MimeOpcode::SetDefaultHandler),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                          nullptr);
            }

            // A file dragged out of Files comes open. From elsewhere it's a path this
            // sandbox can't open: ask through the picker, starting in its folder.
            XApplication::setOnDrop("text/uri-list",
                [&v = *video, show_opened, pick_file](float, float, const std::string& data) {
                    std::string path = uriToPath(data);
                    if (path.empty() || !isVideoExtension(path)) return;
                    if (const auto fd = XApplication::takeDroppedFile()) {
                        show_opened(v.open(fd.get(), path), path);
                        return;
                    }
                    const auto sep = path.rfind('/');
                    pick_file(sep != std::string::npos ? path.substr(0, sep) : "");
                });

            XApplication::setTitle("Video Player");

            // Load pre-specified file
            // (this runs before the sandbox starts, so a path still opens)
            if (!preload_path.empty()) show_opened(video->open(preload_path), preload_path);
        });
}
