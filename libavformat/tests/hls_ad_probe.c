/*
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

#include <stdio.h>

#define ffurl_open_whitelist test_open_whitelist
#define ffurl_closep test_closep
#define ff_http_get_range_end test_get_range_end
#define ff_hls_ad_probe test_hls_ad_probe
#define ff_hls_ad_peek_pts test_hls_ad_peek_pts
#define av_gettime_relative test_gettime_relative
#include "libavformat/hls_ad_probe.c"

static int open_calls;
static int remaining;
static int64_t test_time_us;
static uint64_t range_end;

uint64_t test_get_range_end(const URLContext *h)
{
    return range_end;
}

int64_t test_gettime_relative(void)
{
    return test_time_us;
}

static int test_canceled(void *opaque)
{
    return *(int *)opaque;
}

static int read_segment(URLContext *h, uint8_t *buf, int size)
{
    if (!remaining)
        return AVERROR(EIO);
    size = FFMIN(size, remaining);
    memset(buf, 0, size);
    remaining -= size;
    return size;
}

int test_open_whitelist(URLContext **s, const char *url, int flags,
                        const AVIOInterruptCB *int_cb, AVDictionary **options,
                        const char *whitelist, const char *blacklist,
                        URLContext *parent)
{
    static const URLProtocol protocol = { .url_read = read_segment };
    static URLContext input = { .prot = &protocol, .flags = AVIO_FLAG_READ };

    open_calls++;
    *s = &input;
    return 0;
}

int test_closep(URLContext **s)
{
    *s = NULL;
    return 0;
}

static int check_prefix_range(uint64_t end, int expected_ret, int expected_bytes)
{
    int ret, bytes_read;
    int64_t pts;

    remaining = 2 * HLS_AD_PREFIX_BYTES;
    range_end = end;
    ret = test_hls_ad_peek_pts("http://test.invalid/segment.ts", NULL, NULL,
                                NULL, NULL, INT64_MAX, &bytes_read, &pts);
    return ret != expected_ret || bytes_read != expected_bytes ||
           remaining != 2 * HLS_AD_PREFIX_BYTES - expected_bytes || pts != AV_NOPTS_VALUE;
}

static int check_prefix(void)
{
    uint8_t packet[TS_PACKET_SIZE] = {
        0x47, 0x41, 0, 0x30, 1, 0,
        0, 0, 1, 0xe0, 0, 0, 0x80, 0x80, 5,
        0x21, 0, 5, 0xbf, 0x21,
    };

    if (first_video_pts(packet, sizeof(packet)) != 1000000 ||
        first_video_pts(packet, sizeof(packet) - 1) != AV_NOPTS_VALUE)
        return 1;
    packet[19] &= ~1;
    if (first_video_pts(packet, sizeof(packet)) != AV_NOPTS_VALUE)
        return 1;
    packet[4] = 255;
    if (first_video_pts(packet, sizeof(packet)) != AV_NOPTS_VALUE)
        return 1;
#if CONFIG_HTTP_PROTOCOL || CONFIG_HTTPS_PROTOCOL
    if (check_prefix_range(0, AVERROR(ENOSYS), 0) ||
        check_prefix_range(HLS_AD_PREFIX_BYTES + 1, AVERROR(ENOSYS), 0) ||
        check_prefix_range(TS_PACKET_SIZE, AVERROR_INVALIDDATA, TS_PACKET_SIZE))
        return 1;
#endif
    return check_prefix_range(HLS_AD_PREFIX_BYTES, AVERROR_INVALIDDATA, HLS_AD_PREFIX_BYTES);
}

int main(void)
{
    AVDictionary *options = NULL;
    FFHLSAdProbeResult result = { 0 };
    uint8_t *data = NULL;
    char *value;
    int ret, bytes_read;
    int canceled = 0;
    AVIOInterruptCB outer = {test_canceled, &canceled};
    HLSAdProbeInterrupt interrupt = {&outer, 10 * AV_TIME_BASE, 0};
    int64_t pts[] = {1400000, 1440000, 1480000, 1520000, 1560000, 1600000};
    FFHLSAdTiming timing = probe_timing(pts, FF_ARRAY_ELEMS(pts), 0);

    for (int i = 0; i < 4; i++) {
        test_time_us += 6 * AV_TIME_BASE;
        if (probe_interrupted(&interrupt))
            return 1;
        interrupt.last_progress_us = test_time_us;
    }
    test_time_us += 10 * AV_TIME_BASE;
    if (!probe_interrupted(&interrupt))
        return 1;
    interrupt.last_progress_us = test_time_us;
    canceled = 1;
    if (!probe_interrupted(&interrupt))
        return 1;

    ret = test_hls_ad_probe("http://test.invalid/segment.ts", NULL, NULL,
                            NULL, NULL, 0, HLS_AD_PROBE_MAX_READ, &bytes_read, &result, NULL);
    if (ret != AVERROR(EINVAL) || open_calls || bytes_read)
        return 1;

    if (timing.first_pts != 1400000 || timing.last_pts != 1600000 ||
        timing.min_sample_duration != 40000 || timing.max_sample_duration != 40000 ||
        probe_timing(pts, 5, 0).min_sample_duration)
        return 1;
    pts[3] += 2000;
    if (probe_timing(pts, FF_ARRAY_ELEMS(pts), 0).min_sample_duration)
        return 1;
    timing = probe_timing(pts, FF_ARRAY_ELEMS(pts), 1);
    if (timing.min_sample_duration != 38000 || timing.max_sample_duration != 42000)
        return 1;
    pts[3] = pts[2];
    if (probe_timing(pts, FF_ARRAY_ELEMS(pts), 0).min_sample_duration ||
        probe_timing(pts, FF_ARRAY_ELEMS(pts), 1).min_sample_duration)
        return 1;
    pts[2] = 1520000;
    pts[3] = 1480000;
    if (probe_timing(pts, FF_ARRAY_ELEMS(pts), 0).min_sample_duration ||
        probe_timing(pts, FF_ARRAY_ELEMS(pts), 1).min_sample_duration)
        return 1;
    pts[2] = 1480000;
    pts[3] = 1520000;
    for (unsigned int i = 0; i < FF_ARRAY_ELEMS(pts); i++)
        pts[i] -= 1500000;
    timing = probe_timing(pts, FF_ARRAY_ELEMS(pts), 0);
    if (timing.first_pts != -100000 || timing.last_pts != 100000 ||
        timing.min_sample_duration != 40000 || timing.max_sample_duration != 40000)
        return 1;
    pts[3] += 40000;
    pts[4] += 40000;
    pts[5] += 40000;
    timing = probe_timing(pts, FF_ARRAY_ELEMS(pts), 1);
    if (timing.first_pts != -100000 || timing.last_pts != 140000 ||
        timing.min_sample_duration != 40000 || timing.max_sample_duration != 80000 ||
        probe_timing(pts, FF_ARRAY_ELEMS(pts), 0).min_sample_duration ||
        probe_timing(pts, 5, 1).min_sample_duration)
        return 1;

    value = av_malloc(12 * 1024 * 1024);
    if (!value)
        return 1;
    memset(value, 'x', 12 * 1024 * 1024 - 1);
    value[12 * 1024 * 1024 - 1] = 0;
    ret = av_dict_set(&options, "headers", value, AV_DICT_DONT_STRDUP_VAL);
    if (ret < 0)
        return 1;

    /* Initial probe allocations fit; duplicating this header does not. */
    av_max_alloc(10 * 1024 * 1024);
    ret = test_hls_ad_probe("http://test.invalid/segment.ts", options, NULL,
                            NULL, NULL, INT64_MAX, HLS_AD_PROBE_MAX_READ,
                            &bytes_read, &result, NULL);
    av_max_alloc(SIZE_MAX);
    av_dict_free(&options);

    if (ret != AVERROR(ENOMEM) || open_calls || bytes_read) {
        fprintf(stderr, "HLS probe ignored option-copy failure: ret=%d, opens=%d\n",
                ret, open_calls);
        return 1;
    }

    remaining = 200;
    ret = test_hls_ad_probe("http://test.invalid/segment.ts", NULL, NULL,
                            NULL, NULL, INT64_MAX, 188, &bytes_read, &result, &data);
    if (ret != AVERROR_INVALIDDATA || bytes_read != 188 || remaining != 12 || data ||
        result.has_content_fingerprint)
        return 1;

    ret = test_hls_ad_probe("http://test.invalid/segment.ts", NULL, NULL,
                            NULL, NULL, INT64_MAX, 188, &bytes_read, &result, &data);
    if (ret != AVERROR(EIO) || bytes_read != 12 || remaining || data)
        return 1;
    return check_prefix();
}
