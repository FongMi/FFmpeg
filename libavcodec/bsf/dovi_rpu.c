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

#include "libavutil/common.h"
#include "libavutil/csp.h"
#include "libavutil/hdr_dynamic_metadata.h"
#include "libavutil/mem.h"
#include "libavutil/opt.h"
#include "libavutil/refstruct.h"

#include "libavcodec/bsf.h"
#include "libavcodec/bsf_internal.h"
#include "libavcodec/bytestream.h"
#include "libavcodec/cbs.h"
#include "libavcodec/cbs_bsf.h"
#include "libavcodec/cbs_av1.h"
#include "libavcodec/cbs_h265.h"
#include "libavcodec/defs.h"
#include "libavcodec/dovi_rpu.h"
#include "libavcodec/h2645data.h"
#include "libavcodec/h265_profile_level.h"
#include "libavcodec/itut35.h"
#include "libavcodec/sei.h"

#include "libavcodec/hevc/hevc.h"

typedef struct DoviRpuContext {
    CBSBSFContext common;
    DOVIContext dec;
    DOVIContext enc;

    int strip;
    int compression;
    int conversion;
    int stream_has_hdr10plus;
    int hdr10plus_mode;
    int64_t hdr10plus_recovery_pts;
    int synthesized_hdr10plus;
} DoviRpuContext;

enum DoviRpuConversion {
    DOVI_RPU_CONVERSION_NONE,
    DOVI_RPU_CONVERSION_P81,
    DOVI_RPU_CONVERSION_HDR10PLUS,
};

enum DoviHdr10PlusMode {
    DOVI_HDR10PLUS_OPTIONAL,
    DOVI_HDR10PLUS_REQUIRED,
    DOVI_HDR10PLUS_AUTHORED,
    DOVI_HDR10PLUS_RECOVERABLE,
};

static int update_rpu(AVBSFContext *bsf, const AVPacket *pkt, int flags,
                      const uint8_t *rpu, size_t rpu_size,
                      uint8_t **out_rpu, int *out_size)
{
    DoviRpuContext *s = bsf->priv_data;
    AVDOVIMetadata *metadata = NULL;
    int ret;

    ret = ff_dovi_rpu_parse(&s->dec, rpu, rpu_size,
                            s->conversion == DOVI_RPU_CONVERSION_P81 ?
                            AV_EF_CRCCHECK | AV_EF_EXPLODE : 0);
    if (ret < 0)
        return ret;

    ret = ff_dovi_get_metadata(&s->dec, &metadata);
    if (ret == 0 /* no metadata */) {
        *out_rpu = NULL;
        *out_size = 0;
        return 0;
    } else if (ret < 0) {
        ff_dovi_ctx_flush(&s->dec);
        return ret;
    }

    if (s->conversion == DOVI_RPU_CONVERSION_P81) {
        ret = av_dovi_metadata_convert_to_p81(metadata);
        if (ret < 0) {
            av_free(metadata);
            ff_dovi_ctx_flush(&s->dec);
            return ret;
        }
    }

    if (pkt && !(pkt->flags & AV_PKT_FLAG_KEY))
        flags |= FF_DOVI_COMPRESS_RPU;
    ret = ff_dovi_rpu_generate(&s->enc, metadata, flags, out_rpu, out_size);
    av_free(metadata);
    if (ret < 0)
        ff_dovi_ctx_flush(&s->enc);

    return ret;
}

static int update_hevc_rpu(AVBSFContext *bsf, AVPacket *pkt,
                           CodedBitstreamUnit *nal)
{
    uint8_t *rpu = NULL;
    int rpu_size, ret;

    if (nal->data_size < 2)
        return AVERROR_INVALIDDATA;

    ret = update_rpu(bsf, pkt, 0, nal->data + 2, nal->data_size - 2,
                     &rpu, &rpu_size);
    if (ret < 0)
        return ret;
    if (!rpu || rpu_size <= 0) {
        DoviRpuContext *s = bsf->priv_data;
        return s->conversion == DOVI_RPU_CONVERSION_P81 ? AVERROR_INVALIDDATA : 0;
    }

    /* NAL unit header + NAL prefix */
    if (rpu_size + 3 <= nal->data_size && av_buffer_is_writable(nal->data_ref)) {
        memcpy(nal->data + 3, rpu, rpu_size);
        av_free(rpu);
        nal->data_size = rpu_size + 3;
    } else {
        AVBufferRef *ref = av_buffer_alloc(rpu_size + 3);
        if (!ref) {
            av_free(rpu);
            return AVERROR(ENOMEM);
        }

        memcpy(ref->data, nal->data, 3);
        memcpy(ref->data + 3, rpu, rpu_size);
        av_buffer_unref(&nal->data_ref);
        av_free(rpu);
        nal->data = ref->data;
        nal->data_size = rpu_size + 3;
        nal->data_ref = ref;
        nal->data_bit_padding = 0;
    }

    return 0;
}

static int sei_read_length(GetByteContext *gb)
{
    int length = 0;

    while (bytestream2_get_bytes_left(gb)) {
        int byte = bytestream2_get_byteu(gb);

        if (length > INT_MAX - byte)
            return AVERROR_INVALIDDATA;
        length += byte;
        if (byte != 0xff)
            return length;
    }

    return AVERROR_INVALIDDATA;
}

