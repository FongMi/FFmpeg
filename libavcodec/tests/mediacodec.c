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

#include <limits.h>
#include <string.h>

#include "libavutil/avassert.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavcodec/codec_internal.h"
#include "libavcodec/internal.h"
#include "libavcodec/mediacodecdec_common.h"

typedef struct TestCodec {
    FFAMediaCodec api;
    uint8_t buffer[3];
    int queued;
    int released;
    int64_t output_timeout;
} TestCodec;

static ssize_t dequeue_input(FFAMediaCodec *codec, int64_t timeout)
{
    return -1;
}

static int try_again(FFAMediaCodec *codec, ssize_t index)
{
    return index == -1;
}

static int no_output_event(FFAMediaCodec *codec, ssize_t index)
{
    return 0;
}

static ssize_t no_output(FFAMediaCodec *codec, FFAMediaCodecBufferInfo *info,
                         int64_t timeout)
{
    TestCodec *test = (TestCodec *)codec;
    test->output_timeout = timeout;
    return -1;
}

static uint8_t *get_input(FFAMediaCodec *codec, size_t index, size_t *size)
{
    TestCodec *test = (TestCodec *)codec;

    *size = sizeof(test->buffer);
    return test->buffer;
}

static int partial_frame(FFAMediaCodec *codec)
{
    return 8;
}

static int queue_input(FFAMediaCodec *codec, size_t index, off_t offset,
                       size_t size, uint64_t pts, uint32_t flags)
{
    TestCodec *test = (TestCodec *)codec;

    av_assert0(!offset && size == 3 && pts == 42);
    av_assert0(flags == (test->queued ? 0 : partial_frame(codec)));
    av_assert0(!memcmp(test->buffer, test->queued ? "def" : "abc", size));
    test->queued++;
    return 0;
}

static int flush(FFAMediaCodec *codec)
{
    TestCodec *test = (TestCodec *)codec;

    test->queued = 0;
    return 0;
}

static int queue_frame_input(FFAMediaCodec *codec, size_t index, off_t offset,
                             size_t size, uint64_t pts, uint32_t flags)
{
    TestCodec *test = (TestCodec *)codec;

    av_assert0(!offset && size == 3 && pts == 42 && !flags);
    av_assert0(!memcmp(test->buffer, "abc", size));
    return 0;
}

static ssize_t dequeue_output(FFAMediaCodec *codec, FFAMediaCodecBufferInfo *info,
                              int64_t timeout)
{
    *info = (FFAMediaCodecBufferInfo) { .size = 3, .presentationTimeUs = 42 };
    return 0;
}

static int no_output_flag(FFAMediaCodec *codec)
{
    return 0;
}

static int release_output(FFAMediaCodec *codec, size_t index, int render)
{
    TestCodec *test = (TestCodec *)codec;

    av_assert0(index == 0 && !render);
    test->released++;
    return 0;
}

static void check_dovi_output(bool fel, bool submitted, bool has_rpu,
                              int expected)
{
    static const FFCodec output_codec = {
        .p.type = AVMEDIA_TYPE_VIDEO,
    };
    TestCodec test = { .api = {
        .dequeueOutputBuffer      = dequeue_output,
        .getBufferFlagEndOfStream = no_output_flag,
        .getBufferFlagKeyFrame    = no_output_flag,
        .releaseOutputBuffer      = release_output,
        .getInputBuffer           = get_input,
        .queueInputBuffer         = queue_frame_input,
    } };
    MediaCodecDecContext s = {
        .codec = &test.api,
        .surface = (void *)&test,
        .refcount = 1,
        .require_dovi_mapping = true,
        .dovi_fel = fel,
    };
    AVPacket frame_props = { .pts = AV_NOPTS_VALUE };
    AVCodecInternal internal = { .last_pkt_props = &frame_props };
    AVCodecContext avctx = {
        .codec = &output_codec.p,
        .internal = &internal,
        .codec_type = AVMEDIA_TYPE_VIDEO,
        .pix_fmt = AV_PIX_FMT_MEDIACODEC,
    };
    uint8_t data[] = "abc";
    AVPacket pkt = { .data = data, .size = 3, .pts = 42 };
    AVFrame *frame = av_frame_alloc();

    av_assert0(frame && !ff_mutex_init(&s.output_mutex, NULL));
    if (submitted) {
        frame->chroma_location = AVCHROMA_LOC_LEFT;
        if (has_rpu)
            av_assert0(av_frame_new_side_data(frame, AV_FRAME_DATA_DOVI_METADATA, 1));
        av_assert0(ff_mediacodec_dec_send(&avctx, &s, &pkt, frame, false) == 3);
        av_frame_unref(frame);
    }

    av_assert0(ff_mediacodec_dec_receive(&avctx, &s, frame, false) == expected);
    if (!expected) {
        av_assert0(frame->pts == 42 && frame->chroma_location == AVCHROMA_LOC_LEFT);
        av_assert0(!!av_frame_get_side_data(frame, AV_FRAME_DATA_DOVI_METADATA) == has_rpu);
    }
    av_frame_free(&frame);
    av_assert0(test.released == 1 && !s.packet_props_count);
    ff_mutex_destroy(&s.output_mutex);
}

