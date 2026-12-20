// Native zero-polling Wayland LayerShell HUD for Deckvox.
// Speaks the Wayland wire protocol directly over the compositor socket and
// renders via dynamically loaded system libcairo/libpangocairo (no dev headers).
#include "deckvox/hud.hpp"

#include "deckvox/common.hpp"

#include "json.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <poll.h>
#include <set>
#include <string>
#include <thread>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace deckvox {
namespace {

using json = nlohmann::json;

constexpr uint32_t kWlDisplayId = 1;
constexpr uint32_t kWlShmFormatArgb8888 = 0;
constexpr uint32_t kZwlrLayerOverlay = 3;
constexpr uint32_t kZwlrAnchorTop = 1;
constexpr uint32_t kZwlrAnchorBottom = 2;
constexpr uint32_t kZwlrKbNone = 0;
constexpr uint32_t kWlSeatCapPointer = 1;
constexpr uint32_t kWlSeatCapTouch = 4;
constexpr uint32_t kBtnLeft = 0x110;

constexpr const char* kClearLabel = "\xE2\x9C\x95 Clear";    // ✕ Clear
constexpr const char* kRepasteLabel = "\xE2\x86\xBB Paste";  // ↻ Paste
constexpr int kHitSlopPx = 4;
constexpr int kHudCanvasW = 960;
constexpr int kHudCanvasH = 224;
constexpr int kHudTopMargin = 32;
constexpr int kHudBottomMargin = 56;
constexpr int kPangoScale = 1024;
constexpr int kPangoEllipsizeStart = 1;
constexpr int kPangoWrapWordChar = 2;
constexpr int kHudMaxTextWidth = 680;
constexpr int kHudMaxTextLines = 4;

constexpr double kRmsBarWeights[4] = {0.55, 0.90, 1.00, 0.72};

bool is_pulsing_state(const std::string& s) {
    return s == "loading" || s == "listening" || s == "speaking" || s == "polishing";
}

struct Rgb {
    double r, g, b;
};

Rgb state_accent(const std::string& state) {
    if (state == "loading") return {0x22 / 255.0, 0xD3 / 255.0, 0xEE / 255.0};
    if (state == "speaking") return {0x4A / 255.0, 0xDE / 255.0, 0x80 / 255.0};
    if (state == "polishing") return {0xFB / 255.0, 0xBF / 255.0, 0x24 / 255.0};
    if (state == "committed") return {0x38 / 255.0, 0xBD / 255.0, 0xF8 / 255.0};
    if (state == "command") return {0xA7 / 255.0, 0x8B / 255.0, 0xFA / 255.0};
    if (state == "error") return {0xF8 / 255.0, 0x71 / 255.0, 0x71 / 255.0};
    return {0x34 / 255.0, 0xD3 / 255.0, 0x99 / 255.0};
}

std::string state_badge(const std::string& state) {
    if (state == "loading") return "LOAD";
    if (state == "speaking") return "VOICE";
    if (state == "polishing") return "ASR";
    if (state == "committed") return "SENT";
    if (state == "command") return "CMD";
    if (state == "error") return "ERR";
    return "LIVE";
}

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool valid = false;
};

std::optional<Rect> padded_rect(const Rect& r, int slop = kHitSlopPx, int max_w = kHudCanvasW,
                                int max_h = kHudCanvasH) {
    if (!r.valid) return std::nullopt;
    int x0 = std::max(0, r.x - slop);
    int y0 = std::max(0, r.y - slop);
    int x1 = std::min(max_w, r.x + r.w + slop);
    int y1 = std::min(max_h, r.y + r.h + slop);
    Rect out;
    out.x = x0;
    out.y = y0;
    out.w = std::max(1, x1 - x0);
    out.h = std::max(1, y1 - y0);
    out.valid = true;
    return out;
}

bool point_in_padded(const Rect& r, double x, double y) {
    if (!r.valid) return false;
    return x >= (r.x - kHitSlopPx) && x <= (r.x + r.w + kHitSlopPx) && y >= (r.y - kHitSlopPx) &&
           y <= (r.y + r.h + kHitSlopPx);
}

// ---- byte packing ---------------------------------------------------------

void put_u32(std::string& b, uint32_t v) {
    b.push_back(static_cast<char>(v & 0xFF));
    b.push_back(static_cast<char>((v >> 8) & 0xFF));
    b.push_back(static_cast<char>((v >> 16) & 0xFF));
    b.push_back(static_cast<char>((v >> 24) & 0xFF));
}

void put_i32(std::string& b, int32_t v) { put_u32(b, static_cast<uint32_t>(v)); }

uint32_t get_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

int32_t get_i32(const uint8_t* p) { return static_cast<int32_t>(get_u32(p)); }

std::string pack_wl_str(const std::string& s) {
    std::string raw = s;
    raw.push_back('\0');
    size_t pad = (4 - (raw.size() % 4)) % 4;
    std::string out;
    put_u32(out, static_cast<uint32_t>(raw.size()));
    out += raw;
    out.append(pad, '\0');
    return out;
}

std::string pack_msg(uint32_t obj_id, uint16_t opcode, const std::string& payload = "") {
    std::string out;
    uint32_t size = static_cast<uint32_t>(8 + payload.size());
    put_u32(out, obj_id);
    put_u32(out, (size << 16) | opcode);
    out += payload;
    return out;
}

// ---- Cairo / Pango dynamic bindings ---------------------------------------

struct CairoApi {
    void* cairo_lib = nullptr;
    void* pc_lib = nullptr;
    void* pango_lib = nullptr;
    void* gobj_lib = nullptr;

    void* (*image_surface_create_for_data)(unsigned char*, int, int, int, int) = nullptr;
    void (*surface_destroy)(void*) = nullptr;
    void (*surface_flush)(void*) = nullptr;
    void* (*create)(void*) = nullptr;
    void (*destroy)(void*) = nullptr;
    void (*set_operator)(void*, int) = nullptr;
    void (*paint)(void*) = nullptr;
    void (*set_source_rgba)(void*, double, double, double, double) = nullptr;
    void (*set_line_width)(void*, double) = nullptr;
    void (*new_sub_path)(void*) = nullptr;
    void (*arc)(void*, double, double, double, double, double) = nullptr;
    void (*close_path)(void*) = nullptr;
    void (*fill)(void*) = nullptr;
    void (*fill_preserve)(void*) = nullptr;
    void (*stroke)(void*) = nullptr;
    void (*move_to)(void*, double, double) = nullptr;

    void* (*pc_create_layout)(void*) = nullptr;
    void (*pc_show_layout)(void*, void*) = nullptr;

    void* (*font_desc_from_string)(const char*) = nullptr;
    void (*font_desc_free)(void*) = nullptr;
    void (*layout_set_font_description)(void*, void*) = nullptr;
    void (*layout_set_text)(void*, const char*, int) = nullptr;
    void (*layout_set_width)(void*, int) = nullptr;
    void (*layout_set_height)(void*, int) = nullptr;
    void (*layout_set_wrap)(void*, int) = nullptr;
    void (*layout_set_ellipsize)(void*, int) = nullptr;
    void (*layout_get_pixel_size)(void*, int*, int*) = nullptr;
    void (*object_unref)(void*) = nullptr;