static int has_hdr10plus_sei(const CodedBitstreamUnit *nal)
{
    GetByteContext gb;

    if ((nal->type != HEVC_NAL_SEI_PREFIX && nal->type != HEVC_NAL_SEI_SUFFIX) ||
        nal->data_size <= 2 || nal->data_size > INT_MAX)
        return 0;

    // CBS has already removed emulation-prevention bytes from the NAL.
    bytestream2_init(&gb, nal->data + 2, nal->data_size - 2);
    while (bytestream2_get_bytes_left(&gb) > 1) {
        int type = sei_read_length(&gb);
        int size = sei_read_length(&gb);
        FFITUTT35 t35;

        if (type < 0 || size < 0 || size > bytestream2_get_bytes_left(&gb))
            break;
        if (type == SEI_TYPE_USER_DATA_REGISTERED_ITU_T_T35 &&
            ff_itut_t35_parse_buffer(&t35, gb.buffer, size, 0) > 0 &&
            t35.country_code == ITU_T_T35_COUNTRY_CODE_US &&
            t35.provider_code == ITU_T_T35_PROVIDER_CODE_SAMSUNG) {
            AVDynamicHDRPlus hdr;

            if (av_dynamic_hdr_plus_from_t35(&hdr, t35.payload, t35.payload_size) >= 0)
                return 1;
        }

        bytestream2_skipu(&gb, size);
    }

    return 0;
}

static int estimate_percent_at_100_nits(double min, double avg, double max)
{
    if (max <= 100)
        return 100;
    if (min > 100)
        return 0;
    if (avg > 100)
        return lrint(50 * (100 - min) / (avg - min));
    return lrint(50 + 50 * (100 - avg) / (max - avg));
}

static int build_hdr10plus(AVDynamicHDRPlus *hdr, const AVDOVIMetadata *dovi)
{
    const AVDOVIDmData *level1 = av_dovi_find_level(dovi, 1);
    const AVDOVIDmData *level6 = av_dovi_find_level(dovi, 6);
    av_csp_trc_function pq_to_nits = av_csp_trc_func_inv_from_id(AVCOL_TRC_SMPTE2084);
    AVHDRPlusColorTransformParams *params = &hdr->params[0];
    static const uint8_t distribution_indices[] = { 1, 5, 10, 25, 50, 75, 90, 95, 99 };
    double min_pq, avg_pq, max_pq, peak_limit = 10000;
    double min_nits, avg_nits, max_nits;

    if (!level1 || !pq_to_nits)
        return 0;

    min_pq = level1->l1.min_pq;
    avg_pq = level1->l1.avg_pq;
    max_pq = level1->l1.max_pq;
    if (min_pq > avg_pq || avg_pq > max_pq || max_pq > 4095)
        return 0;

    // MaxCLL bounds the estimates when present. The mastering display
    // luminance describes a different display and does not cap the content.
    if (level6 && level6->l6.max_cll && level6->l6.max_cll <= peak_limit &&
        level6->l6.max_fall <= level6->l6.max_cll)
        peak_limit = level6->l6.max_cll;

    // Profile A carries luminance statistics without an authored tone curve.
    // L1 does not contain an RGB histogram.
    hdr->itu_t_t35_country_code = ITU_T_T35_COUNTRY_CODE_US;
    hdr->application_version = 1;
    hdr->num_windows = 1;
    hdr->targeted_system_display_maximum_luminance = (AVRational){ 0, 1 };
    params->fraction_bright_pixels = (AVRational){ 0, 1 };
    min_nits = FFMIN(pq_to_nits(min_pq / 4095), peak_limit);
    avg_nits = FFMIN(pq_to_nits(avg_pq / 4095), peak_limit);
    max_nits = FFMIN(pq_to_nits(max_pq / 4095), peak_limit);
    params->average_maxrgb = (AVRational){ lrint(10 * avg_nits), 100000 };
    for (int i = 0; i < 3; i++)
        params->maxscl[i] = (AVRational){ lrint(10 * max_nits), 100000 };

    params->num_distribution_maxrgb_percentiles = FF_ARRAY_ELEMS(distribution_indices);
    for (size_t i = 0; i < FF_ARRAY_ELEMS(distribution_indices); i++) {
        int index = distribution_indices[i];
        int value;

        // Application version 1 reserves indices 5 and 10 for Y99 and Y100nit.
        if (index == 10) {
            value = estimate_percent_at_100_nits(min_nits, avg_nits, max_nits);
        } else {
            double pct = index == 99 ? 99.98 : index;
            double pq = pct <= 50 ? min_pq + (avg_pq - min_pq) * pct / 50
                                  : avg_pq + (max_pq - avg_pq) * (pct - 50) / 50;
            if (index == 5)
                pq = avg_pq + 0.95 * (max_pq - avg_pq);
            value = lrint(10 * FFMIN(pq_to_nits(pq / 4095), peak_limit));
        }
        params->distribution_maxrgb[i] = (AVHDRPlusPercentile){ index, { value, 100000 } };
    }

    return 1;
}

