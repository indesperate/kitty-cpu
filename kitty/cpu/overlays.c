/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "color_lut.h"
#include "../window_logo.h"
#include "../animation.h"
#include "../fonts.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static Animation *cpu_default_visual_bell_anim = NULL;

static inline float
clampf_01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline float
smoothstep_f(float edge0, float edge1, float x) {
    float t = clampf_01((x - edge0) / (edge1 - edge0));
    return t * t * (3.0f - 2.0f * t);
}

static inline void
blend_rect_rgba(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int x1, int y1, int x2, int y2,
    uint32_t rgb24, float alpha, bool linear_mode, CpuDamage *damage) {
    if (alpha <= 0.002f) return;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > (int)fb_w) x2 = (int)fb_w;
    if (y2 > (int)fb_h) y2 = (int)fb_h;
    if (x1 >= x2 || y1 >= y2) return;

    const unsigned w = (unsigned)(x2 - x1);
    const uint8_t sr = (uint8_t)((rgb24 >> 16) & 0xffu);
    const uint8_t sg = (uint8_t)((rgb24 >> 8) & 0xffu);
    const uint8_t sb = (uint8_t)(rgb24 & 0xffu);
    const uint32_t sa = alpha >= 0.998f ? 255u : (uint32_t)(alpha * 255.0f + 0.5f);

    if (sa == 255u) {
        uint32_t px = cpu_pack_argb(255, sr, sg, sb);
        for (int y = y1; y < y2; y++) {
            cpu_fill_span_u32(fb + (size_t)y * fb_stride + x1, w, px);
        }
    } else if (linear_mode) {
        for (int y = y1; y < y2; y++) {
            cpu_blend_span_const_linear(fb + (size_t)y * fb_stride + x1, w, sr, sg, sb, (uint8_t)sa);
        }
    } else {
        uint32_t premul = cpu_premul_srgb_argb((uint8_t)sa, sr, sg, sb);
        for (int y = y1; y < y2; y++) {
            cpu_blend_span_const_srgb(fb + (size_t)y * fb_stride + x1, w, premul);
        }
    }
    if (damage) cpu_damage_add(damage, x1, y1, x2, y2);
}

// Analytic SDF anti-aliased rounded rectangle (exact match to rounded_rect.slang / frame.slang hole cutout)
void
cpu_draw_rounded_rect_with_hole_px(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int rx, int ry, int rw, int rh,
    float thickness, float radius,
    uint32_t border_rgb, float border_alpha,
    uint32_t bg_rgb, float bg_alpha,
    uint32_t outer_rgb, float outer_alpha,
    const CpuRect *hole,
    bool linear_mode, CpuDamage *damage) {
    if (rw <= 0 || rh <= 0) return;
    int x1 = rx < 0 ? 0 : rx;
    int y1 = ry < 0 ? 0 : ry;
    int x2 = (rx + rw) > (int)fb_w ? (int)fb_w : (rx + rw);
    int y2 = (ry + rh) > (int)fb_h ? (int)fb_h : (ry + rh);
    if (x1 >= x2 || y1 >= y2) return;

    float max_r = 0.5f * (float)(rw < rh ? rw : rh);
    if (radius > max_r) radius = max_r;
    if (radius < 0.0f) radius = 0.0f;

    const float cx = (float)rx + 0.5f * (float)rw;
    const float cy = (float)ry + 0.5f * (float)rh;
    const float bx = 0.5f * (float)rw - radius;
    const float by = 0.5f * (float)rh - radius;
    const bool is_filled_interior = (thickness >= max_r);

    const uint8_t br = (uint8_t)((border_rgb >> 16) & 0xffu);
    const uint8_t bg = (uint8_t)((border_rgb >> 8) & 0xffu);
    const uint8_t bb = (uint8_t)(border_rgb & 0xffu);
    const uint8_t fr = (uint8_t)((bg_rgb >> 16) & 0xffu);
    const uint8_t fg = (uint8_t)((bg_rgb >> 8) & 0xffu);
    const uint8_t fb_c = (uint8_t)(bg_rgb & 0xffu);
    const uint8_t or_ = (uint8_t)((outer_rgb >> 16) & 0xffu);
    const uint8_t og = (uint8_t)((outer_rgb >> 8) & 0xffu);
    const uint8_t ob = (uint8_t)(outer_rgb & 0xffu);

    const float b_lin[3] = {cpu_srgb8_to_linf[br], cpu_srgb8_to_linf[bg], cpu_srgb8_to_linf[bb]};
    const float f_lin[3] = {cpu_srgb8_to_linf[fr], cpu_srgb8_to_linf[fg], cpu_srgb8_to_linf[fb_c]};
    const float o_lin[3] = {cpu_srgb8_to_linf[or_], cpu_srgb8_to_linf[og], cpu_srgb8_to_linf[ob]};

    // Skip inner hollow/hole pixels completely when neither border nor background paints them
    int skip_x1 = rx + (int)ceilf(thickness + radius + 2.0f);
    int skip_x2 = rx + rw - (int)ceilf(thickness + radius + 2.0f);
    int skip_y1 = ry + (int)ceilf(thickness + radius + 2.0f);
    int skip_y2 = ry + rh - (int)ceilf(thickness + radius + 2.0f);
    bool can_skip_hollow = false;
    if (!is_filled_interior && bg_alpha <= 0.001f) {
        can_skip_hollow = (skip_x1 < skip_x2 && skip_y1 < skip_y2);
    } else if (!is_filled_interior && hole != NULL && outer_alpha <= 0.001f) {
        if (hole->x1 > skip_x1) skip_x1 = hole->x1;
        if (hole->x2 < skip_x2) skip_x2 = hole->x2;
        if (hole->y1 > skip_y1) skip_y1 = hole->y1;
        if (hole->y2 < skip_y2) skip_y2 = hole->y2;
        can_skip_hollow = (skip_x1 < skip_x2 && skip_y1 < skip_y2);
    }

    for (int y = y1; y < y2; y++) {
        uint32_t *drow = fb + (size_t)y * fb_stride;
        float py = fabsf(((float)y + 0.5f) - cy) - by;
        const bool in_skip_y = can_skip_hollow && y >= skip_y1 && y < skip_y2;
        const bool in_hole_y = (hole != NULL && y >= hole->y1 && y < hole->y2);

        for (int x = x1; x < x2; x++) {
            if (in_skip_y && x == skip_x1) {
                x = skip_x2 - 1;
                continue;
            }
            float px = fabsf(((float)x + 0.5f) - cx) - bx;
            float qx = px > 0.0f ? px : 0.0f;
            float qy = py > 0.0f ? py : 0.0f;
            float m = px > py ? px : py;
            if (m > 0.0f) m = 0.0f;
            float dist = sqrtf(qx * qx + qy * qy) + m - radius;

            float outer_edge = -dist;
            float inner_edge = outer_edge - thickness;
            float outer_cov = smoothstep_f(-1.0f, 1.0f, outer_edge);
            float inner_cov = is_filled_interior ? 0.0f : smoothstep_f(-1.0f, 1.0f, inner_edge);
            float cov = outer_cov - inner_cov;
            if (cov < 0.0f) cov = 0.0f;

            const bool in_hole = in_hole_y && x >= hole->x1 && x < hole->x2;
            float eff_bg_alpha = in_hole ? 0.0f : bg_alpha;
            float ba = border_alpha * cov;
            float ua = outer_alpha + (eff_bg_alpha - outer_alpha) * outer_cov;
            if (ba <= 0.001f && ua <= 0.001f) continue;

            // Combine border over under (matches rounded_rect.slang: alpha_blend(ans, under))
            float out_a = ua + (1.0f - ua) * ba;
            if (out_a <= 0.001f) continue;
            float u_lin[3] = {
                o_lin[0] + (f_lin[0] - o_lin[0]) * outer_cov,
                o_lin[1] + (f_lin[1] - o_lin[1]) * outer_cov,
                o_lin[2] + (f_lin[2] - o_lin[2]) * outer_cov,
            };
            float c_lin[3] = {
                (u_lin[0] * ua * (1.0f - ba) + b_lin[0] * ba) / out_a,
                (u_lin[1] * ua * (1.0f - ba) + b_lin[1] * ba) / out_a,
                (u_lin[2] * ua * (1.0f - ba) + b_lin[2] * ba) / out_a,
            };
            uint8_t sr = cpu_linf_to_srgb8(c_lin[0]);
            uint8_t sg = cpu_linf_to_srgb8(c_lin[1]);
            uint8_t sb = cpu_linf_to_srgb8(c_lin[2]);
            uint32_t sa = (uint32_t)(clampf_01(out_a) * 255.0f + 0.5f);
            if (sa >= 255u) {
                drow[x] = cpu_pack_argb(255, sr, sg, sb);
            } else if (linear_mode) {
                drow[x] = cpu_blend_straight_over_linear(sr, sg, sb, (uint8_t)sa, drow[x]);
            } else {
                drow[x] = cpu_blend_straight_over_srgb(sr, sg, sb, (uint8_t)sa, drow[x]);
            }
        }
    }
    if (damage) cpu_damage_add(damage, x1, y1, x2, y2);
}