    void* font_badge = nullptr;
    void* font_btn = nullptr;
    void* font_text = nullptr;
    void* font_text_italic = nullptr;
    void* font_text_bold = nullptr;

    template <typename T>
    static bool load_sym(void* lib, const char* name, T* out) {
        void* p = dlsym(lib, name);
        if (!p) return false;
        *out = reinterpret_cast<T>(p);
        return true;
    }

    bool init(std::string* error) {
        cairo_lib = dlopen("libcairo.so.2", RTLD_NOW | RTLD_GLOBAL);
        pc_lib = dlopen("libpangocairo-1.0.so.0", RTLD_NOW | RTLD_GLOBAL);
        pango_lib = dlopen("libpango-1.0.so.0", RTLD_NOW | RTLD_GLOBAL);
        gobj_lib = dlopen("libgobject-2.0.so.0", RTLD_NOW | RTLD_GLOBAL);
        if (!cairo_lib || !pc_lib || !pango_lib || !gobj_lib) {
            if (error) *error = "missing Cairo/Pango shared libraries";
            return false;
        }
        bool ok = true;
        ok &= load_sym(cairo_lib, "cairo_image_surface_create_for_data", &image_surface_create_for_data);
        ok &= load_sym(cairo_lib, "cairo_surface_destroy", &surface_destroy);
        ok &= load_sym(cairo_lib, "cairo_surface_flush", &surface_flush);
        ok &= load_sym(cairo_lib, "cairo_create", &create);
        ok &= load_sym(cairo_lib, "cairo_destroy", &destroy);
        ok &= load_sym(cairo_lib, "cairo_set_operator", &set_operator);
        ok &= load_sym(cairo_lib, "cairo_paint", &paint);
        ok &= load_sym(cairo_lib, "cairo_set_source_rgba", &set_source_rgba);
        ok &= load_sym(cairo_lib, "cairo_set_line_width", &set_line_width);
        ok &= load_sym(cairo_lib, "cairo_new_sub_path", &new_sub_path);
        ok &= load_sym(cairo_lib, "cairo_arc", &arc);
        ok &= load_sym(cairo_lib, "cairo_close_path", &close_path);
        ok &= load_sym(cairo_lib, "cairo_fill", &fill);
        ok &= load_sym(cairo_lib, "cairo_fill_preserve", &fill_preserve);
        ok &= load_sym(cairo_lib, "cairo_stroke", &stroke);
        ok &= load_sym(cairo_lib, "cairo_move_to", &move_to);
        ok &= load_sym(pc_lib, "pango_cairo_create_layout", &pc_create_layout);
        ok &= load_sym(pc_lib, "pango_cairo_show_layout", &pc_show_layout);
        ok &= load_sym(pango_lib, "pango_font_description_from_string", &font_desc_from_string);
        ok &= load_sym(pango_lib, "pango_font_description_free", &font_desc_free);
        ok &= load_sym(pango_lib, "pango_layout_set_font_description", &layout_set_font_description);
        ok &= load_sym(pango_lib, "pango_layout_set_text", &layout_set_text);
        ok &= load_sym(pango_lib, "pango_layout_set_width", &layout_set_width);
        ok &= load_sym(pango_lib, "pango_layout_set_height", &layout_set_height);
        ok &= load_sym(pango_lib, "pango_layout_set_wrap", &layout_set_wrap);
        ok &= load_sym(pango_lib, "pango_layout_set_ellipsize", &layout_set_ellipsize);
        ok &= load_sym(pango_lib, "pango_layout_get_pixel_size", &layout_get_pixel_size);
        ok &= load_sym(gobj_lib, "g_object_unref", &object_unref);
        if (!ok) {
            if (error) *error = "missing Cairo/Pango symbols";
            return false;
        }
        font_badge = font_desc_from_string("Sans Bold 8.5");
        font_btn = font_desc_from_string("Sans Bold 9.5");
        font_text = font_desc_from_string("Sans Medium 12");
        font_text_italic = font_desc_from_string("Sans Italic 12");
        font_text_bold = font_desc_from_string("Sans SemiBold 12");
        return true;
    }

    void close() {
        for (void** d : {&font_badge, &font_btn, &font_text, &font_text_italic, &font_text_bold}) {
            if (*d && font_desc_free) {
                font_desc_free(*d);
                *d = nullptr;
            }
        }
        if (cairo_lib) dlclose(cairo_lib);
        if (pc_lib) dlclose(pc_lib);
        if (pango_lib) dlclose(pango_lib);
        if (gobj_lib) dlclose(gobj_lib);
        cairo_lib = pc_lib = pango_lib = gobj_lib = nullptr;
    }

    void rounded_rect(void* cr, double x, double y, double w, double h, double r) const {
        r = std::min(r, std::min(w / 2.0, h / 2.0));
        new_sub_path(cr);
        arc(cr, x + w - r, y + r, r, -M_PI / 2.0, 0.0);
        arc(cr, x + w - r, y + h - r, r, 0.0, M_PI / 2.0);
        arc(cr, x + r, y + h - r, r, M_PI / 2.0, M_PI);
        arc(cr, x + r, y + r, r, M_PI, 1.5 * M_PI);
        close_path(cr);
    }

    std::pair<int, int> measure_action_btn(void* cr, const std::string& label) const {
        void* layout = pc_create_layout(cr);
        layout_set_font_description(layout, font_btn);
        layout_set_text(layout, label.c_str(), static_cast<int>(label.size()));
        int cw = 0, ch = 0;
        layout_get_pixel_size(layout, &cw, &ch);
        object_unref(layout);
        return {cw + 22, std::max(38, ch + 14)};
    }