static int insert_hdr10plus_sei_t35(CodedBitstreamFragment *au, int vcl,
                                    const uint8_t *t35, size_t t35_size)
{
    CodedBitstreamUnit sei;
    uint8_t *data, *p;
    int ret;

    data = av_malloc(t35_size + t35_size / 255 + 5);
    if (!data)
        return AVERROR(ENOMEM);

    p = data;
    bytestream_put_byte(&p, HEVC_NAL_SEI_PREFIX << 1);
    bytestream_put_byte(&p, au->units[vcl].data[1] & 7); // base layer, picture's temporal ID
    bytestream_put_byte(&p, SEI_TYPE_USER_DATA_REGISTERED_ITU_T_T35);
    for (size_t n = t35_size / 255; n; n--)
        bytestream_put_byte(&p, 0xff);
    bytestream_put_byte(&p, t35_size % 255);
    bytestream_put_buffer(&p, t35, t35_size);
    bytestream_put_byte(&p, 0x80); // rbsp_trailing_bits

    ret = ff_cbs_append_unit_data(au, HEVC_NAL_SEI_PREFIX, data, p - data, NULL);
    if (ret < 0)
        return ret;
    // Keep the existing parameter sets and SEI in order and insert before VCL.
    sei = au->units[au->nb_units - 1];
    memmove(au->units + vcl + 1, au->units + vcl,
            (au->nb_units - 1 - vcl) * sizeof(*au->units));
    au->units[vcl] = sei;
    return 0;
}

static int insert_hdr10plus_obu(CodedBitstreamFragment *tu, int picture,
                                const uint8_t *t35, size_t t35_size)
{
    const AV1RawOBU *frame = tu->units[picture].content;
    AV1RawOBU *obu = av_refstruct_allocz(sizeof(*obu) + t35_size - 1);
    AV1RawMetadataITUTT35 *metadata;
    int ret;

    if (!obu)
        return AVERROR(ENOMEM);

    obu->header = frame->header;
    obu->header.obu_type = AV1_OBU_METADATA;
    obu->obu.metadata.metadata_type = AV1_METADATA_TYPE_ITUT_T35;
    metadata = &obu->obu.metadata.metadata.itut_t35;
    metadata->itu_t_t35_country_code = t35[0];
    metadata->payload = (uint8_t *)(obu + 1);
    metadata->payload_size = t35_size - 1;
    memcpy(metadata->payload, t35 + 1, metadata->payload_size);
    ret = ff_cbs_insert_unit_content(tu, picture, AV1_OBU_METADATA, obu, obu);
    av_refstruct_unref(&obu);
    return ret;
}

static int insert_hdr10plus_t35(AVBSFContext *bsf, CodedBitstreamFragment *au,
                                int picture, const uint8_t *t35, size_t t35_size)
{
    if (bsf->par_in->codec_id == AV_CODEC_ID_AV1)
        return insert_hdr10plus_obu(au, picture, t35, t35_size);
    return insert_hdr10plus_sei_t35(au, picture, t35, t35_size);
}

static int insert_hdr10plus(AVBSFContext *bsf, CodedBitstreamFragment *au,
                            int picture, const AVDynamicHDRPlus *hdr)
{
    uint8_t t35[6 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE] = {
        ITU_T_T35_COUNTRY_CODE_US, ITU_T_T35_PROVIDER_CODE_SAMSUNG >> 8,
        ITU_T_T35_PROVIDER_CODE_SAMSUNG & 0xff, 0, 1, 4,
    };
    uint8_t *payload = t35 + 6;
    size_t size = sizeof(t35) - 6;
    int ret = av_dynamic_hdr_plus_to_t35_preserve_version(hdr, &payload, &size);

    return ret < 0 ? ret : insert_hdr10plus_t35(bsf, au, picture, t35, size + 6);
}

typedef struct DoviHdr10PlusPicture {
    const uint8_t *rpu;
    size_t rpu_size;
    int index;
    int has_hdr10plus;
    int conflicting_rpus;
    int packet_metadata_applies;
} DoviHdr10PlusPicture;