static void check_decoder_options(const char *driver, const char *component)
{
    const AVCodec *codec = avcodec_find_decoder_by_name(driver);
    AVCodecContext *ctx;
    uint8_t *name = NULL;
    int64_t mode;

    if (!codec)
        return;

    ctx = avcodec_alloc_context3(codec);
    av_assert0(ctx);
    av_assert0(!av_opt_get(ctx, "codec_name", AV_OPT_SEARCH_CHILDREN, &name));
    av_assert0(!name || !*name);
    av_freep(&name);
    av_assert0(!av_opt_set(ctx, "codec_name", component, AV_OPT_SEARCH_CHILDREN));
    av_assert0(!av_opt_get(ctx, "codec_name", AV_OPT_SEARCH_CHILDREN, &name));
    av_assert0(name && !strcmp((const char *)name, component));
    av_freep(&name);
    av_assert0(!av_opt_get(ctx, "codec_component", AV_OPT_SEARCH_CHILDREN, &name));
    av_assert0(!name || !*name);
    av_assert0(av_opt_set(ctx, "codec_component", component,
                          AV_OPT_SEARCH_CHILDREN) == AVERROR(EINVAL));
    av_free(name);
    av_assert0(!av_opt_get_int(ctx, "codec_mode", AV_OPT_SEARCH_CHILDREN, &mode));
    av_assert0(mode == FF_MEDIACODEC_MODE_AUTO);
    av_assert0(!av_opt_set(ctx, "codec_mode", "hardware", AV_OPT_SEARCH_CHILDREN));
    av_assert0(!av_opt_get_int(ctx, "codec_mode", AV_OPT_SEARCH_CHILDREN, &mode));
    av_assert0(mode == FF_MEDIACODEC_MODE_HARDWARE);
    av_assert0(!av_opt_set(ctx, "codec_mode", "software", AV_OPT_SEARCH_CHILDREN));
    av_assert0(!av_opt_get_int(ctx, "codec_mode", AV_OPT_SEARCH_CHILDREN, &mode));
    av_assert0(mode == FF_MEDIACODEC_MODE_SOFTWARE);
    avcodec_free_context(&ctx);
}

static void check_decoder_class(void)
{
    av_assert0(ff_mediacodec_get_decoder_class("OMX.google.h264.decoder", 0, 0) ==
               FF_MEDIACODEC_MODE_SOFTWARE);
    av_assert0(ff_mediacodec_get_decoder_class("c2.android.aac.decoder", 0, 0) ==
               FF_MEDIACODEC_MODE_SOFTWARE);
    av_assert0(ff_mediacodec_get_decoder_class("c2.google.avc.decoder", 0, 0) ==
               FF_MEDIACODEC_MODE_SOFTWARE);
    av_assert0(ff_mediacodec_get_decoder_class("OMX.vendor.h264.decoder", 0, 0) ==
               FF_MEDIACODEC_MODE_AUTO);
    av_assert0(ff_mediacodec_get_decoder_class("OMX.vendor.h264.decoder", 0, 1) ==
               FF_MEDIACODEC_MODE_SOFTWARE);
    av_assert0(ff_mediacodec_get_decoder_class("OMX.google.h264.decoder", 1, 0) ==
               FF_MEDIACODEC_MODE_HARDWARE);
}

