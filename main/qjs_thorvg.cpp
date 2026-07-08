#include "qjs_thorvg.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wignored-qualifiers"
#include "thorvg_capi.h"
#pragma GCC diagnostic pop

namespace {

constexpr char kTag[] = "qjs_thorvg";
constexpr std::uint32_t kPsramCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
constexpr std::uint32_t kSlotMask = 0xffffU;
constexpr std::uint32_t kMaxGeneration = 0x7fffU;
constexpr std::size_t kMaxTreeDepth = 64U;
constexpr std::uint32_t kMaxTextureDimension = 512U;
constexpr std::uint32_t kStyleMagic = 0x54534344U;
constexpr std::uint16_t kStyleVersion = 1U;
constexpr std::uint32_t kFontMagic = 0x41464344U;
constexpr std::uint16_t kFontVersion = 2U;
constexpr std::size_t kFontHeaderSize = 16U;
constexpr std::size_t kFontCmapEntrySize = 8U;

enum Operation : int {
    CreateNode,
    DestroyNode,
    InsertBefore,
    RemoveChild,
    SetStyle,
    SetProp,
    SetText,
    ReplaceText,
    UploadTexture,
    SetImage,
    SetSprite,
    SetFocus,
    LoadStyles,
    LoadFontAtlas,
    MeasureText,
};

struct Binding {
    const char* name;
    int argc;
    Operation operation;
};

constexpr Binding kBindings[] {
    {"createNode", 1, CreateNode},
    {"destroyNode", 1, DestroyNode},
    {"insertBefore", 3, InsertBefore},
    {"removeChild", 2, RemoveChild},
    {"setStyle", 2, SetStyle},
    {"setProp", 3, SetProp},
    {"setText", 2, SetText},
    {"replaceText", 2, ReplaceText},
    {"uploadTexture", 4, UploadTexture},
    {"setImage", 2, SetImage},
    {"setSprite", 5, SetSprite},
    {"setFocus", 1, SetFocus},
    {"loadStyles", 1, LoadStyles},
    {"loadFontAtlas", 1, LoadFontAtlas},
    {"measureText", 2, MeasureText},
};

[[nodiscard]] std::uint16_t read_u16(const std::uint8_t* data) noexcept
{
    return static_cast<std::uint16_t>(data[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[1]) << 8U);
}

[[nodiscard]] std::uint32_t read_u32(const std::uint8_t* data) noexcept
{
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8U) |
           (static_cast<std::uint32_t>(data[2]) << 16U) |
           (static_cast<std::uint32_t>(data[3]) << 24U);
}

[[nodiscard]] float bits_to_float(const std::uint32_t bits) noexcept
{
    float result = 0.0F;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

[[nodiscard]] bool is_power_of_two(const std::uint32_t value) noexcept
{
    return value != 0U && (value & (value - 1U)) == 0U;
}

[[nodiscard]] std::uint8_t color_r(const std::uint32_t abgr) noexcept
{
    return static_cast<std::uint8_t>(abgr & 0xffU);
}

[[nodiscard]] std::uint8_t color_g(const std::uint32_t abgr) noexcept
{
    return static_cast<std::uint8_t>((abgr >> 8U) & 0xffU);
}

[[nodiscard]] std::uint8_t color_b(const std::uint32_t abgr) noexcept
{
    return static_cast<std::uint8_t>((abgr >> 16U) & 0xffU);
}

[[nodiscard]] std::uint8_t color_a(const std::uint32_t abgr) noexcept
{
    return static_cast<std::uint8_t>((abgr >> 24U) & 0xffU);
}

[[nodiscard]] bool js_i32(JSContext* context, JSValueConst value, std::int32_t& out) noexcept
{
    return JS_ToInt32(context, &out, value) == 0;
}

[[nodiscard]] bool js_f64(JSContext* context, JSValueConst value, double& out) noexcept
{
    return JS_ToFloat64(context, &out, value) == 0 && std::isfinite(out);
}

struct BufferView {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0U;
};

[[nodiscard]] bool js_buffer(JSContext* context, JSValueConst value, BufferView& out) noexcept
{
    std::size_t size = 0U;
    if (std::uint8_t* bytes = JS_GetArrayBuffer(context, &size, value); bytes != nullptr) {
        out = {bytes, size};
        return true;
    }
    JS_FreeValue(context, JS_GetException(context));

    std::size_t offset = 0U;
    std::size_t length = 0U;
    std::size_t bytes_per_element = 0U;
    JSValue array_buffer =
        JS_GetTypedArrayBuffer(context, value, &offset, &length, &bytes_per_element);
    if (JS_IsException(array_buffer)) {
        JS_FreeValue(context, JS_GetException(context));
        return false;
    }

    std::size_t buffer_size = 0U;
    std::uint8_t* bytes = JS_GetArrayBuffer(context, &buffer_size, array_buffer);
    JS_FreeValue(context, array_buffer);
    if (bytes == nullptr || offset > buffer_size || length > buffer_size - offset) {
        return false;
    }
    out = {bytes + offset, length};
    return true;
}

}  // namespace

struct QjsThorvg::Impl {
    enum PaintDirty : std::uint8_t {
        PaintClean = 0U,
        GeometryDirty = 1U << 0U,
        StyleDirty = 1U << 1U,
        TransformDirty = 1U << 2U,
        StateDirty = 1U << 3U,
        ImageSizeDirty = 1U << 4U,
        AllPaintDirty = GeometryDirty | StyleDirty | TransformDirty | StateDirty | ImageSizeDirty,
    };

