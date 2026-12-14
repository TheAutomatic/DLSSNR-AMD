#pragma once
// NR Control "Ember Noir" visual shell for the OptiScaler-route menu (nr_pe_menu.cpp).
//
// SCOPE / ABI NOTE:
//   Include this header from nr_pe_menu.cpp only. It calls ImGui functions that return ImVec2 / ImVec4 by value;
//   the ReShade add-on route (src/ui/*.hpp, nr_reshade_addon.cpp) goes through an MSVC-built ImGui function table
//   where those returns differ under MinGW. Never include this header from src/ui/ or nr_reshade_addon.cpp.
//
// Attribution:
//   Derived from TheAutomatic/DLSSNR-AMD (PolyForm Noncommercial 1.0.0); preserve original authorship, upstream
//   notices, and repository links per NOTICE. Credits the "Ember Noir" theme UI designed by kushlna. Noncommercial
//   visual skin only (palette, spacing, vector navigation glyphs, and header widgets).

#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nr::ember {

// Near-black warm-gray cockpit surfaces with crimson accents.
constexpr ImVec4 kWindowBg   = {0.055f, 0.043f, 0.047f, 0.86f};   // #0e0b0c
constexpr ImVec4 kCardBg     = {0.098f, 0.074f, 0.080f, 0.89f};   // #191314
constexpr ImVec4 kCard2      = {0.137f, 0.102f, 0.110f, 0.92f};   // #231a1c
constexpr ImVec4 kInset      = {0.173f, 0.125f, 0.133f, 0.95f};   // #2c2022
constexpr ImVec4 kBorder     = {0.270f, 0.153f, 0.161f, 1.00f};   // #452729
constexpr ImVec4 kBorderSoft = {0.196f, 0.122f, 0.130f, 1.00f};   // #321f21
constexpr ImVec4 kAccent     = {0.910f, 0.204f, 0.180f, 1.00f};   // #e8342e
constexpr ImVec4 kAccentSoft = {1.000f, 0.420f, 0.376f, 1.00f};   // #ff6b60
constexpr ImVec4 kText       = {0.945f, 0.918f, 0.922f, 1.00f};   // #f1eaeb
constexpr ImVec4 kDim        = {0.612f, 0.553f, 0.560f, 1.00f};   // #9c8d8f

