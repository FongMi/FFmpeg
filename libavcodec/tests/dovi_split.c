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

#include <stdbool.h>
#include <string.h>

#include "libavutil/avassert.h"
#include "libavutil/opt.h"
#include "libavcodec/bsf.h"
#include "libavcodec/defs.h"
#include "libavcodec/hevc/hevc.h"
#include "libavutil/mem.h"

/* A 128x64 Main 10 enhancement configuration with VPS, SPS and PPS. */
static const uint8_t enhancement_hvcc[] = {
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x03, 0xa0,
    0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x02, 0x20,
    0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x1e, 0x95, 0x98, 0x09, 0xa1, 0x00, 0x01, 0x00, 0x2a, 0x42, 0x01, 0x01,
    0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00,
    0x03, 0x00, 0x1e, 0xa0, 0x10, 0x20, 0x41, 0x36, 0x59, 0x59, 0xa4, 0x93,
    0x2b, 0xc0, 0x5a, 0x02, 0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03,
    0x00, 0x02, 0x10, 0xa2, 0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc1, 0x72,
    0xb4, 0x22, 0x40,
};

static void test_el_config(const AVBitStreamFilter *filter, bool hvce)
{
    AVBSFContext *bsf = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVPacketSideData *side_data;
    uint8_t *packet_config;
    const uint8_t au[] = {
        0, 0, 0, 5, HEVC_NAL_UNSPEC63 << 1, 1, HEVC_NAL_IDR_W_RADL << 1, 1, 0x80,
    };

    av_assert0(pkt);
    av_assert0(av_bsf_alloc(filter, &bsf) == 0);
    bsf->par_in->codec_type = AVMEDIA_TYPE_VIDEO;
    bsf->par_in->codec_id = AV_CODEC_ID_HEVC;
    bsf->par_in->width = 3840;
    bsf->par_in->height = 2160;
    bsf->par_in->extradata = av_mallocz(23 + AV_INPUT_BUFFER_PADDING_SIZE);
    av_assert0(bsf->par_in->extradata);
    bsf->par_in->extradata_size = 23;
    bsf->par_in->extradata[0] = 1;
    bsf->par_in->extradata[21] = 3;
    if (hvce) {
        side_data = av_packet_side_data_new(&bsf->par_in->coded_side_data,
                                           &bsf->par_in->nb_coded_side_data,
                                           AV_PKT_DATA_HEVC_CONF,
                                           sizeof(enhancement_hvcc), 0);
        av_assert0(side_data);
        memcpy(side_data->data, enhancement_hvcc, sizeof(enhancement_hvcc));
    }
    av_assert0(av_opt_set(bsf->priv_data, "mode", "el", 0) == 0);
    av_assert0(av_bsf_init(bsf) == 0);
    av_assert0(bsf->par_out->width == (hvce ? 128 : 0));
    av_assert0(bsf->par_out->height == (hvce ? 64 : 0));
    av_assert0(bsf->par_out->extradata_size == (hvce ? sizeof(enhancement_hvcc) : 0));
    if (hvce)
        av_assert0(!memcmp(bsf->par_out->extradata, enhancement_hvcc,
                           sizeof(enhancement_hvcc)));
    else
        av_assert0(!bsf->par_out->extradata);

    av_assert0(av_new_packet(pkt, sizeof(au)) == 0);
    memcpy(pkt->data, au, sizeof(au));
    packet_config = av_packet_new_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, 23);
    av_assert0(packet_config);
    memcpy(packet_config, bsf->par_in->extradata, 23);
    av_assert0(av_bsf_send_packet(bsf, pkt) == 0);
    av_assert0(av_bsf_receive_packet(bsf, pkt) == 0);
    av_assert0(pkt->size == 7 && pkt->data[3] == (hvce ? 3 : 1));
    av_assert0(pkt->data[4] == HEVC_NAL_IDR_W_RADL << 1);
    av_assert0(!av_packet_get_side_data(pkt, AV_PKT_DATA_NEW_EXTRADATA, NULL));

    av_bsf_free(&bsf);
    av_packet_free(&pkt);
}