static int convert_hdr10plus_picture(AVBSFContext *bsf, const AVPacket *pkt,
                                     CodedBitstreamFragment *au,
                                     const DoviHdr10PlusPicture *info)
{
    DoviRpuContext *s = bsf->priv_data;
    AVDOVIMetadata *metadata = NULL;
    size_t hdr_size = 0, t35_size = 0;
    const int picture = info->index;
    const int inline_hdr10plus = info->has_hdr10plus;
    const AVPacket *packet_metadata = info->packet_metadata_applies ? pkt : NULL;
    const uint8_t *t35 = packet_metadata
        ? av_packet_get_side_data(packet_metadata, AV_PKT_DATA_HDR10_PLUS_ITU_T35, &t35_size)
        : NULL;
    int64_t timestamp = pkt && pkt->pts != AV_NOPTS_VALUE ? pkt->pts :
                        pkt ? pkt->dts : AV_NOPTS_VALUE;
    const AVDynamicHDRPlus *packet_hdr = packet_metadata
        ? (const void *)av_packet_get_side_data(packet_metadata, AV_PKT_DATA_DYNAMIC_HDR10_PLUS,
                                                &hdr_size)
        : NULL;
    int ret;

    if (!packet_hdr || hdr_size < sizeof(*packet_hdr) || !packet_hdr->num_windows ||
        packet_hdr->num_windows > 3)
        packet_hdr = NULL;
    if (t35) {
        FFITUTT35 header;
        AVDynamicHDRPlus hdr;

        if (t35_size > 6 + AV_HDR_PLUS_MAX_PAYLOAD_SIZE ||
            ff_itut_t35_parse_buffer(&header, t35, t35_size, 0) != 1 ||
            header.country_code != ITU_T_T35_COUNTRY_CODE_US ||
            header.provider_code != ITU_T_T35_PROVIDER_CODE_SAMSUNG ||
            av_dynamic_hdr_plus_from_t35(&hdr, header.payload, header.payload_size) < 0)
            t35 = NULL;
    }
    // RPU references can cross a picture carrying authored HDR10+.
    if (pkt && !s->stream_has_hdr10plus &&
        s->hdr10plus_mode != DOVI_HDR10PLUS_AUTHORED && info->rpu) {
        if (info->conflicting_rpus) {
            ff_dovi_ctx_flush(&s->dec);
        } else {
            ret = ff_dovi_rpu_parse(&s->dec, info->rpu, info->rpu_size,
                                    AV_EF_CRCCHECK | AV_EF_EXPLODE);
            if (ret == AVERROR(ENOMEM))
                return ret;
            if (ret >= 0 && !inline_hdr10plus && !packet_hdr && !t35) {
                ret = ff_dovi_get_metadata(&s->dec, &metadata);
                if (ret < 0)
                    return ret;
            }
        }
    }

    // Non-picture packets cannot end decoder preroll.
    if (picture >= 0 && pkt && s->hdr10plus_recovery_pts != AV_NOPTS_VALUE &&
        (timestamp == s->hdr10plus_recovery_pts ||
         ((pkt->flags & AV_PKT_FLAG_KEY) && timestamp > s->hdr10plus_recovery_pts)))
        s->hdr10plus_recovery_pts = AV_NOPTS_VALUE;

    ret = 0;
    if (picture >= 0) {
        if (inline_hdr10plus || t35 || packet_hdr || s->stream_has_hdr10plus) {
            if (!inline_hdr10plus && t35)
                ret = insert_hdr10plus_t35(bsf, au, picture, t35, t35_size);
            else if (!inline_hdr10plus && packet_hdr)
                ret = insert_hdr10plus(bsf, au, picture, packet_hdr);
            s->synthesized_hdr10plus = 0;
        } else if (s->hdr10plus_recovery_pts == AV_NOPTS_VALUE) {
            AVDynamicHDRPlus hdr = { 0 };
            if (metadata && build_hdr10plus(&hdr, metadata)) {
                ret = insert_hdr10plus(bsf, au, picture, &hdr);
                if (ret >= 0)
                    s->synthesized_hdr10plus = 1;
                if (ret < 0 && s->hdr10plus_mode == DOVI_HDR10PLUS_OPTIONAL) {
                    av_log(bsf, AV_LOG_WARNING, "Could not add synthesized HDR10+ metadata: %s.\n",
                           av_err2str(ret));
                    ret = 0;
                }
            } else if (pkt && s->hdr10plus_mode == DOVI_HDR10PLUS_REQUIRED) {
                ret = AVERROR_INVALIDDATA;
            } else if (pkt && s->hdr10plus_mode == DOVI_HDR10PLUS_RECOVERABLE &&
                       s->synthesized_hdr10plus) {
                ret = AVERROR(ENODATA);
            }
        }
    }
    av_free(metadata);
    return ret;
}

static int dovi_rpu_to_hdr10plus_hevc(AVBSFContext *bsf, AVPacket *pkt,
                                      CodedBitstreamFragment *au)
{
    const CodedBitstreamUnit *rpu = NULL;
    int picture = -1, inline_hdr10plus = 0, has_multiple_rpus = 0;
    int ret;

    for (int i = 0; i < au->nb_units; i++) {
        const CodedBitstreamUnit *nal = &au->units[i];

        if (!inline_hdr10plus)
            inline_hdr10plus = has_hdr10plus_sei(nal);
        if (picture < 0 && nal->type < HEVC_NAL_VPS)
            picture = i;
        if (nal->type == HEVC_NAL_UNSPEC62) {
            if (rpu) {
                has_multiple_rpus |= rpu->data_size != nal->data_size ||
                    memcmp(rpu->data, nal->data, nal->data_size);
            } else {
                rpu = nal;
            }
        }
    }

    DoviHdr10PlusPicture info = {
        .rpu = rpu ? rpu->data + FFMIN(2, rpu->data_size) : NULL,
        .rpu_size = rpu && rpu->data_size > 2 ? rpu->data_size - 2 : 0,
        .index = picture,
        .has_hdr10plus = inline_hdr10plus,
        .conflicting_rpus = has_multiple_rpus,
        .packet_metadata_applies = 1,
    };
    ret = convert_hdr10plus_picture(bsf, pkt, au, &info);
    if (ret < 0)
        return ret;

    for (int i = au->nb_units - 1; i >= 0; i--) {
        if (au->units[i].type == HEVC_NAL_UNSPEC62 ||
            au->units[i].type == HEVC_NAL_UNSPEC63)
            ff_cbs_delete_unit(au, i);
    }
    if (pkt)
        av_packet_side_data_remove(pkt->side_data, &pkt->side_data_elems,
                                   AV_PKT_DATA_DOVI_CONF);
    return 0;
}

static int has_hevc_picture(const CodedBitstreamFragment *au)
{
    for (int i = 0; i < au->nb_units; i++)
        if (au->units[i].type < HEVC_NAL_VPS)
            return 1;
    return 0;
}