// Build a fresh scaled ImGuiStyle so switching Theme 6 -> 0 -> 6 or changing MenuScale leaves zero style residue.
inline void ApplyStyle(float scale) {
    ImGuiStyle st;
    ImGui::StyleColorsDark(&st);

    st.WindowRounding          = 6.f;
    st.ChildRounding           = 4.f;
    st.FrameRounding           = 3.f;
    st.PopupRounding           = 4.f;
    st.ScrollbarRounding       = 3.f;
    st.GrabRounding            = 3.f;
    st.TabRounding             = 3.f;

    st.WindowBorderSize        = 1.f;
    st.ChildBorderSize         = 1.f;
    st.PopupBorderSize         = 1.f;
    st.FrameBorderSize         = 0.f;
    st.ScrollbarSize           = 9.f;
    st.GrabMinSize             = 10.f;
    st.SeparatorTextBorderSize = 1.f;

    st.WindowPadding           = {14.f, 14.f};
    st.FramePadding            = {10.f, 7.f};
    st.ItemSpacing             = {11.f, 10.f};
    st.ItemInnerSpacing        = {9.f, 7.f};
    st.WindowTitleAlign        = {0.f, 0.5f};

    const auto wash = [](const ImVec4& base, const ImVec4& acc, float k) {
        return ImVec4(base.x + (acc.x - base.x) * k, base.y + (acc.y - base.y) * k,
                      base.z + (acc.z - base.z) * k, base.w);
    };

    ImVec4* c = st.Colors;
    c[ImGuiCol_Text]                 = kText;
    c[ImGuiCol_TextDisabled]         = kDim;
    c[ImGuiCol_WindowBg]             = kWindowBg;
    c[ImGuiCol_ChildBg]              = kCardBg;
    c[ImGuiCol_PopupBg]              = {kCardBg.x, kCardBg.y, kCardBg.z, 0.96f};
    c[ImGuiCol_Border]               = kBorder;
    c[ImGuiCol_BorderShadow]         = {0.f, 0.f, 0.f, 0.f};
    c[ImGuiCol_FrameBg]              = kInset;
    c[ImGuiCol_FrameBgHovered]       = wash(kInset, kAccent, 0.14f);
    c[ImGuiCol_FrameBgActive]        = wash(kInset, kAccent, 0.24f);
    c[ImGuiCol_TitleBg]              = kWindowBg;
    c[ImGuiCol_TitleBgActive]        = kWindowBg;
    c[ImGuiCol_TitleBgCollapsed]     = kWindowBg;
    c[ImGuiCol_ScrollbarBg]          = {0.f, 0.f, 0.f, 0.f};
    c[ImGuiCol_ScrollbarGrab]        = kCard2;
    c[ImGuiCol_ScrollbarGrabHovered] = kInset;
    c[ImGuiCol_ScrollbarGrabActive]  = kAccent;
    c[ImGuiCol_CheckMark]            = kAccentSoft;
    c[ImGuiCol_SliderGrab]           = kAccentSoft;
    c[ImGuiCol_SliderGrabActive]     = {1.f, 1.f, 1.f, 1.f};
    c[ImGuiCol_Button]               = kCard2;
    c[ImGuiCol_ButtonHovered]        = kInset;
    c[ImGuiCol_ButtonActive]         = kAccent;
    // Low-saturation flat header wash so CollapsingHeader and TreeNode stay calm without loud red bars.
    c[ImGuiCol_Header]               = wash(kCard2, kAccent, 0.14f);
    c[ImGuiCol_HeaderHovered]        = wash(kInset, kAccent, 0.22f);
    c[ImGuiCol_HeaderActive]         = wash(kInset, kAccent, 0.34f);
    c[ImGuiCol_Separator]            = kBorderSoft;
    c[ImGuiCol_SeparatorHovered]     = kBorder;
    c[ImGuiCol_SeparatorActive]      = kAccent;
    c[ImGuiCol_ResizeGrip]           = {0.f, 0.f, 0.f, 0.f};
    c[ImGuiCol_ResizeGripHovered]    = kInset;
    c[ImGuiCol_ResizeGripActive]     = kAccent;
    c[ImGuiCol_Tab]                  = kCard2;
    c[ImGuiCol_TabHovered]           = kInset;
    c[ImGuiCol_TabSelected]          = kInset;
    c[ImGuiCol_TextSelectedBg]       = {kAccent.x, kAccent.y, kAccent.z, 0.35f};
    c[ImGuiCol_NavCursor]            = kAccentSoft;
    c[ImGuiCol_TableHeaderBg]        = kCard2;
    c[ImGuiCol_TableBorderStrong]    = kBorder;
    c[ImGuiCol_TableBorderLight]     = kBorderSoft;
    c[ImGuiCol_TableRowBg]           = {0.f, 0.f, 0.f, 0.f};
    c[ImGuiCol_TableRowBgAlt]        = {1.f, 1.f, 1.f, 0.03f};
    c[ImGuiCol_PlotHistogram]        = {kAccent.x, kAccent.y, kAccent.z, 0.85f};

    st.ScaleAllSizes(scale);
    ImGui::GetStyle() = st;
}

// Sidebar vector glyph IDs (zero external icon font required).
enum Glyph : int {
    kGlyphChain       = 0,
    kGlyphSliders     = 1,
    kGlyphNetwork     = 3,
    kGlyphPreprocess  = 4,
    kGlyphHudFix      = 5,
    kGlyphHotkeys     = 6,
    kGlyphScreenshot  = 7,
    kGlyphCompare     = 8,
    kGlyphDiagnostics = 9,
    kGlyphMenu        = 10,
    kGlyphBookmark    = 11,
    kGlyphStatus      = 12,
    kGlyphAntiLatency = 13,
};

