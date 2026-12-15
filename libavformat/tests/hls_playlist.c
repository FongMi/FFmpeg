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

#define ff_hls_ad_probe test_hls_ad_probe
#include "libavformat/hls.c"

static int check_playlist(const char *line, int position,
                          int allow_repeated, int valid_cue)
{
    AVFormatContext *format = avformat_alloc_context();
    HLSContext hls = { .ctx = format };
    FFIOContext io;
    char *manifest = av_asprintf(
        "#EXTM3U\n"
        "#EXT-X-TARGETDURATION:4\n"
        "%s\n"
        "#EXTINF:4,\n"
        "before.ts\n"
        "#EXT-X-DISCONTINUITY\n"
        "#EXTINF:4,\n"
        "%s\n"
        "ad.ts\n"
        "#EXT-X-DISCONTINUITY\n"
        "#EXTINF:4,\n"
        "after.ts\n"
        "#EXT-X-ENDLIST\n"
        "%s\n", position == 0 ? line : "",
                  position == 1 ? line : "",
                  position == 2 ? line : "");
    int ret = 1;

    if (!format || !manifest)
        goto end;
    format->priv_data = &hls;
    ffio_init_read_context(&io, (const uint8_t *)manifest, strlen(manifest));
    if (parse_playlist(&hls, "http://test.invalid/index.m3u8", NULL, &io.pub) < 0)
        goto end;
    if (hls.n_playlists != 1 || !hls.playlists[0]->finished ||
        hls.playlists[0]->n_segments != 3 || format->duration != 12000000 ||
        !hls.playlists[0]->segments[1]->discontinuity ||
        !hls.playlists[0]->segments[2]->discontinuity ||
        hls.playlists[0]->allow_repeated_ad_blocks != allow_repeated ||
        hls.playlists[0]->valid_cue != valid_cue) {
        fprintf(stderr, "HLS comment/tag handling mismatch: '%s'\n", line);
        goto end;
    }
    ret = 0;

end:
    free_playlist_list(&hls);
    free_variant_list(&hls);
    free_rendition_list(&hls);
    if (format)
        format->priv_data = NULL;
    avformat_free_context(format);
    av_free(manifest);
    return ret;
}

static int check_ad_timeline(void)
{
    static const char manifest[] =
        "#EXTM3U\n"
        "#EXT-X-TARGETDURATION:4\n"
        "#EXTINF:4.100000,first\n"
        "before.ts\n"
        "#EXT-X-CUE-OUT:4\n"
        "#EXTINF:4,\n"
        "ad.ts\n"
        "#EXT-X-CUE-IN\n"
        "#EXTINF:4,\n"
        "after.ts\n"
        "#EXT-X-ENDLIST\n";
    AVFormatContext *format = avformat_alloc_context();
    HLSContext hls = { .class = (AVClass *)&hls_class, .ctx = format, .hls_adblock = 1 };
    FFIOContext io;
    uint8_t *timeline = NULL;
    int ret = 1;

    if (!format)
        return ret;
    format->priv_data = &hls;
    ffio_init_read_context(&io, (const uint8_t *)manifest, strlen(manifest));
    if (parse_playlist(&hls, "http://test.invalid/vod.m3u8", NULL, &io.pub) < 0)
        goto end;
    publish_ad_timeline(&hls);
    if (!hls.hls_ad_timeline || strcmp(hls.hls_ad_timeline, "12100000"))
        goto end;
    apply_ad_detection(&hls);
    publish_ad_timeline(&hls);
    if (format->duration != 8100000 ||
        av_opt_get(&hls, "hls_ad_timeline", 0, &timeline) < 0 || !timeline ||
        strcmp((char *)timeline, "12100000;4100000:8100000") ||
        av_opt_set(&hls, "hls_ad_timeline", "1", 0) >= 0)
        goto end;
    ret = 0;

end:
    free_playlist_list(&hls);
    free_variant_list(&hls);
    free_rendition_list(&hls);
    format->priv_data = NULL;
    avformat_free_context(format);
    av_free(hls.hls_ad_timeline);
    av_free(timeline);
    return ret;
}

