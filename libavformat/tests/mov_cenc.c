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

static int resolve_key(void *opaque, const uint8_t kid[16], uint8_t key[16])
{
    int *calls = opaque;

    if (kid[0] != 1)
        return AVERROR_INVALIDDATA;
    (*calls)++;
    if (*calls == 1)
        return AVERROR_EXIT;

    memset(key, 0, 16);
    return 0;
}

int main(void)
{
    AVFormatContext *parent = avformat_alloc_context();
    AVFormatContext *child  = avformat_alloc_context();
    MOVContext mov = { .fc = child };
    MOVEncryptionIndex index = { 0 };
    uint8_t kid[16] = { 4 }, iv[16] = { 0 }, data[16] = { 0 };
    AVEncryptionInfo sample = {
        .scheme = MKBETAG('c', 'e', 'n', 'c'),
        .key_id = kid, .key_id_size = sizeof(kid),
        .iv = iv, .iv_size = sizeof(iv),
    };
    MOVStreamContext sc = {
        .cenc.default_encrypted_sample = &sample,
        .cenc.encryption_index = &index,
    };
    AVPacket pkt = { .data = data, .size = sizeof(data) };
    uint8_t key[16], default_key[16] = { 2 }, configured_key[16] = { 3 };
    int calls = 0, ret = 1;

    if (!parent || !child)
        goto end;
    avformat_set_cenc_key_callback(parent, resolve_key, &calls);
    ff_copy_cenc_key_callback(child, parent);

    /* Configured keys take precedence over the callback. */
    mov.decryption_default_key = default_key;
    mov.decryption_default_key_len = sizeof(default_key);
    if (av_dict_set(&mov.decryption_keys, "04000000000000000000000000000000",
                    "03000000000000000000000000000000", 0) < 0 ||
        get_key_from_kid(key, sizeof(key), &mov, &sample) < 0 ||
        memcmp(key, configured_key, sizeof(key)))
        goto end;
    kid[0] = 1;
    if (get_key_from_kid(key, sizeof(key), &mov, &sample) < 0 ||
        memcmp(key, default_key, sizeof(key)) || calls)
        goto end;

    /* An interrupted lookup must not initialize the cipher. */
    mov.decryption_default_key = NULL;
    if (cenc_filter(&mov, NULL, &sc, &pkt, 0) != AVERROR_EXIT ||
        calls != 1 || sc.cenc.aes_ctr)
        goto end;
    av_dict_free(&mov.decryption_keys);
    if (cenc_filter(&mov, NULL, &sc, &pkt, 0) < 0 ||
        calls != 2 || !memcmp(data, iv, sizeof(data)))
        goto end;
    /* Reusing the same IV reverses the first pass without another lookup. */
    if (cenc_filter(&mov, NULL, &sc, &pkt, 0) < 0 ||
        calls != 2 || memcmp(data, iv, sizeof(data)))
        goto end;

    avformat_set_cenc_key_callback(child, NULL, NULL);
    if (cenc_filter(&mov, NULL, &sc, &pkt, 0) < 0 ||
        !av_packet_get_side_data(&pkt, AV_PKT_DATA_ENCRYPTION_INFO, NULL))
        goto end;
    ret = 0;

end:
    av_packet_unref(&pkt);
    av_aes_ctr_free(sc.cenc.aes_ctr);
    av_dict_free(&mov.decryption_keys);
    avformat_free_context(child);
    avformat_free_context(parent);
    return ret;
}