// Vector glyph drawn in an 18u box centred at `center`.
inline void NavGlyph(int kind, ImDrawList* dl, ImVec2 center, float u, const ImVec4& col) {
    const ImU32 ink = ImGui::GetColorU32(col);
    const float s = 9.f * u;
    const ImVec2 a(center.x - s, center.y - s), b(center.x + s, center.y + s);
    switch (kind) {
        case kGlyphChain: {   // chain: three linked nodes
            dl->AddLine(ImVec2(a.x, center.y), ImVec2(b.x, center.y), ink, 1.6f * u);
            dl->AddCircleFilled(ImVec2(a.x + 2.f * u, center.y), 2.6f * u, ink);
            dl->AddCircleFilled(center, 2.6f * u, ink);
            dl->AddCircleFilled(ImVec2(b.x - 2.f * u, center.y), 2.6f * u, ink);
            break;
        }
        case kGlyphSliders:
        case 2:
        case kGlyphMenu: {   // sliders: three rails with grab dots
            const float ys[3] = {center.y - 5.f * u, center.y, center.y + 5.f * u};
            const float grab[3] = {center.x + 4.f * u, center.x - 3.f * u, center.x + 1.f * u};
            for (int r = 0; r < 3; ++r) {
                dl->AddLine(ImVec2(a.x, ys[r]), ImVec2(b.x, ys[r]), ink, 1.4f * u);
                dl->AddCircleFilled(ImVec2(grab[r], ys[r]), 2.2f * u, ink);
            }
            break;
        }
        case kGlyphNetwork: {   // network: globe with centre dot
            dl->AddCircle(center, s, ink, 0, 1.5f * u);
            dl->AddCircleFilled(center, 2.2f * u, ink);
            dl->AddLine(ImVec2(a.x, center.y), ImVec2(b.x, center.y), ink, 1.2f * u);
            break;
        }
        case kGlyphPreprocess: {   // preprocess: funnel
            dl->AddLine(a, ImVec2(center.x - 3.f * u, center.y + 2.f * u), ink, 1.6f * u);
            dl->AddLine(ImVec2(b.x, a.y), ImVec2(center.x + 3.f * u, center.y + 2.f * u), ink, 1.6f * u);
            dl->AddLine(ImVec2(center.x - 3.f * u, center.y + 2.f * u),
                        ImVec2(center.x + 3.f * u, center.y + 2.f * u), ink, 1.6f * u);
            dl->AddLine(ImVec2(center.x, center.y + 2.f * u), ImVec2(center.x, b.y - 1.f * u), ink, 1.6f * u);
            break;
        }
        case kGlyphHudFix: {   // HUD fix: frame + crosshair
            dl->AddRect(a, b, ink, 3.f * u, 0, 1.4f * u);
            dl->AddLine(ImVec2(center.x, a.y + 2.f * u), ImVec2(center.x, b.y - 2.f * u), ink, 1.2f * u);
            dl->AddLine(ImVec2(a.x + 2.f * u, center.y), ImVec2(b.x - 2.f * u, center.y), ink, 1.2f * u);
            break;
        }
        case kGlyphHotkeys: {   // hotkeys: key body + teeth
            dl->AddRect(ImVec2(a.x, center.y - 3.f * u), ImVec2(b.x, center.y + 4.f * u), ink, 3.f * u, 0, 1.5f * u);
            dl->AddCircleFilled(ImVec2(a.x + 4.f * u, center.y + 0.5f * u), 1.6f * u, ink);
            dl->AddLine(ImVec2(b.x - 3.f * u, center.y - 3.f * u), ImVec2(b.x - 3.f * u, center.y - 6.f * u), ink, 1.5f * u);
            dl->AddLine(ImVec2(b.x - 1.f * u, center.y - 3.f * u), ImVec2(b.x - 1.f * u, center.y - 6.f * u), ink, 1.5f * u);
            break;
        }
        case kGlyphScreenshot: {   // screenshot: camera body + lens
            dl->AddRect(a, b, ink, 3.f * u, 0, 1.5f * u);
            dl->AddCircle(center, 3.4f * u, ink, 0, 1.4f * u);
            break;
        }
        case kGlyphCompare: {   // compare: split frame
            dl->AddRect(a, b, ink, 3.f * u, 0, 1.4f * u);
            dl->AddLine(ImVec2(center.x, a.y), ImVec2(center.x, b.y), ink, 1.4f * u);
            break;
        }
        case kGlyphDiagnostics: {   // diagnostics: gear ring + spokes
            dl->AddCircle(center, s - 1.f * u, ink, 0, 1.6f * u);
            for (int sp = 0; sp < 6; ++sp) {
                const float ang = float(sp) * 6.2831853f / 6.f;
                dl->AddLine(ImVec2(center.x + std::cos(ang) * 3.f * u, center.y + std::sin(ang) * 3.f * u),
                            ImVec2(center.x + std::cos(ang) * (s - 1.f * u), center.y + std::sin(ang) * (s - 1.f * u)),
                            ink, 1.4f * u);
            }
            break;
        }
        case kGlyphBookmark: {   // bookmark ribbon
            const float x0 = center.x - 5.f * u, x1 = center.x + 5.f * u;
            const float y0 = center.y - 8.f * u, y1 = center.y + 8.f * u, yn = center.y + 3.f * u;
            dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y0), ink, 1.6f * u);
            dl->AddLine(ImVec2(x0, y0), ImVec2(x0, y1), ink, 1.6f * u);
            dl->AddLine(ImVec2(x1, y0), ImVec2(x1, y1), ink, 1.6f * u);
            dl->AddLine(ImVec2(x0, y1), ImVec2(center.x, yn), ink, 1.6f * u);
            dl->AddLine(ImVec2(center.x, yn), ImVec2(x1, y1), ink, 1.6f * u);
            break;
        }
        case kGlyphAntiLatency: {   // anti-latency: symmetric lightning bolt
            dl->AddTriangleFilled(ImVec2(center.x + 1.8f * u, center.y - 8.0f * u),
                                  ImVec2(center.x - 4.2f * u, center.y + 0.8f * u),
                                  ImVec2(center.x + 0.4f * u, center.y + 0.8f * u), ink);
            dl->AddTriangleFilled(ImVec2(center.x - 1.8f * u, center.y + 8.0f * u),
                                  ImVec2(center.x + 4.2f * u, center.y - 0.8f * u),
                                  ImVec2(center.x - 0.4f * u, center.y - 0.8f * u), ink);
            break;
        }
        case kGlyphStatus:
        default: {   // status: three bars
            const float xs[3] = {a.x + 2.f * u, center.x, b.x - 2.f * u};
            const float hs[3] = {4.f * u, 7.f * u, 5.f * u};
            for (int r = 0; r < 3; ++r)
                dl->AddRectFilled(ImVec2(xs[r] - 1.6f * u, b.y - hs[r]), ImVec2(xs[r] + 1.6f * u, b.y), ink);
            break;
        }
    }
}

