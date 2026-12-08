/*
 * Copyright (C) 2026 kitty-cpu contributors
 *
 * Distributed under terms of the GPL3 license.
 */

#include "cpu_renderer.h"
#include "color_lut.h"
#include <string.h>

typedef void (*fill_span_fn)(uint32_t *dst, unsigned count, uint32_t color);
typedef void (*blend_span_srgb_fn)(uint32_t *dst, unsigned count, uint32_t premul_src);

#if defined(__x86_64__) || defined(__i386__)
extern void cpu_fill_span_u32_sse42(uint32_t *dst, unsigned count, uint32_t color);
extern void cpu_blend_span_const_srgb_sse42(uint32_t *dst, unsigned count, uint32_t premul_src);
extern void cpu_fill_span_u32_avx2(uint32_t *dst, unsigned count, uint32_t color);
extern void cpu_blend_span_const_srgb_avx2(uint32_t *dst, unsigned count, uint32_t premul_src);
#endif

static void
fill_span_scalar(uint32_t *dst, unsigned count, uint32_t color) {
    for (unsigned i = 0; i < count; i++) dst[i] = color;
}

static void
blend_span_const_srgb_scalar(uint32_t *dst, unsigned count, uint32_t premul_src) {
    uint32_t sa = premul_src >> 24;
    if (sa == 0u) return;
    if (sa == 255u) {
        fill_span_scalar(dst, count, premul_src);
        return;
    }
    for (unsigned i = 0; i < count; i++) {
        dst[i] = cpu_blend_over_premul_srgb(premul_src, dst[i]);
    }
}

static fill_span_fn active_fill_span = fill_span_scalar;
static blend_span_srgb_fn active_blend_span_srgb = blend_span_const_srgb_scalar;
static const char *active_isa = "scalar";

void
cpu_blit_init(void) {
    active_fill_span = fill_span_scalar;
    active_blend_span_srgb = blend_span_const_srgb_scalar;
    active_isa = "scalar";
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2")) {
        active_fill_span = cpu_fill_span_u32_avx2;
        active_blend_span_srgb = cpu_blend_span_const_srgb_avx2;
        active_isa = "AVX2";
    } else if (__builtin_cpu_supports("sse4.2")) {
        active_fill_span = cpu_fill_span_u32_sse42;
        active_blend_span_srgb = cpu_blend_span_const_srgb_sse42;
        active_isa = "SSE4.2";
    }
#endif
}

const char *
cpu_blit_isa_name(void) {
    return active_isa;
}

void
cpu_fill_span_u32(uint32_t *dst, unsigned count, uint32_t color) {
    active_fill_span(dst, count, color);
}

void
cpu_blend_span_const_srgb(uint32_t *dst, unsigned count, uint32_t premul_src) {
    active_blend_span_srgb(dst, count, premul_src);
}

void
cpu_blend_span_const_linear(uint32_t *dst, unsigned count, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t sa) {
    if (sa == 0) return;
    if (sa == 255) {
        active_fill_span(dst, count, cpu_pack_argb(255, sr, sg, sb));
        return;
    }
    const uint32_t sl_r = (uint32_t)cpu_srgb8_to_lin12[sr] * sa;
    const uint32_t sl_g = (uint32_t)cpu_srgb8_to_lin12[sg] * sa;
    const uint32_t sl_b = (uint32_t)cpu_srgb8_to_lin12[sb] * sa;
    const uint32_t inv = 255u - sa;
    for (unsigned i = 0; i < count; i++) {
        uint32_t d = dst[i];
        if ((d >> 24) == 255u) {
            uint32_t dr = (d >> 16) & 0xffu;
            uint32_t dg = (d >> 8) & 0xffu;
            uint32_t db = d & 0xffu;
            uint32_t r_lin = cpu_div255_u20(sl_r + (uint32_t)cpu_srgb8_to_lin12[dr] * inv);
            uint32_t g_lin = cpu_div255_u20(sl_g + (uint32_t)cpu_srgb8_to_lin12[dg] * inv);
            uint32_t b_lin = cpu_div255_u20(sl_b + (uint32_t)cpu_srgb8_to_lin12[db] * inv);
            dst[i] = cpu_pack_argb(255, cpu_lin12_to_srgb8[r_lin], cpu_lin12_to_srgb8[g_lin], cpu_lin12_to_srgb8[b_lin]);
        } else {
            dst[i] = cpu_blend_straight_over_linear(sr, sg, sb, sa, d);
        }
    }
}