static int check_segment_keys(void)
{
    const AVInputFormat mov = { .name = "mov,mp4" };
    const AVInputFormat ts  = { .name = "mpegts" };
    char keys[] = "01=02:03=04";
    HLSContext hls = { .decryption_keys = keys };
    const AVDictionaryEntry *entry;
    AVDictionary *opts = NULL;
    int ret = 1;

    if (set_segment_options(&hls, &ts, &opts) < 0 || opts ||
        set_segment_options(&hls, &mov, &opts) < 0)
        goto end;
    entry = av_dict_get(opts, "decryption_keys", NULL, 0);
    if (!entry || strcmp(entry->value, hls.decryption_keys))
        goto end;

    av_dict_free(&opts);
    if (av_dict_set(&hls.seg_format_opts, "decryption_keys", "05=06", 0) < 0 ||
        set_segment_options(&hls, &mov, &opts) < 0)
        goto end;
    entry = av_dict_get(opts, "decryption_keys", NULL, 0);
    ret = !entry || strcmp(entry->value, "05=06");

end:
    av_dict_free(&opts);
    av_dict_free(&hls.seg_format_opts);
    return ret;
}

static int check_padded_probe(void)
{
    static const char playlist[] = "#EXTM3U\n#EXT-X-TARGETDURATION:4\n#EXTINF:4,\nseg.ts\n";
    uint8_t buf[2048 + sizeof(playlist) + AVPROBE_PADDING_SIZE] = { 0 };
    AVProbeData pd = { .filename = "", .buf = buf, .buf_size = 2048,
                       .mime_type = "application/vnd.apple.mpegurl" };
    int score = AVPROBE_SCORE_RETRY;

    /* A first probe may end before the playlist header. */
    for (int i = 0; i < pd.buf_size; i += 4)
        memcpy(buf + i, "\t \r\n", 4);
    if (av_probe_input_format2(&pd, 1, &score))
        return 1;
    memcpy(buf + pd.buf_size, playlist, sizeof(playlist));
    pd.buf_size += sizeof(playlist) - 1;
    return av_probe_input_format2(&pd, 1, &score) != av_find_input_format("hls");
}

static int read_header_byte(void *opaque, uint8_t *buf, int size)
{
    const char **p = opaque;

    if (!**p)
        return AVERROR_EXIT;
    *buf = *(*p)++;
    return 1;
}

static int check_header_io(void)
{
    const char *p = "\xef\xbb\xbf \n#EXTM3U\n#EXT";
    uint8_t buf[1];
    FFIOContext io;

    ffio_init_context(&io, buf, sizeof(buf), 0, &p, read_header_byte, NULL, NULL);
    if (read_playlist_header(&io.pub) < 0 || avio_r8(&io.pub) != '#')
        return 1;
    p = "\xef\xbb";
    ffio_init_context(&io, buf, sizeof(buf), 0, &p, read_header_byte, NULL, NULL);
    return read_playlist_header(&io.pub) != AVERROR_EXIT;
}

static int check_header(const char *header, int padding, int valid)
{
    static const char body[] = "\r\n#EXT-X-TARGETDURATION:4\n"
                               "#EXTINF:4,\nseg.ts\n#EXT-X-ENDLIST\n";
    uint8_t buf[MAX_HEADER_PADDING + sizeof(body) + AVPROBE_PADDING_SIZE + 32] = { 0 };
    AVProbeData pd = { .filename = "https://test.invalid/list.m3u8", .buf = buf };
    AVFormatContext *format = avformat_alloc_context();
    HLSContext hls = { .ctx = format };
    FFIOContext io;
    int ret = 1;

    if (!format)
        return 1;
    format->priv_data = &hls;
    memset(buf, ' ', padding);
    pd.buf_size = padding + snprintf((char *)buf + padding, sizeof(buf) - padding,
                                     "%s%s", header, body);
    if (!!hls_probe(&pd) != valid)
        goto end;
    pd.filename = "https://test.invalid/video.mp4";
    if (hls_probe(&pd))
        goto end;
    pd.mime_type = "application/vnd.apple.mpegurl";
    if (!!hls_probe(&pd) != valid)
        goto end;
    ffio_init_read_context(&io, buf, pd.buf_size);
    ret = parse_playlist(&hls, pd.filename, NULL, &io.pub);
    if (valid)
        ret = ret < 0 || hls.n_playlists != 1 || hls.playlists[0]->n_segments != 1 ||
              strcmp(hls.playlists[0]->segments[0]->url, "https://test.invalid/seg.ts");
    else
        ret = ret != AVERROR_INVALIDDATA;

end:
    free_playlist_list(&hls);
    free_variant_list(&hls);
    free_rendition_list(&hls);
    format->priv_data = NULL;
    avformat_free_context(format);
    return ret;
}