static void test_rpu_only(const AVBitStreamFilter *filter)
{
    static const uint8_t length_prefixed[] = {
        0, 3, HEVC_NAL_TRAIL_R << 1, 1, 0x80,
        0, 3, HEVC_NAL_UNSPEC62 << 1, 1, 0x80,
    };
    static const uint8_t rpu[] = { 0, 0, 0, 1, HEVC_NAL_UNSPEC62 << 1, 1, 0x80 };
    AVBSFContext *bsf = NULL;
    AVPacket *pkt = av_packet_alloc();

    av_assert0(pkt && av_bsf_alloc(filter, &bsf) == 0);
    bsf->par_in->codec_type = AVMEDIA_TYPE_VIDEO;
    bsf->par_in->codec_id = AV_CODEC_ID_HEVC;
    bsf->par_in->extradata = av_mallocz(23 + AV_INPUT_BUFFER_PADDING_SIZE);
    av_assert0(bsf->par_in->extradata);
    bsf->par_in->extradata_size = 23;
    bsf->par_in->extradata[0] = 1;
    bsf->par_in->extradata[21] = 1;
    av_assert0(av_opt_set(bsf->priv_data, "mode", "rpu", 0) == 0);
    av_assert0(av_bsf_init(bsf) == 0 && !bsf->par_out->extradata);

    av_assert0(av_new_packet(pkt, sizeof(length_prefixed)) == 0);
    memcpy(pkt->data, length_prefixed, pkt->size);
    pkt->pts = 624;
    pkt->flags = AV_PKT_FLAG_KEY;
    av_assert0(av_bsf_send_packet(bsf, pkt) == 0);
    av_assert0(av_bsf_receive_packet(bsf, pkt) == 0);
    av_assert0(pkt->pts == 624 && !(pkt->flags & AV_PKT_FLAG_KEY));
    av_assert0(pkt->size == sizeof(rpu) && !memcmp(pkt->data, rpu, sizeof(rpu)));
    av_packet_unref(pkt);

    av_assert0(av_new_packet(pkt, 5) == 0);
    memcpy(pkt->data, length_prefixed, pkt->size);
    av_assert0(av_bsf_send_packet(bsf, pkt) == 0);
    av_assert0(av_bsf_receive_packet(bsf, pkt) == AVERROR(EAGAIN));

    av_bsf_free(&bsf);
    av_packet_free(&pkt);
}

int main(void)
{
    const AVBitStreamFilter *filter = av_bsf_get_by_name("dovi_split");
    AVBSFContext *bsf = NULL;
    AVPacket *pkt = av_packet_alloc();
    uint8_t au[] = {
        0, 0, 0, 1, HEVC_NAL_CRA_NUT << 1, 1, 0x80,
        0, 0, 1, HEVC_NAL_UNSPEC63 << 1, 1, HEVC_NAL_PPS << 1, 1, 0x80,
        0, 0, 1, HEVC_NAL_UNSPEC63 << 1, 1, HEVC_NAL_TRAIL_R << 1, 1, 0x80,
        0, 0, 1, HEVC_NAL_UNSPEC62 << 1, 1, 0x80,
    };
    const size_t el_vcl = 20;

    av_assert0(pkt && filter);
    test_el_config(filter, false);
    test_el_config(filter, true);
    test_rpu_only(filter);
    av_assert0(av_bsf_alloc(filter, &bsf) == 0);
    bsf->par_in->codec_type = AVMEDIA_TYPE_VIDEO;
    bsf->par_in->codec_id = AV_CODEC_ID_HEVC;
    av_assert0(av_opt_set(bsf->priv_data, "mode", "el_rpu", 0) == 0);
    av_assert0(av_bsf_init(bsf) == 0);

    for (int i = 0; i < 2; i++) {
        av_assert0(av_new_packet(pkt, sizeof(au)) == 0);
        memcpy(pkt->data, au, sizeof(au));
        pkt->flags = AV_PKT_FLAG_TRUSTED | (i ? 0 : AV_PKT_FLAG_KEY);
        pkt->pts = pkt->dts = 100 + i;
        av_assert0(av_bsf_send_packet(bsf, pkt) == 0);
        av_assert0(av_bsf_receive_packet(bsf, pkt) == 0);
        av_assert0(pkt->flags == (AV_PKT_FLAG_TRUSTED | (i ? AV_PKT_FLAG_KEY : 0)));
        av_assert0(pkt->pts == 100 + i && pkt->dts == 100 + i);
        av_assert0(pkt->size == 21 && pkt->data[11] == au[el_vcl]);
        av_packet_unref(pkt);
        av_bsf_flush(bsf);

        au[4] = HEVC_NAL_TRAIL_R << 1;
        au[el_vcl] = HEVC_NAL_IDR_W_RADL << 1;
    }

    // An RPU without an EL picture does not start a new decoding sequence.
    av_assert0(av_new_packet(pkt, 6) == 0);
    memcpy(pkt->data, au + sizeof(au) - 6, 6);
    pkt->flags = AV_PKT_FLAG_KEY;
    av_assert0(av_bsf_send_packet(bsf, pkt) == 0);
    av_assert0(av_bsf_receive_packet(bsf, pkt) == 0);
    av_assert0(!(pkt->flags & AV_PKT_FLAG_KEY));

    av_bsf_free(&bsf);
    av_packet_free(&pkt);
    return 0;
}
