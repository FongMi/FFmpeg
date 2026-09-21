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
#include <string.h>

#include "libavutil/error.h"
#include "libavutil/hdr_dynamic_metadata.h"
#include "libavutil/log.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"

#include "libavcodec/av1_parse.h"
#include "libavcodec/bsf.h"
#include "libavcodec/bytestream.h"
#include "libavcodec/dovi_rpu.h"
#include "libavcodec/h2645_parse.h"
#include "libavcodec/hevc/hevc.h"
#include "libavcodec/itut35.h"
#include "libavcodec/sei.h"

// Unregistered user data with a complete payload but no rbsp_trailing_bits.
static const uint8_t opaque_sei[] = {
    0x00, 0x00, 0x00, 0x01, 0x4e, 0x01, 0x05, 0x10,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};

static int init_filter(AVBSFContext **bsf, const char *mode,
                        int profile, int compatibility,
                        enum AVColorTransferCharacteristic transfer)
{
    const AVBitStreamFilter *filter = av_bsf_get_by_name("dovi_rpu");
    AVDOVIDecoderConfigurationRecord *cfg;
    AVPacketSideData *sd;
    int ret;

    if (!filter)
        return AVERROR_BSF_NOT_FOUND;
    ret = av_bsf_alloc(filter, bsf);
    if (ret < 0)
        return ret;
    (*bsf)->par_in->codec_type = AVMEDIA_TYPE_VIDEO;
    (*bsf)->par_in->codec_id = profile == 10 ? AV_CODEC_ID_AV1 : AV_CODEC_ID_HEVC;
    (*bsf)->par_in->color_trc = transfer;
    sd = av_packet_side_data_new(&(*bsf)->par_in->coded_side_data,
                                &(*bsf)->par_in->nb_coded_side_data,
                                AV_PKT_DATA_DOVI_CONF, sizeof(*cfg), 0);
    if (!sd)
        return AVERROR(ENOMEM);
    cfg = (AVDOVIDecoderConfigurationRecord *) sd->data;
    memset(cfg, 0, sizeof(*cfg));
    cfg->dv_version_major = 1;
    cfg->dv_profile = profile;
    cfg->dv_bl_signal_compatibility_id = compatibility;
    cfg->dv_level = 6;
    cfg->rpu_present_flag = cfg->bl_present_flag = 1;
    cfg->el_present_flag = profile != 10;
    ret = av_opt_set((*bsf)->priv_data, "convert", mode, 0);
    if (ret < 0)
        return ret;
    ret = av_opt_set((*bsf)->priv_data, "compression", "none", 0);
    return ret < 0 ? ret : av_bsf_init(*bsf);
}

static int generate_rpu(uint8_t **rpu, int *size, int profile, int disable_residual)
{
    DOVIContext enc = { .enable = 1, .cfg = { .dv_profile = 7 } };
    AVDOVIMetadata *metadata = av_dovi_metadata_alloc(NULL);
    AVDOVIRpuDataHeader *hdr;
    AVDOVIDataMapping *mapping;
    AVDOVIDmData *level1, *level6;
    int ret;

    if (!metadata)
        return AVERROR(ENOMEM);
    hdr = av_dovi_get_header(metadata);
    hdr->rpu_type = 2;
    hdr->rpu_format = 18;
    hdr->vdr_rpu_profile = 1;
    hdr->coef_log2_denom = 23;
    hdr->vdr_rpu_normalized_idc = 1;
    hdr->bl_bit_depth = hdr->el_bit_depth = 10;
    hdr->vdr_bit_depth = 12;
    hdr->el_spatial_resampling_filter_flag = 1;
    hdr->disable_residual_flag = disable_residual;
    mapping = av_dovi_get_mapping(metadata);
    mapping->num_x_partitions = mapping->num_y_partitions = 1;
    mapping->nlq_method_idc = disable_residual ? AV_DOVI_NLQ_NONE : AV_DOVI_NLQ_LINEAR_DZ;
    for (int c = 0; c < 3; c++) {
        AVDOVIReshapingCurve *curve = &mapping->curves[c];

        curve->num_pivots = 2;
        curve->pivots[1] = 1023;
        curve->poly_order[0] = 1;
        curve->poly_coef[0][1] = UINT64_C(1) << hdr->coef_log2_denom;
        mapping->nlq[c].vdr_in_max = UINT64_C(1) << hdr->coef_log2_denom;
    }
    *av_dovi_get_color(metadata) = ff_dovi_color_default;
    metadata->num_ext_blocks = 2;
    level1 = av_dovi_get_ext(metadata, 0);
    level1->level = 1;
    level1->l1 = (AVDOVIDmLevel1) { .min_pq = 300, .avg_pq = 1700, .max_pq = 3000 };
    level6 = av_dovi_get_ext(metadata, 1);
    level6->level = 6;
    level6->l6 = (AVDOVIDmLevel6) { .max_luminance = 1000, .max_cll = 400, .max_fall = 200 };
    if (profile == 8 || profile == 10) {
        ret = av_dovi_metadata_convert_to_p81(metadata);
        if (ret < 0) {
            av_free(metadata);
            return ret;
        }
        enc.cfg.dv_profile = profile;
    }
    ret = ff_dovi_rpu_generate(&enc, metadata,
                               profile == 10 ? FF_DOVI_WRAP_T35 : FF_DOVI_WRAP_NAL,
                               rpu, size);
    ff_dovi_ctx_unref(&enc);
    av_free(metadata);
    return ret;
}