static int check_live_playlist(void)
{
    static const char manifest[] =
        "#EXTM3U\n"
        "#EXT-X-TARGETDURATION:4\n"
        "#EXT-X-MEDIA-SEQUENCE:100\n"
        "#EXTINF:4,\n"
        "segment.ts\n";
    AVFormatContext *format = avformat_alloc_context();
    HLSContext hls = { .ctx = format };
    FFIOContext io;
    int ret = 1;

    if (!format)
        return ret;
    format->priv_data = &hls;
    ffio_init_read_context(&io, (const uint8_t *)manifest, strlen(manifest));
    if (parse_playlist(&hls, "http://test.invalid/live.m3u8", NULL, &io.pub) < 0)
        goto end;
    if (!(format->ctx_flags & AVFMTCTX_LIVE_STATUS_KNOWN) ||
        !(format->ctx_flags & AVFMTCTX_LIVE) ||
        (format->ctx_flags & AVFMTCTX_UNSEEKABLE))
        goto end;
    ret = 0;

end:
    free_playlist_list(&hls);
    free_variant_list(&hls);
    free_rendition_list(&hls);
    format->priv_data = NULL;
    avformat_free_context(format);
    return ret;
}

static int check_byte_ranges(void)
{
    struct segment segments[6] = {0};
    struct segment *entries[6];
    struct segment init = { .url_offset = 8, .size = 4 };
    struct playlist pls = {
        .start_seq_no = 100, .cur_seq_no = 100,
        .n_segments = 6, .segments = entries,
    };

    for (int i = 0; i < 6; i++) {
        entries[i] = &segments[i];
        segments[i].url = "http://test.invalid/segments.ts";
        segments[i].url_offset = 128 + 4 * i;
        segments[i].size = 4;
        segments[i].key_type = KEY_NONE;
    }
    if (range_end(&pls, entries[0]) != 152 ||
        range_end(&pls, entries[1]) != 152 ||
        !segment_continues(entries[0], entries[1], 136) ||
        segment_continues(entries[0], entries[1], 135))
        return 1;
    segments[1].ad_removed = segments[2].ad_removed = 1;
    segments[5].ad_removed = 1;
    if (next_segment(&pls) != entries[3] ||
        range_end(&pls, entries[0]) != 132 ||
        range_end(&pls, entries[3]) != 148 ||
        range_end(&pls, &init) != 12)
        return 1;
    pls.cur_seq_no = 103;
    if (range_end(&pls, entries[3]) != 148 ||
        !segment_continues(entries[3], entries[4], 148) ||
        segment_continues(entries[3], NULL, 148))
        return 1;
    segments[4].key_type = KEY_AES_128;
    if (segment_continues(entries[3], entries[4], 148) ||
        range_end(&pls, entries[3]) != 144)
        return 1;
    segments[4].key_type = KEY_NONE;
    segments[4].init_section = &init;
    if (segment_continues(entries[3], entries[4], 148))
        return 1;
    segments[4].init_section = NULL;
    segments[4].url = "http://test.invalid/other.ts";
    if (segment_continues(entries[3], entries[4], 148))
        return 1;
    return 0;
}

