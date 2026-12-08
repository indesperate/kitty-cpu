/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "color_lut.h"
#include "../fonts.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void cpu_cell_invalidate_all_vaos(void);

static OSWindow *current_cpu_os_window = NULL;
static bool cpu_initialized = false;
static char driver_info_buf[160] = {0};

OSWindow *
cpu_renderer_set_current_os_window(OSWindow *w) {
    OSWindow *prev = current_cpu_os_window;
    current_cpu_os_window = w;
    return prev;
}

void
cpu_renderer_invalidate_os_window(OSWindow *w UNUSED) {
    cpu_cell_invalidate_all_vaos();
}

void
cpu_initialize(void) {
    if (cpu_initialized) return;
    cpu_color_lut_init();
    cpu_blit_init();

    int threads = OPT(cpu_render_threads);
    const char *env_threads = getenv("KITTY_CPU_THREADS");
    if (env_threads && env_threads[0]) {
        if (strcmp(env_threads, "auto") == 0) threads = -1;
        else threads = atoi(env_threads);
    }
    cpu_workers_init(threads);

    // Give Kitty's sprite tracker generous limits so glyph caching never overflows
    sprite_tracker_set_limits(16384, 2048);
    global_state.supports_framebuffer_srgb = true;
    global_state.gl_version = 0;
    cpu_initialized = true;

    if (global_state.debug_rendering) {
        log_error("Initialized CPU renderer: %s", cpu_driver_version_string());
    }
}

void
cpu_cleanup_on_terminate(void) {
    cpu_workers_shutdown();
    cpu_surface_shutdown_globals();
    current_cpu_os_window = NULL;
    cpu_initialized = false;
}

void
cpu_bind_shader_globals(void) {
    // No GPU shader globals needed in CPU mode
}

void
cpu_upload_gamma_lut(void) {
    cpu_color_lut_init();
}

void
cpu_free_framebuffer(uint32_t *fb_id) {
    if (fb_id) *fb_id = 0;
}

void
cpu_set_viewport(unsigned w, unsigned h) {
    if (!current_cpu_os_window || !w || !h) return;
    cpu_surface_ensure_size(current_cpu_os_window, w, h);
}

void
cpu_blank_canvas(float background_opacity, color_type color_in_srgb, bool for_final_output UNUSED) {
    if (!current_cpu_os_window) return;
    CpuSurface *surf = cpu_surface_get_or_create(current_cpu_os_window);
    if (!surf) return;
    unsigned w = 0, h = 0, stride = 0;
    uint32_t *fb = cpu_surface_pixels(surf, &w, &h, &stride, NULL);
    if (!fb || !w || !h) return;
    uint32_t px = cpu_premul_rgb24_alpha(color_in_srgb, background_opacity);
    for (unsigned y = 0; y < h; y++) {
        cpu_fill_span_u32(fb + (size_t)y * stride, w, px);
    }
    cpu_damage_mark_full(cpu_surface_damage(surf), (int)w, (int)h);
    cpu_cell_invalidate_all_vaos();
}

void
cpu_blank_os_window(OSWindow *osw) {
    if (!osw) return;
    OSWindow *prev = cpu_renderer_set_current_os_window(osw);
    color_type color = OPT(background);
    if (osw->num_tabs > 0) {
        Tab *t = osw->tabs + osw->active_tab;
        if (t->num_windows == 1) {
            Window *w = t->windows + t->active_window;
            Screen *s = w->render_data.screen;
            if (s) {
                color = colorprofile_to_color(s->color_profile, s->color_profile->overridden.default_bg, s->color_profile->configured.default_bg).rgb;
            }
        }
    }
    cpu_blank_canvas(effective_os_window_alpha(osw), color, true);
    cpu_renderer_set_current_os_window(prev);
}

bool
cpu_screen_needs_rendering_in_layers(OSWindow *os_window, Window *w, Screen *screen) {
    if (!screen) return false;
    const bool has_ui = w && (
        (screen->start_visual_bell_at | screen->start_drag_overlay_at) ||
        screen_has_scrollbar(screen, w->scrollbar.is_hovering) ||
        (OPT(progress_bar) != PROGRESS_BAR_HIDDEN && screen->progress_state != PROGRESS_STATE_UNSET) ||
        (screen->current_hyperlink_under_mouse.id && global_state.mouse_hover_in_window == w->id && !is_mouse_hidden(os_window)) ||
        screen->display_window_char != 0 ||
        w->window_logo.id != 0);
    GraphicsManager *grman = (screen->paused_rendering.expires_at && screen->paused_rendering.grman) ? screen->paused_rendering.grman : screen->grman;
    return has_ui || grman_has_images(grman);
}