void
cpu_draw_rounded_rect_px(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int rx, int ry, int rw, int rh,
    float thickness, float radius,
    uint32_t border_rgb, float border_alpha,
    uint32_t bg_rgb, float bg_alpha,
    uint32_t outer_rgb, float outer_alpha,
    bool linear_mode, CpuDamage *damage) {
    cpu_draw_rounded_rect_with_hole_px(
        fb, fb_w, fb_h, fb_stride, rx, ry, rw, rh, thickness, radius,
        border_rgb, border_alpha, bg_rgb, bg_alpha, outer_rgb, outer_alpha,
        NULL, linear_mode, damage);
}

// Background image (all 6 layouts: TILING, MIRRORED, CLAMPED, SCALED, CENTER_CLAMPED, CENTER_SCALED)
static inline int
wrap_coord(int v, int size, RepeatStrategy rep, bool *out_of_bounds) {
    *out_of_bounds = false;
    if (size <= 0) {
        *out_of_bounds = true;
        return 0;
    }
    switch (rep) {
        case REPEAT_CLAMP:
            if (v < 0 || v >= size) {
                *out_of_bounds = true;
                return 0;
            }
            return v;
        case REPEAT_MIRROR: {
            int period = size * 2;
            int m = v % period;
            if (m < 0) m += period;
            return m < size ? m : (period - 1 - m);
        }
        default: {
            int m = v % size;
            if (m < 0) m += size;
            return m;
        }
    }
}