static int check_external_opening(void)
{
    static const char manifest[] =
        "#EXTM3U\n#EXT-X-TARGETDURATION:3\n#EXT-X-KEY:METHOD=NONE\n"
        "#EXTINF:3,\n/other/hls/0.ts\n"
        "#EXTINF:3,\n/other/hls/1.ts\n"
        "#EXT-X-DISCONTINUITY\n"
        "#EXTINF:3,\n2.ts\n#EXTINF:3,\n3.ts\n#EXTINF:3,\n4.ts\n"
        "#EXT-X-DISCONTINUITY\n#EXT-X-ENDLIST\n";
    AVFormatContext *format = avformat_alloc_context();
    HLSContext hls = { .ctx = format, .cur_timestamp = AV_NOPTS_VALUE };
    FFIOContext io;
    struct playlist *pls;
    int ret = 1;

    if (!format)
        return 1;
    format->priv_data = &hls;
    ffio_init_read_context(&io, (const uint8_t *)manifest, strlen(manifest));
    if (parse_playlist(&hls, "https://test.invalid/movie/hls/index.m3u8", NULL, &io.pub) < 0 ||
        hls.n_playlists != 1 || format->duration != 15000000)
        goto end;
    pls = hls.playlists[0];
    /* Disabled means the original playlist and first request are preserved. */
    apply_ad_detection(&hls);
    if (pls->segments[0]->ad_removed || next_segment(pls) != pls->segments[1])
        goto end;
    hls.hls_adblock = 1;
    apply_ad_detection(&hls);
    pls->cur_seq_no = select_cur_seq_no(&hls, pls);
    /* read_header reserves the first nonremoved segment before opening TS I/O. */
    while (pls->cur_seq_no < pls->start_seq_no + pls->n_segments &&
           pls->segments[pls->cur_seq_no - pls->start_seq_no]->ad_removed)
        pls->cur_seq_no++;
    if (format->duration != 9000000 ||
        pls->cur_seq_no != pls->start_seq_no + 2 ||
        !pls->segments[0]->ad_removed || !pls->segments[1]->ad_removed ||
        pls->segments[2]->ad_removed || next_segment(pls) != pls->segments[3])
        goto end;
    ret = 0;
end:
    free_playlist_list(&hls);
    free_variant_list(&hls);
    free_rendition_list(&hls);
    format->priv_data = NULL;
    avformat_free_context(format);
    return ret;
}

#if HAVE_THREADS
int test_hls_ad_probe(const char *url, const AVDictionary *avio_opts,
                      const AVIOInterruptCB *interrupt_callback,
                      const char *protocol_whitelist, const char *protocol_blacklist,
                      int64_t timeout_us, int max_bytes, int *bytes_read,
                      FFHLSAdProbeResult *result, uint8_t **segment_data)
{
    *bytes_read = max_bytes;
    return AVERROR_INVALIDDATA;
}

static int check_ad_probe_budget(void)
{
    struct segment segment = { .size = -1 };
    struct segment *entries[] = { &segment, &segment, &segment, &segment };
    struct playlist pls = { .segments = entries, .n_segments = 4 };
    AVFormatContext *format = avformat_alloc_context();
    HLSContext hls = { .ctx = format };
    FFHLSAdProbeResult results[4] = { 0 };
    uint8_t measurements[4] = { 0 };
    const int indices[] = { 0, 1, 2, 3 };
    int64_t bytes = AD_PROBE_MAX_TOTAL_BYTES - 2 * HLS_AD_PROBE_MAX_READ - 188;
    int probes = 0, ret;

    if (!format)
        return 1;
    /* Two parallel failures and a short final read exhaust the budget. */
    ret = ad_probe_measure_batch(&hls, &pls, results, measurements, NULL,
                                 indices, FF_ARRAY_ELEMS(indices), &probes, &bytes,
                                 (FFHLSAdCandidate){ 0 });
    avformat_free_context(format);
    return ret || probes != 3 || bytes != AD_PROBE_MAX_TOTAL_BYTES;
}