static int check_packet(const uint8_t *rpu, int rpu_size, int expect_error)
{
    static const uint8_t rpu_start[] = { 0, 0, 0, 1, 0x7c, 1 };
    static const uint8_t el[] = { 0, 0, 0, 1, 0x7e, 1, 0x80 };
    DOVIContext dec = { .cfg = { .dv_profile = 8 } };
    H2645Packet nals = { 0 };
    AVBSFContext *bsf = NULL;
    AVPacket *pkt = av_packet_alloc();
    int size = sizeof(opaque_sei) + sizeof(el);
    int ret, offset;

    if (!pkt)
        return AVERROR(ENOMEM);
    if (rpu_size)
        size += sizeof(rpu_start) + rpu_size;
    ret = init_filter(&bsf, "p81", 7, 0, AVCOL_TRC_SMPTE2084);
    if (ret < 0)
        goto done;
    ret = av_new_packet(pkt, size);
    if (ret < 0)
        goto done;
    memcpy(pkt->data, opaque_sei, sizeof(opaque_sei));
    offset = sizeof(opaque_sei);
    if (rpu_size) {
        memcpy(pkt->data + offset, rpu_start, sizeof(rpu_start));
        offset += sizeof(rpu_start);
        memcpy(pkt->data + offset, rpu, rpu_size);
        offset += rpu_size;
    }
    memcpy(pkt->data + offset, el, sizeof(el));
    pkt->pts = 1234;
    pkt->dts = 1200;
    pkt->duration = 41;
    pkt->flags = AV_PKT_FLAG_KEY;
    ret = av_bsf_send_packet(bsf, pkt);
    if (ret < 0)
        goto done;
    ret = av_bsf_receive_packet(bsf, pkt);
    if (expect_error) {
        if (ret != AVERROR_INVALIDDATA) {
            fprintf(stderr, "malformed RPU returned %d\n", ret);
            ret = AVERROR_INVALIDDATA;
        } else {
            ret = 0;
        }
        goto done;
    }
    if (ret < 0)
        goto done;
    if (pkt->pts != 1234 || pkt->dts != 1200 || pkt->duration != 41 ||
        pkt->flags != AV_PKT_FLAG_KEY) {
        fprintf(stderr, "packet properties changed\n");
        ret = AVERROR_INVALIDDATA;
        goto done;
    }
    ret = ff_h2645_packet_split(&nals, pkt->data, pkt->size, NULL, 0,
                                AV_CODEC_ID_HEVC, H2645_FLAG_SMALL_PADDING);
    if (ret < 0)
        goto done;
    if (nals.nb_nals != 1 + !!rpu_size ||
        nals.nals[0].type != HEVC_NAL_SEI_PREFIX ||
        nals.nals[0].size != sizeof(opaque_sei) - 4 ||
        memcmp(nals.nals[0].data, opaque_sei + 4, sizeof(opaque_sei) - 4)) {
        fprintf(stderr, "opaque SEI changed or enhancement layer retained\n");
        ret = AVERROR_INVALIDDATA;
        goto done;
    }
    if (rpu_size) {
        if (nals.nals[1].type != HEVC_NAL_UNSPEC62) {
            ret = AVERROR_INVALIDDATA;
            goto done;
        }
        ret = ff_dovi_rpu_parse(&dec, nals.nals[1].data + 2,
                                 nals.nals[1].size - 2, 0);
        if (ret < 0)
            goto done;
        if (!dec.header.disable_residual_flag ||
            dec.header.el_spatial_resampling_filter_flag ||
            !dec.mapping || dec.mapping->nlq_method_idc != AV_DOVI_NLQ_NONE) {
            fprintf(stderr, "RPU was not converted to profile 8.1\n");
            ret = AVERROR_INVALIDDATA;
            goto done;
        }
    }

done:
    ff_dovi_ctx_unref(&dec);
    ff_h2645_packet_uninit(&nals);
    av_packet_free(&pkt);
    av_bsf_free(&bsf);
    return ret;
}