// Required inner width of a horizontal NavItem row (matches NavItem's glyph, gaps, and right margin).
inline float NavItemWidth(const char* label) {
    const float u = ImGui::GetFontSize() / 17.f;
    return 34.f * u + ImGui::CalcTextSize(label).x + 10.f * u;
}

// Horizontal sidebar row: left vector glyph + label, crimson left accent bar when active.
// Uses ImGui::Selectable as its sole item so keyboard navigation and trailing test_mark() attach directly to it.
inline bool NavItem(int icon, const char* label, bool active) {
    const float u = ImGui::GetFontSize() / 17.f;
    const float row_h = std::max(ImGui::GetTextLineHeight() + 8.f * u, 26.f * u);
    const ImVec4 active_col = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    const ImVec4 hover_col = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    const ImVec4 idle_col = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);

    ImGui::PushID(label);
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.13f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
                          active ? ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.20f)
                                 : ImVec4(kInset.x, kInset.y, kInset.z, 0.85f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(kAccent.x, kAccent.y, kAccent.z, 0.28f));
    const bool picked = ImGui::Selectable("##nav_row", active, 0, ImVec2(0.f, row_h));
    ImGui::PopStyleColor(3);

    const bool hovered = ImGui::IsItemHovered();
    const ImVec4& col = active ? active_col : (hovered ? hover_col : idle_col);
    const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (active)
        dl->AddRectFilled(ImVec2(mn.x, mn.y + 4.f * u), ImVec2(mn.x + 3.f * u, mx.y - 4.f * u),
                          ImGui::GetColorU32(kAccent), 1.5f * u);

    const float cy = (mn.y + mx.y) * 0.5f;
    NavGlyph(icon, dl, ImVec2(mn.x + 18.f * u, cy), u * 0.82f, col);

    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float tx = mn.x + 34.f * u;
    const float ty = mn.y + (row_h - ts.y) * 0.5f;
    ImGui::PushClipRect(ImVec2(tx, mn.y), ImVec2(mx.x - 4.f * u, mx.y), true);
    dl->AddText(ImVec2(tx, ty), ImGui::GetColorU32(col), label);
    ImGui::PopClipRect();

    ImGui::PopID();
    return picked;
}