    struct Node {
        bool alive = false;
        std::uint16_t generation = 0U;
        NodeType type = NodeType::View;
        std::uint16_t parent = 0U;
        std::uint16_t first_child = 0U;
        std::uint16_t previous = 0U;
        std::uint16_t next = 0U;
        Tvg_Paint group = nullptr;
        Tvg_Paint visual = nullptr;
        Tvg_Paint image = nullptr;
        char* text = nullptr;
        std::size_t text_size = 0U;
        float width = 0.0F;
        float height = 0.0F;
        float x = 0.0F;
        float y = 0.0F;
        float translate_x = 0.0F;
        float translate_y = 0.0F;
        float radius = 0.0F;
        float opacity = 1.0F;
        float border_width = 0.0F;
        float scale = 1.0F;
        float scale_x = 1.0F;
        float scale_y = 1.0F;
        float rotate = 0.0F;
        float tracking = 0.0F;
        std::uint32_t background = 0x00000000U;
        std::uint32_t border = 0x00000000U;
        std::uint32_t text_color = 0xff000000U;
        std::int32_t style_id = -1;
        std::int32_t texture = -1;
        std::uint8_t font_slot = 0U;
        std::uint8_t paint_dirty = AllPaintDirty;
        bool visible = true;
        std::uint32_t dynamic_props[5] {};
    };

    struct Texture {
        std::uint32_t* pixels = nullptr;
        std::uint32_t width = 0U;
        std::uint32_t height = 0U;
    };

    struct FontAtlas {
        std::uint8_t* bytes = nullptr;
        std::size_t size = 0U;
        std::uint16_t glyph_count = 0U;
        std::uint8_t line_height = 0U;
    };

    JSContext* context = nullptr;
    Node nodes[kMaxNodes] {};
    Texture textures[kMaxTextures] {};
    FontAtlas fonts[kMaxFontSlots] {};
    std::size_t texture_count = 0U;
    std::uint8_t* styles = nullptr;
    std::size_t styles_size = 0U;
    std::uint16_t style_count = 0U;
    std::int32_t focused_id = 0;
    Tvg_Canvas canvas = nullptr;
    bool root_on_canvas = false;
    bool dirty = true;

    [[nodiscard]] std::int32_t handle(const std::uint16_t slot) const noexcept
    {
        return static_cast<std::int32_t>(
            (static_cast<std::uint32_t>(nodes[slot].generation) << 16U) | slot);
    }

    [[nodiscard]] Node* find(const std::int32_t id) noexcept
    {
        if (id <= 0) return nullptr;
        const auto raw = static_cast<std::uint32_t>(id);
        const auto slot = static_cast<std::uint16_t>(raw & kSlotMask);
        const auto generation = static_cast<std::uint16_t>(raw >> 16U);
        if (slot == 0U || slot >= kMaxNodes) return nullptr;
        Node& node = nodes[slot];
        return node.alive && node.generation == generation ? &node : nullptr;
    }

    [[nodiscard]] std::uint16_t slot_of(const Node& node) const noexcept
    {
        return static_cast<std::uint16_t>(&node - nodes);
    }

    void reset_visual_defaults(Node& node) noexcept
    {
        node.width = 0.0F;
        node.height = 0.0F;
        node.x = 0.0F;
        node.y = 0.0F;
        node.translate_x = 0.0F;
        node.translate_y = 0.0F;
        node.radius = 0.0F;
        node.opacity = 1.0F;
        node.border_width = 0.0F;
        node.scale = 1.0F;
        node.scale_x = 1.0F;
        node.scale_y = 1.0F;
        node.rotate = 0.0F;
        node.tracking = 0.0F;
        node.background = 0x00000000U;
        node.border = 0x00000000U;
        node.text_color = 0xff000000U;
        node.font_slot = 0U;
        node.visible = true;
    }

    void reset_style_properties(Node& node) noexcept
    {
        const Node previous = node;
        reset_visual_defaults(node);
        auto restore = [&](const std::uint8_t prop, const double value) {
            if (prop_is_dynamic(previous, prop)) (void)apply_prop(node, prop, value, false);
        };
        restore(1U, previous.width);
        restore(2U, previous.height);
        restore(25U, previous.y);
        restore(28U, previous.x);
        restore(29U, previous.visible ? 0.0 : 1.0);
        restore(64U, previous.background);
        restore(68U, previous.radius);
        restore(69U, previous.opacity);
        restore(70U, previous.border);
        restore(71U, previous.border_width);
        restore(96U, previous.text_color);
        restore(97U, previous.font_slot);
        restore(100U, previous.tracking);
        restore(128U, previous.translate_x);
        restore(129U, previous.translate_y);
        restore(130U, previous.scale);
        restore(131U, previous.rotate);
        restore(132U, previous.scale_x);
        restore(133U, previous.scale_y);
        mark_paint_dirty(node, AllPaintDirty);
    }

    [[nodiscard]] bool prop_is_dynamic(const Node& node, const std::uint8_t prop) const noexcept
    {
        return prop < 160U && (node.dynamic_props[prop / 32U] & (1U << (prop % 32U))) != 0U;
    }

    void mark_prop_dynamic(Node& node, const std::uint8_t prop) noexcept
    {
        if (prop < 160U) node.dynamic_props[prop / 32U] |= 1U << (prop % 32U);
    }

    void mark_paint_dirty(Node& node, const std::uint8_t flags) noexcept
    {
        node.paint_dirty = static_cast<std::uint8_t>(node.paint_dirty | flags);
        dirty = true;
    }

