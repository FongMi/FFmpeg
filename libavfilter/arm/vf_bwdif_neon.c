/*
 * BobWeaver Deinterlacing Filter DSP functions
 * Copyright (C) 2016 Thomas Mundt <loudmax@yahoo.de>
 *
 * Based on YADIF (Yet Another Deinterlacing Filter)
 * Copyright (C) 2006-2011 Michael Niedermayer <michaelni@gmx.at>
 *               2010      James Darnley <james.darnley@gmail.com>
 *
 * With use of Weston 3 Field Deinterlacing Filter algorithm
 * Copyright (C) 2012 British Broadcasting Corporation, All Rights Reserved
 * Author of de-interlace algorithm: Jim Easterbrook for BBC R&D
 * Based on the process described by Martin Weston for BBC R&D
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <arm_neon.h>

#include "libavfilter/bwdifdsp.h"

typedef struct BWDIFLine8 {
    int16x8_t center, near_above, near_below, far_above, far_below;
    int16x8_t above, below, third_above, third_below;
} BWDIFLine8;

static inline int16x8_t widen(uint8x8_t pixels)
{
    return vreinterpretq_s16_u16(vmovl_u8(pixels));
}

static inline int16x8_t load_sum(const uint8_t *a, const uint8_t *b)
{
    return vreinterpretq_s16_u16(vaddl_u8(vld1_u8(a), vld1_u8(b)));
}

static inline int16x8_t distance(int16x8_t a, int16x8_t b)
{
    return vabdq_s16(a, b);
}

static inline int16x4_t interpolate(int16x4_t center, int16x4_t near,
                                    int16x4_t far, int16x4_t around,
                                    int16x4_t distant, uint16x4_t temporal)
{
    int32x4_t spatial = vmull_n_s16(around, 5077);
    spatial = vmlsl_n_s16(spatial, distant, 981);
    int32x4_t high = vmull_n_s16(center, 5570);
    high = vmlsl_n_s16(high, near, 3801);
    high = vmlal_n_s16(high, far, 1016);
    int32x4_t mixed = vshrq_n_s32(high, 2);
    mixed = vmlal_n_s16(mixed, around, 4309);
    mixed = vmlsl_n_s16(mixed, distant, 213);
    return vbsl_s16(temporal, vshrn_n_s32(mixed, 13), vshrn_n_s32(spatial, 13));
}

static inline uint8x8_t filter_pixels(const BWDIFLine8 *rows, int16x8_t limit,
                                      int16x8_t temporal)
{
    const int16x8_t zero = vdupq_n_s16(0);
    const int16x8_t center = vshrq_n_s16(rows->center, 1);
    const int16x8_t b = vsubq_s16(vshrq_n_s16(rows->near_above, 1), rows->above);
    const int16x8_t f = vsubq_s16(vshrq_n_s16(rows->near_below, 1), rows->below);
    const int16x8_t dc = vsubq_s16(center, rows->above);
    const int16x8_t de = vsubq_s16(center, rows->below);
    const int16x8_t upper = vmaxq_s16(vmaxq_s16(dc, de), vminq_s16(b, f));
    const int16x8_t lower = vminq_s16(vminq_s16(dc, de), vmaxq_s16(b, f));
    const int16x8_t bound = vmaxq_s16(limit, vmaxq_s16(lower, vnegq_s16(upper)));
    const int16x8_t near = vaddq_s16(rows->near_above, rows->near_below);
    const int16x8_t far = vaddq_s16(rows->far_above, rows->far_below);
    const int16x8_t around = vaddq_s16(rows->above, rows->below);
    const int16x8_t distant = vaddq_s16(rows->third_above, rows->third_below);
    const uint16x8_t mixed = vcgtq_s16(distance(rows->above, rows->below), temporal);
    const int16x8_t value = vcombine_s16(
        interpolate(vget_low_s16(rows->center), vget_low_s16(near), vget_low_s16(far),
                    vget_low_s16(around), vget_low_s16(distant), vget_low_u16(mixed)),
        interpolate(vget_high_s16(rows->center), vget_high_s16(near), vget_high_s16(far),
                    vget_high_s16(around), vget_high_s16(distant), vget_high_u16(mixed)));
    const int16x8_t limited = vminq_s16(vaddq_s16(center, bound),
                                        vmaxq_s16(vsubq_s16(center, bound), value));
    return vqmovun_s16(vbslq_s16(vceqq_s16(limit, zero), center, limited));
}

void ff_bwdif_filter_line_arm_neon(void *dst_base, const void *prev_base, const void *cur_base,
                                  const void *next_base, int w, int prefs, int mrefs,
                                  int prefs2, int mrefs2, int prefs3, int mrefs3,
                                  int prefs4, int mrefs4, int parity, int clip_max)
{
    uint8_t *dst = dst_base;
    const uint8_t *prev = prev_base;
    const uint8_t *cur = cur_base;
    const uint8_t *next = next_base;
    const uint8_t *prev2 = parity ? prev : cur;
    const uint8_t *next2 = parity ? cur : next;
    int x = 0;

    if (clip_max == 255) {
        for (; x + 8 <= w; x += 8) {
            const uint8x8_t p = vld1_u8(prev2 + x);
            const uint8x8_t n = vld1_u8(next2 + x);
            const uint8x8_t c = vld1_u8(cur + mrefs + x);
            const uint8x8_t e = vld1_u8(cur + prefs + x);
            const uint8x8_t temporal = vabd_u8(p, n);
            const uint8x8_t prev_diff = vhadd_u8(vabd_u8(vld1_u8(prev + mrefs + x), c),
                                                vabd_u8(vld1_u8(prev + prefs + x), e));
            const uint8x8_t next_diff = vhadd_u8(vabd_u8(vld1_u8(next + mrefs + x), c),
                                                vabd_u8(vld1_u8(next + prefs + x), e));
            const uint8x8_t limit = vmax_u8(vshr_n_u8(temporal, 1), vmax_u8(prev_diff, next_diff));
            if (!vget_lane_u64(vreinterpret_u64_u8(limit), 0)) {
                vst1_u8(dst + x, vhadd_u8(p, n));
                continue;
            }

            const BWDIFLine8 rows = {
                .center = vreinterpretq_s16_u16(vaddl_u8(p, n)),
                .near_above = load_sum(prev2 + mrefs2 + x, next2 + mrefs2 + x),
                .near_below = load_sum(prev2 + prefs2 + x, next2 + prefs2 + x),
                .far_above = load_sum(prev2 + mrefs4 + x, next2 + mrefs4 + x),
                .far_below = load_sum(prev2 + prefs4 + x, next2 + prefs4 + x),
                .above = widen(c),
                .below = widen(e),
                .third_above = widen(vld1_u8(cur + mrefs3 + x)),
                .third_below = widen(vld1_u8(cur + prefs3 + x)),
            };
            vst1_u8(dst + x, filter_pixels(&rows, widen(limit), widen(temporal)));
        }
    }
    if (x < w)
        ff_bwdif_filter_line_c(dst + x, prev + x, cur + x, next + x, w - x,
                               prefs, mrefs, prefs2, mrefs2, prefs3, mrefs3,
                               prefs4, mrefs4, parity, clip_max);
}