static int dovi_rpu_update_fragment_hevc(AVBSFContext *bsf, AVPacket *pkt,
                                         CodedBitstreamFragment *au)
{
    DoviRpuContext *s = bsf->priv_data;

    if (s->conversion == DOVI_RPU_CONVERSION_HDR10PLUS)
        return dovi_rpu_to_hdr10plus_hevc(bsf, pkt, au);

    // Preserve the existing last-NAL behavior unless profile conversion is requested.
    if (s->conversion == DOVI_RPU_CONVERSION_NONE) {
        CodedBitstreamUnit *nal = au->nb_units ? &au->units[au->nb_units - 1] : NULL;

        // HEVC_NAL_UNSPEC62 is Dolby Vision RPU and HEVC_NAL_UNSPEC63 is Dolby Vision EL.
        if (!nal || (nal->type != HEVC_NAL_UNSPEC62 && nal->type != HEVC_NAL_UNSPEC63))
            return 0;
        if (s->strip) {
            ff_cbs_delete_unit(au, au->nb_units - 1);
            return 0;
        }
        return nal->type == HEVC_NAL_UNSPEC62 ? update_hevc_rpu(bsf, pkt, nal) : 0;
    }

    for (int i = 0; i < au->nb_units;) {
        CodedBitstreamUnit *nal = &au->units[i];

        if (nal->type == HEVC_NAL_UNSPEC63) {
            ff_cbs_delete_unit(au, i);
            continue;
        }
        if (nal->type == HEVC_NAL_UNSPEC62) {
            int ret = update_hevc_rpu(bsf, pkt, nal);
            if (ret == AVERROR_INVALIDDATA && pkt && has_hevc_picture(au)) {
                // Keep the base picture even if its dynamic metadata is unusable.
                ff_dovi_ctx_flush(&s->dec);
                ff_dovi_ctx_flush(&s->enc);
                ff_cbs_delete_unit(au, i);
                continue;
            }
            if (ret < 0)
                return ret;
        }
        i++;
    }

    return 0;
}

static AV1RawMetadataITUTT35 *get_av1_t35(const CodedBitstreamUnit *unit)
{
    AV1RawOBU *obu = unit->content;

    if (unit->type != AV1_OBU_METADATA || !obu ||
        obu->obu.metadata.metadata_type != AV1_METADATA_TYPE_ITUT_T35)
        return NULL;
    return &obu->obu.metadata.metadata.itut_t35;
}

static int is_av1_dovi_t35(const AV1RawMetadataITUTT35 *t35)
{
    return t35 && t35->itu_t_t35_country_code == ITU_T_T35_COUNTRY_CODE_US &&
           t35->payload_size >= 6 &&
           AV_RB16(t35->payload) == ITU_T_T35_PROVIDER_CODE_DOLBY &&
           AV_RB32(t35->payload + 2) == 0x800;
}

static int has_av1_hdr10plus(const AV1RawMetadataITUTT35 *t35)
{
    FFITUTT35 header = { .country_code = t35->itu_t_t35_country_code };
    AVDynamicHDRPlus hdr;

    return ff_itut_t35_parse_buffer(&header, t35->payload, t35->payload_size,
                                    FF_ITUT_T35_FLAG_COUNTRY_CODE) == 1 &&
           header.country_code == ITU_T_T35_COUNTRY_CODE_US &&
           header.provider_code == ITU_T_T35_PROVIDER_CODE_SAMSUNG &&
           av_dynamic_hdr_plus_from_t35(&hdr, header.payload, header.payload_size) >= 0;
}

static int dovi_rpu_to_hdr10plus_av1(AVBSFContext *bsf, AVPacket *pkt,
                                     CodedBitstreamFragment *frag)
{
    int end, ret;

    for (int start = 0; start < frag->nb_units; start = end) {
        const AV1RawMetadataITUTT35 *rpu = NULL;
        int picture = -1, inline_hdr10plus = 0, has_multiple_rpus = 0;

        for (end = start; end < frag->nb_units; end++) {
            const CodedBitstreamUnit *unit = &frag->units[end];
            const AV1RawOBU *obu = unit->content;
            const AV1RawFrameHeader *frame = NULL;
            const AV1RawMetadataITUTT35 *t35;

            if (end > start && unit->type == AV1_OBU_TEMPORAL_DELIMITER)
                break;
            if (obu && unit->type == AV1_OBU_FRAME)
                frame = &obu->obu.frame.header;
            else if (obu && unit->type == AV1_OBU_FRAME_HEADER)
                frame = &obu->obu.frame_header;

            if (frame && (frame->show_frame || frame->show_existing_frame)) {
                // Single-layer Dolby Vision has one display frame per temporal unit.
                if (picture >= 0)
                    return AVERROR_INVALIDDATA;
                picture = end;
            }

            t35 = get_av1_t35(unit);
            if (is_av1_dovi_t35(t35)) {
                if (rpu) {
                    has_multiple_rpus |= rpu->payload_size != t35->payload_size ||
                        memcmp(rpu->payload, t35->payload, t35->payload_size);
                } else {
                    rpu = t35;
                }
            } else if (t35 && !inline_hdr10plus) {
                inline_hdr10plus = has_av1_hdr10plus(t35);
            }
        }

        int unit_count = frag->nb_units;
        DoviHdr10PlusPicture info = {
            .rpu = rpu ? rpu->payload + 6 : NULL,
            .rpu_size = rpu ? rpu->payload_size - 6 : 0,
            .index = picture,
            .has_hdr10plus = inline_hdr10plus,
            .conflicting_rpus = has_multiple_rpus,
            // Packet side data has no picture index when multiple temporal units are present.
            .packet_metadata_applies = start == 0 && end == unit_count,
        };
        ret = convert_hdr10plus_picture(bsf, pkt, frag, &info);
        if (ret < 0)
            return ret;
        end += frag->nb_units - unit_count;
    }

    for (int i = frag->nb_units - 1; i >= 0; i--) {
        CodedBitstreamUnit *unit = &frag->units[i];

        if (is_av1_dovi_t35(get_av1_t35(unit))) {
            ff_cbs_delete_unit(frag, i);
        } else if (unit->data) {
            // The parsed frame header is used only to locate the metadata insertion point.
            av_refstruct_unref(&unit->content_ref);
            unit->content = NULL;
        }
    }
    if (pkt)
        av_packet_side_data_remove(pkt->side_data, &pkt->side_data_elems,
                                   AV_PKT_DATA_DOVI_CONF);
    return 0;
}

