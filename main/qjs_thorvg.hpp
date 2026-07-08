#pragma once

#include <cstddef>
#include <cstdint>

#include "quickjs.h"

class QjsThorvg final {
public:
    static constexpr std::int32_t kRootId = 1;
    static constexpr std::size_t kMaxNodes = 256;
    static constexpr std::size_t kMaxTextures = 32;
    static constexpr std::size_t kMaxFontSlots = 16;
    static constexpr std::size_t kTextCapacityBytes = 512;

    enum class NodeType : std::uint8_t {
        View = 0,
        Text = 1,
        Image = 2,
    };

    enum class PixelFormat : std::uint8_t {
        Rgba4444 = 2,
        Rgba8888 = 3,
    };

    // IDs intentionally match PocketJS's append-only property ABI.
    enum class Property : std::uint8_t {
        Width = 1,
        Height = 2,
        InsetTop = 25,
        InsetLeft = 28,
        Display = 29,
        BackgroundColor = 64,
        Radius = 68,
        Opacity = 69,
        BorderColor = 70,
        BorderWidth = 71,
        TextColor = 96,
        FontSlot = 97,
        Tracking = 100,
        TranslateX = 128,
        TranslateY = 129,
        Scale = 130,
        Rotate = 131,
        ScaleX = 132,
        ScaleY = 133,
    };

    [[nodiscard]] static QjsThorvg& instance() noexcept;

    QjsThorvg(const QjsThorvg&) = delete;
    QjsThorvg& operator=(const QjsThorvg&) = delete;
    QjsThorvg(QjsThorvg&&) = delete;
    QjsThorvg& operator=(QjsThorvg&&) = delete;

    // Installs globalThis.ui and creates the stable root node.
    [[nodiscard]] bool initialize(JSContext* context) noexcept;
    void shutdown() noexcept;

    // The display backend supplies an ARGB8888/ABGR8888 framebuffer later.
    [[nodiscard]] bool set_render_target(
        std::uint32_t* pixels,
        std::uint32_t stride,
        std::uint32_t width,
        std::uint32_t height) const noexcept;
    [[nodiscard]] bool render(bool clear = true) const noexcept;

    [[nodiscard]] bool is_initialized() const noexcept;
    [[nodiscard]] bool is_dirty() const noexcept;

private:
    struct Impl;

    QjsThorvg() noexcept = default;
    ~QjsThorvg();

    static JSValue dispatch(
        JSContext* context,
        JSValueConst this_value,
        int argc,
        JSValueConst* argv,
        int magic);

    Impl* impl_ = nullptr;
};