void
cpu_draw_bg_image(OSWindow *os_window, uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride, CpuDamage *damage) {
    BackgroundImage *bg = background_image_for_os_window(os_window);
    if (!bg || !bg->texture_id) return;
    CpuTexture *t = cpu_texture_find(bg->texture_id);
    if (!t || !t->pixels || t->width <= 0 || t->height <= 0 || !fb_w || !fb_h) return;

    BackgroundImageLayout layout = os_window->background_image.has_layout ? os_window->background_image.layout : OPT(background_image_layout);
    float bg_alpha = effective_os_window_alpha(os_window);
    uint32_t bg_rgb = OPT(background);
    uint32_t bg_px = cpu_premul_rgb24_alpha(bg_rgb, bg_alpha);
    bool linear_mode = (OPT(cpu_render_color_space) == CPU_COLOR_SPACE_LINEAR);

    float iwidth = (float)t->width, iheight = (float)t->height;
    float vwidth = (float)fb_w, vheight = (float)fb_h;
    if (layout == CENTER_SCALED) {
        float ifrac = iwidth / iheight;
        if (ifrac > (vwidth / vheight)) {
            iheight = vheight;
            iwidth = iheight * ifrac;
        } else {
            iwidth = vwidth;
            iheight = iwidth / ifrac;
        }
    }

    float ox = 0.0f, oy = 0.0f, dw = vwidth, dh = vheight;
    bool tiled = false;
    RepeatStrategy rep = REPEAT_DEFAULT;
    switch (layout) {
        case TILING: tiled = true; rep = REPEAT_DEFAULT; break;
        case MIRRORED: tiled = true; rep = REPEAT_MIRROR; break;
        case CLAMPED: tiled = true; rep = REPEAT_CLAMP; break;
        case SCALED: tiled = false; rep = REPEAT_CLAMP; break;
        case CENTER_CLAMPED:
        case CENTER_SCALED:
            tiled = false;
            rep = REPEAT_CLAMP;
            ox = (vwidth - iwidth) * 0.5f;
            oy = (vheight - iheight) * 0.5f;
            dw = iwidth;
            dh = iheight;
            break;
    }

    for (unsigned y = 0; y < fb_h; y++) {
        uint32_t *drow = fb + (size_t)y * fb_stride;
        for (unsigned x = 0; x < fb_w; x++) {
            int sx, sy;
            bool oob_x = false, oob_y = false;
            if (tiled) {
                sx = wrap_coord((int)x, t->width, rep, &oob_x);
                sy = wrap_coord((int)y, t->height, rep, &oob_y);
            } else {
                float u = ((float)x + 0.5f - ox) / dw;
                float v = ((float)y + 0.5f - oy) / dh;
                if (u < 0.0f || u >= 1.0f || v < 0.0f || v >= 1.0f) {
                    drow[x] = bg_px;
                    continue;
                }
                sx = (int)(u * (float)t->width);
                sy = (int)(v * (float)t->height);
                if (sx >= t->width) sx = t->width - 1;
                if (sy >= t->height) sy = t->height - 1;
            }
            if (oob_x || oob_y) {
                drow[x] = bg_px;
                continue;
            }
            uint32_t px = t->pixels[(size_t)sy * (size_t)t->width + (size_t)sx];
            uint32_t a = px >> 24;
            if (a == 255u) {
                drow[x] = px;
            } else if (a == 0u) {
                drow[x] = bg_px;
            } else if (linear_mode) {
                drow[x] = cpu_blend_straight_over_linear((uint8_t)((px >> 16) & 0xffu), (uint8_t)((px >> 8) & 0xffu), (uint8_t)(px & 0xffu), (uint8_t)a, bg_px);
            } else {
                drow[x] = cpu_blend_straight_over_srgb((uint8_t)((px >> 16) & 0xffu), (uint8_t)((px >> 8) & 0xffu), (uint8_t)(px & 0xffu), (uint8_t)a, bg_px);
            }
        }
    }
    if (damage) cpu_damage_mark_full(damage, (int)fb_w, (int)fb_h);
}

void
cpu_draw_window_logo(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    WindowLogoRenderData *wl, const CpuRect *clip_rect, bool linear_mode, bool bilinear) {
    if (!wl || !wl->instance || !wl->instance->texture_id || vp_w <= 0 || vp_h <= 0) return;
    unsigned w = wl->instance->width, h = wl->instance->height;
    if (!w || !h) return;
    if (OPT(window_logo_scale.width) > 0 || OPT(window_logo_scale.height) > 0) {
        unsigned sw = (unsigned)vp_w, sh = (unsigned)vp_h;
        if (OPT(window_logo_scale.height) < 0) {
            if (vp_h < vp_w) {
                sh = (unsigned)(vp_h * OPT(window_logo_scale.width) / 100.0f);
                sw = wl->instance->width * sh / wl->instance->height;
            } else {
                sw = (unsigned)(vp_w * OPT(window_logo_scale.width) / 100.0f);
                sh = wl->instance->height * sw / wl->instance->width;
            }
        } else if (OPT(window_logo_scale.width) == 0.0f) {
            sh = (unsigned)(sh * OPT(window_logo_scale.height) / 100.0f);
            sw = wl->instance->width;
        } else if (OPT(window_logo_scale.height) == 0.0f) {
            sw = (unsigned)(sw * OPT(window_logo_scale.width) / 100.0f);
            sh = wl->instance->height;
        } else {
            sh = (unsigned)(sh * OPT(window_logo_scale.height) / 100.0f);
            sw = (unsigned)(sw * OPT(window_logo_scale.width) / 100.0f);
        }
        w = sw;
        h = sh;
    }
    int left = (int)(vp_w * wl->position.canvas_x - w * wl->position.image_x);
    int top = (int)(vp_h * wl->position.canvas_y - h * wl->position.image_y);
    float nl = gl_pos_x(left, (unsigned)vp_w), nt = gl_pos_y(top, (unsigned)vp_h);
    ImageRenderData d = {.texture_id = wl->instance->texture_id};
    gpu_data_for_image(&d, nl, nt, nl + gl_size(w, (unsigned)vp_w), nt + gl_size(h, (unsigned)vp_h));
    cpu_draw_graphics_range(fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_w, vp_h, &d, 0, 1, NULL, OPT(window_logo_alpha), clip_rect, linear_mode, bilinear);
}