static int dovi_rpu_update_fragment_av1(AVBSFContext *bsf, AVPacket *pkt,
                                        CodedBitstreamFragment *frag)
{
    DoviRpuContext *s = bsf->priv_data;
    int rpu_size, ret;
    AVBufferRef *ref;
    uint8_t *rpu;

    if (s->conversion == DOVI_RPU_CONVERSION_HDR10PLUS)
        return dovi_rpu_to_hdr10plus_av1(bsf, pkt, frag);

    for (int i = 0; i < frag->nb_units; i++) {
        AV1RawMetadataITUTT35 *t35 = get_av1_t35(&frag->units[i]);

        if (!is_av1_dovi_t35(t35))
            continue;

        if (s->strip) {
            ff_cbs_delete_unit(frag, i);
            return 0;
        }

        ret = update_rpu(bsf, pkt, FF_DOVI_WRAP_T35,
                         t35->payload + 6, t35->payload_size - 6,
                         &rpu, &rpu_size);
        if (ret < 0)
            return ret;
        if (!rpu || rpu_size <= 1) {
            av_free(rpu);
            continue;
        }

        ref = av_buffer_create(rpu, rpu_size, av_buffer_default_free, NULL, 0);
        if (!ref) {
            av_free(rpu);
            return AVERROR(ENOMEM);
        }

        av_buffer_unref(&t35->payload_ref);
        t35->payload_ref = ref;
        t35->payload = rpu + 1; /* skip country code */
        t35->payload_size = rpu_size - 1;
        break; /* should be only one RPU per packet */
    }

    return 0;
}

static const CBSBSFType dovi_rpu_hevc_type = {
    .codec_id        = AV_CODEC_ID_HEVC,
    .fragment_name   = "access unit",
    .unit_name       = "NAL unit",
    .update_fragment = &dovi_rpu_update_fragment_hevc,
};

static const CBSBSFType dovi_rpu_av1_type = {
    .codec_id        = AV_CODEC_ID_AV1,
    .fragment_name   = "temporal unit",
    .unit_name       = "OBU",
    .update_fragment = &dovi_rpu_update_fragment_av1,
};

