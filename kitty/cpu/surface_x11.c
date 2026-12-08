/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "x11_bridge.h"
#include "../glfw-wrapper.h"
#include <stdlib.h>

struct CpuSurface {
    CpuX11Buffer *x11_buf;
    CpuDamage damage;
    bool has_valid_frame;
    bool had_full_overlay;
};

CpuSurface *
cpu_surface_get_or_create(OSWindow *w) {
    if (!w || !w->handle) return NULL;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    if (s) return s;

    unsigned init_w = w->viewport_width > 0 ? (unsigned)w->viewport_width : 1u;
    unsigned init_h = w->viewport_height > 0 ? (unsigned)w->viewport_height : 1u;
    if (init_w <= 1u || init_h <= 1u) {
        int fw = 0, fh = 0;
        glfwGetFramebufferSize(w->handle, &fw, &fh);
        if (fw > 0) init_w = (unsigned)fw;
        if (fh > 0) init_h = (unsigned)fh;
    }

    void *dpy = glfwGetX11Display ? glfwGetX11Display() : NULL;
    unsigned long xwin = glfwGetX11Window ? glfwGetX11Window(w->handle) : 0ul;
    CpuX11Buffer *xb = cpu_x11_buffer_create(dpy, xwin, init_w, init_h);
    if (!xb) {
        log_error("cpu_surface: failed to create X11 CPU surface for OSWindow %llu", w->id);
        return NULL;
    }

    s = calloc(1, sizeof(CpuSurface));
    if (!s) {
        cpu_x11_buffer_destroy(xb);
        fatal("Out of memory allocating CpuSurface");
    }
    s->x11_buf = xb;
    cpu_damage_mark_full(&s->damage, (int)init_w, (int)init_h);
    w->cpu_surface = s;
    return s;
}

void
cpu_surface_ensure_size(OSWindow *w, unsigned width, unsigned height) {
    if (!w || !width || !height) return;
    CpuSurface *s = cpu_surface_get_or_create(w);
    if (!s || !s->x11_buf) return;
    unsigned cur_w = 0, cur_h = 0;
    cpu_x11_buffer_pixels(s->x11_buf, &cur_w, &cur_h, NULL, NULL);
    if (cur_w != width || cur_h != height) {
        if (cpu_x11_buffer_resize(s->x11_buf, width, height)) {
            cpu_damage_mark_full(&s->damage, (int)width, (int)height);
            s->has_valid_frame = false;
            cpu_renderer_invalidate_os_window(w);
        }
    }
}

void
cpu_surface_destroy(OSWindow *w) {
    if (!w || !w->cpu_surface) return;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    cpu_x11_buffer_destroy(s->x11_buf);
    free(s);
    w->cpu_surface = NULL;
}

uint32_t *
cpu_surface_pixels(CpuSurface *s, unsigned *width, unsigned *height, unsigned *stride_px, int *depth) {
    if (!s || !s->x11_buf) return NULL;
    cpu_x11_buffer_sync_before_write(s->x11_buf);
    return cpu_x11_buffer_pixels(s->x11_buf, width, height, stride_px, depth);
}

CpuDamage *
cpu_surface_damage(CpuSurface *s) {
    return s ? &s->damage : NULL;
}

void
cpu_surface_present(OSWindow *w) {
    if (!w || !w->cpu_surface) return;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    if (!s->x11_buf || s->damage.count == 0) return;

    unsigned bw = 0, bh = 0;
    cpu_x11_buffer_pixels(s->x11_buf, &bw, &bh, NULL, NULL);
    for (unsigned i = 0; i < s->damage.count; i++) {
        CpuRect r = s->damage.rects[i];
        if (r.x1 < 0) r.x1 = 0;
        if (r.y1 < 0) r.y1 = 0;
        if (r.x2 > (int)bw) r.x2 = (int)bw;
        if (r.y2 > (int)bh) r.y2 = (int)bh;
        if (r.x1 < r.x2 && r.y1 < r.y2) {
            cpu_x11_buffer_present_rect(s->x11_buf, r.x1, r.y1, r.x2 - r.x1, r.y2 - r.y1);
        }
    }
    cpu_x11_buffer_flush(s->x11_buf);
    cpu_damage_reset(&s->damage);
    s->has_valid_frame = true;
}

void
cpu_surface_reblit_exposed(OSWindow *w) {
    if (!w || !w->cpu_surface) return;
    CpuSurface *s = (CpuSurface *)w->cpu_surface;
    if (!s->x11_buf || !s->has_valid_frame) {
        // Haven't rendered a frame yet; let normal redraw run
        if (!w->redraw_count) w->redraw_count++;
        return;
    }
    unsigned bw = 0, bh = 0;
    cpu_x11_buffer_pixels(s->x11_buf, &bw, &bh, NULL, NULL);
    if (bw > 0 && bh > 0) {
        cpu_x11_buffer_present_rect(s->x11_buf, 0, 0, (int)bw, (int)bh);
        cpu_x11_buffer_flush(s->x11_buf);
    }
}

void
cpu_surface_set_full_overlay(CpuSurface *s, bool v) {
    if (s) s->had_full_overlay = v;
}

bool
cpu_surface_had_full_overlay(const CpuSurface *s) {
    return s ? s->had_full_overlay : false;
}

const char *
cpu_surface_transport_name(void) {
    return cpu_x11_transport_name();
}

void
cpu_surface_shutdown_globals(void) {
    cpu_x11_shutdown();
}
