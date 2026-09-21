/*
 * Copyright (c) 2020 Jun Zhao<barryjzhao@tencent.com>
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

#include <string.h>

#include "dovi_meta.h"
#include "error.h"
#include "mem.h"

AVDOVIDecoderConfigurationRecord *av_dovi_alloc(size_t *size)
{
    AVDOVIDecoderConfigurationRecord *dovi =
        av_mallocz(sizeof(AVDOVIDecoderConfigurationRecord));

    if (size)
        *size = dovi ? sizeof(*dovi) : 0;

    return dovi;
}

typedef struct AVDOVIMetadataInternal {
    AVDOVIMetadata metadata;
    AVDOVIRpuDataHeader header;
    AVDOVIDataMapping mapping;
    AVDOVIColorMetadata color;
    AVDOVIDmData ext_blocks[AV_DOVI_MAX_EXT_BLOCKS];
} AVDOVIMetadataInternal;

AVDOVIMetadata *av_dovi_metadata_alloc(size_t *size)
{
    AVDOVIMetadataInternal *dovi = av_mallocz(sizeof(AVDOVIMetadataInternal));

    if (size)
        *size = dovi ? sizeof(*dovi) : 0;

    if (!dovi)
        return NULL;

    dovi->metadata = (struct AVDOVIMetadata) {
        .header_offset      = offsetof(AVDOVIMetadataInternal, header),
        .mapping_offset     = offsetof(AVDOVIMetadataInternal, mapping),
        .color_offset       = offsetof(AVDOVIMetadataInternal, color),
        .ext_block_offset   = offsetof(AVDOVIMetadataInternal, ext_blocks),
        .ext_block_size     = sizeof(AVDOVIDmData),
    };

    return &dovi->metadata;
}

AVDOVIDmData *av_dovi_find_level(const AVDOVIMetadata *data, uint8_t level)
{
    for (int i = 0; i < data->num_ext_blocks; i++) {
        AVDOVIDmData *ext = av_dovi_get_ext(data, i);
        if (ext->level == level)
            return ext;
    }

    return NULL;
}

static int is_fel_mapping(const AVDOVIRpuDataHeader *header,
                          const AVDOVIDataMapping *mapping)
{
    uint64_t one;

    if (mapping->nlq_method_idc != AV_DOVI_NLQ_LINEAR_DZ ||
        header->coef_log2_denom >= 63)
        return 0;

    one = UINT64_C(1) << header->coef_log2_denom;
    for (int i = 0; i < 3; i++) {
        const AVDOVINLQParams *nlq = &mapping->nlq[i];

        if (nlq->nlq_offset || nlq->vdr_in_max != one ||
            nlq->linear_deadzone_slope || nlq->linear_deadzone_threshold)
            return 1;
    }

    return 0;
}

int av_dovi_metadata_convert_to_p81(AVDOVIMetadata *metadata)
{
    AVDOVIRpuDataHeader *header = av_dovi_get_header(metadata);
    AVDOVIDataMapping *mapping = av_dovi_get_mapping(metadata);
    AVDOVIColorMetadata *color = av_dovi_get_color(metadata);
    int is_fel = is_fel_mapping(header, mapping);

    if (header->coef_log2_denom >= 63)
        return AVERROR_INVALIDDATA;

    header->el_spatial_resampling_filter_flag = 0;
    header->disable_residual_flag = 1;

    mapping->nlq_method_idc = AV_DOVI_NLQ_NONE;
    mapping->num_x_partitions = 1;
    mapping->num_y_partitions = 1;
    memset(mapping->nlq, 0, sizeof(mapping->nlq));
    memset(mapping->nlq_pivots, 0, sizeof(mapping->nlq_pivots));

    if (is_fel) {
        for (int i = 0; i < 3; i++) {
            AVDOVIReshapingCurve *curve = &mapping->curves[i];

            memset(curve, 0, sizeof(*curve));
            curve->num_pivots = 2;
            curve->pivots[1] = 1023;
            curve->mapping_idc[0] = AV_DOVI_MAPPING_POLYNOMIAL;
            curve->poly_order[0] = 1;
            curve->poly_coef[0][1] = INT64_C(1) << header->coef_log2_denom;
        }
    }

    color->ycc_to_rgb_matrix[0] = av_make_q( 9574, 8192);
    color->ycc_to_rgb_matrix[1] = av_make_q(    0, 8192);
    color->ycc_to_rgb_matrix[2] = av_make_q(13802, 8192);
    color->ycc_to_rgb_matrix[3] = av_make_q( 9574, 8192);
    color->ycc_to_rgb_matrix[4] = av_make_q(-1540, 8192);
    color->ycc_to_rgb_matrix[5] = av_make_q(-5348, 8192);
    color->ycc_to_rgb_matrix[6] = av_make_q( 9574, 8192);
    color->ycc_to_rgb_matrix[7] = av_make_q(17610, 8192);
    color->ycc_to_rgb_matrix[8] = av_make_q(    0, 8192);
    color->ycc_to_rgb_offset[0] = av_make_q( 16777216, 1 << 28);
    color->ycc_to_rgb_offset[1] = av_make_q(134217728, 1 << 28);
    color->ycc_to_rgb_offset[2] = av_make_q(134217728, 1 << 28);
    color->rgb_to_lms_matrix[0] = av_make_q( 7222, 16384);
    color->rgb_to_lms_matrix[1] = av_make_q( 8771, 16384);
    color->rgb_to_lms_matrix[2] = av_make_q(  390, 16384);
    color->rgb_to_lms_matrix[3] = av_make_q( 2654, 16384);
    color->rgb_to_lms_matrix[4] = av_make_q(12430, 16384);
    color->rgb_to_lms_matrix[5] = av_make_q( 1300, 16384);
    color->rgb_to_lms_matrix[6] = av_make_q(    0, 16384);
    color->rgb_to_lms_matrix[7] = av_make_q(  422, 16384);
    color->rgb_to_lms_matrix[8] = av_make_q(15962, 16384);
    color->signal_color_space = 0;

    return 0;
}