    std::pair<int, int> measure_pill(const std::string& state, const std::string& text,
                                     const std::string& hint, bool can_clear, bool can_repaste,
                                     bool show_rms) const {
        unsigned char dummy[16] = {0};
        void* surf = image_surface_create_for_data(dummy, 0, 2, 2, 8);
        void* cr = create(surf);
        std::string badge_label = state_badge(state);
        void* b_layout = pc_create_layout(cr);
        layout_set_font_description(b_layout, font_badge);
        layout_set_text(b_layout, badge_label.c_str(), static_cast<int>(badge_label.size()));
        int bw = 0, bh = 0;
        layout_get_pixel_size(b_layout, &bw, &bh);
        object_unref(b_layout);

        int actions_extra = 0;
        int action_h = 0;
        if (can_repaste) {
            auto [rw, rh] = measure_action_btn(cr, kRepasteLabel);
            actions_extra += 10 + rw;
            action_h = std::max(action_h, rh);
        }
        if (can_clear) {
            auto [cw, ch] = measure_action_btn(cr, kClearLabel);
            actions_extra += (can_repaste ? 8 : 10) + cw;
            action_h = std::max(action_h, ch);
        }
        int indicator_w = show_rms ? 20 : 11;
        int badge_w = bw + 14;
        int chrome_w = 20 + indicator_w + 12 + badge_w + 12 + actions_extra + 20;
        int max_text_w = std::max(140, std::min(kHudMaxTextWidth, kHudCanvasW - chrome_w));
        std::string display_text = !text.empty() ? text : (!hint.empty() ? hint : "Listening...");
        void* t_layout = pc_create_layout(cr);
        void* font = (state == "listening" && !text.empty())
                         ? font_text_italic
                         : (state == "committed" ? font_text_bold : font_text);
        layout_set_font_description(t_layout, font);
        layout_set_width(t_layout, max_text_w * kPangoScale);
        layout_set_wrap(t_layout, kPangoWrapWordChar);
        layout_set_height(t_layout, -kHudMaxTextLines);
        layout_set_ellipsize(t_layout, kPangoEllipsizeStart);
        layout_set_text(t_layout, display_text.c_str(), static_cast<int>(display_text.size()));
        int tw = 0, th = 0;
        layout_get_pixel_size(t_layout, &tw, &th);
        object_unref(t_layout);

        int text_w = std::min(max_text_w, tw);
        int total_w = std::max(300, std::min(kHudCanvasW, chrome_w + text_w));
        int inner_h = std::max({bh + 10, th, action_h});
        int total_h = std::max(56, std::min(kHudCanvasH, inner_h + 24));
        destroy(cr);
        surface_destroy(surf);
        return {total_w, total_h};
    }

    std::pair<double, Rect> draw_action_pill(void* cr, const std::string& label, double right_edge,
                                             double pill_y, double pill_h, bool hovered, Rgb rgb,
                                             Rgb text_rgb) const {
        void* c_layout = pc_create_layout(cr);
        layout_set_font_description(c_layout, font_btn);
        layout_set_text(c_layout, label.c_str(), static_cast<int>(label.size()));
        int cw = 0, ch = 0;
        layout_get_pixel_size(c_layout, &cw, &ch);
        double btn_w = cw + 22.0;
        double btn_h = std::max(38.0, ch + 14.0);
        double btn_x = right_edge - btn_w;
        double btn_y = pill_y + (pill_h - btn_h) / 2.0;
        Rect rect;
        rect.x = static_cast<int>(btn_x);
        rect.y = static_cast<int>(btn_y);
        rect.w = static_cast<int>(std::ceil(btn_w));
        rect.h = static_cast<int>(std::ceil(btn_h));
        rect.valid = true;

        rounded_rect(cr, btn_x, btn_y, btn_w, btn_h, btn_h / 2.0);
        set_source_rgba(cr, rgb.r, rgb.g, rgb.b, hovered ? 0.32 : 0.17);
        fill_preserve(cr);
        set_source_rgba(cr, rgb.r, rgb.g, rgb.b, 0.58);
        set_line_width(cr, 1.1);
        stroke(cr);
        set_source_rgba(cr, text_rgb.r, text_rgb.g, text_rgb.b, 1.0);
        move_to(cr, btn_x + 11.0, btn_y + (btn_h - ch) / 2.0);
        pc_show_layout(cr, c_layout);
        object_unref(c_layout);
        return {btn_x, rect};
    }

    struct RenderOutput {
        Rect clear_rect;
        Rect repaste_rect;
        Rect pill_box;
    };

    RenderOutput render(unsigned char* buf, int canvas_w, int canvas_h, int pill_w, int pill_h,
                        bool anchor_top, const std::string& state, const std::string& text,
                        const std::string& hint, double dot_alpha, int rms_level, bool can_clear,
                        bool clear_hovered, bool can_repaste, bool repaste_hovered) const {
        int stride = canvas_w * 4;
        void* surf = image_surface_create_for_data(buf, 0, canvas_w, canvas_h, stride);
        void* cr = create(surf);
        RenderOutput out;
        double pill_x = static_cast<double>((canvas_w - pill_w) / 2);
        double pill_y = anchor_top ? 2.0 : static_cast<double>(std::max(0, canvas_h - pill_h - 2));
        out.pill_box.x = static_cast<int>(pill_x);
        out.pill_box.y = static_cast<int>(pill_y);
        out.pill_box.w = pill_w;
        out.pill_box.h = pill_h;
        out.pill_box.valid = true;

        set_operator(cr, 0);  // CAIRO_OPERATOR_CLEAR
        paint(cr);
        set_operator(cr, 2);  // CAIRO_OPERATOR_OVER
        Rgb ar = state_accent(state);

        rounded_rect(cr, pill_x + 1.0, pill_y + 1.0, pill_w - 2.0, pill_h - 2.0, 18.0);
        set_source_rgba(cr, 0x11 / 255.0, 0x15 / 255.0, 0x1E / 255.0, 0xEB / 255.0);
        fill_preserve(cr);
        set_source_rgba(cr, ar.r, ar.g, ar.b, 0.72);
        set_line_width(cr, 1.5);
        stroke(cr);

        bool show_rms = rms_level >= 0 && (state == "listening" || state == "speaking");
        double center_y = pill_y + pill_h / 2.0;
        double indicator_end_x = 0.0;
        if (show_rms) {
            double lvl = std::max(0, std::min(8, rms_level)) / 8.0;
            double bar_x0 = pill_x + 20.0;
            for (int idx = 0; idx < 4; ++idx) {
                double scaled = std::min(1.0, lvl * kRmsBarWeights[idx] * 1.15);
                double bh_px = 5.0 + scaled * 17.0;
                double bx = bar_x0 + idx * 5.2;
                double by = center_y - bh_px / 2.0;
                rounded_rect(cr, bx, by, 3.2, bh_px, 1.6);
                if (rms_level == 0)
                    set_source_rgba(cr, 0x64 / 255.0, 0x74 / 255.0, 0x8B / 255.0, 0.75);
                else
                    set_source_rgba(cr, ar.r, ar.g, ar.b, 0.95);
                fill(cr);
            }
            indicator_end_x = bar_x0 + 20.0;
        } else {
            double dot_x = pill_x + 20.0 + 5.5;
            new_sub_path(cr);
            arc(cr, dot_x, center_y, 5.5, 0.0, 2.0 * M_PI);
            set_source_rgba(cr, ar.r, ar.g, ar.b, std::max(0.25, std::min(1.0, dot_alpha)));
            fill(cr);
            indicator_end_x = pill_x + 20.0 + 11.0;
        }

        std::string badge_label = state_badge(state);
        void* b_layout = pc_create_layout(cr);
        layout_set_font_description(b_layout, font_badge);
        layout_set_text(b_layout, badge_label.c_str(), static_cast<int>(badge_label.size()));
        int bw = 0, bh = 0;
        layout_get_pixel_size(b_layout, &bw, &bh);
        double badge_x = indicator_end_x + 12.0;
        double badge_w = bw + 14.0;
        double badge_h = bh + 8.0;
        double badge_y = center_y - badge_h / 2.0;
        rounded_rect(cr, badge_x, badge_y, badge_w, badge_h, 6.0);
        set_source_rgba(cr, ar.r, ar.g, ar.b, 0.18);
        fill(cr);
        set_source_rgba(cr, ar.r, ar.g, ar.b, 1.0);
        move_to(cr, badge_x + 7.0, badge_y + 4.0);
        pc_show_layout(cr, b_layout);
        object_unref(b_layout);

        double right_cursor = pill_x + pill_w - 14.0;
        if (can_clear) {
            auto [next_x, rect] = draw_action_pill(cr, kClearLabel, right_cursor, pill_y, pill_h,
                                                   clear_hovered, {0xF8 / 255.0, 0x71 / 255.0, 0x71 / 255.0},
                                                   {0xFE / 255.0, 0xCA / 255.0, 0xCA / 255.0});
            right_cursor = next_x - 8.0;
            out.clear_rect = rect;
        }
        if (can_repaste) {
            auto [next_x, rect] = draw_action_pill(
                cr, kRepasteLabel, right_cursor, pill_y, pill_h, repaste_hovered,
                {0x38 / 255.0, 0xBD / 255.0, 0xF8 / 255.0}, {0xBA / 255.0, 0xE6 / 255.0, 0xFD / 255.0});
            right_cursor = next_x - 8.0;
            out.repaste_rect = rect;
        }
        double text_limit_right = (can_clear || can_repaste) ? (right_cursor - 6.0) : (pill_x + pill_w - 20.0);
        std::string display_text = !text.empty() ? text : (!hint.empty() ? hint : "Listening...");
        double text_x = badge_x + badge_w + 12.0;
        double max_text_w = std::max(80.0, text_limit_right - text_x);
        void* t_layout = pc_create_layout(cr);
        void* font = (state == "listening" && !text.empty())
                         ? font_text_italic
                         : (state == "committed" ? font_text_bold : font_text);
        layout_set_font_description(t_layout, font);
        layout_set_width(t_layout, static_cast<int>(max_text_w * kPangoScale));
        layout_set_wrap(t_layout, kPangoWrapWordChar);
        layout_set_height(t_layout, -kHudMaxTextLines);
        layout_set_ellipsize(t_layout, kPangoEllipsizeStart);
        layout_set_text(t_layout, display_text.c_str(), static_cast<int>(display_text.size()));
        int tw = 0, th = 0;
        layout_get_pixel_size(t_layout, &tw, &th);
        (void)tw;
        double tr, tg, tb;
        if (text.empty()) {
            tr = 0x94 / 255.0;
            tg = 0xA3 / 255.0;
            tb = 0xB8 / 255.0;
        } else if (state == "listening") {
            tr = 0xCB / 255.0;
            tg = 0xD5 / 255.0;
            tb = 0xE1 / 255.0;
        } else {
            tr = 0xF8 / 255.0;
            tg = 0xFA / 255.0;
            tb = 0xFC / 255.0;
        }
        set_source_rgba(cr, tr, tg, tb, 1.0);
        move_to(cr, text_x, center_y - th / 2.0);
        pc_show_layout(cr, t_layout);
        object_unref(t_layout);
        surface_flush(surf);
        destroy(cr);
        surface_destroy(surf);
        return out;
    }
};

