// Shared UIX 2.0 Morph Ball & Space backdrop renderer for launcher Preparation and startup Shader Preparation.
// Keeps visual language, stretched luminous lighting, orbit rings, and reduced-motion behavior identical across both.
#pragma once
#include <cmath>
#include <cstdint>
#include <vector>
#include "imgui.h"

namespace mp4_uix {

// Smooth hardware-interpolated elliptical gradient (2-band quadratic falloff -> alpha 0 at rim: zero banding)
inline void draw_ellipse_glow(ImDrawList *dl, ImVec2 c, float rx, float ry, float rot_rad, int r, int g, int b, int alpha,
                              int segs = 56) {
    if (alpha <= 0 || rx <= 1.0f || ry <= 1.0f) return;
    if (segs < 16) segs = 16;
    if (alpha > 255) alpha = 255;
    const float ct = cosf(rot_rad), st = sinf(rot_rad);
    const ImVec2 uv = dl->_Data->TexUvWhitePixel;
    const ImU32 c_center = IM_COL32(r, g, b, alpha);
    const ImU32 c_mid    = IM_COL32(r, g, b, (alpha * 34) / 100);
    const ImU32 c_edge   = IM_COL32(r, g, b, 0);

    // 1 center vertex + segs mid-ring vertices + segs outer-ring vertices
    const int n_vtx = 1 + 2 * segs;
    const int n_idx = segs * 3 + segs * 6;
    dl->PrimReserve(n_idx, n_vtx);
    const ImDrawIdx base = (ImDrawIdx)dl->_VtxCurrentIdx;
    dl->PrimWriteVtx(c, uv, c_center);
    for (int i = 0; i < segs; ++i) {
        float a = (float)i * (6.2831853f / (float)segs);
        float ca = cosf(a), sa = sinf(a);
        float mx = ca * rx * 0.46f, my = sa * ry * 0.46f;
        float ox = ca * rx,         oy = sa * ry;
        dl->PrimWriteVtx(ImVec2(c.x + mx * ct - my * st, c.y + mx * st + my * ct), uv, c_mid);
        dl->PrimWriteVtx(ImVec2(c.x + ox * ct - oy * st, c.y + ox * st + oy * ct), uv, c_edge);
    }
    for (int i = 0; i < segs; ++i) {
        int ni = (i + 1) % segs;
        ImDrawIdx m0 = (ImDrawIdx)(base + 1 + i * 2);
        ImDrawIdx o0 = (ImDrawIdx)(base + 2 + i * 2);
        ImDrawIdx m1 = (ImDrawIdx)(base + 1 + ni * 2);
        ImDrawIdx o1 = (ImDrawIdx)(base + 2 + ni * 2);
        // Inner fan: center -> m0 -> m1
        dl->PrimWriteIdx(base); dl->PrimWriteIdx(m0); dl->PrimWriteIdx(m1);
        // Outer feather quad: m0 -> o0 -> o1 and m0 -> o1 -> m1
        dl->PrimWriteIdx(m0); dl->PrimWriteIdx(o0); dl->PrimWriteIdx(o1);
        dl->PrimWriteIdx(m0); dl->PrimWriteIdx(o1); dl->PrimWriteIdx(m1);
    }
}

inline void draw_radial_glow(ImDrawList *dl, ImVec2 c, float radius, int r, int g, int b, int alpha) {
    draw_ellipse_glow(dl, c, radius, radius, 0.0f, r, g, b, alpha, 56);
}

inline void draw_tilted_ellipse(ImDrawList *dl, ImVec2 center, float rx, float ry, float tilt_rad, ImU32 col,
                                float thickness, int segs = 72) {
    if ((col >> 24) == 0 || rx <= 1.0f || ry <= 1.0f) return;
    float ct = cosf(tilt_rad), st = sinf(tilt_rad);
    std::vector<ImVec2> pts;
    pts.reserve((size_t)segs);
    for (int i = 0; i < segs; ++i) {
        float a = (float)i * (6.2831853f / (float)segs);
        float lx = cosf(a) * rx, ly = sinf(a) * ry;
        pts.push_back(ImVec2(center.x + lx * ct - ly * st, center.y + lx * st + ly * ct));
    }
    dl->AddPolyline(pts.data(), segs, col, ImDrawFlags_Closed, thickness);
}

inline void draw_dashed_circle(ImDrawList *dl, ImVec2 center, float radius, float start_rad, ImU32 col,
                               float thickness, int dashes = 28) {
    if ((col >> 24) == 0 || radius <= 1.0f) return;
    float step = 6.2831853f / (float)dashes;
    for (int i = 0; i < dashes; ++i) {
        float a0 = start_rad + (float)i * step;
        float a1 = a0 + step * 0.56f;
        dl->PathArcTo(center, radius, a0, a1, 5);
        dl->PathStroke(col, 0, thickness);
    }
}

inline void draw_rotated_image(ImDrawList *dl, uint64_t tex, ImVec2 center, float half_w, float half_h, float angle_rad,
                               ImU32 tint = IM_COL32(255, 255, 255, 255)) {
    float c = cosf(angle_rad), s = sinf(angle_rad);
    auto rot = [&](float dx, float dy) {
        return ImVec2(center.x + dx * c - dy * s, center.y + dx * s + dy * c);
    };
    dl->AddImageQuad((ImTextureID)tex, rot(-half_w, -half_h), rot(half_w, -half_h), rot(half_w, half_h), rot(-half_w, half_h),
                     ImVec2(0, 0), ImVec2(1, 0), ImVec2(1, 1), ImVec2(0, 1), tint);
}

inline void draw_space_cover(ImDrawList *dl, uint64_t space_tex, int tex_w, int tex_h, ImVec2 mn, ImVec2 mx) {
    dl->AddRectFilled(mn, mx, IM_COL32(11, 8, 19, 255));
    float bw = mx.x - mn.x, bh = mx.y - mn.y;
    if (space_tex && tex_w > 0 && tex_h > 0 && bw > 1.0f && bh > 1.0f) {
        float pr = (float)tex_w / (float)tex_h, br = bw / bh;
        float u_span = 1.0f, v_span = 1.0f;
        if (pr > br) u_span = br / pr;
        else v_span = pr / br;
        float u0 = (1.0f - u_span) * 0.5f, v0 = (1.0f - v_span) * 0.5f;
        dl->AddImage((ImTextureID)space_tex, mn, mx, ImVec2(u0, v0), ImVec2(u0 + u_span, v0 + v_span));
        dl->AddRectFilledMultiColor(mn, mx,
                                    IM_COL32(9, 6, 18, 86), IM_COL32(9, 6, 18, 86),
                                    IM_COL32(9, 6, 18, 134), IM_COL32(9, 6, 18, 134));
    } else {
        float k = bh / 720.0f;
        draw_radial_glow(dl, ImVec2(mn.x + bw * 0.25f, mn.y + bh * 0.5f), 460.0f * k, 118, 36, 180, 72);
        draw_radial_glow(dl, ImVec2(mn.x + bw * 0.78f, mn.y + bh * 0.3f), 380.0f * k, 96, 26, 150, 56);
    }
}

struct MorphBallParams {
    ImVec2 center;           // screen-space orb center
    float scale;             // pixels per 720p layout unit
    uint64_t orb_tex;        // base Morph Ball texture (dimmed-seam base when orb_emi_tex is set, or original PNG)
    uint64_t orb_emi_tex;    // pixel-exact isolated emissive seam mask (rotates in 1:1 lockstep with orb_tex)
    uint64_t orb_bloom_tex;  // soft blurred bloom of the emissive seam (rotates in 1:1 lockstep)
    double t_sec;            // monotonic time in seconds
    float progress;          // 0.0..1.0 determinate progress bar fraction, or < 0.0f when indeterminate
    bool active;             // animating continuously
    bool complete;           // completion pulse & ring fade
    bool blocked;            // error state (crimson tint, static)
    bool reduced_motion;
    float complete_t;        // seconds since completion (0..1+)
};

// Renders the Morph Ball scene with progress-responsive pulsing emissive seam directly ON the rotating orb,
// stretched luminous violet energy lighting, platform light wash, rotating rim sheen, and dual tilted orbit rings.
inline void draw_morphball_orb(ImDrawList *dl, const MorphBallParams &p) {
    const float s = p.scale;
    const ImVec2 c = p.center;
    const bool anim = p.active && !p.reduced_motion && !p.blocked;
    const float breathe = anim ? (0.5f - 0.5f * cosf((float)(p.t_sec * 6.2831853 / 2.0))) : 0.40f;

    // Progress-coupled energy charge (0.0 -> 1.0) drives the pulsing glow directly on the rotating Morph Ball seam
    float charge = 0.45f;
    if (p.blocked) charge = 0.0f;
    else if (p.complete) charge = 1.0f;
    else if (p.progress >= 0.0f) charge = fminf(1.0f, fmaxf(0.0f, p.progress));

    // Phase-continuous pulse wave: steady 1.65s base breath + subtle faster harmonic as progress approaches 100%
    float seam_wave = 0.65f;
    if (anim) {
        float w1 = 0.5f - 0.5f * cosf((float)(p.t_sec * 6.2831853 / 1.65));
        float w2 = 0.5f - 0.5f * cosf((float)(p.t_sec * 6.2831853 / 0.825));
        float mix = 0.28f * charge;
        seam_wave = (1.0f - mix) * w1 + mix * (0.55f * w1 + 0.45f * w2);
    } else if (p.blocked) {
        seam_wave = 0.10f;
    }

    float ring_alpha = 1.0f;
    if (p.complete) ring_alpha = fmaxf(0.0f, 1.0f - p.complete_t / 0.6f);
    else if (p.blocked) ring_alpha = 0.28f;

    float orb_scale = 1.0f;
    float pulse_boost = 0.0f;
    if (p.complete && !p.reduced_motion && p.complete_t < 0.7f) {
        float u = p.complete_t / 0.7f;
        float peak = u < 0.35f ? (u / 0.35f) : fmaxf(0.0f, 1.0f - (u - 0.35f) / 0.65f);
        orb_scale = 1.0f + 0.12f * peak;
        pulse_boost = peak;
    }

    const float env_gain = p.blocked ? 0.55f : (0.72f + 0.34f * charge);
    const int gr = p.blocked ? 220 : 196;
    const int gg = p.blocked ? 66  : 86;
    const int gb = p.blocked ? 94  : 255;

    // 1. Wide ambient violet spotlight behind the entire scene
    draw_radial_glow(dl, c, (245.0f + 18.0f * breathe) * s, p.blocked ? 150 : 118, p.blocked ? 24 : 30, p.blocked ? 52 : 190,
                     p.blocked ? 46 : (int)((52.0f + 22.0f * breathe) * env_gain));

    // 2. Stretched horizontal energy flare radiating outward from the orb's core seam (responds to progress + pulse)
    float flare_stretch = (0.94f + 0.12f * charge) + 0.14f * seam_wave + 0.30f * pulse_boost;
    float flare_tilt = anim ? (0.05f * sinf((float)(p.t_sec * 1.1))) : 0.0f;
    draw_ellipse_glow(dl, c, 265.0f * flare_stretch * s, 34.0f * (1.0f + 0.12f * seam_wave) * s, flare_tilt,
                      p.blocked ? 225 : 210, p.blocked ? 72 : 108, p.blocked ? 100 : 255,
                      p.blocked ? 48 : (int)((96.0f + 46.0f * seam_wave) * env_gain + 85.0f * pulse_boost));
    // Secondary crisp horizontal light streak right across the equatorial plane
    draw_ellipse_glow(dl, c, 185.0f * flare_stretch * s, 10.5f * s, flare_tilt,
                      p.blocked ? 255 : 242, p.blocked ? 120 : 192, 255,
                      p.blocked ? 36 : (int)((78.0f + 42.0f * seam_wave) * env_gain + 75.0f * pulse_boost));

    // 3. Vertical energy wash connecting orb underside to the glowing pedestal platform
    ImVec2 plat_c(c.x, c.y + 114.0f * s);
    float plat_alpha = p.complete ? 0.55f : p.blocked ? 0.28f : ((0.68f + 0.22f * charge) * (0.82f + 0.18f * seam_wave));
    draw_ellipse_glow(dl, ImVec2(c.x, c.y + 76.0f * s), 76.0f * s, 60.0f * s, 0.0f,
                      gr, gg, gb, (int)(plat_alpha * 92.0f));

    // 4. Stretched luminous pedestal platform + subtle outer energy ring
    draw_ellipse_glow(dl, plat_c, (190.0f + 18.0f * breathe) * s, 18.0f * s, 0.0f,
                      p.blocked ? 210 : 184, p.blocked ? 56 : 78, p.blocked ? 88 : 255,
                      (int)(plat_alpha * 124.0f));
    draw_ellipse_glow(dl, plat_c, (105.0f + 12.0f * breathe) * s, 9.0f * s, 0.0f,
                      246, 206, 255, (int)(plat_alpha * 165.0f));
    if (ring_alpha > 0.02f) {
        draw_tilted_ellipse(dl, plat_c, 152.0f * s, 13.5f * s, 0.0f,
                            IM_COL32(204, 128, 255, (int)(66.0f * plat_alpha * ring_alpha)), 1.3f * s, 64);
    }

    // 5. Back dashed circular scan ring (9.0s rotation)
    if (ring_alpha > 0.01f) {
        float dash_rot = anim ? (float)(p.t_sec * 6.2831853 / 9.0) : 0.0f;
        draw_dashed_circle(dl, c, 105.0f * s, dash_rot,
                           IM_COL32(194, 118, 255, (int)(126.0f * ring_alpha)), 2.0f * s, 26);
    }

    // 6. Close breathing violet corona around the Morph Ball
    float aura_r = (106.0f + 18.0f * seam_wave + 38.0f * pulse_boost) * s;
    int aura_a = p.blocked ? 48 : (int)((86.0f + 50.0f * seam_wave) * env_gain + 98.0f * pulse_boost);
    draw_radial_glow(dl, c, aura_r, gr, gg, gb, aura_a);

    // 7. Centered Morph Ball sprite (153x153 units, smooth planar 5.0s rotation)
    //    Base metallic gold shell + pixel-exact rotating emissive violet seam + localized seam bloom
    float orb_half = (153.0f * 0.5f) * orb_scale * s;
    float spin_rad = anim ? (float)(p.t_sec * 6.2831853 / 5.0) : 0.0f;
    if (p.orb_tex) {
        draw_rotated_image(dl, p.orb_tex, c, orb_half, orb_half, spin_rad);
        if (p.orb_emi_tex && !p.blocked) {
            // Progress-coupled pulsing directly on the rotating Morph Ball seam:
            //   - Deep trough-to-peak contrast so the pulse is unmistakable at every percentage
            //   - Both trough floor and peak hot-core overdrive ramp up as the progress bar fills 0% -> 100%
            float seam_min = 0.12f + 0.30f * charge;
            float seam_max = 0.54f + 0.82f * charge;
            float seam_intensity = seam_min + (seam_max - seam_min) * seam_wave + 0.55f * pulse_boost;
            if (p.complete && pulse_boost < 0.01f) seam_intensity = fmaxf(seam_intensity, 1.05f);

            int emi_a = (int)(fminf(1.0f, seam_intensity) * 255.0f);
            if (emi_a > 2) {
                draw_rotated_image(dl, p.orb_emi_tex, c, orb_half, orb_half, spin_rad,
                                   IM_COL32(255, 255, 255, emi_a));
            }
            // Localized luminous bloom radiating right off the rotating seam onto the adjacent metallic bevels
            if (p.orb_bloom_tex) {
                float bloom_f = (0.14f + 0.68f * charge) * (0.20f + 0.80f * seam_wave) + 0.58f * pulse_boost;
                int bloom_a = (int)(fminf(1.0f, bloom_f) * 235.0f);
                if (bloom_a > 2) {
                    draw_rotated_image(dl, p.orb_bloom_tex, c, orb_half * 1.018f, orb_half * 1.018f, spin_rad,
                                       IM_COL32(236, 172, 255, bloom_a));
                }
            }
            // High-charge / peak-pulse white-lavender overdrive pass right along the seam core
            if (seam_intensity > 0.70f) {
                float hot = fminf(1.0f, (seam_intensity - 0.70f) / 0.60f);
                int hot_a = (int)(hot * 210.0f);
                if (hot_a > 2) {
                    draw_rotated_image(dl, p.orb_emi_tex, c, orb_half, orb_half, spin_rad,
                                       IM_COL32(255, 236, 255, hot_a));
                }
            }
        }
    } else {
        dl->AddCircleFilled(c, orb_half, IM_COL32(90, 48, 130, 255), 64);
        dl->AddCircle(c, orb_half, IM_COL32(187, 100, 255, 255), 64, 3.0f * s);
    }

    // 8. Dynamic luminous rim sheen sweeping smoothly around the orb's perimeter (enhances live lighting without warping sprite)
    if (!p.blocked) {
        float sheen_a = anim ? (float)(-p.t_sec * 6.2831853 / 6.0) : -0.6f;
        float rim_r = orb_half - 1.5f * s;
        int rim_alpha = (int)((78.0f + 48.0f * breathe + 90.0f * pulse_boost) * (p.complete ? 1.15f : 1.0f));
        if (rim_alpha > 235) rim_alpha = 235;
        // Soft luminous outer halo arc + bright thin specular arc (two opposing energy sweeps)
        for (int k = 0; k < 2; ++k) {
            float a0 = sheen_a + (float)k * 3.1415926f;
            float span = (k == 0) ? 1.35f : 0.85f;
            dl->PathArcTo(c, rim_r + 1.5f * s, a0, a0 + span, 24);
            dl->PathStroke(IM_COL32(212, 118, 255, rim_alpha / 3), 0, 7.5f * s);
            dl->PathArcTo(c, rim_r, a0 + 0.15f, a0 + span - 0.15f, 20);
            dl->PathStroke(IM_COL32(246, 208, 255, (rim_alpha * 2) / 3), 0, 2.2f * s);
        }
    }
    if (pulse_boost > 0.01f) {
        dl->AddCircle(c, orb_half + 4.0f * s, IM_COL32(236, 178, 255, (int)(225.0f * pulse_boost)), 64, 3.6f * s);
    }

    // 9. Front tilted glowing orbit rings (3.4s + 4.2s counter-orbit)
    if (ring_alpha > 0.01f) {
        float orb1_phase = anim ? (float)(p.t_sec * 6.2831853 / 3.4) : 0.0f;
        float orb2_phase = anim ? (float)(-p.t_sec * 6.2831853 / 4.2) : 0.0f;
        float tilt1 = -0.384f + orb1_phase;  // -22 deg
        float sx1 = 0.92f + 0.08f * cosf(orb1_phase * 2.0f);
        float tilt2 = 0.785f + orb2_phase;   // +45 deg
        draw_tilted_ellipse(dl, c, 126.0f * sx1 * s, 46.0f * s, tilt1,
                            IM_COL32(174, 57, 255, (int)(78.0f * ring_alpha)), 6.5f * s);
        draw_tilted_ellipse(dl, c, 126.0f * sx1 * s, 46.0f * s, tilt1,
                            IM_COL32(204, 124, 255, (int)(188.0f * ring_alpha)), 2.1f * s);
        draw_tilted_ellipse(dl, c, 124.0f * s, 35.5f * s, tilt2,
                            IM_COL32(181, 74, 255, (int)(58.0f * ring_alpha)), 5.2f * s);
        draw_tilted_ellipse(dl, c, 124.0f * s, 35.5f * s, tilt2,
                            IM_COL32(200, 118, 255, (int)(142.0f * ring_alpha)), 1.8f * s);
    }
}

// UIX 2.0 glowing violet progress bar (560x16 reference geometry): determinate fill or smooth indeterminate scan pulse
inline void draw_uix_progress_bar(ImDrawList *dl, ImVec2 mn, ImVec2 mx, float scale, float frac, bool indeterminate,
                                  bool blocked, double t_sec, bool reduced_motion) {
    float r = 5.0f * scale;
    dl->AddRectFilled(mn, mx, IM_COL32(19, 11, 32, 255), r);
    dl->AddRect(mn, mx, blocked ? IM_COL32(240, 107, 122, 255) : IM_COL32(163, 108, 211, 255), r, 0, 1.0f * scale);
    float pad = 3.0f * scale;
    float ix = mn.x + pad, iy = mn.y + pad, iw = (mx.x - mn.x) - 2.0f * pad, ih = (mx.y - mn.y) - 2.0f * pad;
    if (iw <= 1.0f || ih <= 1.0f) return;
    if (!indeterminate && frac > 0.004f) {
        float fw = iw * (frac > 1.0f ? 1.0f : frac);
        dl->AddRectFilledMultiColor(ImVec2(ix, iy), ImVec2(ix + fw, iy + ih),
                                    IM_COL32(129, 52, 188, 255), IM_COL32(225, 139, 255, 255),
                                    IM_COL32(225, 139, 255, 255), IM_COL32(129, 52, 188, 255));
        if (!blocked) {
            dl->AddRectFilled(ImVec2(ix, iy - 1.0f * scale), ImVec2(ix + fw, iy + ih + 1.0f * scale),
                              IM_COL32(180, 71, 255, 46), 3.0f * scale);
        }
    } else if (indeterminate && !blocked) {
        float pos = reduced_motion ? 0.36f : fmodf((float)(t_sec * 0.48), 1.28f) - 0.28f;
        float s0 = fmaxf(0.0f, pos) * iw;
        float s1 = fminf(1.0f, pos + 0.28f) * iw;
        if (s1 > s0) {
            dl->AddRectFilledMultiColor(ImVec2(ix + s0, iy), ImVec2(ix + s1, iy + ih),
                                        IM_COL32(129, 52, 188, 60), IM_COL32(225, 139, 255, 255),
                                        IM_COL32(225, 139, 255, 255), IM_COL32(129, 52, 188, 60));
        }
    }
}

}  // namespace mp4_uix