static int check_p81_recovery(const uint8_t *rpu, int rpu_size)
{
    static const enum {
        VALID, BAD_CRC, BAD_CRC_AFTER_FLUSH, SHORT_RPU, UNKNOWN_TYPE,
        BAD_TERMINATOR, MISSING_TERMINATOR, UNSUPPORTED_FORMAT,
    } cases[] = {
        VALID, BAD_CRC, VALID, BAD_CRC_AFTER_FLUSH, VALID, SHORT_RPU, VALID,
        UNKNOWN_TYPE, VALID, BAD_TERMINATOR, VALID, MISSING_TERMINATOR, VALID,
        UNSUPPORTED_FORMAT, VALID,
    };
    static const uint8_t vcl[] = { 0, 0, 0, 1, 0x26, 1, 0x9b, 0x80 };
    static const uint8_t rpu_nal[] = { 0, 0, 0, 1, 0x7c, 1 };
    AVBSFContext *bsf = NULL;
    AVPacket *pkt = av_packet_alloc();
    int ret;

    if (!pkt)
        return AVERROR(ENOMEM);
    ret = init_filter(&bsf, "p81", 7, 0, AVCOL_TRC_SMPTE2084);
    if (ret < 0)
        goto done;
    for (int i = 0; i < FF_ARRAY_ELEMS(cases); i++) {
        uint8_t *data;
        int size = rpu_size;

        if (cases[i] == BAD_CRC_AFTER_FLUSH)
            av_bsf_flush(bsf);
        if (cases[i] == SHORT_RPU)
            size = 4;
        else if (cases[i] == MISSING_TERMINATOR)
            size--;
        ret = av_new_packet(pkt, sizeof(vcl) + sizeof(rpu_nal) + size);
        if (ret < 0)
            goto done;
        memcpy(pkt->data, vcl, sizeof(vcl));
        memcpy(pkt->data + sizeof(vcl), rpu_nal, sizeof(rpu_nal));
        data = pkt->data + sizeof(vcl) + sizeof(rpu_nal);
        memcpy(data, rpu, size);
        if (cases[i] == BAD_CRC || cases[i] == BAD_CRC_AFTER_FLUSH)
            data[size - 2] ^= 1;
        else if (cases[i] == UNKNOWN_TYPE)
            data[1] ^= 0x80;
        else if (cases[i] == BAD_TERMINATOR)
            data[size - 1] = 0x81;
        else if (cases[i] == UNSUPPORTED_FORMAT)
            data[1] |= 1; // Set bit 9 of rpu_format.
        pkt->pts = i;
        ret = av_bsf_send_packet(bsf, pkt);
        if (ret < 0)
            goto done;
        ret = av_bsf_receive_packet(bsf, pkt);
        if (cases[i] == UNSUPPORTED_FORMAT && ret == AVERROR_PATCHWELCOME)
            continue;
        if (ret < 0)
            goto done;
        if (cases[i] == UNSUPPORTED_FORMAT ||
            pkt->pts != i || pkt->size < sizeof(vcl) ||
            memcmp(pkt->data, vcl, sizeof(vcl)) ||
            (pkt->size > sizeof(vcl)) != (cases[i] == VALID)) {
            fprintf(stderr, "Unexpected profile 8.1 output at picture %d\n", i);
            ret = AVERROR_INVALIDDATA;
            goto done;
        }
        av_packet_unref(pkt);
    }

done:
    av_packet_free(&pkt);
    av_bsf_free(&bsf);
    return ret;
}