static int check_probed_segments(void)
{
    struct segment segments[6] = { 0 };
    struct playlist pls = { 0 };
    struct playlist *playlists[] = { &pls };
    HLSContext hls = { .playlists = playlists, .ad_probe_started = 1 };
    AVIOContext *input = NULL;
    uint8_t buf[188];
    int ret = 1;

    if (ff_mutex_init(&hls.ad_probe_mutex, NULL))
        return 1;
    for (int i = 5; i >= 1; i--) {
        AdProbeTask task = {
            .index = i, .segment = &segments[i],
            .data = av_malloc(sizeof(buf)), .bytes_read = sizeof(buf),
        };
        if (!task.data)
            goto end;
        memset(task.data, i, sizeof(buf));
        ad_probe_store(&hls, &task);
    }
    /* Keep the four closest entries. Segment identity, not the URL, owns the bytes. */
    input = take_probed_segment(&hls, &segments[5]);
    if (input)
        goto end;
    for (int i = 1; i <= 4; i++) {
        input = take_probed_segment(&hls, &segments[i]);
        if (!input || avio_read(input, buf, sizeof(buf)) != sizeof(buf) ||
            buf[0] != i || buf[sizeof(buf) - 1] != i ||
            avio_read(input, buf, 1) != AVERROR_EOF)
            goto end;
        close_segment_input(&pls, &input);
        input = take_probed_segment(&hls, &segments[i]);
        if (input)
            goto end;
    }
    ret = 0;
end:
    close_segment_input(&pls, &input);
    for (int i = 0; i < FF_ARRAY_ELEMS(hls.probed_segments); i++)
        av_free(hls.probed_segments[i].data);
    ff_mutex_destroy(&hls.ad_probe_mutex);
    return ret;
}

static int check_ad_frontier(void)
{
    struct segment segments[6] = {0};
    struct segment *entries[6];
    struct playlist pls = {
        .start_seq_no = 100, .cur_seq_no = 100,
        .n_segments = 6, .segments = entries, .finished = 1,
    };
    struct playlist *playlists[] = { &pls };
    AVFormatContext *format = avformat_alloc_context();
    HLSContext hls = {
        .ctx = format, .first_timestamp = 0, .playlists = playlists,
        .n_playlists = 1, .ad_probe_started = 1, .hls_adblock = 1,
    };
    uint8_t confirmed[6] = {0}, covered[6] = {0};
    int ret = 1;

    if (!format)
        return 1;
    if (ff_mutex_init(&hls.ad_probe_mutex, NULL))
        goto end;
    if (ff_cond_init(&hls.ad_probe_wakeup, NULL)) {
        ff_mutex_destroy(&hls.ad_probe_mutex);
        goto end;
    }
    hls.ad_probe_confirmed = confirmed;
    for (int i = 0; i < 6; i++) {
        entries[i] = &segments[i];
        segments[i].duration = 4000000;
    }
    format->duration = 24000000;
    publish_ad_timeline(&hls);
    if (!hls.hls_ad_timeline || strcmp(hls.hls_ad_timeline, "24000000"))
        goto destroy;
    /* Even a manually supplied leading confirmation is rejected. */
    ad_probe_publish(&hls, covered, 0, 3, 0);
    if (covered[0] || confirmed[0])
        goto destroy;
    ad_probe_publish(&hls, covered, 1, 3, 0);
    if (!covered[1] || !confirmed[1])
        goto destroy;
    /* Playback may advance between confirmation and application. */
    pls.cur_seq_no = 101;
    apply_probed_ads(&hls);
    if (segments[0].ad_removed || segments[1].ad_removed ||
        segments[2].ad_removed || format->duration != 24000000 ||
        pls.has_discontinuity || !hls.hls_ad_timeline ||
        strcmp(hls.hls_ad_timeline, "24000000"))
        goto destroy;
    /* Backward seeks cannot make selected prefixes removable again. */
    pls.cur_seq_no = 100;
    memset(covered, 0, sizeof(covered));
    ad_probe_publish(&hls, covered, 1, 3, 0);
    apply_probed_ads(&hls);
    if (covered[1] || segments[1].ad_removed || segments[2].ad_removed ||
        format->duration != 24000000)
        goto destroy;
    /* Interior windows remain atomic when playback enters their range. */
    memset(covered, 0, sizeof(covered));
    ad_probe_publish(&hls, covered, 3, 5, 0);
    if (!covered[3])
        goto destroy;
    pls.cur_seq_no = 103;
    apply_probed_ads(&hls);
    if (segments[3].ad_removed || segments[4].ad_removed ||
        format->duration != 24000000)
        goto destroy;
    /* A future interior window is still removed once, including after backward seeks. */
    memset(covered, 0, sizeof(covered));
    ad_probe_publish(&hls, covered, 4, 5, 0);
    apply_probed_ads(&hls);
    if (!segments[4].ad_removed || segments[5].ad_removed ||
        format->duration != 20000000 || !pls.has_discontinuity ||
        !hls.hls_ad_timeline ||
        strcmp(hls.hls_ad_timeline, "24000000;16000000:20000000"))
        goto destroy;
    memset(covered, 0, sizeof(covered));
    pls.cur_seq_no = 100;
    ad_probe_publish(&hls, covered, 4, 5, 0);
    apply_probed_ads(&hls);
    if (format->duration != 20000000)
        goto destroy;
    /* Results can arrive out of order before the next read. Keep the gap. */
    memset(covered, 0, sizeof(covered));
    segments[4].ad_removed = 0;
    format->duration = 24000000;
    hls.ad_probe_frontier = 1;
    ad_probe_publish(&hls, covered, 4, 5, 0);
    ad_probe_publish(&hls, covered, 1, 3, 0);
    apply_probed_ads(&hls);
    if (!segments[1].ad_removed || !segments[2].ad_removed || segments[3].ad_removed ||
        !segments[4].ad_removed || hls.ad_probe_pending.end ||
        format->duration != 12000000 || !hls.hls_ad_timeline ||
        strcmp(hls.hls_ad_timeline, "24000000;4000000:12000000;16000000:20000000"))
        goto destroy;
    ret = 0;
destroy:
    av_free(hls.hls_ad_timeline);
    ff_cond_destroy(&hls.ad_probe_wakeup);
    ff_mutex_destroy(&hls.ad_probe_mutex);
end:
    avformat_free_context(format);
    return ret;
}
#endif