static int dovi_rpu_init(AVBSFContext *bsf)
{
    static const CodedBitstreamUnitType no_decompose_types[] = { 0 };
    int ret;
    DoviRpuContext *s = bsf->priv_data;
    s->dec.logctx = s->enc.logctx = bsf;
    s->enc.enable = 1;

    if (s->strip && s->conversion != DOVI_RPU_CONVERSION_NONE) {
        av_log(bsf, AV_LOG_ERROR, "strip and conversion cannot be enabled together.\n");
        return AVERROR(EINVAL);
    }
    if (s->conversion == DOVI_RPU_CONVERSION_P81 &&
        bsf->par_in->codec_id != AV_CODEC_ID_HEVC) {
        av_log(bsf, AV_LOG_ERROR, "Profile 8.1 conversion requires HEVC input.\n");
        return AVERROR(EINVAL);
    }

    if (s->compression == AV_DOVI_COMPRESSION_RESERVED) {
        av_log(bsf, AV_LOG_ERROR, "Invalid compression level: %d\n", s->compression);
        return AVERROR(EINVAL);
    }

    if (s->conversion == DOVI_RPU_CONVERSION_HDR10PLUS) {
        const AVPacketSideData *sd = av_packet_side_data_get(
            bsf->par_in->coded_side_data, bsf->par_in->nb_coded_side_data,
            AV_PKT_DATA_DOVI_CONF);
        const AVDOVIDecoderConfigurationRecord *cfg =
            sd && sd->size >= sizeof(*cfg) ? (const void *)sd->data : NULL;

        int compatible = 0;

        if (cfg && bsf->par_in->codec_id == AV_CODEC_ID_HEVC)
            compatible = cfg->dv_profile == 7 ||
                         (cfg->dv_profile == 8 && cfg->dv_bl_signal_compatibility_id == 1);
        else if (cfg && bsf->par_in->codec_id == AV_CODEC_ID_AV1)
            compatible = cfg->dv_profile == 10 && cfg->dv_bl_signal_compatibility_id == 1 &&
                         !cfg->el_present_flag;

        if (!compatible || !cfg->bl_present_flag || !cfg->rpu_present_flag ||
            bsf->par_in->color_trc != AVCOL_TRC_SMPTE2084) {
            av_log(bsf, AV_LOG_ERROR, "HDR10+ conversion requires Dolby Vision profile 7, "
                   "8.1 or 10.1 with a PQ base layer and RPU.\n");
            return AVERROR(EINVAL);
        }

        s->dec.cfg = *cfg;
        s->stream_has_hdr10plus = !!av_packet_side_data_get(
            bsf->par_in->coded_side_data, bsf->par_in->nb_coded_side_data,
            AV_PKT_DATA_DYNAMIC_HDR10_PLUS);
        av_packet_side_data_remove(bsf->par_out->coded_side_data,
                                   &bsf->par_out->nb_coded_side_data,
                                   AV_PKT_DATA_DOVI_CONF);
        bsf->par_out->codec_tag = 0;
    } else if (s->strip) {
        av_packet_side_data_remove(bsf->par_out->coded_side_data,
                                   &bsf->par_out->nb_coded_side_data,
                                   AV_PKT_DATA_DOVI_CONF);
    } else {
        const AVPacketSideData *sd;
        sd = av_packet_side_data_get(bsf->par_out->coded_side_data,
                                     bsf->par_out->nb_coded_side_data,
                                     AV_PKT_DATA_DOVI_CONF);

        if (sd) {
            AVDOVIDecoderConfigurationRecord *cfg;

            if (sd->size < sizeof(*cfg)) {
                av_log(bsf, AV_LOG_ERROR,
                       "Invalid Dolby Vision configuration record.\n");
                return AVERROR_INVALIDDATA;
            }
            cfg = (AVDOVIDecoderConfigurationRecord *) sd->data;
            s->dec.cfg = *cfg;

            if (s->conversion == DOVI_RPU_CONVERSION_P81) {
                if (cfg->dv_profile != 7 || !cfg->rpu_present_flag ||
                    !cfg->bl_present_flag) {
                    av_log(bsf, AV_LOG_ERROR,
                           "Profile 8.1 conversion requires profile 7 with RPU and base layer.\n");
                    return AVERROR(EINVAL);
                }
                cfg->dv_profile = 8;
                cfg->rpu_present_flag = 1;
                cfg->el_present_flag = 0;
                cfg->bl_present_flag = 1;
                cfg->dv_bl_signal_compatibility_id = 1;
            }

            /* Update configuration record before setting to enc ctx */
            cfg->dv_md_compression = s->compression;
            if (s->compression && s->dec.cfg.dv_profile < 8 &&
                s->conversion == DOVI_RPU_CONVERSION_NONE) {
                av_log(bsf, AV_LOG_ERROR, "Invalid compression level %d for "
                       "Dolby Vision profile %d.\n", s->compression, s->dec.cfg.dv_profile);
                return AVERROR(EINVAL);
            }

            s->enc.cfg = *cfg;
        } else {
            if (s->conversion == DOVI_RPU_CONVERSION_P81) {
                av_log(bsf, AV_LOG_ERROR,
                       "Profile 8.1 conversion requires a Dolby Vision configuration record.\n");
                return AVERROR(EINVAL);
            }
            av_log(bsf, AV_LOG_WARNING, "No Dolby Vision configuration record "
                   "found? Generating one, but results may be invalid.\n");
            ret = ff_dovi_configure_from_codedpar(&s->enc, bsf->par_out, NULL, s->compression,
                                                  FF_COMPLIANCE_NORMAL);
            if (ret < 0)
                return ret;
            /* Be conservative in accepting all compressed RPUs */
            s->dec.cfg = s->enc.cfg;
            s->dec.cfg.dv_md_compression = AV_DOVI_COMPRESSION_EXTENDED;
        }
    }

    if (s->conversion != DOVI_RPU_CONVERSION_NONE &&
        bsf->par_in->codec_id == AV_CODEC_ID_HEVC) {
        /* hvcE configures the enhancement layer removed by conversion. */
        av_packet_side_data_remove(bsf->par_out->coded_side_data,
                                   &bsf->par_out->nb_coded_side_data,
                                   AV_PKT_DATA_HEVC_CONF);
    }

    switch (bsf->par_in->codec_id) {
    case AV_CODEC_ID_HEVC:
        ret = ff_cbs_bsf_generic_init(bsf, &dovi_rpu_hevc_type);
        if (ret < 0)
            return ret;
        // RPU and EL units use raw data; preserve the other HEVC units.
        s->common.input->decompose_unit_types = no_decompose_types;
        s->common.input->nb_decompose_unit_types = 0;
        return 0;
    case AV_CODEC_ID_AV1:
        return ff_cbs_bsf_generic_init(bsf, &dovi_rpu_av1_type);
    default:
        return AVERROR_BUG;
    }
}

static void dovi_rpu_flush(AVBSFContext *bsf)
{
    DoviRpuContext *s = bsf->priv_data;

    if (s->conversion == DOVI_RPU_CONVERSION_P81) {
        ff_dovi_ctx_flush(&s->dec);
        ff_dovi_ctx_flush(&s->enc);
    } else if (s->conversion == DOVI_RPU_CONVERSION_HDR10PLUS) {
        ff_dovi_ctx_flush(&s->dec);
        s->synthesized_hdr10plus = 0;
        s->hdr10plus_recovery_pts = AV_NOPTS_VALUE;
    }
}