static int check_hdr10plus(int profile, int disable_residual, const char *mode)
{
    static const uint8_t vcl[] = { 0, 0, 0, 1, 0x26, 1, 0x9b, 0x80 };
    static const uint8_t rpu_nal[] = { 0, 0, 0, 1, 0x7c, 1 };
    static const uint8_t bad_rpu[] = { 25, 0xff, 0xff, 0xff };
    static const uint8_t el[] = { 0, 0, 0, 1, 0x7e, 1, 0x80 };
    uint8_t native_sei[4 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE + 64] = { 0, 0, 0, 1 };
    uint8_t authored_t35[6 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE];
    int native_size = 0, t35_size = 0, recovering = 0, recovered_again = 0;
    const int recoverable = !strcmp(mode, "recoverable");
    AVDynamicHDRPlus authored = {0};
    AVBSFContext *bsf = NULL;
    AVPacket *pkt = av_packet_alloc();
    H2645Packet nals = { 0 };
    uint8_t *rpu = NULL;
    int rpu_size, ret;

    if (!pkt)
        return AVERROR(ENOMEM);

    ret = generate_rpu(&rpu, &rpu_size, profile, disable_residual);
    if (ret < 0)
        goto done;
    ret = init_filter(&bsf, "hdr10plus", profile, profile == 8,
                      AVCOL_TRC_SMPTE2084);
    if (ret < 0)
        goto done;
    if (av_packet_side_data_get(bsf->par_out->coded_side_data,
                                bsf->par_out->nb_coded_side_data,
                                AV_PKT_DATA_DOVI_CONF)) {
        ret = AVERROR_INVALIDDATA;
        goto done;
    }

    ret = av_opt_set(bsf->priv_data, "hdr10plus_mode", !strcmp(mode, "authored") ? "optional" : mode, 0);
    if (ret < 0)
        goto done;

    for (int i = 0; i < (recoverable ? 14 : 11); i++) {
        // Generated, absent, malformed or CRC-damaged RPU, then recovery.
        // Also check late native SEI, seek and native packet side data.
        const int rpu_length = i == 1 || i == 12 ? 0 : i == 2 ? sizeof(bad_rpu) : rpu_size;
        const int inline_hdr10plus = i == 5 || i == 8;
        const int missing = (i >= 1 && i <= 3) || i == 12;
        const int hdr10plus = !strcmp(mode, "authored")
            ? i == 0 || inline_hdr10plus || i == 7 || i == 10
            : !missing && !(i == 0 && recovering);
        uint8_t *p;

        if (i == 1 && !strcmp(mode, "authored")) {
            ret = av_opt_set(bsf->priv_data, "hdr10plus_mode", mode, 0);
            if (ret < 0)
                goto done;
        }
        if (i == 9)
            av_bsf_flush(bsf);
        ret = av_new_packet(pkt, sizeof(vcl) + sizeof(opaque_sei) +
                            (profile == 7 ? sizeof(el) : 0) +
                            (rpu_length ? sizeof(rpu_nal) + rpu_length : 0) +
                            (inline_hdr10plus ? native_size : 0));
        if (ret < 0)
            goto done;
        p = pkt->data;
        memcpy(p, opaque_sei, sizeof(opaque_sei));
        p += sizeof(opaque_sei);
        if (inline_hdr10plus) {
            memcpy(p, native_sei, native_size);
            p += native_size;
        }
        memcpy(p, vcl, sizeof(vcl));
        p += sizeof(vcl);
        if (rpu_length) {
            memcpy(p, rpu_nal, sizeof(rpu_nal));
            p += sizeof(rpu_nal);
            memcpy(p, i == 2 ? bad_rpu : rpu, rpu_length);
            if (i == 3)
                p[rpu_length - 2] ^= 1;
            p += rpu_length;
        }
        if (profile == 7)
            memcpy(p, el, sizeof(el));
        if (i == 7 || i == 8) {
            uint8_t *side_data = av_packet_new_side_data(pkt, AV_PKT_DATA_DYNAMIC_HDR10_PLUS,
                                                        sizeof(authored));
            if (!side_data) {
                ret = AVERROR(ENOMEM);
                goto done;
            }
            memcpy(side_data, &authored, sizeof(authored));
        }
        if (i == 10) {
            uint8_t *raw = av_packet_new_side_data(pkt, AV_PKT_DATA_HDR10_PLUS_ITU_T35,
                                                   t35_size);
            if (!raw) {
                ret = AVERROR(ENOMEM);
                goto done;
            }
            memcpy(raw, authored_t35, t35_size);
        }
        pkt->pts = 100 + i;
        pkt->flags = AV_PKT_FLAG_KEY;

        ret = av_bsf_send_packet(bsf, pkt);
        if (ret < 0)
            goto done;
        ret = av_bsf_receive_packet(bsf, pkt);
        if (recoverable && i == 1 && !recovering) {
            if (ret != AVERROR(ENODATA)) {
                ret = AVERROR_INVALIDDATA;
                goto done;
            }
            av_bsf_flush(bsf);
            ret = av_opt_set_int(bsf->priv_data, "hdr10plus_recovery_pts", 101, 0);
            if (ret < 0)
                goto done;
            // A non-picture packet may carry the timestamp of the failed
            // picture without being the access unit that ended synthesis.
            ret = av_new_packet(pkt, sizeof(opaque_sei));
            if (ret < 0)
                goto done;
            memcpy(pkt->data, opaque_sei, sizeof(opaque_sei));
            pkt->pts = 101;
            ret = av_bsf_send_packet(bsf, pkt);
            if (ret >= 0)
                ret = av_bsf_receive_packet(bsf, pkt);
            if (ret < 0)
                goto done;
            av_packet_unref(pkt);
            recovering = 1;
            i = -1;
            continue;
        }
        if (i == 12 && !recovered_again) {
            if (ret != AVERROR(ENODATA)) {
                ret = AVERROR_INVALIDDATA;
                goto done;
            }
            av_bsf_flush(bsf);
            ret = av_opt_set_int(bsf->priv_data, "hdr10plus_recovery_pts", 112, 0);
            if (ret < 0)
                goto done;
            recovered_again = 1;
            i--;
            continue;
        }
        if (missing && !strcmp(mode, "required")) {
            if (ret != AVERROR_INVALIDDATA) {
                ret = AVERROR_INVALIDDATA;
                goto done;
            }
            continue;
        }
        if (ret < 0)
            goto done;
        ret = ff_h2645_packet_split(&nals, pkt->data, pkt->size, NULL, 0,
                                    AV_CODEC_ID_HEVC, H2645_FLAG_SMALL_PADDING);
        if (ret < 0)
            goto done;
        ret = AVERROR_INVALIDDATA;
        if (nals.nb_nals != 2 + hdr10plus || pkt->pts != 100 + i ||
            pkt->flags != AV_PKT_FLAG_KEY ||
            nals.nals[0].size != sizeof(opaque_sei) - 4 ||
            memcmp(nals.nals[0].data, opaque_sei + 4, sizeof(opaque_sei) - 4) ||
            nals.nals[1 + hdr10plus].size != sizeof(vcl) - 4 ||
            memcmp(nals.nals[1 + hdr10plus].data, vcl + 4, sizeof(vcl) - 4))
            goto done;

        if (hdr10plus) {
            const H2645NAL *nal = &nals.nals[1];
            FFITUTT35 t35;
            AVDynamicHDRPlus hdr = { 0 };

            if (nal->type != HEVC_NAL_SEI_PREFIX || nal->size < 5 ||
                nal->data[2] != SEI_TYPE_USER_DATA_REGISTERED_ITU_T_T35 ||
                nal->data[3] != nal->size - 5 ||
                ff_itut_t35_parse_buffer(&t35, nal->data + 4, nal->data[3], 0) != 1 ||
                t35.provider_code != ITU_T_T35_PROVIDER_CODE_SAMSUNG ||
                av_dynamic_hdr_plus_from_t35(&hdr, t35.payload, t35.payload_size) < 0 ||
                hdr.num_windows != 1 ||
                av_cmp_q(hdr.params[0].maxscl[0], (AVRational){ 400, 10000 }))
                goto done;

            if (i == 0) {
                const AVHDRPlusColorTransformParams *params = &hdr.params[0];
                const AVHDRPlusPercentile *distribution = params->distribution_maxrgb;

                if (hdr.application_version != 1 ||
                    params->num_distribution_maxrgb_percentiles != 9 ||
                    distribution[1].percentage != 5 ||
                    distribution[2].percentage != 10 ||
                    distribution[8].percentage != 99 ||
                    av_cmp_q(distribution[1].percentile, params->average_maxrgb) <= 0 ||
                    av_cmp_q(distribution[2].percentile, (AVRational){ 50, 100000 }) <= 0 ||
                    av_cmp_q(distribution[2].percentile, (AVRational){ 100, 100000 }) >= 0 ||
                    av_cmp_q(distribution[8].percentile, params->maxscl[0]))
                    goto done;
                if (nal->raw_size > sizeof(native_sei) - 4)
                    goto done;
                native_size = nal->raw_size + 4;
                memcpy(native_sei + 4, nal->raw_data, nal->raw_size);
                t35_size = nal->data[3];
                memcpy(authored_t35, nal->data + 4, t35_size);
                authored_t35[6] = 0;
                authored = hdr;
                authored.application_version = 0;
                authored.params[0].average_maxrgb = (AVRational){ 10, 10000 };
            } else if (i == 7) {
                if (hdr.application_version != authored.application_version ||
                    av_cmp_q(hdr.params[0].average_maxrgb, authored.params[0].average_maxrgb))
                    goto done;
            } else if (i == 10) {
                if (nal->data[3] != t35_size ||
                    memcmp(nal->data + 4, authored_t35, t35_size))
                    goto done;
            } else if (inline_hdr10plus &&
                       (native_size != nal->raw_size + 4 ||
                        memcmp(native_sei + 4, nal->raw_data, nal->raw_size))) {
                goto done;
            }
        }
        av_packet_unref(pkt);
        ret = 0;
    }

done:
    if (ret < 0)
        fprintf(stderr, "profile %d (disable_residual=%d) to HDR10+ regression failed: %d\n",
                profile, disable_residual, ret);
    ff_h2645_packet_uninit(&nals);
    av_packet_free(&pkt);
    av_bsf_free(&bsf);
    av_free(rpu);
    return ret;
}