void
cpu_setup_os_window_for_rendering(OSWindow *os_window, Tab *tab, Window *active_window, bool start, monotonic_t now UNUSED) {
    if (!os_window) return;
    cpu_renderer_set_current_os_window(os_window);
    CpuSurface *surf = cpu_surface_get_or_create(os_window);
    if (!surf) return;
    if (os_window->viewport_width > 0 && os_window->viewport_height > 0) {
        cpu_surface_ensure_size(os_window, (unsigned)os_window->viewport_width, (unsigned)os_window->viewport_height);
    }
    unsigned fb_w = 0, fb_h = 0, fb_stride = 0;
    uint32_t *fb = cpu_surface_pixels(surf, &fb_w, &fb_h, &fb_stride, NULL);
    if (!fb || !fb_w || !fb_h) return;
    CpuDamage *damage = cpu_surface_damage(surf);
    const bool linear_mode = (OPT(cpu_render_color_space) == CPU_COLOR_SPACE_LINEAR);

    if (start) {
        // Tab switch or first frames: invalidate shadow grids so everything paints cleanly
        if (os_window->last_active_tab != os_window->active_tab || os_window->last_num_tabs != os_window->num_tabs || os_window->redraw_count > 0) {
            cpu_cell_invalidate_all_vaos();
        }
        if (cpu_surface_had_full_overlay(surf) || os_window->live_resize.in_progress) {
            cpu_blank_os_window(os_window);
            cpu_surface_set_full_overlay(surf, false);
        }
        if (background_image_for_os_window(os_window) != NULL) {
            cpu_draw_bg_image(os_window, fb, fb_w, fb_h, fb_stride, damage);
            cpu_cell_invalidate_all_vaos();
        }
    } else {
        if (tab && OPT(cursor_trail) && tab->cursor_trail.needs_render) {
            cpu_draw_cursor_trail(fb, fb_w, fb_h, fb_stride, &tab->cursor_trail, active_window, linear_mode, damage);
            // Cursor trail paints over cells, borders & margins; blank and redraw next frame until trail finishes
            cpu_surface_set_full_overlay(surf, true);
        }
        if (os_window->live_resize.in_progress) {
            cpu_draw_resizing_text(os_window, fb, fb_w, fb_h, fb_stride, linear_mode, damage);
            cpu_surface_set_full_overlay(surf, true);
        }
    }
}

static void
populate_border_colors_cpu(uint32_t colors[9], color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, const OSWindow *w) {
    colors[0] = (num_visible_windows > 1 && !all_windows_have_same_bg) ? OPT(background) : active_window_bg;
    colors[1] = OPT(active_border_color);
    colors[2] = OPT(inactive_border_color);
    colors[3] = 0;
    colors[4] = OPT(bell_border_color);
    colors[5] = OPT(tab_bar_background);
    colors[6] = OPT(tab_bar_margin_color);
    colors[7] = w->tab_bar_edge_color.left;
    colors[8] = w->tab_bar_edge_color.right;
}