static void dovi_rpu_close(AVBSFContext *bsf)
{
    DoviRpuContext *s = bsf->priv_data;
    ff_dovi_ctx_unref(&s->dec);
    ff_dovi_ctx_unref(&s->enc);
    ff_cbs_bsf_generic_close(bsf);
}

#define OFFSET(x) offsetof(DoviRpuContext, x)
#define FLAGS (AV_OPT_FLAG_VIDEO_PARAM|AV_OPT_FLAG_BSF_PARAM)
static const AVOption dovi_rpu_options[] = {
    { "strip",          "Strip Dolby Vision metadata",  OFFSET(strip),       AV_OPT_TYPE_BOOL,  { .i64 = 0 }, 0, 1, FLAGS },
    { "convert",        "Dolby Vision profile conversion", OFFSET(conversion), AV_OPT_TYPE_INT,
                        { .i64 = DOVI_RPU_CONVERSION_NONE }, DOVI_RPU_CONVERSION_NONE,
                        DOVI_RPU_CONVERSION_HDR10PLUS, FLAGS, .unit = "conversion" },
        { "none",       "Do not convert the profile", 0, AV_OPT_TYPE_CONST,
                        { .i64 = DOVI_RPU_CONVERSION_NONE }, .flags = FLAGS, .unit = "conversion" },
        { "p81",        "Convert profile 7 to profile 8.1 and discard the enhancement layer",
                        0, AV_OPT_TYPE_CONST, { .i64 = DOVI_RPU_CONVERSION_P81 },
                        .flags = FLAGS, .unit = "conversion" },
        { "hdr10plus",  "Convert eligible Dolby Vision profile 7, 8.1 or 10.1 to HDR10+",
                        0, AV_OPT_TYPE_CONST, { .i64 = DOVI_RPU_CONVERSION_HDR10PLUS },
                        .flags = FLAGS, .unit = "conversion" },
    { "hdr10plus_mode", "Metadata policy for HDR10+ conversion", OFFSET(hdr10plus_mode), AV_OPT_TYPE_INT,
                        { .i64 = DOVI_HDR10PLUS_OPTIONAL }, DOVI_HDR10PLUS_OPTIONAL,
                        DOVI_HDR10PLUS_RECOVERABLE, FLAGS, .unit = "hdr10plus_mode" },
        { "optional",   "Keep the base layer when synthesis fails", 0, AV_OPT_TYPE_CONST,
                        { .i64 = DOVI_HDR10PLUS_OPTIONAL }, .flags = FLAGS, .unit = "hdr10plus_mode" },
        { "required",   "Reject pictures that lack authored or synthesized HDR10+ metadata",
                        0, AV_OPT_TYPE_CONST, { .i64 = DOVI_HDR10PLUS_REQUIRED },
                        .flags = FLAGS, .unit = "hdr10plus_mode" },
        { "authored",   "Keep authored HDR10+ metadata without synthesizing metadata",
                        0, AV_OPT_TYPE_CONST, { .i64 = DOVI_HDR10PLUS_AUTHORED },
                        .flags = FLAGS, .unit = "hdr10plus_mode" },
        { "recoverable", "Signal a decoder reset after a synthesized HDR10+ span",
                         0, AV_OPT_TYPE_CONST, { .i64 = DOVI_HDR10PLUS_RECOVERABLE },
                         .flags = FLAGS, .unit = "hdr10plus_mode" },
    { "hdr10plus_recovery_pts", "Suppress synthesis until this access unit during decoder preroll",
                        OFFSET(hdr10plus_recovery_pts), AV_OPT_TYPE_INT64,
                        { .i64 = AV_NOPTS_VALUE }, INT64_MIN, INT64_MAX, FLAGS },
    { "compression",    "DV metadata compression mode", OFFSET(compression), AV_OPT_TYPE_INT,   { .i64 = AV_DOVI_COMPRESSION_LIMITED }, 0, AV_DOVI_COMPRESSION_EXTENDED, FLAGS, .unit = "compression" },
        { "none",       "Don't compress metadata",      0, AV_OPT_TYPE_CONST, {.i64 = 0},                            .flags = FLAGS, .unit = "compression" },
        { "limited",    "Limited metadata compression", 0, AV_OPT_TYPE_CONST, {.i64 = AV_DOVI_COMPRESSION_LIMITED},  .flags = FLAGS, .unit = "compression" },
        { "extended",   "Extended metadata compression",0, AV_OPT_TYPE_CONST, {.i64 = AV_DOVI_COMPRESSION_EXTENDED}, .flags = FLAGS, .unit = "compression" },
    { NULL }
};

static const AVClass dovi_rpu_class = {
    .class_name = "dovi_rpu_bsf",
    .item_name  = av_default_item_name,
    .option     = dovi_rpu_options,
    .version    = LIBAVUTIL_VERSION_INT,
};

static const enum AVCodecID dovi_rpu_codec_ids[] = {
    AV_CODEC_ID_HEVC, AV_CODEC_ID_AV1, AV_CODEC_ID_NONE,
};

const FFBitStreamFilter ff_dovi_rpu_bsf = {
    .p.name         = "dovi_rpu",
    .p.codec_ids    = dovi_rpu_codec_ids,
    .p.priv_class   = &dovi_rpu_class,
    .priv_data_size = sizeof(DoviRpuContext),
    .init           = &dovi_rpu_init,
    .close          = &dovi_rpu_close,
    .flush          = &dovi_rpu_flush,
    .filter         = &ff_cbs_bsf_generic_filter,
};
