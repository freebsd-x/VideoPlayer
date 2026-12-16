#pragma once
// The picture: as large as fits in the window less what's kept clear at its top and
// bottom, at its own shape, on black.

#include "xkit/element.h"
#include "xkit/render_node.h"
#include "xkit/widget.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace video {

class VideoView : public fbx::xkit::Widget {
public:
    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0;
    uint64_t version = 0;               // another picture, another number
    float clear_top = 0, clear_bottom = 0;

    VideoView() noexcept { setKeepColors(true); }
    [[nodiscard]] std::shared_ptr<fbx::xkit::Element> createElement() noexcept override;
};

class RenderVideo : public fbx::xkit::RenderNode {
public:
    explicit RenderVideo(std::weak_ptr<VideoView> view) noexcept : view_(std::move(view)) {}
    [[nodiscard]] fbx::xkit::Size performLayout(const fbx::xkit::Constraints& c) noexcept override {
        return c.clamp({c.max_width_, c.max_height_});
    }
    void paintSelf(fbx::xrender::DisplayList& dl, fbx::xkit::Offset off) noexcept override {
        using namespace fbx;
        const auto v = view_.lock();
        if (!v) return;
        shared::RectData black{};
        black.x_ = off.x_;
        black.y_ = off.y_;
        black.width_ = size_.width_;
        black.height_ = size_.height_;
        black.a_ = 1.0f;
        dl.addCommand(shared::CommandType::DrawRect, {reinterpret_cast<const uint8_t*>(&black), sizeof(black)});
        if (v->rgba.empty() || !v->width || !v->height) return;
        const float room = std::max(1.0f, size_.height_ - v->clear_top - v->clear_bottom);
        const float fit = std::min(size_.width_ / static_cast<float>(v->width), room / static_cast<float>(v->height));
        shared::ImageData img{};
        img.width_ = static_cast<float>(v->width) * fit;
        img.height_ = static_cast<float>(v->height) * fit;
        img.x_ = off.x_ + (size_.width_ - img.width_) / 2;
        img.y_ = off.y_ + v->clear_top + (room - img.height_) / 2;
        if (v->version != drawn_ || !id_) { id_ = xkit::nextImageId(); drawn_ = v->version; }   // (new content: a new id)
        img.texture_id_ = id_;
        img.pixel_ptr_ = v->rgba.data();
        img.pixel_width_ = v->width;
        img.pixel_height_ = v->height;
        dl.addCommand(shared::CommandType::DrawImage, {reinterpret_cast<const uint8_t*>(&img), sizeof(img)});
    }

private:
    std::weak_ptr<VideoView> view_;
    uint32_t id_ = 0;
    uint64_t drawn_ = 0;
};

class VideoViewElement : public fbx::xkit::Element {
public:
    explicit VideoViewElement(std::shared_ptr<VideoView> view) noexcept {
        renderNode_ = std::make_shared<RenderVideo>(view);
        widget_ = std::move(view);
    }
    void mount(std::shared_ptr<fbx::xkit::Element> parent) noexcept override {
        parent_ = parent;
        renderNode_->setOwnerElement(shared_from_this());
    }
    void update(std::shared_ptr<fbx::xkit::Widget>) noexcept override {}
    void unmount() noexcept override { parent_.reset(); }
};

inline std::shared_ptr<fbx::xkit::Element> VideoView::createElement() noexcept {
    return std::make_shared<VideoViewElement>(std::static_pointer_cast<VideoView>(shared_from_this()));
}

}  // namespace video