struct timestamp_test_input {
    const int64_t *timestamps;
    int64_t pts_offset;
    int index;
};

static int read_timestamp_test_packet(AVFormatContext *format, AVPacket *pkt)
{
    struct timestamp_test_input *input = format->opaque;
    int ret;

    if (input->timestamps[input->index] == AV_NOPTS_VALUE)
        return AVERROR_EOF;
    ret = av_new_packet(pkt, 1);
    if (ret < 0)
        return ret;
    pkt->data[0] = input->index;
    pkt->dts = input->timestamps[input->index++];
    pkt->pts = pkt->dts + input->pts_offset;
    pkt->duration = format->streams[0]->time_base.den;
    pkt->flags = AV_PKT_FLAG_KEY;
    return 0;
}

static int check_timestamp_mapping(int seek, int discontinuity)
{
    static const FFInputFormat input = {
        .p.name      = "hls-timestamp-test",
        .p.flags     = AVFMT_NOFILE,
        .read_packet = read_timestamp_test_packet,
    };
    static const int64_t seek_timestamps[] = {
        500000, 1500000, 2500000, AV_NOPTS_VALUE
    };
    static const int64_t precise_timestamps[] = {
        5000001, 15000002, 25000003, AV_NOPTS_VALUE
    };
    struct timestamp_test_input source = {
        .timestamps = seek ? seek_timestamps : precise_timestamps,
        .pts_offset = 125000,
    };
    struct segment before = { .duration = 5 * AV_TIME_BASE };
    struct segment after = { .duration = 5 * AV_TIME_BASE, .discontinuity = discontinuity };
    struct segment *segments[] = { &before, &after };
    struct playlist pls = {
        .segments          = segments,
        .n_segments        = FF_ARRAY_ELEMS(segments),
        .target_duration   = 5 * AV_TIME_BASE,
        .has_discontinuity = discontinuity,
        .finished          = 1,
        .needed            = 1,
        .seek_timestamp    = AV_NOPTS_VALUE,
        .ts_offset         = seek ? 0 : AV_NOPTS_VALUE,
    };
    struct playlist *playlists[] = { &pls };
    HLSContext hls = {
        .playlists       = playlists,
        .n_playlists     = FF_ARRAY_ELEMS(playlists),
        .first_timestamp = seek ? AV_TIME_BASE : AV_NOPTS_VALUE,
    };
    AVFormatContext *format = avformat_alloc_context();
    AVStream *stream, *substream;
    AVPacket *pkt = av_packet_alloc();
    AVProgram *program;
    const AVRational time_base = { 1, seek ? AV_TIME_BASE : 10000000 };
    const int64_t offset = seek ? 5500000 : 0;
    int ret = 1;

    if (!format || !pkt)
        goto end;
    pls.parent = hls.ctx = format;
    format->priv_data = &hls;
    format->duration = 10 * AV_TIME_BASE;
    ff_hls_timestamp_init(&pls.timestamp_state);
    pls.pkt = av_packet_alloc();
    if (!pls.pkt || avformat_open_input(&pls.ctx, NULL, &input.p, NULL) < 0)
        goto end;
    pls.ctx->opaque = &source;
    pls.ctx->flags |= AVFMT_FLAG_NOFILLIN;
    stream = avformat_new_stream(format, NULL);
    substream = avformat_new_stream(pls.ctx, NULL);
    program = av_new_program(format, 0);
    if (!stream || !substream || !program)
        goto end;
    av_program_add_stream_index(format, program->id, stream->index);
    stream->time_base = substream->time_base = time_base;
    stream->codecpar->codec_type = substream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    stream->codecpar->codec_id = substream->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
    pls.main_streams = format->streams;
    pls.n_main_streams = 1;

    if (seek &&
        (hls_read_seek(format, stream->index, 6500000, AVSEEK_FLAG_ANY) < 0 ||
         !hls.first_timestamp_locked || pls.cur_seq_no != 1))
        goto end;

    for (int i = seek != 0; source.timestamps[i] != AV_NOPTS_VALUE; i++) {
        int64_t expected_dts = source.timestamps[i] + offset;

        if (hls_read_packet(format, pkt) < 0 || pkt->size != 1 ||
            pkt->data[0] != i || pkt->dts != expected_dts ||
            pkt->pts != expected_dts + source.pts_offset)
            goto end;
        av_packet_unref(pkt);
    }
    ret = 0;

end:
    av_freep(&pls.stream_timestamp_states);
    avformat_close_input(&pls.ctx);
    av_packet_free(&pls.pkt);
    av_packet_free(&pkt);
    if (format)
        format->priv_data = NULL;
    avformat_free_context(format);
    return ret;
}