    [[nodiscard]] bool apply_prop(
        Node& node,
        const std::uint8_t prop,
        const double value,
        const bool dynamic) noexcept
    {
        if (dynamic) mark_prop_dynamic(node, prop);
        std::uint8_t flags = PaintClean;
        switch (prop) {
            case 1:
                node.width = static_cast<float>(std::max(0.0, value));
                flags = GeometryDirty | TransformDirty | ImageSizeDirty;
                break;
            case 2:
                node.height = static_cast<float>(std::max(0.0, value));
                flags = GeometryDirty | TransformDirty | ImageSizeDirty;
                break;
            case 25: node.y = static_cast<float>(value); flags = TransformDirty; break;
            case 28: node.x = static_cast<float>(value); flags = TransformDirty; break;
            case 29:
                node.visible = static_cast<std::int32_t>(value) == 0;
                flags = StateDirty;
                break;
            case 64:
                node.background = static_cast<std::uint32_t>(value);
                flags = StyleDirty;
                break;
            case 68:
                node.radius = static_cast<float>(std::max(0.0, value));
                flags = GeometryDirty;
                break;
            case 69:
                node.opacity = static_cast<float>(std::clamp(value, 0.0, 1.0));
                flags = StateDirty;
                break;
            case 70:
                node.border = static_cast<std::uint32_t>(value);
                flags = StyleDirty;
                break;
            case 71:
                node.border_width = static_cast<float>(std::max(0.0, value));
                flags = StyleDirty;
                break;
            case 96: node.text_color = static_cast<std::uint32_t>(value); break;
            case 97: node.font_slot = static_cast<std::uint8_t>(value); break;
            case 100: node.tracking = static_cast<float>(value); break;
            case 128:
                node.translate_x = static_cast<float>(value);
                flags = TransformDirty;
                break;
            case 129:
                node.translate_y = static_cast<float>(value);
                flags = TransformDirty;
                break;
            case 130: node.scale = static_cast<float>(value); flags = TransformDirty; break;
            case 131: node.rotate = static_cast<float>(value); flags = TransformDirty; break;
            case 132: node.scale_x = static_cast<float>(value); flags = TransformDirty; break;
            case 133: node.scale_y = static_cast<float>(value); flags = TransformDirty; break;
            default:
                // Valid PocketJS properties not yet consumed by the explicit-coordinate renderer.
                if (prop > 0U && prop < 160U) {
                    dirty = true;
                    return true;
                }
                return false;
        }
        if (flags != PaintClean) mark_paint_dirty(node, flags);
        else dirty = true;
        return true;
    }

    void flush_paint(Node& node) noexcept
    {
        const std::uint8_t flags = node.paint_dirty;
        if (flags == PaintClean) return;

        if ((flags & GeometryDirty) != 0U && node.visual != nullptr) {
            (void)tvg_shape_reset(node.visual);
            if (node.width > 0.0F && node.height > 0.0F) {
                const float radius = std::min(node.radius, std::min(node.width, node.height) * 0.5F);
                (void)tvg_shape_append_rect(
                    node.visual, 0.0F, 0.0F, node.width, node.height, radius, radius, true);
            }
        }

        if ((flags & StyleDirty) != 0U && node.visual != nullptr) {
            (void)tvg_shape_set_fill_color(
                node.visual,
                color_r(node.background),
                color_g(node.background),
                color_b(node.background),
                color_a(node.background));
            (void)tvg_shape_set_stroke_width(node.visual, node.border_width);
            (void)tvg_shape_set_stroke_color(
                node.visual,
                color_r(node.border),
                color_g(node.border),
                color_b(node.border),
                color_a(node.border));
        }

        if ((flags & ImageSizeDirty) != 0U && node.image != nullptr &&
            node.width > 0.0F && node.height > 0.0F) {
            (void)tvg_picture_set_size(node.image, node.width, node.height);
        }

        if ((flags & TransformDirty) != 0U) {
            const float radians = node.rotate * 0.01745329251994329577F;
            const float cosine = std::cos(radians);
            const float sine = std::sin(radians);
            const float sx = node.scale * node.scale_x;
            const float sy = node.scale * node.scale_y;
            const float a = cosine * sx;
            const float b = -sine * sy;
            const float c = sine * sx;
            const float d = cosine * sy;
            const float cx = node.width * 0.5F;
            const float cy = node.height * 0.5F;
            Tvg_Matrix matrix {
                .e11 = a,
                .e12 = b,
                .e13 = node.x + node.translate_x + cx - a * cx - b * cy,
                .e21 = c,
                .e22 = d,
                .e23 = node.y + node.translate_y + cy - c * cx - d * cy,
                .e31 = 0.0F,
                .e32 = 0.0F,
                .e33 = 1.0F,
            };
            (void)tvg_paint_set_transform(node.group, &matrix);
        }

        if ((flags & StateDirty) != 0U) {
            (void)tvg_paint_set_opacity(
                node.group,
                static_cast<std::uint8_t>(std::clamp(node.opacity, 0.0F, 1.0F) * 255.0F));
            (void)tvg_paint_set_visible(node.group, node.visible);
        }
        node.paint_dirty = PaintClean;
    }

    void flush_paints() noexcept
    {
        for (Node& node : nodes) {
            if (node.alive) flush_paint(node);
        }
    }

    [[nodiscard]] bool create_root() noexcept
    {
        Node& root = nodes[1];
        root.alive = true;
        root.type = NodeType::View;
        root.group = tvg_scene_new();
        if (root.group == nullptr) return false;
        (void)tvg_paint_ref(root.group);
        return true;
    }