static void check_audio_stall(void)
{
    TestCodec test = { .api = {
        .getInputBuffer            = get_input,
        .queueInputBuffer          = queue_frame_input,
        .dequeueOutputBuffer      = no_output,
        .infoTryAgainLater         = try_again,
        .infoOutputFormatChanged  = no_output_event,
        .infoOutputBuffersChanged = no_output_event,
        .flush                    = flush,
    } };
    MediaCodecDecContext s = { .codec = &test.api };
    AVCodecContext avctx = { .codec_type = AVMEDIA_TYPE_AUDIO };
    AVFrame *frame = av_frame_alloc();
    uint8_t data[] = "abc";
    AVPacket pkt = { .data = data, .size = 3, .pts = 42 };

    av_assert0(frame && !ff_mutex_init(&s.output_mutex, NULL));
    av_assert0(ff_mediacodec_dec_receive(&avctx, &s, frame, true) == AVERROR(EAGAIN));
    av_assert0(test.output_timeout > 0);
    for (int i = 1; i <= MEDIACODEC_MAX_PACKET_PROPS; i++) {
        s.current_input_buffer = 0;
        av_assert0(ff_mediacodec_dec_send(&avctx, &s, &pkt, NULL, false) == pkt.size);
        if (i < MEDIACODEC_MAX_PACKET_PROPS) {
            av_assert0(ff_mediacodec_dec_receive(&avctx, &s, frame, false) == AVERROR(EAGAIN));
            av_assert0(!test.output_timeout);
        }
    }
    av_assert0(ff_mediacodec_dec_receive(&avctx, &s, frame, false) == AVERROR(ETIMEDOUT));
    av_assert0(test.output_timeout > 0);
    av_assert0(ff_mediacodec_dec_flush(&avctx, &s) == 1);
    av_assert0(ff_mediacodec_dec_receive(&avctx, &s, frame, false) == AVERROR(EAGAIN));
    av_assert0(!test.output_timeout);
    av_frame_free(&frame);
    ff_mutex_destroy(&s.output_mutex);
}

int main(void)
{
    TestCodec test = { .api = {
        .dequeueInputBuffer        = dequeue_input,
        .infoTryAgainLater         = try_again,
        .getInputBuffer            = get_input,
        .getBufferFlagPartialFrame = partial_frame,
        .queueInputBuffer          = queue_input,
        .flush                     = flush,
    } };
    MediaCodecDecContext s = { .codec = &test.api };
    AVCodecContext avctx = { 0 };
    uint8_t data[] = "abcdef";
    AVPacket pkt = { .data = data, .size = 6, .pts = 42 };
    int ret;

    av_assert0(!ff_mutex_init(&s.output_mutex, NULL));
    pkt.opaque_ref = av_buffer_alloc(1);
    av_assert0(pkt.opaque_ref);

    /* A failed allocation must leave the entire packet available for retry. */
    av_max_alloc(1);
    ret = ff_mediacodec_dec_send(&avctx, &s, &pkt, NULL, false);
    av_max_alloc(INT_MAX);
    av_assert0(ret == AVERROR(ENOMEM) && !test.queued && !s.packet_props_count);

    for (int i = 0; i < 2; i++) {
        s.current_input_buffer = 0;
        ret = ff_mediacodec_dec_send(&avctx, &s, &pkt, NULL, false);
        av_assert0(ret == 3 && test.queued == 1 && !s.packet_props_count);
        av_assert0(av_buffer_get_ref_count(pkt.opaque_ref) == 2);
        if (i) {
            /* Completing a partial frame must not allocate or copy properties again. */
            pkt.data += ret;
            pkt.size -= ret;
            s.current_input_buffer = 0;
            av_max_alloc(1);
            ret = ff_mediacodec_dec_send(&avctx, &s, &pkt, NULL, false);
            av_max_alloc(INT_MAX);
            av_assert0(ret == 3 && test.queued == 2 && s.packet_props_count == 1);
        }
        av_assert0(ff_mediacodec_dec_flush(&avctx, &s) == 1);
        av_assert0(!s.packet_props_count && av_buffer_get_ref_count(pkt.opaque_ref) == 1);
    }

    av_packet_unref(&pkt);
    ff_mutex_destroy(&s.output_mutex);

    check_decoder_options("aac_mediacodec", "c2.android.aac.decoder");
    check_decoder_options("h264_mediacodec", "c2.android.avc.decoder");
    check_decoder_class();
    check_audio_stall();

    check_dovi_output(true,  true,  false, 0);
    check_dovi_output(true,  true,  true,  0);
    check_dovi_output(true,  false, false, AVERROR_INVALIDDATA);
    check_dovi_output(false, true,  false, AVERROR_INVALIDDATA);
    check_dovi_output(false, true,  true,  0);
    return 0;
}