void
cpu_draw_borders(
    ssize_t vao_idx UNUSED,
    unsigned int num_border_rects,
    BorderRect *rect_buf,
    bool rect_data_is_dirty,
    color_type active_window_bg,
    unsigned int num_visible_windows,
    bool all_windows_have_same_bg,
    OSWindow *w) {
    if (!num_border_rects || !rect_buf || !w) return;
    CpuSurface *surf = cpu_surface_get_or_create(w);
    if (!surf) return;
    unsigned fb_w = 0, fb_h = 0, fb_stride = 0;
    uint32_t *fb = cpu_surface_pixels(surf, &fb_w, &fb_h, &fb_stride, NULL);
    if (!fb || !fb_w || !fb_h) return;
    CpuDamage *damage = cpu_surface_damage(surf);

    // Note: skip re-painting unchanged static borders when not full-redrawing and no bgimage!
    const bool has_bgimg = (background_image_for_os_window(w) != NULL);
    if (!rect_data_is_dirty && !has_bgimg && !damage->full && w->redraw_count == 0 &&
        w->last_active_tab == w->active_tab && w->last_num_tabs == w->num_tabs &&
        w->focused_at_last_render == w->is_focused && w->render_calls > 2) {
        return;
    }

    uint32_t colors[9];
    populate_border_colors_cpu(colors, active_window_bg, num_visible_windows, all_windows_have_same_bg, w);
    float bg_opacity = has_bgimg ? (OPT(background_tint) * OPT(background_tint_gaps)) : effective_os_window_alpha(w);
    const bool linear_mode = (OPT(cpu_render_color_space) == CPU_COLOR_SPACE_LINEAR);

    for (unsigned i = 0; i < num_border_rects; i++) {
        const BorderRect *r = rect_buf + i;
        // Skip rounded-only border rects (they are rendered by cpu_draw_rounded_borders after cells)
        if (r->radius && r->thickness) continue;

        int x1 = (int)r->px.left;
        int y1 = (int)r->px.top;
        int x2 = (int)r->px.right;
        int y2 = (int)r->px.bottom;
        // Fallback to NDC if pixel coords weren't populated
        if (x1 == 0 && x2 == 0 && y1 == 0 && y2 == 0) {
            x1 = (int)floorf((r->left + 1.0f) * 0.5f * (float)fb_w + 0.5f);
            x2 = (int)floorf((r->right + 1.0f) * 0.5f * (float)fb_w + 0.5f);
            y1 = (int)floorf((1.0f - r->top) * 0.5f * (float)fb_h + 0.5f);
            y2 = (int)floorf((1.0f - r->bottom) * 0.5f * (float)fb_h + 0.5f);
        }
        if (x1 < 0) x1 = 0;
        if (y1 < 0) y1 = 0;
        if (x2 > (int)fb_w) x2 = (int)fb_w;
        if (y2 > (int)fb_h) y2 = (int)fb_h;
        if (x1 >= x2 || y1 >= y2) continue;

        unsigned color_idx = r->color & 0xffu;
        uint32_t rgb = (color_idx == 3u) ? (r->color >> 8) : colors[MIN(color_idx, 8u)];
        // Non-background borders (active/inactive/bell border) are always opaque (matches border.slang)
        bool is_border_line = (color_idx == 1u || color_idx == 2u || color_idx == 4u);
        float alpha = is_border_line ? 1.0f : bg_opacity;
        unsigned span_w = (unsigned)(x2 - x1);

        if (!has_bgimg) {
            uint32_t px = cpu_premul_rgb24_alpha(rgb, alpha);
            for (int y = y1; y < y2; y++) cpu_fill_span_u32(fb + (size_t)y * fb_stride + x1, span_w, px);
        } else if (alpha >= 0.998f) {
            uint32_t px = cpu_pack_rgb_opaque(rgb);
            for (int y = y1; y < y2; y++) cpu_fill_span_u32(fb + (size_t)y * fb_stride + x1, span_w, px);
        } else if (alpha > 0.002f) {
            uint8_t cr = (uint8_t)((rgb >> 16) & 0xffu), cg = (uint8_t)((rgb >> 8) & 0xffu), cb = (uint8_t)(rgb & 0xffu);
            uint8_t ca = (uint8_t)(alpha * 255.0f + 0.5f);
            if (linear_mode) {
                for (int y = y1; y < y2; y++) cpu_blend_span_const_linear(fb + (size_t)y * fb_stride + x1, span_w, cr, cg, cb, ca);
            } else {
                uint32_t premul = cpu_premul_srgb_argb(ca, cr, cg, cb);
                for (int y = y1; y < y2; y++) cpu_blend_span_const_srgb(fb + (size_t)y * fb_stride + x1, span_w, premul);
            }
        }
        cpu_damage_add(damage, x1, y1, x2, y2);
    }
}