    [[nodiscard]] std::int32_t create_node(const std::int32_t type_value) noexcept
    {
        if (type_value < 0 || type_value > 2) return 0;
        for (std::uint16_t slot = 2U; slot < kMaxNodes; ++slot) {
            Node& node = nodes[slot];
            if (node.alive) continue;
            const std::uint16_t generation = node.generation;
            node = Node {};
            node.generation = generation;
            node.alive = true;
            node.type = static_cast<NodeType>(type_value);
            node.group = tvg_scene_new();
            if (node.group == nullptr) {
                node.alive = false;
                return 0;
            }
            (void)tvg_paint_ref(node.group);
            if (node.type == NodeType::View) {
                node.visual = tvg_shape_new();
                if (node.visual == nullptr) {
                    (void)tvg_paint_unref(node.group, true);
                    node = Node {};
                    node.generation = generation;
                    return 0;
                }
                // Reserve enough ThorVG path storage for a rounded rectangle and
                // create its stroke object now, not on the first property update.
                (void)tvg_shape_append_rect(
                    node.visual, 0.0F, 0.0F, 1.0F, 1.0F, 0.5F, 0.5F, true);
                (void)tvg_shape_reset(node.visual);
                (void)tvg_shape_set_stroke_width(node.visual, 0.0F);
                if (tvg_scene_add(node.group, node.visual) != TVG_RESULT_SUCCESS) {
                    (void)tvg_paint_rel(node.visual);
                    (void)tvg_paint_unref(node.group, true);
                    node = Node {};
                    node.generation = generation;
                    return 0;
                }
            } else if (node.type == NodeType::Text) {
                node.text = static_cast<char*>(
                    heap_caps_malloc(kTextCapacityBytes + 1U, kPsramCaps));
                if (node.text == nullptr) {
                    (void)tvg_paint_unref(node.group, true);
                    node = Node {};
                    node.generation = generation;
                    return 0;
                }
                node.text[0] = '\0';
            }
            flush_paint(node);
            dirty = true;
            return handle(slot);
        }
        return 0;
    }

    void unlink(Node& node) noexcept
    {
        if (node.parent == 0U) return;
        Node& parent = nodes[node.parent];
        const std::uint16_t slot = slot_of(node);
        if (node.previous != 0U) nodes[node.previous].next = node.next;
        else parent.first_child = node.next;
        if (node.next != 0U) nodes[node.next].previous = node.previous;
        (void)tvg_scene_remove(parent.group, node.group);
        node.parent = 0U;
        node.previous = 0U;
        node.next = 0U;
        (void)slot;
        dirty = true;
    }

    void destroy_slot(const std::uint16_t slot) noexcept
    {
        Node& node = nodes[slot];
        while (node.first_child != 0U) destroy_slot(node.first_child);
        if (focused_id == handle(slot)) focused_id = 0;
        unlink(node);
        if (node.text != nullptr) heap_caps_free(node.text);
        node.text = nullptr;
        if (node.group != nullptr) (void)tvg_paint_unref(node.group, true);
        const std::uint16_t next_generation = static_cast<std::uint16_t>(
            (static_cast<std::uint32_t>(node.generation) + 1U) & kMaxGeneration);
        node = Node {};
        node.generation = next_generation;
        dirty = true;
    }

    [[nodiscard]] bool is_ancestor(const std::uint16_t ancestor, std::uint16_t node) const noexcept
    {
        while (node != 0U) {
            if (node == ancestor) return true;
            node = nodes[node].parent;
        }
        return false;
    }

    [[nodiscard]] std::size_t depth(std::uint16_t slot) const noexcept
    {
        std::size_t result = 0U;
        while (slot != 0U && result <= kMaxTreeDepth) {
            slot = nodes[slot].parent;
            ++result;
        }
        return result;
    }

    [[nodiscard]] std::size_t subtree_height(const std::uint16_t slot) const noexcept
    {
        std::size_t result = 1U;
        for (std::uint16_t child = nodes[slot].first_child; child != 0U;
             child = nodes[child].next) {
            result = std::max(result, 1U + subtree_height(child));
        }
        return result;
    }

    [[nodiscard]] bool insert_before(Node& parent, Node& child, Node* anchor) noexcept
    {
        const std::uint16_t parent_slot = slot_of(parent);
        const std::uint16_t child_slot = slot_of(child);
        if (child_slot == 1U || parent_slot == child_slot || is_ancestor(child_slot, parent_slot)) {
            return false;
        }
        if (depth(parent_slot) + subtree_height(child_slot) > kMaxTreeDepth) return false;
        if (anchor != nullptr && anchor->parent != parent_slot) return false;

        unlink(child);
        const Tvg_Result result = anchor != nullptr
            ? tvg_scene_insert(parent.group, child.group, anchor->group)
            : tvg_scene_add(parent.group, child.group);
        if (result != TVG_RESULT_SUCCESS) return false;

        child.parent = parent_slot;
        if (anchor != nullptr) {
            const std::uint16_t anchor_slot = slot_of(*anchor);
            child.next = anchor_slot;
            child.previous = anchor->previous;
            if (anchor->previous != 0U) nodes[anchor->previous].next = child_slot;
            else parent.first_child = child_slot;
            anchor->previous = child_slot;
        } else if (parent.first_child == 0U) {
            parent.first_child = child_slot;
        } else {
            std::uint16_t tail = parent.first_child;
            while (nodes[tail].next != 0U) tail = nodes[tail].next;
            nodes[tail].next = child_slot;
            child.previous = tail;
        }
        dirty = true;
        return true;
    }

    [[nodiscard]] bool set_text(Node& node, const char* text, const std::size_t size) noexcept
    {
        if (node.type != NodeType::Text || node.text == nullptr || size > kTextCapacityBytes) {
            return false;
        }
        if (size > 0U) std::memcpy(node.text, text, size);
        node.text[size] = '\0';
        node.text_size = size;
        dirty = true;
        return true;
    }

    void remove_image(Node& node) noexcept
    {
        if (node.image != nullptr) {
            (void)tvg_scene_remove(node.group, node.image);
            node.image = nullptr;
        }
        node.texture = -1;
    }