static void write_t35_obu(uint8_t **data, const uint8_t *t35, size_t size)
{
    size_t obu_size = size + 2; // Metadata type and trailing bits.

    bytestream_put_byte(data, (AV1_OBU_METADATA << 3) | 2);
    while (obu_size >= 128) {
        bytestream_put_byte(data, (obu_size & 127) | 128);
        obu_size >>= 7;
    }
    bytestream_put_byte(data, obu_size);
    bytestream_put_byte(data, AV1_METADATA_TYPE_ITUT_T35);
    bytestream_put_buffer(data, t35, size);
    bytestream_put_byte(data, 0x80);
}

static int check_av1_hdr10plus(void)
{
    // Temporal delimiter, then the sequence header of a generated 16x16 PQ keyframe.
    static const uint8_t header[] = {
        0x12, 0x00, 0x0a, 0x0d, 0x00, 0x00, 0x00, 0x01, 0x9f,
        0xf9, 0xb5, 0xf2, 0xa0, 0x40, 0x41, 0x20, 0x80,
    };
    static const uint8_t frame[] = {
        0x32, 0x0e, 0x10, 0x00, 0xc0, 0x00, 0x00, 0x02,
        0x80, 0x00, 0x00, 0x00, 0xa9, 0x8e, 0x58, 0xd4,
    };
    static const uint8_t damaged_rpu[] = { 0xb5, 0, 0x3b, 0, 0, 8, 0, 0xff };
    uint8_t authored[6 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE] = {
        ITU_T_T35_COUNTRY_CODE_US, 0, ITU_T_T35_PROVIDER_CODE_SAMSUNG, 0, 1, 4,
    };
    uint8_t *authored_payload = authored + 6, *rpu = NULL;
    size_t authored_payload_size = sizeof(authored) - 6;
    AVBSFContext *bsf = NULL;
    AVPacket *pkt = av_packet_alloc();
    AVDynamicHDRPlus native_hdr10plus = {
        .application_version = 1,
        .num_windows = 1,
        .targeted_system_display_maximum_luminance = {600, 1},
        .params[0] = {
            .maxscl = { {300, 10000}, {300, 10000}, {300, 10000} },
            .average_maxrgb = {100, 10000},
            .fraction_bright_pixels = {0, 1},
        },
    };
    int rpu_size, ret;

    if (!pkt)
        return AVERROR(ENOMEM);
    ret = av_dynamic_hdr_plus_to_t35_preserve_version(&native_hdr10plus,
                                                      &authored_payload,
                                                      &authored_payload_size);
    if (ret < 0)
        goto done;
    ret = generate_rpu(&rpu, &rpu_size, 10, 1);
    if (ret < 0)
        goto done;
    ret = init_filter(&bsf, "hdr10plus", 10, 1, AVCOL_TRC_SMPTE2084);
    if (ret >= 0)
        ret = av_opt_set(bsf->priv_data, "hdr10plus_mode", "recoverable", 0);
    if (ret < 0)
        goto done;

    for (int i = 0; i < 9; i++) {
        const size_t t35_size = authored_payload_size + 6;
        const int have_rpu = i != 2 && i != 4 && i != 6 && i != 7;
        const int expect_authored = i == 0 || i == 6;
        const int expect_t35 = expect_authored || i == 1 || i == 5 || i == 8;
        const int two_temporal_units = i == 7;
        uint8_t *data;
        int metadata_size;

        ret = av_new_packet(pkt, 2 * (sizeof(header) + sizeof(frame)) +
                            rpu_size + t35_size + 16);
        if (ret < 0)
            goto done;
        data = pkt->data;
        bytestream_put_buffer(&data, header, sizeof(header));
        if (have_rpu)
            write_t35_obu(&data, rpu, rpu_size);
        else if (i == 2)
            write_t35_obu(&data, damaged_rpu, sizeof(damaged_rpu));
        if (i == 0) {
            // A bad RPU CRC must not affect authored HDR10+ or the next AV1 RPU.
            data[-6] ^= 1;
            write_t35_obu(&data, authored, t35_size);
        }
        bytestream_put_buffer(&data, frame, sizeof(frame));
        if (two_temporal_units) {
            bytestream_put_buffer(&data, header, sizeof(header));
            bytestream_put_buffer(&data, frame, sizeof(frame));
        }
        av_shrink_packet(pkt, data - pkt->data);
        if (i >= 6) {
            size_t side_size = i == 8 ? 7 : t35_size;
            data = av_packet_new_side_data(pkt, AV_PKT_DATA_HDR10_PLUS_ITU_T35, side_size);
            if (!data) {
                ret = AVERROR(ENOMEM);
                goto done;
            }
            memcpy(data, authored, side_size);
        }
        pkt->flags = AV_PKT_FLAG_KEY;
        pkt->pts = i < 3 ? 100 + i : 98 + i;

        ret = av_bsf_send_packet(bsf, pkt);
        if (ret >= 0)
            ret = av_bsf_receive_packet(bsf, pkt);
        if (i == 2) {
            if (ret != AVERROR(ENODATA))
                goto invalid;
            av_bsf_flush(bsf);
            ret = av_opt_set_int(bsf->priv_data, "hdr10plus_recovery_pts", 102, 0);
            if (ret >= 0)
                continue;
        }
        if (ret < 0)
            goto done;

        if (two_temporal_units) {
            if (pkt->size != 2 * (sizeof(header) + sizeof(frame)) ||
                memcmp(pkt->data, header, sizeof(header)) ||
                memcmp(pkt->data + sizeof(header), frame, sizeof(frame)) ||
                memcmp(pkt->data, pkt->data + pkt->size / 2, pkt->size / 2))
                goto invalid;
            av_packet_unref(pkt);
            continue;
        }

        metadata_size = pkt->size - (int)(sizeof(header) + sizeof(frame));
        if (metadata_size < 0 || !!metadata_size != expect_t35 ||
            memcmp(pkt->data, header, sizeof(header)) ||
            memcmp(pkt->data + sizeof(header) + metadata_size, frame, sizeof(frame)))
            goto invalid;
        if (expect_t35) {
            int64_t obu_size;
            int offset, type, temporal, spatial;
            const uint8_t *obu = pkt->data + sizeof(header);
            FFITUTT35 t35;
            AVDynamicHDRPlus hdr;

            ret = parse_obu_header(obu, metadata_size, &obu_size, &offset, &type,
                                   &temporal, &spatial);
            if (ret != metadata_size || type != AV1_OBU_METADATA || obu_size < 3 ||
                obu[offset] != AV1_METADATA_TYPE_ITUT_T35 ||
                ff_itut_t35_parse_buffer(&t35, obu + offset + 1, obu_size - 2, 0) != 1 ||
                t35.provider_code != ITU_T_T35_PROVIDER_CODE_SAMSUNG ||
                av_dynamic_hdr_plus_from_t35(&hdr, t35.payload, t35.payload_size) < 0 ||
                hdr.application_version != 1 ||
                (expect_authored && (obu_size != t35_size + 2 ||
                                     memcmp(obu + offset + 1, authored, t35_size))) ||
                (!expect_authored && obu_size == t35_size + 2 &&
                 !memcmp(obu + offset + 1, authored, t35_size)))
                goto invalid;
        }
        av_packet_unref(pkt);
    }
    ret = 0;
    goto done;
invalid:
    ret = AVERROR_INVALIDDATA;
done:
    if (ret < 0)
        fprintf(stderr, "profile 10.1 to AV1 HDR10+ regression failed: %d\n", ret);
    av_bsf_free(&bsf);
    av_packet_free(&pkt);
    av_free(rpu);
    return ret;
}