// ---- Wayland client -------------------------------------------------------

struct WaylandEvent {
    uint32_t obj;
    uint16_t op;
    std::string payload;
};

struct ShmBuffer {
    uint32_t pool_id = 0;
    uint32_t buf_id = 0;
    int width = 0;
    int height = 0;
    int stride = 0;
    size_t size = 0;
    int fd = -1;
    void* mm = MAP_FAILED;
    bool busy = false;
};

class WaylandHud {
public:
    WaylandHud() = default;
    ~WaylandHud() { close(); }

    bool init(std::string* error) {
        const char* disp = std::getenv("WAYLAND_DISPLAY");
        if (!disp || !*disp) {
            if (error) *error = "WAYLAND_DISPLAY is not set";
            return false;
        }
        std::string runtime = trim(env_or("XDG_RUNTIME_DIR", ""));
        if (runtime.empty()) runtime = "/run/user/" + std::to_string(getuid());
        std::string disp_str = disp;
        std::string sock_path = (!disp_str.empty() && disp_str[0] == '/') ? disp_str : (runtime + "/" + disp_str);
        sock_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sock_ < 0) {
            if (error) *error = std::string("socket: ") + std::strerror(errno);
            return false;
        }
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        if (sock_path.size() >= sizeof(addr.sun_path)) {
            if (error) *error = "Wayland socket path too long";
            return false;
        }
        std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
        if (connect(sock_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
            if (error) *error = "cannot connect to " + sock_path + ": " + std::strerror(errno);
            return false;
        }
        if (!gfx_.init(error)) return false;
        std::string pos_env = lower(trim(env_or("DICTATION_HUD_POSITION", "top")));
        position_ = pos_env == "bottom" ? "bottom" : "top";
        mapped_position_ = position_;
        if (!init_wayland(error)) return false;
        return true;
    }

    int run() {
        int in_fd = STDIN_FILENO;
        int flags = fcntl(in_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(in_fd, F_SETFL, flags | O_NONBLOCK);
        constexpr size_t kMaxHudLineBytes = 64 * 1024;
        std::string in_buf;
        bool discarding_line = false;
        auto next_pulse = std::chrono::steady_clock::now();
        while (!closed_ && !stop_requested_.load()) {
            bool show_rms = rms_level_ >= 0 && (state_ == "listening" || state_ == "speaking");
            bool pulsing = visible_ && is_pulsing_state(state_) && !show_rms;
            int timeout_ms = 200;
            if (pulsing) {
                auto now = std::chrono::steady_clock::now();
                auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(next_pulse - now).count();
                timeout_ms = static_cast<int>(std::max<long long>(0, std::min<long long>(50, wait)));
            }
            struct pollfd fds[2];
            fds[0].fd = sock_;
            fds[0].events = POLLIN;
            fds[0].revents = 0;
            int nfds = 1;
            if (!stdin_eof_) {
                fds[1].fd = in_fd;
                fds[1].events = POLLIN;
                fds[1].revents = 0;
                nfds = 2;
            }
            int pr = poll(fds, static_cast<nfds_t>(nfds), timeout_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr > 0) {
                if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                    read_events();
                    for (const auto& ev : events_) dispatch(ev);
                    events_.clear();
                    if (closed_) break;
                    if (needs_redraw_) {
                        needs_redraw_ = false;
                        redraw();
                    }
                }
                if (nfds == 2 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                    char chunk[4096];
                    ssize_t n = ::read(in_fd, chunk, sizeof(chunk));
                    if (n <= 0) {
                        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                            if (!discarding_line && !trim(in_buf).empty()) {
                                try {
                                    json parsed = json::parse(in_buf);
                                    if (parsed.is_object()) apply_state(parsed);
                                } catch (const std::exception&) {
                                }
                            }
                            stdin_eof_ = true;
                            break;
                        }
                    } else {
                        std::optional<json> latest;
                        size_t start = 0;
                        const size_t nbytes = static_cast<size_t>(n);
                        for (size_t i = 0; i < nbytes; ++i) {
                            if (chunk[i] == '\n') {
                                if (discarding_line) {
                                    discarding_line = false;
                                } else {
                                    size_t seg_len = i - start;
                                    if (in_buf.size() + seg_len <= kMaxHudLineBytes) {
                                        in_buf.append(chunk + start, seg_len);
                                        if (!trim(in_buf).empty()) {
                                            try {
                                                json parsed = json::parse(in_buf);
                                                if (parsed.is_object()) latest = parsed;
                                            } catch (const std::exception&) {
                                            }
                                        }
                                    }
                                    in_buf.clear();
                                }
                                start = i + 1;
                            }
                        }
                        if (!discarding_line && start < nbytes) {
                            size_t rem = nbytes - start;
                            if (in_buf.size() + rem > kMaxHudLineBytes) {
                                in_buf.clear();
                                discarding_line = true;
                            } else {
                                in_buf.append(chunk + start, rem);
                            }
                        }
                        if (latest) {
                            apply_state(*latest);
                            next_pulse = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
                        }
                    }
                }
            }
            if (pulsing && std::chrono::steady_clock::now() >= next_pulse) {
                redraw();
                next_pulse = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
            }
        }
        close();
        return 0;
    }

    void request_stop() { stop_requested_.store(true); }