    [[nodiscard]] bool set_image(Node& node, const std::int32_t handle_value) noexcept
    {
        if (handle_value < 0) {
            remove_image(node);
            dirty = true;
            return true;
        }
        const auto handle = static_cast<std::size_t>(handle_value);
        if (handle >= texture_count || textures[handle].pixels == nullptr) return false;
        remove_image(node);
        Texture& texture = textures[handle];
        Tvg_Paint picture = tvg_picture_new();
        if (picture == nullptr) return false;
        if (tvg_picture_load_raw(
                picture,
                texture.pixels,
                texture.width,
                texture.height,
                TVG_COLORSPACE_ABGR8888S,
                false) != TVG_RESULT_SUCCESS ||
            tvg_scene_add(node.group, picture) != TVG_RESULT_SUCCESS) {
            (void)tvg_paint_rel(picture);
            return false;
        }
        node.image = picture;
        node.texture = handle_value;
        if (node.width <= 0.0F) node.width = static_cast<float>(texture.width);
        if (node.height <= 0.0F) node.height = static_cast<float>(texture.height);
        mark_paint_dirty(
            node,
            static_cast<std::uint8_t>(GeometryDirty | TransformDirty | ImageSizeDirty));
        return true;
    }

    [[nodiscard]] std::int32_t upload_texture(
        const BufferView bytes,
        const std::uint32_t width,
        const std::uint32_t height,
        const std::int32_t format) noexcept
    {
        if (texture_count >= kMaxTextures || !is_power_of_two(width) ||
            !is_power_of_two(height) || width > kMaxTextureDimension ||
            height > kMaxTextureDimension) {
            return -1;
        }
        const std::size_t pixel_count = static_cast<std::size_t>(width) * height;
        const std::size_t source_bpp = format == 2 ? 2U : format == 3 ? 4U : 0U;
        if (source_bpp == 0U || bytes.size != pixel_count * source_bpp) return -1;

        auto* pixels = static_cast<std::uint32_t*>(
            heap_caps_malloc(pixel_count * sizeof(std::uint32_t), kPsramCaps));
        if (pixels == nullptr) return -1;
        if (format == 3) {
            std::memcpy(pixels, bytes.data, pixel_count * sizeof(std::uint32_t));
        } else {
            for (std::size_t i = 0U; i < pixel_count; ++i) {
                const std::uint16_t value = read_u16(bytes.data + i * 2U);
                const std::uint32_t r = (value & 0x0fU) * 17U;
                const std::uint32_t g = ((value >> 4U) & 0x0fU) * 17U;
                const std::uint32_t b = ((value >> 8U) & 0x0fU) * 17U;
                const std::uint32_t a = ((value >> 12U) & 0x0fU) * 17U;
                pixels[i] = r | (g << 8U) | (b << 16U) | (a << 24U);
            }
        }

        const std::size_t handle = texture_count++;
        textures[handle] = {.pixels = pixels, .width = width, .height = height};
        return static_cast<std::int32_t>(handle);
    }

    [[nodiscard]] bool validate_styles(const BufferView bytes, std::uint16_t& count) const noexcept
    {
        if (bytes.size < 8U || read_u32(bytes.data) != kStyleMagic ||
            read_u16(bytes.data + 4U) != kStyleVersion) return false;
        count = read_u16(bytes.data + 6U);
        std::size_t offset = 8U;
        for (std::uint16_t i = 0U; i < count; ++i) {
            if (offset >= bytes.size) return false;
            const std::uint8_t flags = bytes.data[offset++];
            if ((flags & 0xf0U) != 0U) return false;
            if ((flags & 0x08U) != 0U) {
                if (offset + 12U > bytes.size) return false;
                offset += 12U;
            }
            for (std::uint8_t bit = 1U; bit <= 4U; bit <<= 1U) {
                if ((flags & bit) == 0U) continue;
                if (offset >= bytes.size) return false;
                const std::size_t props = bytes.data[offset++];
                if (props > (bytes.size - offset) / 6U) return false;
                offset += props * 6U;
            }
        }
        return offset == bytes.size;
    }

    [[nodiscard]] bool load_styles(const BufferView bytes) noexcept
    {
        std::uint16_t count = 0U;
        if (!validate_styles(bytes, count)) return false;
        auto* copy = static_cast<std::uint8_t*>(heap_caps_malloc(bytes.size, kPsramCaps));
        if (copy == nullptr) return false;
        std::memcpy(copy, bytes.data, bytes.size);
        if (styles != nullptr) heap_caps_free(styles);
        styles = copy;
        styles_size = bytes.size;
        style_count = count;
        return true;
    }