void
cpu_blit_mono_ramp(
    uint32_t *dst, unsigned dst_stride_px,
    const uint8_t *mask, unsigned mask_stride,
    unsigned min_x, unsigned max_x, unsigned min_y, unsigned max_y,
    const uint32_t ramp[256]) {
    if (min_x >= max_x || min_y >= max_y) return;
    const unsigned span_w = max_x - min_x;
    for (unsigned y = min_y; y < max_y; y++) {
        uint32_t *drow = dst + (size_t)y * dst_stride_px + min_x;
        const uint8_t *mrow = mask + (size_t)y * mask_stride + min_x;
        unsigned x = 0;
        // Fast 8-pixel skip when alpha mask chunk is completely empty
        while (x + 8u <= span_w) {
            uint64_t chunk;
            memcpy(&chunk, mrow + x, 8);
            if (chunk != 0) {
                for (unsigned k = 0; k < 8u; k++) {
                    uint8_t a = mrow[x + k];
                    if (a) drow[x + k] = ramp[a];
                }
            }
            x += 8u;
        }
        for (; x < span_w; x++) {
            uint8_t a = mrow[x];
            if (a) drow[x] = ramp[a];
        }
    }
}

void
cpu_blit_mono_over_srgb(
    uint32_t *dst, unsigned dst_stride_px,
    const uint8_t *mask, unsigned mask_stride,
    unsigned min_x, unsigned max_x, unsigned min_y, unsigned max_y,
    uint8_t fr, uint8_t fg, uint8_t fb, float effective_alpha) {
    if (min_x >= max_x || min_y >= max_y || effective_alpha <= 0.002f) return;
    const uint32_t ea_scale = (uint32_t)(effective_alpha * 256.0f + 0.5f);
    const bool full_ea = ea_scale >= 256u;
    const uint32_t opaque_fg = cpu_pack_argb(255, fr, fg, fb);
    for (unsigned y = min_y; y < max_y; y++) {
        uint32_t *drow = dst + (size_t)y * dst_stride_px;
        const uint8_t *mrow = mask + (size_t)y * mask_stride;
        for (unsigned x = min_x; x < max_x; x++) {
            uint32_t a = mrow[x];
            if (!a) continue;
            if (!full_ea) a = (a * ea_scale) >> 8;
            if (!a) continue;
            if (a == 255u) {
                drow[x] = opaque_fg;
            } else {
                drow[x] = cpu_blend_over_premul_srgb(cpu_premul_srgb_argb((uint8_t)a, fr, fg, fb), drow[x]);
            }
        }
    }
}

void
cpu_blit_mono_over_linear(
    uint32_t *dst, unsigned dst_stride_px,
    const uint8_t *mask, unsigned mask_stride,
    unsigned min_x, unsigned max_x, unsigned min_y, unsigned max_y,
    uint8_t fr, uint8_t fg, uint8_t fb, float effective_alpha) {
    if (min_x >= max_x || min_y >= max_y || effective_alpha <= 0.002f) return;
    const uint32_t ea_scale = (uint32_t)(effective_alpha * 256.0f + 0.5f);
    const bool full_ea = ea_scale >= 256u;
    const uint32_t opaque_fg = cpu_pack_argb(255, fr, fg, fb);
    for (unsigned y = min_y; y < max_y; y++) {
        uint32_t *drow = dst + (size_t)y * dst_stride_px;
        const uint8_t *mrow = mask + (size_t)y * mask_stride;
        for (unsigned x = min_x; x < max_x; x++) {
            uint32_t a = mrow[x];
            if (!a) continue;
            if (!full_ea) a = (a * ea_scale) >> 8;
            if (!a) continue;
            if (a == 255u) {
                drow[x] = opaque_fg;
            } else {
                drow[x] = cpu_blend_straight_over_linear(fr, fg, fb, (uint8_t)a, drow[x]);
            }
        }
    }
}