void
cpu_draw_rounded_borders(BorderRects *br, color_type active_window_bg, unsigned int num_visible_windows, bool all_windows_have_same_bg, OSWindow *w) {
    if (!br || !br->num_rounded_rects || !w) return;
    CpuSurface *surf = cpu_surface_get_or_create(w);
    if (!surf) return;
    unsigned fb_w = 0, fb_h = 0, fb_stride = 0;
    uint32_t *fb = cpu_surface_pixels(surf, &fb_w, &fb_h, &fb_stride, NULL);
    if (!fb || !fb_w || !fb_h) return;
    CpuDamage *damage = cpu_surface_damage(surf);

    uint32_t colors[9];
    populate_border_colors_cpu(colors, active_window_bg, num_visible_windows, all_windows_have_same_bg, w);
    float corner_bg_alpha = (background_image_for_os_window(w) != NULL) ? (OPT(background_tint) * OPT(background_tint_gaps)) : effective_os_window_alpha(w);
    const bool linear_mode = (OPT(cpu_render_color_space) == CPU_COLOR_SPACE_LINEAR);

    for (unsigned i = 0; i < br->num_border_rects; i++) {
        const BorderRect *r = br->rect_buf + i;
        if (!r->radius || !r->thickness) continue;
        int rw = (int)(r->px.right - r->px.left);
        int rh = (int)(r->px.bottom - r->px.top);
        if (rw <= 0 || rh <= 0) continue;
        unsigned radius = MIN(r->radius, (unsigned)MIN(rw, rh) / 2u);
        unsigned color_idx = r->color & 0xffu;
        color_type color = (color_idx == 3u) ? (r->color >> 8) : colors[MIN(color_idx, 8u)];
        cpu_draw_rounded_rect_px(
            fb, fb_w, fb_h, fb_stride,
            (int)r->px.left, (int)r->px.top, rw, rh,
            (float)r->thickness, (float)radius,
            color, 1.0f, 0, 0.0f, colors[0], corner_bg_alpha, linear_mode, damage);
    }
}

void
cpu_take_screenshot_of_rectangular_region(OSWindow *os_window, Region region, unsigned char *dst_buf, unsigned *thumb_w, unsigned *thumb_h, bool no_scaling) {
    if (!os_window || !dst_buf || !thumb_w || !thumb_h) return;
    CpuSurface *surf = cpu_surface_get_or_create(os_window);
    if (!surf) return;
    unsigned fb_w = 0, fb_h = 0, fb_stride = 0;
    uint32_t *fb = cpu_surface_pixels(surf, &fb_w, &fb_h, &fb_stride, NULL);
    if (!fb || !fb_w || !fb_h) return;

    unsigned rx = MIN(region.left, fb_w);
    unsigned ry = MIN(region.top, fb_h);
    unsigned rw = MIN(region.right, fb_w) - rx;
    unsigned rh = MIN(region.bottom, fb_h) - ry;
    if (!rw || !rh) {
        *thumb_w = 0;
        *thumb_h = 0;
        return;
    }

    unsigned out_w = no_scaling ? rw : MAX(1u, *thumb_w);
    unsigned out_h = no_scaling ? rh : MAX(1u, *thumb_h);
    *thumb_w = out_w;
    *thumb_h = out_h;

    if (out_w == rw && out_h == rh) {
        for (unsigned y = 0; y < out_h; y++) {
            const uint32_t *srow = fb + (size_t)(ry + y) * fb_stride + rx;
            unsigned char *drow = dst_buf + (size_t)y * out_w * 4u;
            for (unsigned x = 0; x < out_w; x++) {
                uint32_t px = srow[x];
                drow[x * 4u + 0] = (unsigned char)((px >> 16) & 0xffu);
                drow[x * 4u + 1] = (unsigned char)((px >> 8) & 0xffu);
                drow[x * 4u + 2] = (unsigned char)(px & 0xffu);
                drow[x * 4u + 3] = (unsigned char)((px >> 24) & 0xffu);
            }
        }
        return;
    }

    // 4-tap bilinear downscale (matches screenshot.slang)
    const float sx_scale = (float)rw / (float)out_w;
    const float sy_scale = (float)rh / (float)out_h;
    for (unsigned y = 0; y < out_h; y++) {
        float fy = ((float)y + 0.5f) * sy_scale - 0.5f;
        int y0 = (int)floorf(fy);
        int y1 = y0 + 1;
        if (y0 < 0) y0 = 0;
        if (y1 >= (int)rh) y1 = (int)rh - 1;
        if (y0 >= (int)rh) y0 = (int)rh - 1;
        float wy = fy - floorf(fy);
        unsigned char *drow = dst_buf + (size_t)y * out_w * 4u;
        for (unsigned x = 0; x < out_w; x++) {
            float fx = ((float)x + 0.5f) * sx_scale - 0.5f;
            int x0 = (int)floorf(fx);
            int x1 = x0 + 1;
            if (x0 < 0) x0 = 0;
            if (x1 >= (int)rw) x1 = (int)rw - 1;
            if (x0 >= (int)rw) x0 = (int)rw - 1;
            float wx = fx - floorf(fx);

            uint32_t c00 = fb[(size_t)(ry + (unsigned)y0) * fb_stride + rx + (unsigned)x0];
            uint32_t c10 = fb[(size_t)(ry + (unsigned)y0) * fb_stride + rx + (unsigned)x1];
            uint32_t c01 = fb[(size_t)(ry + (unsigned)y1) * fb_stride + rx + (unsigned)x0];
            uint32_t c11 = fb[(size_t)(ry + (unsigned)y1) * fb_stride + rx + (unsigned)x1];

            float w00 = (1.0f - wx) * (1.0f - wy);
            float w10 = wx * (1.0f - wy);
            float w01 = (1.0f - wx) * wy;
            float w11 = wx * wy;
#define CH(shift) ((unsigned char)(((c00 >> shift) & 0xffu) * w00 + ((c10 >> shift) & 0xffu) * w10 + ((c01 >> shift) & 0xffu) * w01 + ((c11 >> shift) & 0xffu) * w11 + 0.5f))
            drow[x * 4u + 0] = CH(16);
            drow[x * 4u + 1] = CH(8);
            drow[x * 4u + 2] = CH(0);
            drow[x * 4u + 3] = CH(24);
#undef CH
        }
    }
}