    [[nodiscard]] bool apply_style_variant(
        Node& node,
        const std::int32_t style_id,
        const bool focused) noexcept
    {
        if (style_id < 0) {
            node.style_id = -1;
            reset_style_properties(node);
            return true;
        }
        if (styles == nullptr || style_id >= style_count) return false;
        std::size_t offset = 8U;
        for (std::int32_t index = 0; index <= style_id; ++index) {
            const std::uint8_t flags = styles[offset++];
            if ((flags & 0x08U) != 0U) offset += 12U;
            if (index != style_id) {
                for (std::uint8_t bit = 1U; bit <= 4U; bit <<= 1U) {
                    if ((flags & bit) == 0U) continue;
                    const std::size_t count = styles[offset++];
                    offset += count * 6U;
                }
                continue;
            }

            reset_style_properties(node);
            for (std::uint8_t bit = 1U; bit <= 4U; bit <<= 1U) {
                if ((flags & bit) == 0U) continue;
                const std::size_t count = styles[offset++];
                const bool apply = bit == 1U || (bit == 2U && focused);
                for (std::size_t property = 0U; property < count; ++property) {
                    const std::uint8_t prop = styles[offset];
                    const std::uint32_t raw = read_u32(styles + offset + 2U);
                    offset += 6U;
                    if (!apply || prop_is_dynamic(node, prop)) continue;
                    const bool f32 = (prop <= 28U && prop != 17U && prop != 18U &&
                                      prop != 19U && prop != 23U && prop != 24U) ||
                                     prop == 68U || prop == 69U || prop == 71U ||
                                     prop == 99U || prop == 100U || prop >= 128U;
                    (void)apply_prop(node, prop, f32 ? bits_to_float(raw) : raw, false);
                }
            }
            node.style_id = style_id;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool load_font(const BufferView bytes) noexcept
    {
        if (bytes.size < kFontHeaderSize || read_u32(bytes.data) != kFontMagic ||
            read_u16(bytes.data + 4U) != kFontVersion) return false;
        const std::uint16_t glyph_count = read_u16(bytes.data + 6U);
        const std::uint8_t cell_width = bytes.data[8];
        const std::uint8_t cell_height = bytes.data[9];
        const std::uint8_t slot = bytes.data[12];
        if (glyph_count == 0U || cell_width == 0U || cell_height == 0U ||
            slot >= kMaxFontSlots) return false;
        const std::size_t cmap_size = static_cast<std::size_t>(glyph_count) * kFontCmapEntrySize;
        const std::size_t coverage_size =
            static_cast<std::size_t>(glyph_count) * cell_width * cell_height;
        if (cmap_size > bytes.size - kFontHeaderSize ||
            coverage_size != bytes.size - kFontHeaderSize - cmap_size) return false;
        auto* copy = static_cast<std::uint8_t*>(heap_caps_malloc(bytes.size, kPsramCaps));
        if (copy == nullptr) return false;
        std::memcpy(copy, bytes.data, bytes.size);
        FontAtlas& font = fonts[slot];
        if (font.bytes != nullptr) heap_caps_free(font.bytes);
        font = {
            .bytes = copy,
            .size = bytes.size,
            .glyph_count = glyph_count,
            .line_height = bytes.data[11],
        };
        return true;
    }

    [[nodiscard]] std::uint8_t glyph_advance(
        const FontAtlas& font,
        const std::uint32_t codepoint) const noexcept
    {
        const std::uint8_t* cmap = font.bytes + kFontHeaderSize;
        std::size_t low = 0U;
        std::size_t high = font.glyph_count;
        while (low < high) {
            const std::size_t mid = low + (high - low) / 2U;
            const std::uint32_t candidate = read_u32(cmap + mid * kFontCmapEntrySize);
            if (candidate < codepoint) low = mid + 1U;
            else high = mid;
        }
        const std::size_t entry = low < font.glyph_count &&
                read_u32(cmap + low * kFontCmapEntrySize) == codepoint
            ? low
            : 0U;
        return cmap[entry * kFontCmapEntrySize + 6U];
    }

    [[nodiscard]] double measure_text(
        const char* text,
        const std::size_t size,
        const std::uint8_t slot) const noexcept
    {
        if (slot >= kMaxFontSlots || fonts[slot].bytes == nullptr) return 0.0;
        const FontAtlas& font = fonts[slot];
        double width = 0.0;
        std::size_t offset = 0U;
        while (offset < size) {
            const std::uint8_t first = static_cast<std::uint8_t>(text[offset++]);
            std::uint32_t codepoint = first;
            std::size_t continuation = 0U;
            if ((first & 0xe0U) == 0xc0U) { codepoint = first & 0x1fU; continuation = 1U; }
            else if ((first & 0xf0U) == 0xe0U) { codepoint = first & 0x0fU; continuation = 2U; }
            else if ((first & 0xf8U) == 0xf0U) { codepoint = first & 0x07U; continuation = 3U; }
            for (std::size_t i = 0U; i < continuation && offset < size; ++i) {
                const std::uint8_t byte = static_cast<std::uint8_t>(text[offset++]);
                codepoint = (codepoint << 6U) | (byte & 0x3fU);
            }
            width += glyph_advance(font, codepoint);
        }
        return width;
    }

    void release_resources() noexcept
    {
        if (canvas != nullptr) {
            if (root_on_canvas) (void)tvg_canvas_remove(canvas, nodes[1].group);
            (void)tvg_canvas_destroy(canvas);
            canvas = nullptr;
            root_on_canvas = false;
        }
        while (nodes[1].first_child != 0U) destroy_slot(nodes[1].first_child);
        if (nodes[1].group != nullptr) (void)tvg_paint_unref(nodes[1].group, true);
        nodes[1] = Node {};
        for (Texture& texture : textures) {
            if (texture.pixels != nullptr) heap_caps_free(texture.pixels);
            texture = Texture {};
        }
        texture_count = 0U;
        for (FontAtlas& font : fonts) {
            if (font.bytes != nullptr) heap_caps_free(font.bytes);
            font = FontAtlas {};
        }
        if (styles != nullptr) heap_caps_free(styles);
        styles = nullptr;
        styles_size = 0U;
        style_count = 0U;
    }
};

QjsThorvg& QjsThorvg::instance() noexcept
{
    static QjsThorvg instance;
    return instance;
}

QjsThorvg::~QjsThorvg()
{
    shutdown();
}

bool QjsThorvg::initialize(JSContext* const context) noexcept
{
    if (impl_ != nullptr) return impl_->context == context;
    if (context == nullptr) return false;

    void* storage = heap_caps_calloc(1U, sizeof(Impl), kPsramCaps);
    if (storage == nullptr) return false;
    impl_ = new (storage) Impl {};
    impl_->context = context;
    if (!impl_->create_root()) {
        impl_->~Impl();
        heap_caps_free(impl_);
        impl_ = nullptr;
        return false;
    }

    const JSValue global = JS_GetGlobalObject(context);
    const JSValue ui = JS_NewObject(context);
    if (JS_IsException(global) || JS_IsException(ui)) {
        JS_FreeValue(context, ui);
        JS_FreeValue(context, global);
        shutdown();
        return false;
    }
    for (const Binding& binding : kBindings) {
        const JSValue function = JS_NewCFunctionMagic(
            context,
            &QjsThorvg::dispatch,
            binding.name,
            binding.argc,
            JS_CFUNC_generic_magic,
            binding.operation);
        if (JS_IsException(function) || JS_SetPropertyStr(context, ui, binding.name, function) < 0) {
            JS_FreeValue(context, ui);
            JS_FreeValue(context, global);
            shutdown();
            return false;
        }
    }
    (void)JS_SetPropertyStr(context, ui, "ROOT_ID", JS_NewInt32(context, kRootId));
    (void)JS_SetPropertyStr(context, ui, "__textures", JS_NewObject(context));
    (void)JS_SetPropertyStr(context, ui, "__sprites", JS_NewObject(context));
    if (JS_SetPropertyStr(context, global, "ui", ui) < 0) {
        JS_FreeValue(context, global);
        shutdown();
        return false;
    }
    JS_FreeValue(context, global);
    ESP_LOGI(kTag, "Installed 15 non-animation ui.* bindings");
    return true;
}

void QjsThorvg::shutdown() noexcept
{
    if (impl_ == nullptr) return;
    impl_->release_resources();
    impl_->~Impl();
    heap_caps_free(impl_);
    impl_ = nullptr;
}

bool QjsThorvg::set_render_target(
    std::uint32_t* const pixels,
    const std::uint32_t stride,
    const std::uint32_t width,
    const std::uint32_t height) const noexcept
{
    if (impl_ == nullptr || pixels == nullptr || stride < width || width == 0U || height == 0U) {
        return false;
    }
    if (impl_->canvas == nullptr) {
        impl_->canvas = tvg_swcanvas_create(TVG_ENGINE_OPTION_SMART_RENDER);
        if (impl_->canvas == nullptr) return false;
    }
    if (tvg_swcanvas_set_target(
            impl_->canvas, pixels, stride, width, height, TVG_COLORSPACE_ABGR8888S) !=
        TVG_RESULT_SUCCESS) return false;
    if (!impl_->root_on_canvas) {
        if (tvg_canvas_add(impl_->canvas, impl_->nodes[1].group) != TVG_RESULT_SUCCESS) return false;
        impl_->root_on_canvas = true;
    }
    impl_->nodes[1].width = static_cast<float>(width);
    impl_->nodes[1].height = static_cast<float>(height);
    impl_->mark_paint_dirty(
        impl_->nodes[1],
        static_cast<std::uint8_t>(Impl::GeometryDirty | Impl::TransformDirty));
    return true;
}

bool QjsThorvg::render(const bool clear) const noexcept
{
    if (impl_ == nullptr || impl_->canvas == nullptr) return false;
    if (!impl_->dirty) return true;
    impl_->flush_paints();
    if (tvg_canvas_update(impl_->canvas) != TVG_RESULT_SUCCESS ||
        tvg_canvas_draw(impl_->canvas, clear) != TVG_RESULT_SUCCESS ||
        tvg_canvas_sync(impl_->canvas) != TVG_RESULT_SUCCESS) return false;
    impl_->dirty = false;
    return true;
}

bool QjsThorvg::is_initialized() const noexcept
{
    return impl_ != nullptr;
}

bool QjsThorvg::is_dirty() const noexcept
{
    return impl_ != nullptr && impl_->dirty;
}

JSValue QjsThorvg::dispatch(
    JSContext* const context,
    JSValueConst,
    const int argc,
    JSValueConst* const argv,
    const int magic)
{
    Impl* const impl = QjsThorvg::instance().impl_;
    if (impl == nullptr || impl->context != context) {
        return JS_ThrowInternalError(context, "ui runtime is not initialized");
    }

    auto require_i32 = [&](const int index, std::int32_t& value) -> bool {
        return index < argc && js_i32(context, argv[index], value);
    };
    auto require_node = [&](const int index, Impl::Node*& node) -> bool {
        std::int32_t id = 0;
        if (!require_i32(index, id)) return false;
        node = impl->find(id);
        return node != nullptr;
    };

    switch (static_cast<Operation>(magic)) {
        case CreateNode: {
            std::int32_t type = 0;
            if (!require_i32(0, type) || type < 0 || type > 2) {
                return JS_ThrowRangeError(context, "ui.createNode: invalid node type");
            }
            const std::int32_t id = impl->create_node(type);
            if (id == 0) return JS_ThrowInternalError(context, "ui.createNode: node arena exhausted");
            return JS_NewInt32(context, id);
        }
        case DestroyNode: {
            Impl::Node* node = nullptr;
            if (!require_node(0, node) || impl->slot_of(*node) == 1U) {
                return JS_ThrowRangeError(context, "ui.destroyNode: invalid node ID");
            }
            impl->destroy_slot(impl->slot_of(*node));
            return JS_UNDEFINED;
        }
        case InsertBefore: {
            Impl::Node* parent = nullptr;
            Impl::Node* child = nullptr;
            std::int32_t anchor_id = 0;
            if (!require_node(0, parent) || !require_node(1, child) || !require_i32(2, anchor_id)) {
                return JS_ThrowTypeError(context, "ui.insertBefore: invalid arguments");
            }
            Impl::Node* anchor = anchor_id == 0 ? nullptr : impl->find(anchor_id);
            if ((anchor_id != 0 && anchor == nullptr) || !impl->insert_before(*parent, *child, anchor)) {
                return JS_ThrowRangeError(context, "ui.insertBefore: invalid tree operation");
            }
            return JS_UNDEFINED;
        }
        case RemoveChild: {
            Impl::Node* parent = nullptr;
            Impl::Node* child = nullptr;
            if (!require_node(0, parent) || !require_node(1, child) ||
                child->parent != impl->slot_of(*parent)) {
                return JS_ThrowRangeError(context, "ui.removeChild: child is not attached to parent");
            }
            impl->unlink(*child);
            return JS_UNDEFINED;
        }
        case SetStyle: {
            Impl::Node* node = nullptr;
            std::int32_t style = -1;
            if (!require_node(0, node) || !require_i32(1, style) ||
                !impl->apply_style_variant(*node, style, impl->focused_id == impl->handle(impl->slot_of(*node)))) {
                return JS_ThrowRangeError(context, "ui.setStyle: invalid node or style ID");
            }
            return JS_UNDEFINED;
        }
        case SetProp: {
            Impl::Node* node = nullptr;
            std::int32_t prop = 0;
            double value = 0.0;
            if (!require_node(0, node) || !require_i32(1, prop) || argc < 3 ||
                !js_f64(context, argv[2], value) || prop <= 0 || prop >= 160 ||
                !impl->apply_prop(*node, static_cast<std::uint8_t>(prop), value, true)) {
                return JS_ThrowTypeError(context, "ui.setProp: invalid arguments");
            }
            return JS_UNDEFINED;
        }
        case SetText:
        case ReplaceText: {
            Impl::Node* node = nullptr;
            if (!require_node(0, node) || argc < 2) {
                return JS_ThrowTypeError(context, "ui.setText: invalid arguments");
            }
            std::size_t size = 0U;
            const char* text = JS_ToCStringLen(context, &size, argv[1]);
            if (text == nullptr) return JS_EXCEPTION;
            const bool ok = impl->set_text(*node, text, size);
            JS_FreeCString(context, text);
            return ok ? JS_UNDEFINED
                      : JS_ThrowRangeError(context, "ui.setText: invalid text node or text too long");
        }
        case UploadTexture: {
            BufferView bytes;
            std::int32_t width = 0;
            std::int32_t height = 0;
            std::int32_t format = 0;
            if (argc < 4 || !js_buffer(context, argv[0], bytes) || !require_i32(1, width) ||
                !require_i32(2, height) || !require_i32(3, format) || width <= 0 || height <= 0) {
                return JS_ThrowTypeError(context, "ui.uploadTexture: invalid arguments");
            }
            const std::int32_t handle = impl->upload_texture(
                bytes, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height), format);
            if (handle < 0) return JS_ThrowRangeError(context, "ui.uploadTexture: invalid texture or no PSRAM");
            return JS_NewInt32(context, handle);
        }
        case SetImage: {
            Impl::Node* node = nullptr;
            std::int32_t texture = -1;
            if (!require_node(0, node) || !require_i32(1, texture) || !impl->set_image(*node, texture)) {
                return JS_ThrowRangeError(context, "ui.setImage: invalid node or texture handle");
            }
            return JS_UNDEFINED;
        }
        case SetSprite: {
            Impl::Node* node = nullptr;
            std::int32_t texture = -1;
            std::int32_t frames = 0;
            std::int32_t columns = 0;
            std::int32_t step = 0;
            if (!require_node(0, node) || !require_i32(1, texture) || !require_i32(2, frames) ||
                !require_i32(3, columns) || !require_i32(4, step) || frames < 0 || columns < 0 ||
                step < 0 || !impl->set_image(*node, frames == 0 ? -1 : texture)) {
                return JS_ThrowRangeError(context, "ui.setSprite: invalid arguments");
            }
            // Frame advancement is intentionally absent with the animation API.
            return JS_UNDEFINED;
        }
        case SetFocus: {
            std::int32_t id = 0;
            if (!require_i32(0, id) || (id != 0 && impl->find(id) == nullptr)) {
                return JS_ThrowRangeError(context, "ui.setFocus: invalid node ID");
            }
            const std::int32_t previous = impl->focused_id;
            impl->focused_id = id;
            if (Impl::Node* node = impl->find(previous); node != nullptr && node->style_id >= 0) {
                (void)impl->apply_style_variant(*node, node->style_id, false);
            }
            if (Impl::Node* node = impl->find(id); node != nullptr && node->style_id >= 0) {
                (void)impl->apply_style_variant(*node, node->style_id, true);
            }
            return JS_UNDEFINED;
        }
        case LoadStyles: {
            BufferView bytes;
            if (argc < 1 || !js_buffer(context, argv[0], bytes)) {
                return JS_ThrowTypeError(context, "ui.loadStyles: expected ArrayBuffer or typed array");
            }
            return JS_NewBool(context, impl->load_styles(bytes));
        }
        case LoadFontAtlas: {
            BufferView bytes;
            if (argc < 1 || !js_buffer(context, argv[0], bytes)) {
                return JS_ThrowTypeError(context, "ui.loadFontAtlas: expected ArrayBuffer or typed array");
            }
            return JS_NewBool(context, impl->load_font(bytes));
        }
        case MeasureText: {
            std::int32_t slot = 0;
            if (argc < 2 || !require_i32(1, slot) || slot < 0 || slot >= kMaxFontSlots) {
                return JS_ThrowRangeError(context, "ui.measureText: invalid font slot");
            }
            std::size_t size = 0U;
            const char* text = JS_ToCStringLen(context, &size, argv[0]);
            if (text == nullptr) return JS_EXCEPTION;
            const double width = impl->measure_text(text, size, static_cast<std::uint8_t>(slot));
            JS_FreeCString(context, text);
            return JS_NewFloat64(context, width);
        }
    }
    return JS_ThrowInternalError(context, "unknown ui operation");
}