static int check_ineligible_hdr10plus(void)
{
    static const struct {
        int profile, compatibility;
        enum AVColorTransferCharacteristic transfer;
    } cases[] = {
        { 5, 0, AVCOL_TRC_SMPTE2084 },
        { 8, 4, AVCOL_TRC_ARIB_STD_B67 },
        { 8, 2, AVCOL_TRC_SMPTE2084 },
        { 7, 0, AVCOL_TRC_UNSPECIFIED },
        { 10, 4, AVCOL_TRC_SMPTE2084 },
        { 10, 1, AVCOL_TRC_ARIB_STD_B67 },
    };

    for (size_t i = 0; i < FF_ARRAY_ELEMS(cases); i++) {
        AVBSFContext *bsf = NULL;
        int ret = init_filter(&bsf, "hdr10plus", cases[i].profile,
                              cases[i].compatibility, cases[i].transfer);
        av_bsf_free(&bsf);
        if (ret != AVERROR(EINVAL))
            return AVERROR_INVALIDDATA;
    }
    return 0;
}

int main(void)
{
    static const uint8_t invalid_rpu[] = { 25, 0xff, 0xff, 0xff };
    uint8_t *rpu = NULL;
    int size, ret;

    av_log_set_level(AV_LOG_QUIET);
    ret = generate_rpu(&rpu, &size, 7, 0);
    if (ret >= 0)
        ret = check_packet(NULL, 0, 0);
    if (ret >= 0)
        ret = check_packet(rpu, size, 0);
    if (ret >= 0)
        ret = check_p81_recovery(rpu, size);
    if (ret >= 0) {
        rpu[size - 2] ^= 1;
        ret = check_packet(rpu, size, 1);
    }
    if (ret >= 0)
        ret = check_packet(invalid_rpu, sizeof(invalid_rpu), 1);
    av_free(rpu);
    if (ret >= 0)
        ret = check_hdr10plus(7, 0, "optional");
    if (ret >= 0)
        ret = check_hdr10plus(7, 1, "optional");
    if (ret >= 0)
        ret = check_hdr10plus(8, 0, "optional");
    if (ret >= 0)
        ret = check_hdr10plus(7, 0, "required");
    if (ret >= 0)
        ret = check_hdr10plus(8, 0, "authored");
    if (ret >= 0)
        ret = check_hdr10plus(7, 0, "recoverable");
    if (ret >= 0)
        ret = check_ineligible_hdr10plus();
    if (ret >= 0)
        ret = check_av1_hdr10plus();
    if (ret < 0)
        fprintf(stderr, "dovi_rpu regression failed: %d\n", ret);
    return ret < 0;
}