// Convex quad rasterizer for cursor trail (matches trail.slang with cursor cutout)
static inline float
cross2d(float ax, float ay, float bx, float by, float px, float py) {
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

void
cpu_draw_cursor_trail(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    CursorTrail *trail, Window *active_window, bool linear_mode, CpuDamage *damage) {
    if (!trail || !trail->needs_render || trail->opacity <= 0.002f || !fb_w || !fb_h) return;
    // trail->corner_x/y are in NDC (x in [-1..1], y in [-1..1] increasing downwards), triangle fan order: 0,1,2,3
    float px[4], py[4];
    float min_x = (float)fb_w, max_x = 0.0f, min_y = (float)fb_h, max_y = 0.0f;
    for (int i = 0; i < 4; i++) {
        px[i] = (trail->corner_x[i] + 1.0f) * 0.5f * (float)fb_w;
        py[i] = (trail->corner_y[i] + 1.0f) * 0.5f * (float)fb_h;
        if (px[i] < min_x) min_x = px[i];
        if (px[i] > max_x) max_x = px[i];
        if (py[i] < min_y) min_y = py[i];
        if (py[i] > max_y) max_y = py[i];
    }
    int ix1 = (int)floorf(min_x);
    int iy1 = (int)floorf(min_y);
    int ix2 = (int)ceilf(max_x);
    int iy2 = (int)ceilf(max_y);
    if (ix1 < 0) ix1 = 0;
    if (iy1 < 0) iy1 = 0;
    if (ix2 > (int)fb_w) ix2 = (int)fb_w;
    if (iy2 > (int)fb_h) iy2 = (int)fb_h;
    if (ix1 >= ix2 || iy1 >= iy2) return;

    float cx1 = (trail->cursor_edge_x[0] + 1.0f) * 0.5f * (float)fb_w;
    float cx2 = (trail->cursor_edge_x[1] + 1.0f) * 0.5f * (float)fb_w;
    float cy1 = (trail->cursor_edge_y[0] + 1.0f) * 0.5f * (float)fb_h;
    float cy2 = (trail->cursor_edge_y[1] + 1.0f) * 0.5f * (float)fb_h;
    if (cx1 > cx2) { float t = cx1; cx1 = cx2; cx2 = t; }
    if (cy1 > cy2) { float t = cy1; cy1 = cy2; cy2 = t; }

    color_type trail_color = OPT(cursor_trail_color);
    if (trail_color == 0) {
        trail_color = active_window ? active_window->render_data.screen->last_rendered.cursor_bg : OPT(foreground);
    }
    uint8_t tr = (uint8_t)((trail_color >> 16) & 0xffu);
    uint8_t tg = (uint8_t)((trail_color >> 8) & 0xffu);
    uint8_t tb = (uint8_t)(trail_color & 0xffu);
    uint8_t ta = (uint8_t)(clampf_01(trail->opacity) * 255.0f + 0.5f);

    for (int y = iy1; y < iy2; y++) {
        float fy = (float)y + 0.5f;
        uint32_t *drow = fb + (size_t)y * fb_stride;
        for (int x = ix1; x < ix2; x++) {
            float fx = (float)x + 0.5f;
            if (fx >= cx1 && fx <= cx2 && fy >= cy1 && fy <= cy2) continue;
            // Inside triangle (0,1,2) or triangle (0,2,3)
            float e0 = cross2d(px[0], py[0], px[1], py[1], fx, fy);
            float e1 = cross2d(px[1], py[1], px[2], py[2], fx, fy);
            float e2 = cross2d(px[2], py[2], px[0], py[0], fx, fy);
            bool in_t1 = (e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0);
            bool inside = in_t1;
            if (!inside) {
                float f0 = cross2d(px[0], py[0], px[2], py[2], fx, fy);
                float f1 = cross2d(px[2], py[2], px[3], py[3], fx, fy);
                float f2 = cross2d(px[3], py[3], px[0], py[0], fx, fy);
                inside = (f0 >= 0 && f1 >= 0 && f2 >= 0) || (f0 <= 0 && f1 <= 0 && f2 <= 0);
            }
            if (inside) {
                drow[x] = linear_mode
                    ? cpu_blend_straight_over_linear(tr, tg, tb, ta, drow[x])
                    : cpu_blend_straight_over_srgb(tr, tg, tb, ta, drow[x]);
            }
        }
    }
    if (damage) cpu_damage_add(damage, ix1, iy1, ix2, iy2);
}

static void
blit_alpha_mask_centered(
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int area_x, int area_y, int area_w, int area_h,
    const uint8_t *mask, size_t mw, size_t mh,
    color_type fg_rgb, color_type bg_rgb, float bg_alpha,
    bool linear_mode, CpuDamage *damage) {
    if (!mask || !mw || !mh || area_w <= 0 || area_h <= 0) return;
    int draw_w = (int)(mw < (size_t)area_w ? mw : (size_t)area_w);
    int draw_h = (int)(mh < (size_t)area_h ? mh : (size_t)area_h);
    int ox = area_x + (area_w - draw_w) / 2;
    int oy = area_y + (area_h - draw_h) / 2;

    if (bg_alpha > 0.002f) {
        blend_rect_rgba(fb, fb_w, fb_h, fb_stride, ox, oy, ox + draw_w, oy + draw_h, bg_rgb, bg_alpha, linear_mode, damage);
    }

    uint8_t fr = (uint8_t)((fg_rgb >> 16) & 0xffu);
    uint8_t fg = (uint8_t)((fg_rgb >> 8) & 0xffu);
    uint8_t fb_c = (uint8_t)(fg_rgb & 0xffu);

    for (int y = 0; y < draw_h; y++) {
        int dy = oy + y;
        if (dy < 0 || dy >= (int)fb_h) continue;
        uint32_t *drow = fb + (size_t)dy * fb_stride;
        const uint8_t *mrow = mask + (size_t)y * mw;
        for (int x = 0; x < draw_w; x++) {
            int dx = ox + x;
            if (dx < 0 || dx >= (int)fb_w) continue;
            uint8_t a = mrow[x];
            if (!a) continue;
            drow[dx] = linear_mode
                ? cpu_blend_straight_over_linear(fr, fg, fb_c, a, drow[dx])
                : cpu_blend_straight_over_srgb(fr, fg, fb_c, a, drow[dx]);
        }
    }
    if (damage) cpu_damage_add(damage, ox, oy, ox + draw_w, oy + draw_h);
}

void
cpu_draw_resizing_text(
    OSWindow *w, uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    bool linear_mode, CpuDamage *damage) {
    if (!w || !w->fonts_data) return;
    if (monotonic() - w->created_at > ms_to_monotonic_t(1000) && w->live_resize.num_of_resize_events > 1) {
        char text[32] = {0};
        unsigned int width = w->live_resize.width, height = w->live_resize.height;
        snprintf(text, sizeof(text), "%u by %u cells", width / w->fonts_data->fcm.cell_width, height / w->fonts_data->fcm.cell_height);
        StringCanvas rendered = render_simple_text(w->fonts_data, text);
        if (rendered.canvas) {
            float bg_a = MAX(0.2f, MIN(OPT(background_opacity), 0.8f));
            blit_alpha_mask_centered(
                fb, fb_w, fb_h, fb_stride, 0, 0, (int)fb_w, (int)fb_h,
                rendered.canvas, rendered.width, rendered.height,
                OPT(foreground), OPT(background), bg_a, linear_mode, damage);
            free(rendered.canvas);
        }
    }
}

static color_type
cpu_get_flash_color(const Screen *screen) {
#define IS_SPECIAL_COLOR(name)                                          \
    (screen->color_profile->overridden.name.type == COLOR_IS_SPECIAL || \
     (screen->color_profile->overridden.name.type == COLOR_NOT_SET && screen->color_profile->configured.name.type == COLOR_IS_SPECIAL))
#define COLOR(name, fallback)                       \
    colorprofile_to_color_with_fallback(            \
        screen->color_profile,                      \
        screen->color_profile->overridden.name,     \
        screen->color_profile->configured.name,     \
        screen->color_profile->overridden.fallback, \
        screen->color_profile->configured.fallback)
    color_type ans = !IS_SPECIAL_COLOR(highlight_bg) ? COLOR(visual_bell_color, highlight_bg) : COLOR(visual_bell_color, default_fg);
#undef COLOR
#undef IS_SPECIAL_COLOR
    return ans;
}

static color_type
cpu_scrollbar_color(Screen *screen, unsigned val) {
    switch (val & 0xffu) {
#define C(which) colorprofile_to_color(screen->color_profile, screen->color_profile->overridden.which, screen->color_profile->configured.which).rgb
        case 0: return C(default_fg);
        case 1: return C(highlight_bg);
#undef C
        default: return val >> 8;
    }
}

static double
cpu_thickness_as_float(const OSWindow *os_window, unsigned level) {
    level = MIN(level, arraysz(OPT(box_drawing_scale)));
    double pts = OPT(box_drawing_scale)[level];
    return pts * (os_window->fonts_data->logical_dpi_x + os_window->fonts_data->logical_dpi_y) / (2.0 * 72.0);
}

static bool
cpu_show_hyperlink_targets_with_mods(int mods) {
    switch (OPT(show_hyperlink_targets)) {
        case SHOW_HYPERLINK_TARGETS_ALWAYS: return true;
        case SHOW_HYPERLINK_TARGETS_CTRL: return (mods & GLFW_MOD_CONTROL) != 0;
        case SHOW_HYPERLINK_TARGETS_SHIFT: return (mods & GLFW_MOD_SHIFT) != 0;
        case SHOW_HYPERLINK_TARGETS_SUPER: return (mods & GLFW_MOD_SUPER) != 0;
        case SHOW_HYPERLINK_TARGETS_ALT: return (mods & GLFW_MOD_ALT) != 0;
        default: return false;
    }
}

static bool
cpu_has_hyperlink_target(OSWindow *os_window, Window *w, Screen *screen) {
    return cpu_show_hyperlink_targets_with_mods(global_state.mods_at_last_key_or_button_event) &&
           screen->current_hyperlink_under_mouse.id && w &&
           !is_mouse_hidden(os_window) && global_state.mouse_hover_in_window == w->id;
}

static void
draw_ui_bar_cpu(
    OSWindow *os_window, Screen *screen, WindowBarData *bar, PyObject *title,
    int rx, int ry, int rw, int rh, bool fit_to_text, int hover_x_px,
    unsigned cell_width, float bg_alpha,
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    bool linear_mode, CpuDamage *damage) {
    if (!title || !os_window->fonts_data) return;
    double thickness = cpu_thickness_as_float(os_window, 1);
    unsigned border_w = MAX(1u, (unsigned)ceil(thickness));
    if (rw <= (int)(2u * border_w) || rh <= (int)(2u * border_w)) return;

    color_type fg = 0xff000000u | colorprofile_to_color_with_fallback(
        screen->color_profile, screen->color_profile->overridden.default_fg, screen->color_profile->configured.default_fg,
        screen->color_profile->overridden.default_fg, screen->color_profile->configured.default_fg);
    color_type bg = 0xff000000u | colorprofile_to_color_with_fallback(
        screen->color_profile, screen->color_profile->overridden.default_bg, screen->color_profile->configured.default_bg,
        screen->color_profile->overridden.default_bg, screen->color_profile->configured.default_bg);

    unsigned max_w = (unsigned)(rw - (int)(2u * border_w));
    unsigned text_h = (unsigned)(rh - (int)(2u * border_w));
    if (!bar->buf || bar->requested_width != max_w || bar->height != text_h || bar->fit_to_text != fit_to_text) {
        free(bar->buf);
        bar->buf = malloc((size_t)4u * max_w * text_h);
        if (!bar->buf) return;
        bar->requested_width = max_w;
        bar->width = max_w;
        bar->height = text_h;
        bar->fit_to_text = fit_to_text;
        bar->needs_render = true;
    }
    if (bar->last_drawn_title_object_id != title || bar->needs_render) {
        char titlebuf[2048] = {0};
        snprintf(titlebuf, arraysz(titlebuf), fit_to_text ? " %s " : " %s", PyUnicode_AsUTF8(title));
        size_t actual_w = max_w;
        if (!draw_window_title(
                os_window->fonts_data->font_sz_in_pts, os_window->fonts_data->logical_dpi_y,
                titlebuf, fg, bg, bar->buf, max_w, text_h, fit_to_text ? &actual_w : NULL)) return;
        bar->width = MAX(1u, (unsigned)actual_w);
        Py_CLEAR(bar->last_drawn_title_object_id);
        bar->last_drawn_title_object_id = Py_NewRef(title);
        bar->needs_render = false;
    }

    int box_x = rx;
    int box_w = rw;
    if (fit_to_text) {
        box_w = (int)(bar->width + 2u * border_w);
        int off = hover_x_px;
        if (off > rw - box_w) off = rw - box_w;
        if (off < 0) off = 0;
        box_x = rx + off;
    }

    // Fill background box
    blend_rect_rgba(fb, fb_w, fb_h, fb_stride, box_x, ry, box_x + box_w, ry + rh, bg, bg_alpha, linear_mode, damage);

    // Blit bar->buf (RGBA byte order)
    int tx = box_x + (int)border_w;
    int ty = ry + (int)border_w;
    for (unsigned y = 0; y < bar->height; y++) {
        int dy = ty + (int)y;
        if (dy < 0 || dy >= (int)fb_h) continue;
        uint32_t *drow = fb + (size_t)dy * fb_stride;
        const uint8_t *srow = bar->buf + (size_t)y * (size_t)bar->width * 4u;
        for (unsigned x = 0; x < bar->width; x++) {
            int dx = tx + (int)x;
            if (dx < 0 || dx >= (int)fb_w) continue;
            uint8_t r = srow[x * 4u + 0], g = srow[x * 4u + 1], b = srow[x * 4u + 2], a = srow[x * 4u + 3];
            if (!a) continue;
            drow[dx] = (a == 255)
                ? cpu_pack_argb(255, r, g, b)
                : (linear_mode ? cpu_blend_straight_over_linear(r, g, b, a, drow[dx])
                               : cpu_blend_straight_over_srgb(r, g, b, a, drow[dx]));
        }
    }

    float drawn_thickness = (float)MIN(thickness, (double)border_w - 0.5);
    cpu_draw_rounded_rect_px(
        fb, fb_w, fb_h, fb_stride, box_x, ry, box_w, rh,
        drawn_thickness, (float)cell_width, fg, 1.0f, bg, 0.0f, 0, 0.0f, linear_mode, damage);
}

void
cpu_draw_window_overlays(
    OSWindow *os_window, Window *window, Screen *screen,
    uint32_t *fb, unsigned fb_w, unsigned fb_h, unsigned fb_stride,
    int vp_left, int vp_top, int vp_w, int vp_h,
    unsigned cell_width, unsigned cell_height,
    color_type background_color UNUSED, float bg_alpha,
    monotonic_t now UNUSED, bool linear_mode, CpuDamage *damage) {
    if (!window || !screen) return;

    // 1. Visual bell flash
    if (screen->start_visual_bell_at > 0) {
        if (!cpu_default_visual_bell_anim) {
            cpu_default_visual_bell_anim = alloc_animation();
            if (cpu_default_visual_bell_anim) {
                add_cubic_bezier_animation(cpu_default_visual_bell_anim, 0, 1, EASE_IN_OUT);
                add_cubic_bezier_animation(cpu_default_visual_bell_anim, 1, 0, EASE_IN_OUT);
            }
        }
        const monotonic_t progress = monotonic() - screen->start_visual_bell_at;
        const monotonic_t duration = OPT(visual_bell_duration) / 2;
        float intensity = 0.0f;
        if (progress <= duration && duration > 0) {
            Animation *a = animation_is_valid(OPT(animation.visual_bell)) ? OPT(animation.visual_bell) : cpu_default_visual_bell_anim;
            if (a) intensity = (float)apply_easing_curve(a, progress / (double)duration, duration);
        } else {
            screen->start_visual_bell_at = 0;
        }
        if (intensity > 0.001f) {
            color_type flash = cpu_get_flash_color(screen);
            float r = cpu_srgb8_to_linf[(flash >> 16) & 0xffu];
            float g = cpu_srgb8_to_linf[(flash >> 8) & 0xffu];
            float b = cpu_srgb8_to_linf[flash & 0xffu];
            float maxc = r > g ? (r > b ? r : b) : (g > b ? g : b);
            float att = maxc > 0.45f ? 0.6f : 0.4f;
            blend_rect_rgba(fb, fb_w, fb_h, fb_stride, vp_left, vp_top, vp_left + vp_w, vp_top + vp_h, flash, intensity * att, linear_mode, damage);
        }
    }

    // 2. Drag preview overlay
    if (screen->start_drag_overlay_at && screen->drag_overlay_quadrant) {
        const monotonic_t elapsed = monotonic() - screen->start_drag_overlay_at;
        const monotonic_t fade_ms = ms_to_monotonic_t(150ll);
        float intensity = elapsed >= fade_ms ? 1.0f : (float)elapsed / (float)fade_ms;
        int dx1 = vp_left, dy1 = vp_top, dx2 = vp_left + vp_w, dy2 = vp_top + vp_h;
        switch (screen->drag_overlay_quadrant) {
            case 1: dx2 = vp_left + vp_w / 2; break;
            case 2: dx1 = vp_left + vp_w / 2; break;
            case 3: dy2 = vp_top + vp_h / 2; break;
            case 4: dy1 = vp_top + vp_h / 2; break;
            case 5: case 6: break;
            default: dx1 = dx2; break;
        }
        if (dx1 < dx2 && dy1 < dy2) {
            blend_rect_rgba(fb, fb_w, fb_h, fb_stride, dx1, dy1, dx2, dy2, cpu_get_flash_color(screen), intensity * 0.25f, linear_mode, damage);
        }
    }

    // 3. Progress bar (OSC 9;4)
    if (OPT(progress_bar) != PROGRESS_BAR_HIDDEN && screen->progress_state != PROGRESS_STATE_UNSET) {
        const ProgressBarPosition pos = OPT(progress_bar);
        const bool is_horiz = (pos == PROGRESS_BAR_TOP || pos == PROGRESS_BAR_BOTTOM);
        color_type bar_color = cpu_scrollbar_color(screen, OPT(scrollbar_handle_color));
        color_type track_color = cpu_scrollbar_color(screen, OPT(scrollbar_track_color));
        float opacity = OPT(scrollbar_handle_opacity);
        float track_opacity = OPT(scrollbar_track_hover_opacity);
        int bar_thick = (int)(OPT(scrollbar_width) * cell_width);
        int gap = (int)(OPT(scrollbar_gap) * cell_width);
        unsigned bar_radius = (unsigned)(OPT(scrollbar_radius) * cell_width);
        if (bar_thick >= 1) {
            int wl = vp_left - (int)window->render_data.geometry.spaces.left;
            int wt = vp_top - (int)window->render_data.geometry.spaces.top;
            int ww = vp_w + (int)(window->render_data.geometry.spaces.left + window->render_data.geometry.spaces.right);
            int wh = vp_h + (int)(window->render_data.geometry.spaces.top + window->render_data.geometry.spaces.bottom);
            int tx = 0, ty = 0, tw = 0, th = 0;
            switch (pos) {
                case PROGRESS_BAR_BOTTOM: tx = wl + gap; tw = ww - 2 * gap; th = bar_thick; ty = wt + wh - bar_thick - gap; break;
                case PROGRESS_BAR_TOP: tx = wl + gap; tw = ww - 2 * gap; th = bar_thick; ty = wt + gap; break;
                case PROGRESS_BAR_LEFT: tx = wl + gap; tw = bar_thick; ty = wt + gap; th = wh - 2 * gap; break;
                case PROGRESS_BAR_RIGHT: tx = wl + ww - bar_thick - gap; tw = bar_thick; ty = wt + gap; th = wh - 2 * gap; break;
                default: break;
            }
            if (tw > 0 && th > 0) {
                if (track_opacity > 0.0f) {
                    blend_rect_rgba(fb, fb_w, fb_h, fb_stride, tx, ty, tx + tw, ty + th, track_color, track_opacity, linear_mode, damage);
                }
                float hstart = 0.0f, hsize = 0.0f;
                if (screen->progress_state == PROGRESS_STATE_INDETERMINATE) {
                    hsize = 0.15f;
                    const monotonic_t cycle = s_double_to_monotonic_t(2.0);
                    monotonic_t elapsed = screen->progress_indeterminate_anim_at > 0 ? monotonic() - screen->progress_indeterminate_anim_at : 0;
                    double t = (double)(elapsed % cycle) / (double)cycle;
                    float pf = (float)(t < 0.5 ? t * 2.0 : 2.0 - t * 2.0);
                    if (!is_horiz) pf = 1.0f - pf;
                    hstart = pf * (1.0f - hsize);
                } else {
                    hsize = (screen->progress_state == PROGRESS_STATE_ERROR) ? 1.0f : (screen->progress_percent / 100.0f);
                    hstart = is_horiz ? 0.0f : (1.0f - hsize);
                }
                if (hsize > 0.0f && opacity > 0.0f) {
                    int hx, hy, hw, hh;
                    if (is_horiz) {
                        int s = (int)lroundf(hstart * (float)tw);
                        int e = (int)lroundf((hstart + hsize) * (float)tw);
                        hx = tx + s; hy = ty; hw = MAX(1, e - s); hh = th;
                    } else {
                        int s = (int)lroundf(hstart * (float)th);
                        int e = (int)lroundf((hstart + hsize) * (float)th);
                        hx = tx; hy = ty + s; hw = tw; hh = MAX(1, e - s);
                    }
                    if (bar_radius > 0) {
                        cpu_draw_rounded_rect_px(
                            fb, fb_w, fb_h, fb_stride, hx, hy, hw, hh,
                            (float)(is_horiz ? hh : hw), (float)bar_radius,
                            bar_color, opacity, 0, 0.0f, 0, 0.0f, linear_mode, damage);
                    } else {
                        blend_rect_rgba(fb, fb_w, fb_h, fb_stride, hx, hy, hx + hw, hy + hh, bar_color, opacity, linear_mode, damage);
                    }
                }
            }
        }
    }

    // 4. Scrollbar
    if (screen_has_scrollbar(screen, window->scrollbar.is_hovering)) {
        color_type bar_color = cpu_scrollbar_color(screen, OPT(scrollbar_handle_color));
        color_type track_color = cpu_scrollbar_color(screen, OPT(scrollbar_track_color));
        float bar_frac = 0.0f, visible_fraction = 1.0f;
        screen_scrollbar_geometry(screen, &bar_frac, &visible_fraction);
        float opacity = OPT(scrollbar_handle_opacity);
        float track_opacity = window->scrollbar.is_hovering ? OPT(scrollbar_track_hover_opacity) : OPT(scrollbar_track_opacity);
        int sb_w = (int)((window->scrollbar.is_hovering ? OPT(scrollbar_hover_width) : OPT(scrollbar_width)) * cell_width);
        int sb_gap = (int)(OPT(scrollbar_gap) * cell_width);
        unsigned sb_radius = (unsigned)(OPT(scrollbar_radius) * cell_width);

        int win_right = vp_left + vp_w + (int)window->render_data.geometry.spaces.right;
        int win_top = vp_top - (int)window->render_data.geometry.spaces.top;
        int win_h = vp_h + (int)(window->render_data.geometry.spaces.top + window->render_data.geometry.spaces.bottom);
        int sb_left = win_right - sb_w - sb_gap;
        int sb_top = win_top + sb_gap;
        int sb_h = win_h - 2 * sb_gap;

        if (sb_w > 0 && sb_h > 0 && win_h > 0 && fb_h > 0) {
            float min_hf = (OPT(scrollbar_min_handle_height) * (float)cell_height) / (float)win_h;
            float thumb_hf = MAX(min_hf, visible_fraction);
            float avail = 2.0f - thumb_hf * 2.0f;
            float thumb_bot_gl = -1.0f + avail * bar_frac;
            float thumb_top_gl = thumb_bot_gl + thumb_hf * 2.0f;
            float thumb_top_f = (1.0f - thumb_top_gl) * 0.5f;
            float thumb_bot_f = (1.0f - thumb_bot_gl) * 0.5f;

            float sb_top_norm = (float)sb_top / (float)fb_h;
            float sb_h_norm = (float)sb_h / (float)fb_h;
            window->scrollbar.thumb_top = sb_top_norm + thumb_top_f * sb_h_norm;
            window->scrollbar.thumb_bottom = sb_top_norm + thumb_bot_f * sb_h_norm;

            if (track_opacity > 0.0f) {
                blend_rect_rgba(fb, fb_w, fb_h, fb_stride, sb_left, sb_top, sb_left + sb_w, sb_top + sb_h, track_color, track_opacity, linear_mode, damage);
            }
            int th_top = sb_top + (int)(thumb_top_f * (float)sb_h);
            int th_h = MAX(1, (int)(thumb_hf * (float)sb_h));
            if (sb_radius > 0) {
                cpu_draw_rounded_rect_px(
                    fb, fb_w, fb_h, fb_stride, sb_left, th_top, sb_w, th_h,
                    (float)MAX(sb_w, th_h), (float)sb_radius,
                    bar_color, opacity, 0, 0.0f, 0, 0.0f, linear_mode, damage);
            } else {
                blend_rect_rgba(fb, fb_w, fb_h, fb_stride, sb_left, th_top, sb_left + sb_w, th_top + th_h, bar_color, opacity, linear_mode, damage);
            }
        }
    }

    // 5. Hyperlink hover target bar/tooltip
    if (cpu_has_hyperlink_target(os_window, window, screen)) {
        unsigned bw = MAX(1u, (unsigned)ceil(cpu_thickness_as_float(os_window, 1)));
        int bar_h = (int)(cell_height + 2u + 2u * bw);
        if (bar_h <= vp_h) {
            WindowBarData *bd = &window->url_target_bar_data;
            hyperlink_id_type hid = screen->current_hyperlink_under_mouse.id;
            if (bd->hyperlink_id_for_title_object != hid) {
                bd->hyperlink_id_for_title_object = hid;
                Py_CLEAR(bd->last_drawn_title_object_id);
                const char *url = get_hyperlink_for_id(screen->hyperlink_pool, hid, true);
                if (!url) url = "";
                bd->last_drawn_title_object_id = PyObject_CallMethod(global_state.boss, "sanitize_url_for_display_to_user", "s", url);
                if (!bd->last_drawn_title_object_id) {
                    PyErr_Print();
                } else {
                    bd->needs_render = true;
                }
            }
            if (bd->last_drawn_title_object_id) {
                PyObject *ref = Py_NewRef(bd->last_drawn_title_object_id);
                double max_top = (double)(vp_h - bar_h);
                double row_top = (double)screen->current_hyperlink_under_mouse.y * cell_height + screen->pixel_scroll_offset_y;
                double row_bot = row_top + cell_height;
                double top = 0.0;
                switch (OPT(hyperlink_target_position)) {
                    case HYPERLINK_TARGET_TOP: top = row_top < bar_h ? max_top : 0.0; break;
                    case HYPERLINK_TARGET_BOTTOM: top = row_bot > max_top ? 0.0 : max_top; break;
                    case HYPERLINK_TARGET_BELOW:
                    case HYPERLINK_TARGET_TOOLTIP: top = row_bot > max_top ? row_top - bar_h : row_bot; break;
                }
                int bar_y = vp_top + (int)MAX(0.0, MIN(top, max_top));
                bool is_tooltip = (OPT(hyperlink_target_position) == HYPERLINK_TARGET_TOOLTIP);
                int hover_x = (int)(screen->current_hyperlink_under_mouse.x * cell_width);
                draw_ui_bar_cpu(
                    os_window, screen, &window->title_bar_data, ref,
                    vp_left, bar_y, vp_w, bar_h, is_tooltip, hover_x,
                    cell_width, bg_alpha, fb, fb_w, fb_h, fb_stride, linear_mode, damage);
                Py_DECREF(ref);
            }
        }
    }

    // 6. Window number badge (focus_visible_window / select overlay)
    if (screen->display_window_char != 0) {
        unsigned bw = MAX(1u, (unsigned)ceil(cpu_thickness_as_float(os_window, 1)));
        int title_bar_h = 0;
        if (window->title && PyUnicode_Check(window->title) && vp_h > (int)((cell_height + 1u) * 2u)) {
            int bar_h = (int)(cell_height + 2u + 2u * bw);
            draw_ui_bar_cpu(
                os_window, screen, &window->title_bar_data, window->title,
                vp_left, vp_top, vp_w, bar_h, false, 0,
                cell_width, bg_alpha, fb, fb_w, fb_h, fb_stride, linear_mode, damage);
            title_bar_h = bar_h;
        }
        int h_for_letter = vp_h - title_bar_h - (int)cell_height;
        int w_for_letter = vp_w - (int)cell_width;
        int req_h = MIN((int)(12u * cell_height), MIN(h_for_letter, w_for_letter));
        if (req_h >= 4) {
#define lr screen->last_rendered_window_char
            if (!lr.canvas || lr.ch != screen->display_window_char || lr.requested_height != (size_t)req_h) {
                free(lr.canvas);
                lr.canvas = NULL;
                lr.requested_height = (size_t)req_h;
                lr.height_px = (size_t)req_h;
                lr.ch = 0;
                lr.canvas = draw_single_ascii_char(screen->display_window_char, &lr.width_px, &lr.height_px);
                if (lr.canvas && lr.width_px >= 4 && lr.height_px >= 4) lr.ch = screen->display_window_char;
            }
            if (lr.canvas && lr.ch == screen->display_window_char) {
                color_type digit_color = colorprofile_to_color_with_fallback(
                    screen->color_profile,
                    screen->color_profile->overridden.highlight_bg, screen->color_profile->configured.highlight_bg,
                    screen->color_profile->overridden.default_fg, screen->color_profile->configured.default_fg);
                blit_alpha_mask_centered(
                    fb, fb_w, fb_h, fb_stride,
                    vp_left, vp_top + title_bar_h, vp_w, vp_h - title_bar_h,
                    lr.canvas, lr.width_px, lr.height_px,
                    digit_color, 0, 0.0f, linear_mode, damage);
            }
#undef lr
        }
    }
}