static int check_image_wrapped_mpegts(void)
{
    static const uint8_t prefix[] = {
        0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a,
        0, 0, 0, 1, 'I', 'D', 'A', 'T', 0, 0, 0, 0, 0,
    };
    static const uint8_t iend[] = {
        0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xae, 0x42, 0x60, 0x82,
    };
    enum {
        CHUNK_OFFSET = sizeof(prefix),
        TS_OFFSET = CHUNK_OFFSET + 9,
        PACKET_SIZE = 188,
        PACKET_SYNC = 0x47,
    };
    uint8_t buf[TS_OFFSET + 3 * PACKET_SIZE] = { 0 };
    AVIOContext pb = { .buffer = buf, .buf_end = buf + sizeof(buf) };

    memcpy(buf, prefix, sizeof(prefix));
    AV_WB32(buf + CHUNK_OFFSET, 1 + 4 * PACKET_SIZE);
    memcpy(buf + CHUNK_OFFSET + 4, "roUd", 4);
    for (int i = 0; i < 3; i++)
        buf[TS_OFFSET + i * PACKET_SIZE] = PACKET_SYNC;

    if (!probe_image_wrapped_mpegts(&pb, "png_pipe"))
        return 1;

    pb.buf_end = buf + TS_OFFSET + 2 * PACKET_SIZE;
    if (probe_image_wrapped_mpegts(&pb, "png_pipe"))
        return 1;
    pb.buf_end = buf + sizeof(buf);

    memmove(buf + TS_OFFSET + 1, buf + TS_OFFSET, 3 * PACKET_SIZE - 1);
    buf[TS_OFFSET] = 0;
    if (probe_image_wrapped_mpegts(&pb, "png_pipe"))
        return 1;
    memmove(buf + TS_OFFSET, buf + TS_OFFSET + 1, 3 * PACKET_SIZE - 1);

    buf[TS_OFFSET - 1] = 1;
    if (probe_image_wrapped_mpegts(&pb, "png_pipe"))
        return 1;
    buf[TS_OFFSET - 1] = 0;

    AV_WB32(buf + CHUNK_OFFSET, 1 + 2 * PACKET_SIZE);
    if (probe_image_wrapped_mpegts(&pb, "png_pipe"))
        return 1;
    AV_WB32(buf + CHUNK_OFFSET, 1 + 4 * PACKET_SIZE);

    buf[CHUNK_OFFSET + 4] = 'x';
    if (probe_image_wrapped_mpegts(&pb, "png_pipe"))
        return 1;

    memset(buf + CHUNK_OFFSET, 0, sizeof(buf) - CHUNK_OFFSET);
    memcpy(buf + CHUNK_OFFSET, iend, sizeof(iend));
    for (int i = 0; i < 3; i++)
        buf[CHUNK_OFFSET + sizeof(iend) + i * PACKET_SIZE] = PACKET_SYNC;

    return !probe_image_wrapped_mpegts(&pb, "png_pipe");
}