bool
cpu_current_framebuffer_is_ok(void) {
    return true;
}

void
cpu_init_shader_animation_state(OSWindow *osw) {
    if (!osw) return;
    osw->shader_anim.has_active_shaders = false;
    osw->shader_anim.min_step = MONOTONIC_T_MAX;
    osw->shader_anim.next_end_at = MONOTONIC_T_MAX;
}

monotonic_t
cpu_update_custom_shader_animations(ShaderAnimEventMask event_mask UNUSED, monotonic_t now UNUSED, OSWindow *os_window) {
    if (os_window) cpu_init_shader_animation_state(os_window);
    return MONOTONIC_T_MAX;
}

bool
cpu_custom_shader_needs_render(const ShaderAnimState *before UNUSED, const ShaderAnimState *after UNUSED, ShaderAnimEventMask event_mask UNUSED, monotonic_t now UNUSED) {
    return false;
}

void
cpu_map_pointer_position(const OSWindow *os_window UNUSED, double *x UNUSED, double *y UNUSED) {
    // Custom post-processing shaders disabled in CPU mode; pointer maps identity
}

const char *
cpu_driver_version_string(void) {
    snprintf(
        driver_info_buf,
        sizeof(driver_info_buf),
        "CPU software renderer (%s, %s, %u threads, %s)",
        cpu_surface_transport_name(),
        cpu_blit_isa_name(),
        cpu_workers_count(),
        OPT(cpu_render_color_space) == CPU_COLOR_SPACE_LINEAR ? "linear" : "sRGB");
    return driver_info_buf;
}

void
cpu_renderer_destroy_os_window(OSWindow *w) {
    if (!w) return;
    if (current_cpu_os_window == w) current_cpu_os_window = NULL;
    cpu_surface_destroy(w);
}

void
cpu_renderer_present_os_window(OSWindow *w) {
    if (!w) return;
    cpu_surface_present(w);
}

void
cpu_renderer_on_expose(OSWindow *w) {
    if (!w) return;
    cpu_surface_reblit_exposed(w);
}

void
cpu_renderer_on_resize(OSWindow *w, unsigned width, unsigned height) {
    if (!w || !width || !height) return;
    cpu_surface_ensure_size(w, width, height);
}
