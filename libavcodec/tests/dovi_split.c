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

#include <string.h>

#include "libavutil/avassert.h"
#include "libavutil/opt.h"
#include "libavcodec/bsf.h"
#include "libavcodec/defs.h"
#include "libavcodec/hevc/hevc.h"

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
