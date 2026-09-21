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

#include "libavformat/mov.c"

enum { VIDEO_ENTRY_SIZE = 86, BV2C_HEADER_SIZE = 18, MAX_CHILDREN_SIZE = 128 };

static const uint8_t bv2c[] = {
    1, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    3,                            /* Array count */
    0x8f, 0, 1, 0, 2, 0, 0x79,    /* SPS with an explicit count */
    0x8c, 0, 2, 0, 0x61,          /* OPI */
    0x8d, 0, 2, 0, 0x69,          /* DCI */
};

typedef struct ExpectedTrack {
    enum AVCodecID codec_id;
    const uint8_t *extradata;
    int extradata_size;
    int error;
    uint32_t previous_tag;
} ExpectedTrack;

static int write_box(uint8_t *dst, uint32_t type, const uint8_t *data, int size)
{
    AV_WB32(dst, 8 + size);
    AV_WL32(dst + 4, type);
    memcpy(dst + 8, data, size);
    return 8 + size;
}

static int write_sinf(uint8_t *dst, uint32_t format)
{
    uint8_t frma[12], tag[4];

    AV_WL32(tag, format);
    write_box(frma, MKTAG('f','r','m','a'), tag, sizeof(tag));
    return write_box(dst, MKTAG('s','i','n','f'), frma, sizeof(frma));
}

static int check_entry(uint32_t tag, const uint8_t *children, int children_size,
                       const ExpectedTrack *expected)
{
    static const uint8_t padding[AV_INPUT_BUFFER_PADDING_SIZE];
    AVFormatContext *format = avformat_alloc_context();
    MOVContext mov = { .fc = format, .cur_item_id = -1, .isom = 1 };
    MOVStreamContext sc = { 0 };
    uint8_t entry[VIDEO_ENTRY_SIZE + MAX_CHILDREN_SIZE] = { 0 };
    int entry_size = VIDEO_ENTRY_SIZE + children_size;
    AVCodecParameters *par;
    AVStream *st;
    FFIOContext io;
    int result, ret = 1;

    if (!format || !(st = avformat_new_stream(format, NULL)))
        goto end;
    par = st->codecpar;

    AV_WB32(entry, entry_size);
    AV_WL32(entry + 4, tag);
    AV_WB16(entry + 14, 1);
    memcpy(entry + VIDEO_ENTRY_SIZE, children, children_size);
    ffio_init_read_context(&io, entry, entry_size);
    par->codec_type = AVMEDIA_TYPE_VIDEO;
    par->codec_tag = expected->previous_tag;
    if (expected->previous_tag)
        format->video_codec_id = expected->codec_id;
    st->priv_data = &sc;
    result = ff_mov_read_stsd_entries(&mov, &io.pub, 1);
    st->priv_data = NULL;

    if (result != expected->error ||
        par->extradata_size != expected->extradata_size ||
        (!result && par->codec_id != expected->codec_id) ||
        (par->extradata_size &&
         (!par->extradata ||
          memcmp(par->extradata, expected->extradata, par->extradata_size) ||
          memcmp(par->extradata + par->extradata_size, padding, sizeof(padding))))) {
        av_log(format, AV_LOG_ERROR,
               "Unexpected %s entry: status %d, codec %d, extradata size %d\n",
               av_fourcc2str(tag), result, par->codec_id, par->extradata_size);
        goto end;
    }
    ret = 0;

end:
    avformat_free_context(format);
    return ret;
}

int main(void)
{
    const uint32_t bvc2_tag = MKTAG('b','v','c','2');
    const uint32_t bv2c_tag = MKTAG('b','v','2','C');
    const uint32_t encv_tag = MKTAG('e','n','c','v');
    const uint32_t avc1_tag = MKTAG('a','v','c','1');
    const uint8_t avcc[] = { 1, 0x64, 0, 0x1f };
    const uint8_t avc_esds[] = {
        0, 0, 0, 0,                                /* version and flags */
        3, 21, 0, 1, 0,                            /* ES descriptor */
        4, 13, 0x21, 0x11, 0, 0, 0, 0, 0, 0, 0,   /* AVC decoder config */
        0, 0, 0, 0,
        6, 1, 2,                                    /* SL config */
    };
    uint8_t vvcc[1 + sizeof(bv2c) - BV2C_HEADER_SIZE] = { 0xfa };
    const ExpectedTrack vvc = { AV_CODEC_ID_VVC, vvcc, sizeof(vvcc) };
    const ExpectedTrack avc = { AV_CODEC_ID_H264, avcc, sizeof(avcc) };
    const ExpectedTrack avc_without_extradata = { .codec_id = AV_CODEC_ID_H264 };
    const ExpectedTrack truncated = { .error = AVERROR_INVALIDDATA };
    const ExpectedTrack unsupported = { .error = AVERROR_PATCHWELCOME };
    ExpectedTrack forced_vvc = vvc;
    uint8_t children[MAX_CHILDREN_SIZE];
    uint8_t invalid[sizeof(bv2c) + 1];
    int size, config_size;

    memcpy(vvcc + 1, bv2c + BV2C_HEADER_SIZE, sizeof(vvcc) - 1);
    config_size = write_box(children, bv2c_tag, bv2c, sizeof(bv2c));
    forced_vvc.previous_tag = MKTAG('v','v','c','1');
    if (check_entry(bvc2_tag, children, config_size, &vvc) ||
        check_entry(bvc2_tag, children, config_size, &forced_vvc))
        return 1;

    /* An encrypted entry can place its original format before or after bv2C. */
    size = config_size + write_sinf(children + config_size, bvc2_tag);
    if (check_entry(encv_tag, children, size, &vvc))
        return 1;
    size = write_sinf(children, bvc2_tag);
    size += write_box(children + size, bv2c_tag, bv2c, sizeof(bv2c));
    if (check_entry(encv_tag, children, size, &vvc))
        return 1;

    size = write_box(children, bv2c_tag, bv2c, sizeof(bv2c));
    size += write_box(children + size, MKTAG('a','v','c','C'), avcc, sizeof(avcc));
    if (check_entry(avc1_tag, children, size, &avc))
        return 1;
    size += write_sinf(children + size, avc1_tag);
    if (check_entry(encv_tag, children, size, &avc))
        return 1;
    children[8] = 2; /* Ignore unsupported bv2C versions in AVC entries. */
    if (check_entry(encv_tag, children, size, &avc))
        return 1;

    /* A conflicting frma does not override the codec identified by esds. */
    size = write_box(children, bv2c_tag, bv2c, sizeof(bv2c));
    size += write_box(children + size, MKTAG('e','s','d','s'),
                      avc_esds, sizeof(avc_esds));
    size += write_sinf(children + size, bvc2_tag);
    if (check_entry(encv_tag, children, size, &avc_without_extradata))
        return 1;

    for (int payload_size = 1; payload_size < sizeof(bv2c); payload_size++) {
        size = write_box(children, bv2c_tag, bv2c, payload_size);
        if (check_entry(bvc2_tag, children, size, &truncated))
            return 1;
    }
    memcpy(invalid, bv2c, sizeof(bv2c));
    invalid[sizeof(bv2c)] = 0;
    size = write_box(children, bv2c_tag, invalid, sizeof(invalid));
    if (check_entry(bvc2_tag, children, size, &truncated))
        return 1;

    invalid[0] = 2;
    size = write_box(children, bv2c_tag, invalid, sizeof(bv2c));
    return check_entry(bvc2_tag, children, size, &unsupported);
}