// Compact horizontal capsule toggle for the header row ("Neural Rendering").
// InvisibleButton covers both label and pill with keyboard navigation enabled so mouse release, Space/Enter,
// request_nr_toggle(bool keyboard), and trailing test_mark() behave identically to ImGui::Checkbox.
inline bool HeaderToggleSwitch(const char* label, bool* v) {
    const ImGuiStyle& st = ImGui::GetStyle();
    const float frame_h = ImGui::GetFrameHeight();
    const float pill_h = std::clamp(ImGui::GetFontSize() * 1.15f, 14.f, std::max(14.f, frame_h - 2.f));
    const float pill_w = pill_h * 1.85f;
    const char* label_end = std::strstr(label, "##");
    const ImVec2 ts = ImGui::CalcTextSize(label, label_end, false);
    const float gap = ts.x > 0.f ? st.ItemInnerSpacing.x : 0.f;
    const float total_w = std::max(1.f, ts.x + gap + pill_w);

    ImGui::AlignTextToFramePadding();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton(label, ImVec2(total_w, frame_h), ImGuiButtonFlags_EnableNav);
    if (pressed) *v = !*v;

    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (ts.x > 0.f) {
        const float ty = pos.y + (frame_h - ts.y) * 0.5f;
        dl->AddText(ImVec2(pos.x, ty), ImGui::GetColorU32(ImGuiCol_Text), label, label_end);
    }

    const ImVec2 p0(pos.x + ts.x + gap, pos.y + (frame_h - pill_h) * 0.5f);
    const ImVec2 p1(p0.x + pill_w, p0.y + pill_h);
    const float rad = pill_h * 0.5f;
    ImVec4 track = *v ? ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive)
                      : ImGui::GetStyleColorVec4(hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg);
    if (*v && hovered) {
        track.x = std::min(1.f, track.x + (1.f - track.x) * 0.14f);
        track.y = std::min(1.f, track.y + (1.f - track.y) * 0.14f);
        track.z = std::min(1.f, track.z + (1.f - track.z) * 0.14f);
    }
    dl->AddRectFilled(p0, p1, ImGui::GetColorU32(track), rad);
    if (!*v) dl->AddRect(p0, p1, ImGui::GetColorU32(ImGuiCol_Border), rad, 0, 1.f);

    const float pad = std::max(2.f, pill_h * 0.14f);
    const float knob_r = std::max(2.f, (pill_h - 2.f * pad) * 0.5f);
    const float kx = *v ? (p1.x - pad - knob_r) : (p0.x + pad + knob_r);
    const float ky = p0.y + rad;
    const ImVec4 knob_col = *v ? ImVec4(0.98f, 0.96f, 0.96f, 1.f) : ImVec4(0.74f, 0.69f, 0.70f, 1.f);
    dl->AddCircleFilled(ImVec2(kx, ky), knob_r, ImGui::GetColorU32(knob_col), 20);
    return pressed;
}

// Subtle standard-ImGui button drawing a half-filled contrast circle for quick theme switching on all themes.
inline bool QuickThemeButton(bool open = false) {
    const float sz = ImGui::GetFrameHeight();
    const float u = ImGui::GetFontSize() / 17.f;
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    const bool pressed = ImGui::InvisibleButton("##theme_btn", ImVec2(sz, sz), ImGuiButtonFlags_EnableNav);
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 mx(mn.x + sz, mn.y + sz);
    if (held)
        dl->AddRectFilled(mn, mx, ImGui::GetColorU32(ImGuiCol_ButtonActive), ImGui::GetStyle().FrameRounding);
    else if (hovered || open)
        dl->AddRectFilled(mn, mx, ImGui::GetColorU32(ImGuiCol_ButtonHovered), ImGui::GetStyle().FrameRounding);

    const ImVec2 c(mn.x + sz * 0.5f, mn.y + sz * 0.5f);
    const float r = std::clamp(ImGui::GetFontSize() * 0.36f, 4.f, sz * 0.36f);
    const ImU32 ink = ImGui::GetColorU32((hovered || open || held) ? ImGuiCol_Text : ImGuiCol_TextDisabled);
    dl->AddCircle(c, r, ink, 24, std::max(1.2f, 1.5f * u));
    dl->PushClipRect(ImVec2(c.x, c.y - r - 1.f), ImVec2(c.x + r + 1.f, c.y + r + 1.f), true);
    dl->AddCircleFilled(c, r * 0.82f, ink, 24);
    dl->PopClipRect();
    return pressed;
}

}  // namespace nr::ember
