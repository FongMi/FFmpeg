/*
 * HLS ad break detection from parsed media-playlist metadata.
 * Copyright (c) 2026 FongMi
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
 */
#ifndef AVFORMAT_HLS_AD_DETECT_H
#define AVFORMAT_HLS_AD_DETECT_H

#include <stdint.h>

#define HLS_AD_MAX_SEGMENTS 30
#define HLS_AD_TIMESTAMP_TOLERANCE_US 1000
#define HLS_AD_PTS_WRAP_US 95443717689LL

typedef struct FFHLSAdSegment {
    const char *url;
    const char *key;
    const char *init_url;
    int64_t duration;
    int64_t offset;
    int64_t size;
    uint8_t iv[16];
    int key_type;
    int discontinuity;
    int cue_ad;
} FFHLSAdSegment;

typedef struct FFHLSAdTiming {
    /* Original unwrapped presentation timestamps, in microseconds. */
    int64_t first_pts;
    int64_t last_pts;
    /* Observed intervals; equal for a regularly spaced sequence of samples. */
    double min_sample_duration;
    double max_sample_duration;
} FFHLSAdTiming;

typedef struct FFHLSAdProbeResult {
    int64_t size;
    double frame_rate;
    double frame_rate_margin;
    int width;
    int height;
    uint8_t content_fingerprint[32];
    int has_content_fingerprint;
    FFHLSAdTiming video_timing;
    FFHLSAdTiming audio_timing;
} FFHLSAdProbeResult;

typedef struct FFHLSAdCandidate {
    int first;
    int end;
} FFHLSAdCandidate;

/* Returns interior blocks in playback order, shortest first within each adjacent group. */
int ff_hls_ad_find_candidates(const FFHLSAdSegment *segments, int count,
                              FFHLSAdCandidate *candidates);

/* Returns removable segments; playlist_url also enables the external-prefix heuristic. */
int ff_hls_ad_detect(const FFHLSAdSegment *segments, int count,
                     int has_cue, int valid_cue, int allow_repeated_blocks,
                     const char *playlist_url, uint8_t *remove);

/* Rejects candidates before measuring their interior segments. */
int ff_hls_ad_candidate_start(const FFHLSAdSegment *segments,
                              const FFHLSAdProbeResult *results,
                              int count, int first);
int ff_hls_ad_candidate_boundaries(const FFHLSAdSegment *segments,
                                   const FFHLSAdProbeResult *results,
                                   int count, int first, int end);

/* Confirms a bounded interior block against its retained neighbors. */
int ff_hls_ad_confirm_window(const FFHLSAdSegment *segments,
                             const FFHLSAdProbeResult *results,
                             int count, int first, int end);

/* Confirms an inserted block when the original audio and video clocks resume. */
int ff_hls_ad_timeline_boundaries(const FFHLSAdSegment *segments,
                                 const FFHLSAdProbeResult *results,
                                 int count, int first, int end);
int ff_hls_ad_confirm_timeline_window(const FFHLSAdSegment *segments,
                                     const FFHLSAdProbeResult *results,
                                     int count, int first, int end);

/* The prefix test is only a hint. Confirm both tracks before removing unmarked media. */
int ff_hls_ad_pts_jump(int64_t pts, int64_t expected);
int ff_hls_ad_insertion_boundaries(const FFHLSAdSegment *segments,
                                   const FFHLSAdProbeResult *results,
                                   int count, int first, int end);
int ff_hls_ad_confirm_insertion(const FFHLSAdSegment *segments,
                                const FFHLSAdProbeResult *results,
                                int count, int first, int end);

/* Confirms two complete discontinuity blocks contain identical media. */
int ff_hls_ad_same_content(const FFHLSAdSegment *segments,
                           const FFHLSAdProbeResult *results, int count,
                           int first, int end, int other_first, int other_end);

#endif