private:
    CairoApi gfx_;
    int sock_ = -1;
    uint32_t next_id_ = 2;
    std::vector<uint32_t> free_ids_;
    std::string rx_buf_;
    std::map<std::string, std::pair<uint32_t, uint32_t>> globals_;
    std::vector<WaylandEvent> events_;
    std::map<uint32_t, std::unique_ptr<ShmBuffer>> buffers_;
    std::vector<uint32_t> pool_buf_ids_;
    uint32_t registry_id_ = 0;
    uint32_t compositor_id_ = 0;
    uint32_t shm_id_ = 0;
    uint32_t layer_shell_id_ = 0;
    uint32_t seat_id_ = 0;
    uint32_t pointer_id_ = 0;
    uint32_t touch_id_ = 0;
    uint32_t surface_id_ = 0;
    uint32_t layer_surface_id_ = 0;
    bool configured_ = false;
    bool closed_ = false;
    std::atomic<bool> stop_requested_{false};
    bool stdin_eof_ = false;
    std::string position_ = "top";
    std::string mapped_position_ = "top";
    int width_ = kHudCanvasW;
    int height_ = kHudCanvasH;
    bool visible_ = false;
    std::string state_ = "idle";
    std::string text_;
    std::string hint_;
    int rms_level_ = -1;
    bool can_clear_ = false;
    bool can_repaste_ = false;
    Rect clear_btn_rect_;
    Rect repaste_btn_rect_;
    std::vector<Rect> last_input_rects_;
    Rect last_pill_box_;
    bool clear_hovered_ = false;
    bool repaste_hovered_ = false;
    bool pointer_in_surface_ = false;
    double pointer_x_ = -1.0;
    double pointer_y_ = -1.0;
    bool needs_redraw_ = false;
    std::chrono::steady_clock::time_point pulse_t0_ = std::chrono::steady_clock::now();

    uint32_t alloc_id() {
        if (!free_ids_.empty()) {
            uint32_t id = free_ids_.back();
            free_ids_.pop_back();
            return id;
        }
        return next_id_++;
    }

    void send(uint32_t obj_id, uint16_t opcode, const std::string& payload = "") {
        if (sock_ < 0) return;
        std::string msg = pack_msg(obj_id, opcode, payload);
        size_t off = 0;
        while (off < msg.size()) {
            ssize_t n = ::send(sock_, msg.data() + off, msg.size() - off, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                closed_ = true;
                return;
            }
            off += static_cast<size_t>(n);
        }
    }

    void send_with_fd(uint32_t obj_id, uint16_t opcode, const std::string& payload, int fd) {
        if (sock_ < 0) return;
        std::string msg = pack_msg(obj_id, opcode, payload);
        size_t off = 0;
        bool sent_fd = false;
        char cbuf[CMSG_SPACE(sizeof(int))];
        std::memset(cbuf, 0, sizeof(cbuf));
        while (off < msg.size()) {
            struct msghdr mh {};
            struct iovec iov {};
            iov.iov_base = msg.data() + off;
            iov.iov_len = msg.size() - off;
            mh.msg_iov = &iov;
            mh.msg_iovlen = 1;
            if (!sent_fd) {
                mh.msg_control = cbuf;
                mh.msg_controllen = sizeof(cbuf);
                struct cmsghdr* cm = CMSG_FIRSTHDR(&mh);
                cm->cmsg_level = SOL_SOCKET;
                cm->cmsg_type = SCM_RIGHTS;
                cm->cmsg_len = CMSG_LEN(sizeof(int));
                std::memcpy(CMSG_DATA(cm), &fd, sizeof(int));
            }
            ssize_t n = ::sendmsg(sock_, &mh, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                closed_ = true;
                return;
            }
            if (n == 0) {
                closed_ = true;
                return;
            }
            sent_fd = true;
            off += static_cast<size_t>(n);
        }
    }

    void read_events() {
        char buf[8192];
        for (;;) {
            ssize_t n = ::recv(sock_, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                rx_buf_.append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                closed_ = true;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                closed_ = true;
                break;
            }
        }
        while (rx_buf_.size() >= 8) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(rx_buf_.data());
            uint32_t oid = get_u32(p);
            uint32_t sz_op = get_u32(p + 4);
            uint32_t sz = sz_op >> 16;
            uint16_t op = static_cast<uint16_t>(sz_op & 0xFFFF);
            if (sz < 8) {
                closed_ = true;
                rx_buf_.clear();
                break;
            }
            if (rx_buf_.size() < sz) break;
            events_.push_back({oid, op, rx_buf_.substr(8, sz - 8)});
            rx_buf_.erase(0, sz);
        }
    }

    void roundtrip() {
        uint32_t cb = alloc_id();
        std::string payload;
        put_u32(payload, cb);
        send(kWlDisplayId, 0, payload);
        bool done = false;
        while (!done && !closed_) {
            struct pollfd pfd {};
            pfd.fd = sock_;
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, 5000);
            if (pr <= 0) {
                if (pr == 0) closed_ = true;
                break;
            }
            read_events();
            std::vector<WaylandEvent> batch;
            batch.swap(events_);
            for (const auto& ev : batch) {
                if (ev.obj == cb && ev.op == 0) {
                    done = true;
                } else {
                    dispatch(ev);
                }
            }
        }
    }

    bool parse_display_error(const WaylandEvent& ev, std::string* msg) const {
        if (ev.obj == kWlDisplayId && ev.op == 0) {
            if (ev.payload.size() >= 12) {
                const uint8_t* p = reinterpret_cast<const uint8_t*>(ev.payload.data());
                uint32_t err_obj = get_u32(p);
                uint32_t code = get_u32(p + 4);
                uint32_t slen = get_u32(p + 8);
                size_t n = std::min<size_t>(slen > 0 ? slen - 1 : 0, ev.payload.size() > 12 ? ev.payload.size() - 12 : 0);
                std::string text = ev.payload.substr(12, n);
                if (msg) {
                    *msg = "Wayland protocol error on obj=" + std::to_string(err_obj) +
                           " code=" + std::to_string(code) + ": " + text;
                }
                return true;
            }
            if (msg) *msg = "Wayland protocol error";
            return true;
        }
        return false;
    }

    void dispatch(const WaylandEvent& ev) {
        std::string err;
        if (parse_display_error(ev, &err)) {
            std::fprintf(stderr, "deckvox-hud: %s\n", err.c_str());
            closed_ = true;
            return;
        }
        if (ev.obj == kWlDisplayId && ev.op == 1 && ev.payload.size() >= 4) {
            uint32_t deleted = get_u32(reinterpret_cast<const uint8_t*>(ev.payload.data()));
            if (deleted >= 2 && free_ids_.size() < 256) free_ids_.push_back(deleted);
            return;
        }
        if (ev.obj == registry_id_ && ev.op == 0 && ev.payload.size() >= 8) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(ev.payload.data());
            uint32_t name = get_u32(p);
            uint32_t slen = get_u32(p + 4);
            size_t avail = ev.payload.size() - 8;
            if (slen == 0 || static_cast<size_t>(slen) > avail) return;
            size_t padded = (static_cast<size_t>(slen) + 3u) & ~size_t{3u};
            if (padded > avail || avail - padded < 4) return;
            size_t ver_off = 8 + padded;
            size_t iface_len = static_cast<size_t>(slen) - 1;
            std::string iface = ev.payload.substr(8, iface_len);
            uint32_t ver = get_u32(p + ver_off);
            globals_[iface] = {name, ver};
            return;
        }
        if (ev.obj == layer_surface_id_ && ev.op == 0 && ev.payload.size() >= 12) {
            uint32_t serial = get_u32(reinterpret_cast<const uint8_t*>(ev.payload.data()));
            std::string payload;
            put_u32(payload, serial);
            send(layer_surface_id_, 6, payload);
            configured_ = true;
            return;
        }
        if (ev.obj == layer_surface_id_ && ev.op == 1) {
            closed_ = true;
            return;
        }
        if (ev.obj && ev.op == 0) {
            auto it = buffers_.find(ev.obj);
            if (it != buffers_.end() && it->second && it->second->buf_id == ev.obj) {
                it->second->busy = false;
                return;
            }
        }
        if (ev.obj == seat_id_ && ev.op == 0 && ev.payload.size() >= 4) {
            uint32_t caps = get_u32(reinterpret_cast<const uint8_t*>(ev.payload.data()));
            if ((caps & kWlSeatCapPointer) && pointer_id_ == 0) {
                pointer_id_ = alloc_id();
                std::string payload;
                put_u32(payload, pointer_id_);
                send(seat_id_, 0, payload);
            }
            if ((caps & kWlSeatCapTouch) && touch_id_ == 0) {
                touch_id_ = alloc_id();
                std::string payload;
                put_u32(payload, touch_id_);
                send(seat_id_, 2, payload);
            }
            return;
        }
        if (ev.obj == pointer_id_ && pointer_id_ != 0) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(ev.payload.data());
            if (ev.op == 0 && ev.payload.size() >= 16) {
                uint32_t surf = get_u32(p + 4);
                pointer_in_surface_ = surface_id_ != 0 && surf == surface_id_;
                pointer_x_ = get_i32(p + 8) / 256.0;
                pointer_y_ = get_i32(p + 12) / 256.0;
                update_hover();
            } else if (ev.op == 1) {
                pointer_in_surface_ = false;
                update_hover();
            } else if (ev.op == 2 && ev.payload.size() >= 12) {
                pointer_x_ = get_i32(p + 4) / 256.0;
                pointer_y_ = get_i32(p + 8) / 256.0;
                update_hover();
            } else if (ev.op == 3 && ev.payload.size() >= 16) {
                uint32_t btn = get_u32(p + 8);
                uint32_t st = get_u32(p + 12);
                if (btn == kBtnLeft && st == 1 && pointer_in_surface_) {
                    if (can_clear_ && point_in_padded(clear_btn_rect_, pointer_x_, pointer_y_)) {
                        trigger_clear();
                    } else if (can_repaste_ && point_in_padded(repaste_btn_rect_, pointer_x_, pointer_y_)) {
                        trigger_repaste();
                    }
                }
            }
            return;
        }
        if (ev.obj == touch_id_ && touch_id_ != 0 && ev.op == 0 && ev.payload.size() >= 24) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(ev.payload.data());
            uint32_t surf = get_u32(p + 8);
            if (surface_id_ != 0 && surf == surface_id_) {
                double tx = get_i32(p + 16) / 256.0;
                double ty = get_i32(p + 20) / 256.0;
                if (can_clear_ && point_in_padded(clear_btn_rect_, tx, ty)) {
                    trigger_clear();
                } else if (can_repaste_ && point_in_padded(repaste_btn_rect_, tx, ty)) {
                    trigger_repaste();
                }
            }
            return;
        }
    }

    void emit_action(const std::string& action) {
        std::string line = "{\"action\":\"" + action + "\"}\n";
        ssize_t ignored = ::write(STDOUT_FILENO, line.data(), line.size());
        (void)ignored;
    }

    void trigger_clear() {
        emit_action("clear_last");
        can_clear_ = false;
        clear_hovered_ = false;
        needs_redraw_ = true;
    }

    void trigger_repaste() {
        emit_action("paste_last");
        repaste_hovered_ = false;
        needs_redraw_ = true;
    }

    void update_hover() {
        bool now_clear = can_clear_ && pointer_in_surface_ &&
                         point_in_padded(clear_btn_rect_, pointer_x_, pointer_y_);
        bool now_repaste = can_repaste_ && pointer_in_surface_ &&
                           point_in_padded(repaste_btn_rect_, pointer_x_, pointer_y_);
        if (now_clear != clear_hovered_ || now_repaste != repaste_hovered_) {
            clear_hovered_ = now_clear;
            repaste_hovered_ = now_repaste;
            needs_redraw_ = true;
        }
    }

    uint32_t bind_global(const std::string& iface, uint32_t max_ver, std::string* error) {
        auto it = globals_.find(iface);
        if (it == globals_.end()) {
            if (error) *error = "Wayland compositor does not support " + iface;
            return 0;
        }
        uint32_t name = it->second.first;
        uint32_t ver = std::min(it->second.second, max_ver);
        uint32_t oid = alloc_id();
        std::string payload;
        put_u32(payload, name);
        payload += pack_wl_str(iface);
        put_u32(payload, ver);
        put_u32(payload, oid);
        send(registry_id_, 0, payload);
        return oid;
    }

    bool init_wayland(std::string* error) {
        registry_id_ = alloc_id();
        std::string payload;
        put_u32(payload, registry_id_);
        send(kWlDisplayId, 1, payload);
        roundtrip();
        if (closed_) {
            if (error) *error = "Wayland registry roundtrip failed";
            return false;
        }
        compositor_id_ = bind_global("wl_compositor", 4, error);
        if (!compositor_id_) return false;
        shm_id_ = bind_global("wl_shm", 1, error);
        if (!shm_id_) return false;
        layer_shell_id_ = bind_global("zwlr_layer_shell_v1", 4, error);
        if (!layer_shell_id_) return false;
        if (globals_.count("wl_seat")) {
            seat_id_ = bind_global("wl_seat", 5, error);
            if (!seat_id_) return false;
            roundtrip();
        }
        if (closed_) {
            if (error) *error = "Wayland init failed";
            return false;
        }
        return true;
    }

    void apply_anchor_and_margin() {
        if (!layer_surface_id_) return;
        if (position_ == "bottom") {
            std::string p;
            put_u32(p, kZwlrAnchorBottom);
            send(layer_surface_id_, 1, p);
            p.clear();
            put_i32(p, 0);
            put_i32(p, 0);
            put_i32(p, kHudBottomMargin);
            put_i32(p, 0);
            send(layer_surface_id_, 3, p);
        } else {
            std::string p;
            put_u32(p, kZwlrAnchorTop);
            send(layer_surface_id_, 1, p);
            p.clear();
            put_i32(p, kHudTopMargin);
            put_i32(p, 0);
            put_i32(p, 0);
            put_i32(p, 0);
            send(layer_surface_id_, 3, p);
        }
        mapped_position_ = position_;
    }

    void set_input_regions(const std::vector<Rect>& rects) {
        if (!surface_id_) return;
        uint32_t region_id = alloc_id();
        std::string payload;
        put_u32(payload, region_id);
        send(compositor_id_, 1, payload);
        for (const auto& r : rects) {
            payload.clear();
            put_i32(payload, r.x);
            put_i32(payload, r.y);
            put_i32(payload, r.w);
            put_i32(payload, r.h);
            send(region_id, 1, payload);
        }
        payload.clear();
        put_u32(payload, region_id);
        send(surface_id_, 5, payload);
        send(region_id, 0);
        last_input_rects_ = rects;
    }

    void map_surface() {
        if (surface_id_) return;
        configured_ = false;
        width_ = kHudCanvasW;
        height_ = kHudCanvasH;
        surface_id_ = alloc_id();
        std::string payload;
        put_u32(payload, surface_id_);
        send(compositor_id_, 0, payload);
        set_input_regions({});

        layer_surface_id_ = alloc_id();
        payload.clear();
        put_u32(payload, layer_surface_id_);
        put_u32(payload, surface_id_);
        put_u32(payload, 0);
        put_u32(payload, kZwlrLayerOverlay);
        payload += pack_wl_str("deckvox-hud");
        send(layer_shell_id_, 0, payload);
        apply_anchor_and_margin();
        payload.clear();
        put_i32(payload, -1);
        send(layer_surface_id_, 2, payload);
        payload.clear();
        put_u32(payload, kZwlrKbNone);
        send(layer_surface_id_, 4, payload);
        payload.clear();
        put_u32(payload, static_cast<uint32_t>(width_));
        put_u32(payload, static_cast<uint32_t>(height_));
        send(layer_surface_id_, 0, payload);
        send(surface_id_, 6);
        roundtrip();
    }

    void clear_buffers() {
        for (uint32_t id : pool_buf_ids_) {
            auto it = buffers_.find(id);
            if (it == buffers_.end()) continue;
            send(it->second->buf_id, 0);
            if (it->second->mm != MAP_FAILED) munmap(it->second->mm, it->second->size);
            if (it->second->fd >= 0) ::close(it->second->fd);
            buffers_.erase(it);
        }
        pool_buf_ids_.clear();
    }

    void unmap_surface() {
        if (layer_surface_id_) {
            send(layer_surface_id_, 7);
            layer_surface_id_ = 0;
        }
        if (surface_id_) {
            send(surface_id_, 0);
            surface_id_ = 0;
        }
        configured_ = false;
        clear_btn_rect_ = Rect{};
        repaste_btn_rect_ = Rect{};
        last_input_rects_.clear();
        last_pill_box_ = Rect{};
        clear_hovered_ = false;
        repaste_hovered_ = false;
        pointer_in_surface_ = false;
        clear_buffers();
    }

    std::unique_ptr<ShmBuffer> create_shm_buffer(int w, int h) {
        auto b = std::make_unique<ShmBuffer>();
        b->width = w;
        b->height = h;
        b->stride = w * 4;
        b->size = static_cast<size_t>(b->stride) * static_cast<size_t>(h);
        b->fd = memfd_create("deckvox-hud", MFD_CLOEXEC);
        if (b->fd < 0) return nullptr;
        if (ftruncate(b->fd, static_cast<off_t>(b->size)) != 0) {
            ::close(b->fd);
            return nullptr;
        }
        b->mm = mmap(nullptr, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
        if (b->mm == MAP_FAILED) {
            ::close(b->fd);
            return nullptr;
        }
        b->pool_id = alloc_id();
        b->buf_id = alloc_id();
        std::string payload;
        put_u32(payload, b->pool_id);
        put_i32(payload, static_cast<int32_t>(b->size));
        send_with_fd(shm_id_, 0, payload, b->fd);
        payload.clear();
        put_u32(payload, b->buf_id);
        put_i32(payload, 0);
        put_i32(payload, w);
        put_i32(payload, h);
        put_i32(payload, b->stride);
        put_u32(payload, kWlShmFormatArgb8888);
        send(b->pool_id, 0, payload);
        send(b->pool_id, 1);
        uint32_t id = b->buf_id;
        buffers_[id] = nullptr;
        return b;
    }

    ShmBuffer* acquire_buffer(int w, int h) {
        if (!pool_buf_ids_.empty()) {
            auto first = buffers_.find(pool_buf_ids_[0]);
            if (first != buffers_.end() && first->second && (first->second->width != w || first->second->height != h)) {
                clear_buffers();
            }
        }
        for (uint32_t id : pool_buf_ids_) {
            auto it = buffers_.find(id);
            if (it != buffers_.end() && it->second && !it->second->busy) return it->second.get();
        }
        if (pool_buf_ids_.size() < 2) {
            auto b = create_shm_buffer(w, h);
            if (!b) return nullptr;
            uint32_t id = b->buf_id;
            ShmBuffer* ptr = b.get();
            buffers_[id] = std::move(b);
            pool_buf_ids_.push_back(id);
            return ptr;
        }
        return nullptr;
    }

    void redraw() {
        if (!visible_) {
            unmap_surface();
            return;
        }
        if (!surface_id_) {
            map_surface();
        } else if (position_ != mapped_position_) {
            apply_anchor_and_margin();
        }
        if (closed_ || !configured_) {
            if (!closed_) needs_redraw_ = true;
            return;
        }
        bool show_rms = rms_level_ >= 0 && (state_ == "listening" || state_ == "speaking");
        auto [pill_w, pill_h] =
            gfx_.measure_pill(state_, text_, hint_, can_clear_, can_repaste_, show_rms);
        double dot_alpha = 1.0;
        if (is_pulsing_state(state_) && !show_rms) {
            double period = state_ == "speaking" ? 0.48 : 1.10;
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - pulse_t0_).count();
            double phase = (elapsed / period) * 2.0 * M_PI;
            dot_alpha = 0.65 + 0.35 * std::cos(phase);
        }
        ShmBuffer* buf = acquire_buffer(width_, height_);
        if (!buf) {
            needs_redraw_ = true;
            return;
        }
        auto out = gfx_.render(static_cast<unsigned char*>(buf->mm), width_, height_, pill_w, pill_h,
                               position_ != "bottom", state_, text_, hint_, dot_alpha, rms_level_,
                               can_clear_, clear_hovered_, can_repaste_, repaste_hovered_);
        clear_btn_rect_ = out.clear_rect;
        repaste_btn_rect_ = out.repaste_rect;
        std::vector<Rect> padded_rects;
        for (const Rect& raw : {out.repaste_rect, out.clear_rect}) {
            if (auto p = padded_rect(raw, kHitSlopPx, width_, height_)) padded_rects.push_back(*p);
        }
        bool same = padded_rects.size() == last_input_rects_.size();
        if (same) {
            for (size_t i = 0; i < padded_rects.size(); ++i) {
                if (padded_rects[i].x != last_input_rects_[i].x ||
                    padded_rects[i].y != last_input_rects_[i].y ||
                    padded_rects[i].w != last_input_rects_[i].w ||
                    padded_rects[i].h != last_input_rects_[i].h) {
                    same = false;
                    break;
                }
            }
        }
        if (!same) set_input_regions(padded_rects);

        int dx = 0, dy = 0, dw = width_, dh = height_;
        if (last_pill_box_.valid) {
            int dx0 = std::max(0, std::min(last_pill_box_.x, out.pill_box.x) - 2);
            int dy0 = std::max(0, std::min(last_pill_box_.y, out.pill_box.y) - 2);
            int dx1 = std::min(width_, std::max(last_pill_box_.x + last_pill_box_.w,
                                                out.pill_box.x + out.pill_box.w) +
                                           2);
            int dy1 = std::min(height_, std::max(last_pill_box_.y + last_pill_box_.h,
                                                 out.pill_box.y + out.pill_box.h) +
                                             2);
            dx = dx0;
            dy = dy0;
            dw = std::max(1, dx1 - dx0);
            dh = std::max(1, dy1 - dy0);
        }
        last_pill_box_ = out.pill_box;

        buf->busy = true;
        std::string payload;
        put_u32(payload, buf->buf_id);
        put_i32(payload, 0);
        put_i32(payload, 0);
        send(surface_id_, 1, payload);
        payload.clear();
        put_i32(payload, dx);
        put_i32(payload, dy);
        put_i32(payload, dw);
        put_i32(payload, dh);
        send(surface_id_, 2, payload);
        send(surface_id_, 6);
        needs_redraw_ = false;
    }

    void apply_state(const json& data) {
        bool was_visible = visible_;
        auto get_bool = [&](const char* k, bool def) -> bool {
            if (!data.contains(k)) return def;
            const auto& v = data[k];
            if (v.is_boolean()) return v.get<bool>();
            if (v.is_number()) return v.get<double>() != 0.0;
            if (v.is_string()) return !v.get<std::string>().empty() && v.get<std::string>() != "false" && v.get<std::string>() != "0";
            return def;
        };
        auto get_str = [&](const char* k, const std::string& def) -> std::string {
            if (!data.contains(k) || data[k].is_null()) return def;
            const auto& v = data[k];
            if (v.is_string()) return v.get<std::string>();
            if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
            if (v.is_number()) return v.dump();
            return def;
        };
        visible_ = get_bool("visible", false);
        state_ = get_str("state", "idle");
        if (state_.empty()) state_ = "idle";
        text_ = get_str("text", "");
        hint_ = get_str("hint", "");
        can_clear_ = get_bool("can_clear", false);
        can_repaste_ = get_bool("can_repaste", false);
        rms_level_ = -1;
        if (data.contains("rms")) {
            const auto& rv = data["rms"];
            if (rv.is_number_integer() && !rv.is_boolean()) {
                long long v = rv.get<long long>();
                if (v >= INT32_MIN && v <= INT32_MAX) rms_level_ = static_cast<int>(v);
            } else if (rv.is_number_float() && !rv.is_boolean()) {
                double v = rv.get<double>();
                if (std::isfinite(v) && v >= static_cast<double>(INT32_MIN) &&
                    v <= static_cast<double>(INT32_MAX)) {
                    rms_level_ = static_cast<int>(v);
                }
            }
        }
        std::string pos = lower(trim(get_str("position", "")));
        if (pos == "top" || pos == "bottom") position_ = pos;
        if (!can_clear_) clear_hovered_ = false;
        if (!can_repaste_) repaste_hovered_ = false;
        if (visible_ && !was_visible) pulse_t0_ = std::chrono::steady_clock::now();
        redraw();
    }

    void close() {
        unmap_surface();
        gfx_.close();
        if (sock_ >= 0) {
            ::close(sock_);
            sock_ = -1;
        }
    }
};