int main(void)
{
    static const struct {
        const char *line;
        int allow_repeated;
        int valid_cue;
    } cases[] = {
        { "",                             1, 1 },
        { "#",                            1, 1 },
        { "# ordinary comment",           1, 1 },
        { "# ppvod-ad-injected v1",        1, 1 },
        { "# comment with #EXT text",     1, 1 },
        { "#ext-lowercase-comment",       1, 1 },
        { "#EXT-X-VERSION:3",             1, 1 },
        { "#EXT-X-INDEPENDENT-SEGMENTS",  1, 1 },
        { "#EXT-X-UNKNOWN:1",             0, 1 },
        { "#EXT-X-SKIP:SKIPPED-SEGMENTS=1", 0, 0 },
    };

    if (check_segment_keys()) {
        fprintf(stderr, "HLS segment decryption options mismatch\n");
        return 1;
    }
    if (check_image_wrapped_mpegts()) {
        fprintf(stderr, "HLS PNG MPEG-TS recognition mismatch\n");
        return 1;
    }
    if (check_padded_probe() || check_header_io() ||
        check_header("#EXTM3U", 0, 1) ||
        check_header("\xef\xbb\xbf#EXTM3U", 0, 1) ||
        check_header("\xef\xbb\xbf \t\r\n#EXTM3U", 0, 1) ||
        check_header("#EXTM3U \t", MAX_HEADER_PADDING, 1) ||
        check_header("#EXTM3U", MAX_HEADER_PADDING + 1, 0) ||
        check_header("#EXTM3U8", 0, 0) ||
        check_header("\xef\xbb#EXTM3U", 0, 0) ||
        check_header("not a playlist\n#EXTM3U", 0, 0)) {
        fprintf(stderr, "HLS header recognition mismatch\n");
        return 1;
    }
    if (check_ad_timeline()) {
        fprintf(stderr, "HLS exported ad timeline mismatch\n");
        return 1;
    }
    if (check_live_playlist()) {
        fprintf(stderr, "HLS live playlist state mismatch\n");
        return 1;
    }
    if (check_timestamp_mapping(1, 1)) {
        fprintf(stderr, "HLS timestamp mapping after seek mismatch\n");
        return 1;
    }
    if (check_timestamp_mapping(0, 0) || check_timestamp_mapping(0, 1)) {
        fprintf(stderr, "HLS packet timestamps changed during continuous playback\n");
        return 1;
    }
    if (check_byte_ranges()) {
        fprintf(stderr, "HLS byte-range/ad-boundary mismatch\n");
        return 1;
    }
    if (check_external_opening()) {
        fprintf(stderr, "HLS external opening startup mismatch\n");
        return 1;
    }
#if HAVE_THREADS
    if (check_ad_probe_budget()) {
        fprintf(stderr, "HLS ad probe byte budget mismatch\n");
        return 1;
    }
    if (check_probed_segments()) {
        fprintf(stderr, "HLS probe buffer handoff mismatch\n");
        return 1;
    }
    if (check_ad_frontier()) {
        fprintf(stderr, "HLS interior-ad frontier mismatch\n");
        return 1;
    }
#endif
    for (int i = 0; i < FF_ARRAY_ELEMS(cases); i++)
        for (int position = 0; position < 3; position++)
            if (check_playlist(cases[i].line, position,
                               cases[i].allow_repeated, cases[i].valid_cue))
                return 1;
    return 0;
}