volatile sig_atomic_t g_hud_stop = 0;
void hud_signal_handler(int) { g_hud_stop = 1; }

}  // namespace

int run_hud() {
    init_logging("DECKVOX_HUD_LOG_LEVEL");
    WaylandHud hud;
    std::string err;
    if (!hud.init(&err)) {
        std::fprintf(stderr, "deckvox-hud: cannot start (%s)\n", err.c_str());
        // Wayland unavailable/incompatible: degrade to a desktop notification instead
        // of spawning a heavier fallback overlay.
        if (auto notify = which("notify-send")) {
            spawn_detached({*notify, "-a", "Deckvox", "-t", "2500", "--", "Deckvox",
                            "Wayland HUD unavailable; using desktop notifications."});
        }
        return 1;
    }
    std::signal(SIGTERM, hud_signal_handler);
    std::signal(SIGINT, hud_signal_handler);
    std::signal(SIGPIPE, SIG_IGN);
    // Bridge signal flag into the loop via a short polling timeout.
    struct SigPoll {
        WaylandHud& hud;
    };
    // The WaylandHud loop checks external stop via request_stop only; use a thread-less
    // check by polling g_hud_stop from a tiny helper thread is not needed: install a
    // SIGTERM handler that sets a flag polled by a background thread.
    std::atomic<bool> done{false};
    std::thread watcher([&]() {
        while (!done.load() && !g_hud_stop) std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (g_hud_stop) hud.request_stop();
    });
    int rc = hud.run();
    done.store(true);
    watcher.join();
    return rc;
}

}  // namespace deckvox

int main() { return deckvox::run_hud(); }
