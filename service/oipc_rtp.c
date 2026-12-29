/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * RTP depacketiser for H.264 (RFC 6184) and H.265 (RFC 7798): in-order RTP
 * after a small reorder window, frame assembly by timestamp and marker bit,
 * Annex-B access units for the hardware decoder.
 */
#include "oipc_rtp.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define OIPC_RTP_HDR_MIN 12u
#define OIPC_RTP_MAX_PKT 2048u
#define OIPC_RTP_MAX_AU (4u << 20)
#define OIPC_RTP_PS_MAX 4096u
#define OIPC_RTP_DEFAULT_REORDER 64u
#define OIPC_RTP_REORDER_MAX 256u
#define OIPC_RTP_FRAME_PKTS_MAX 256u

#define OIPC_ANNEXB_LEN 4u
static const uint8_t oipc_annexb[OIPC_ANNEXB_LEN] = {0, 0, 0, 1};

struct oipc_rtp_pkt {
    uint8_t data[OIPC_RTP_MAX_PKT];
    size_t len;
};

struct oipc_rtp {
    enum oipc_rtp_codec codec;
    void (*on_access_unit)(void *, const uint8_t *, size_t, int);
    void *on_ctx;
    unsigned reorder_depth;

    int have_seq;
    uint16_t next_seq;
    struct oipc_rtp_pkt *reorder;
    unsigned reorder_count;

    uint32_t frame_ts;
    int frame_active;
    int frame_marker_seen;
    int frame_gap;
    struct oipc_rtp_pkt *frame_pkts;
    unsigned frame_pkt_count;

    uint8_t *au;
    size_t au_len;
    size_t au_cap;

    uint8_t ps[OIPC_RTP_PS_MAX];
    size_t ps_len;

    int wait_keyframe;
    int fu_active;
    uint8_t fu_hdr[2];
    size_t fu_nal_len;

    /* H.264 FU-A */
    uint8_t h264_fu_indicator;
};

static uint16_t seq_after(uint16_t s) { return (uint16_t)(s + 1u); }

static int seq_less(uint16_t a, uint16_t b)
{
    return (uint16_t)(b - a) < 0x8000u;
}

static unsigned seq_diff(uint16_t from, uint16_t to)
{
    return (unsigned)((uint16_t)(to - from));
}

static uint32_t rtp_ts(const uint8_t *pkt)
{
    return ((uint32_t)pkt[4] << 24) | ((uint32_t)pkt[5] << 16) | ((uint32_t)pkt[6] << 8) |
           pkt[7];
}

static uint16_t rtp_seq(const uint8_t *pkt)
{
    return (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);
}

static size_t rtp_payload_off(const uint8_t *pkt, size_t len, size_t *pay_len)
{
    if (len < OIPC_RTP_HDR_MIN) {
        return 0;
    }
    unsigned cc = pkt[0] & 0x0fu;
    int ext = (pkt[0] >> 4) & 1;
    size_t off = OIPC_RTP_HDR_MIN + cc * 4u;
    if (off > len) {
        return 0;
    }
    if (ext) {
        if (off + 4u > len) {
            return 0;
        }
        uint16_t ext_len_words = (uint16_t)(((uint16_t)pkt[off + 2] << 8) | pkt[off + 3]);
        off += 4u + (size_t)ext_len_words * 4u;
        if (off > len) {
            return 0;
        }
    }
    *pay_len = len - off;
    return off;
}

static int append_annexb_nal(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *nal,
                             size_t nal_len)
{
    if (nal_len == 0) {
        return 0;
    }
    size_t need = *len + OIPC_ANNEXB_LEN + nal_len;
    if (need > OIPC_RTP_MAX_AU) {
        return -1;
    }
    if (need > *cap) {
        size_t new_cap = *cap ? *cap : 4096u;
        while (new_cap < need) {
            new_cap *= 2u;
        }
        if (new_cap > OIPC_RTP_MAX_AU) {
            new_cap = OIPC_RTP_MAX_AU;
        }
        uint8_t *p = realloc(*buf, new_cap);
        if (!p) {
            return -1;
        }
        *buf = p;
        *cap = new_cap;
    }
    memcpy(*buf + *len, oipc_annexb, OIPC_ANNEXB_LEN);
    *len += OIPC_ANNEXB_LEN;
    memcpy(*buf + *len, nal, nal_len);
    *len += nal_len;
    return 0;
}

static int h264_nal_type(const uint8_t *nal, size_t len)
{
    if (len < 1u) {
        return -1;
    }
    return (int)(nal[0] & 0x1fu);
}

static int h265_nal_type(const uint8_t *nal, size_t len)
{
    if (len < 2u) {
        return -1;
    }
    return (int)((nal[0] >> 1) & 0x3fu);
}

static int h264_is_ps(int type) { return type == 7 || type == 8; }

static int h265_is_ps(int type) { return type == 32 || type == 33 || type == 34; }

static int h264_is_key_nal(int type) { return type == 5; }

static int h265_is_key_nal(int type) { return type >= 16 && type <= 23; }

static int au_has_h264_ps(const uint8_t *au, size_t len)
{
    int sps = 0, pps = 0;
    size_t i = 0;
    while (i + OIPC_ANNEXB_LEN < len) {
        if (memcmp(au + i, oipc_annexb, OIPC_ANNEXB_LEN) != 0) {
            i++;
            continue;
        }
        i += OIPC_ANNEXB_LEN;
        if (i >= len) {
            break;
        }
        int t = h264_nal_type(au + i, len - i);
        if (t == 7) {
            sps = 1;
        }
        if (t == 8) {
            pps = 1;
        }
        i++;
    }
    return sps && pps;
}

static int au_has_h265_ps(const uint8_t *au, size_t len)
{
    int vps = 0, sps = 0, pps = 0;
    size_t i = 0;
    while (i + OIPC_ANNEXB_LEN < len) {
        if (memcmp(au + i, oipc_annexb, OIPC_ANNEXB_LEN) != 0) {
            i++;
            continue;
        }
        i += OIPC_ANNEXB_LEN;
        if (i + 1u >= len) {
            break;
        }
        int t = h265_nal_type(au + i, len - i);
        if (t == 32) {
            vps = 1;
        }
        if (t == 33) {
            sps = 1;
        }
        if (t == 34) {
            pps = 1;
        }
        i += 2u;
    }
    return vps && sps && pps;
}

static int store_ps(struct oipc_rtp *r, const uint8_t *nal, size_t nal_len, int is_h265)
{
    size_t need = OIPC_ANNEXB_LEN + nal_len;
    if (need > OIPC_RTP_PS_MAX) {
        return -1;
    }
    int type = is_h265 ? h265_nal_type(nal, nal_len) : h264_nal_type(nal, nal_len);
    if (type < 0) {
        return -1;
    }

    /* Replace same NAL type in the cache (scan and rebuild). */
    uint8_t tmp[OIPC_RTP_PS_MAX];
    size_t tmp_len = 0;
    size_t i = 0;
    while (i < r->ps_len) {
        if (memcmp(r->ps + i, oipc_annexb, OIPC_ANNEXB_LEN) != 0) {
            return -1;
        }
        i += OIPC_ANNEXB_LEN;
        size_t start = i;
        int old_type;
        if (is_h265) {
            if (i + 2u > r->ps_len) {
                return -1;
            }
            old_type = h265_nal_type(r->ps + i, r->ps_len - i);
            i += 2u;
            while (i < r->ps_len && memcmp(r->ps + i, oipc_annexb, OIPC_ANNEXB_LEN) != 0) {
                i++;
            }
        } else {
            if (i >= r->ps_len) {
                return -1;
            }
            old_type = h264_nal_type(r->ps + i, r->ps_len - i);
            i++;
            while (i < r->ps_len && memcmp(r->ps + i, oipc_annexb, OIPC_ANNEXB_LEN) != 0) {
                i++;
            }
        }
        size_t old_nal_len = i - start;
        if (old_type != type) {
            if (tmp_len + OIPC_ANNEXB_LEN + old_nal_len > sizeof tmp) {
                return -1;
            }
            memcpy(tmp + tmp_len, oipc_annexb, OIPC_ANNEXB_LEN);
            tmp_len += OIPC_ANNEXB_LEN;
            memcpy(tmp + tmp_len, r->ps + start, old_nal_len);
            tmp_len += old_nal_len;
        }
    }
    if (tmp_len + need > sizeof tmp) {
        return -1;
    }
    memcpy(tmp + tmp_len, oipc_annexb, OIPC_ANNEXB_LEN);
    tmp_len += OIPC_ANNEXB_LEN;
    memcpy(tmp + tmp_len, nal, nal_len);
    tmp_len += nal_len;
    memcpy(r->ps, tmp, tmp_len);
    r->ps_len = tmp_len;
    return 0;
}

static int depayload_h264(struct oipc_rtp *r, const uint8_t *pay, size_t pay_len, int *key_out)
{
    if (pay_len < 1u) {
        return -1;
    }
    int nal_type = (int)(pay[0] & 0x1fu);
    *key_out = 0;

    if (nal_type >= 1 && nal_type <= 23) {
        if (h264_is_key_nal(nal_type)) {
            *key_out = 1;
        }
        if (h264_is_ps(nal_type)) {
            if (store_ps(r, pay, pay_len, 0) != 0) {
                return -1;
            }
        }
        return append_annexb_nal(&r->au, &r->au_len, &r->au_cap, pay, pay_len);
    }
    if (nal_type == 24) {
        /* STAP-A */
        size_t off = 1u;
        while (off + 2u <= pay_len) {
            uint16_t sz = (uint16_t)(((uint16_t)pay[off] << 8) | pay[off + 1]);
            off += 2u;
            if (off + sz > pay_len || sz == 0u) {
                return -1;
            }
            const uint8_t *nal = pay + off;
            int t = h264_nal_type(nal, sz);
            if (t < 0) {
                return -1;
            }
            if (h264_is_key_nal(t)) {
                *key_out = 1;
            }
            if (h264_is_ps(t)) {
                if (store_ps(r, nal, sz, 0) != 0) {
                    return -1;
                }
            }
            if (append_annexb_nal(&r->au, &r->au_len, &r->au_cap, nal, sz) != 0) {
                return -1;
            }
            off += sz;
        }
        return off == pay_len ? 0 : -1;
    }
    if (nal_type == 28) {
        /* FU-A */
        if (pay_len < 2u) {
            return -1;
        }
        uint8_t fu_hdr = pay[1];
        int start = (fu_hdr >> 7) & 1;
        int end = (fu_hdr >> 6) & 1;
        int t = (int)(fu_hdr & 0x1fu);
        const uint8_t *frag = pay + 2u;
        size_t frag_len = pay_len - 2u;

        if (start && end) {
            uint8_t hdr = (uint8_t)((pay[0] & 0xe0u) | (unsigned)t);
            uint8_t nal[2048];
            if (frag_len + 1u > sizeof nal) {
                return -1;
            }
            nal[0] = hdr;
            memcpy(nal + 1, frag, frag_len);
            if (h264_is_key_nal(t)) {
                *key_out = 1;
            }
            if (h264_is_ps(t)) {
                if (store_ps(r, nal, 1u + frag_len, 0) != 0) {
                    return -1;
                }
            }
            return append_annexb_nal(&r->au, &r->au_len, &r->au_cap, nal, 1u + frag_len);
        }
        if (start) {
            r->fu_active = 1;
            r->fu_hdr[0] = (uint8_t)((pay[0] & 0xe0u) | (unsigned)t);
            r->fu_nal_len = 1;
            if (r->au_cap < r->au_len + OIPC_ANNEXB_LEN + 2048u) {
                size_t need = r->au_len + OIPC_ANNEXB_LEN + 2048u;
                uint8_t *p = realloc(r->au, need);
                if (!p) {
                    return -1;
                }
                r->au = p;
                r->au_cap = need;
            }
            memcpy(r->au + r->au_len, oipc_annexb, OIPC_ANNEXB_LEN);
            r->au_len += OIPC_ANNEXB_LEN;
            r->au[r->au_len++] = r->fu_hdr[0];
            if (frag_len) {
                if (r->au_len + frag_len > OIPC_RTP_MAX_AU) {
                    return -1;
                }
                memcpy(r->au + r->au_len, frag, frag_len);
                r->au_len += frag_len;
            }
            if (h264_is_key_nal(t)) {
                *key_out = 1;
            }
            return 0;
        }
        if (!r->fu_active) {
            return -1;
        }
        int expect_t = (int)(r->fu_hdr[0] & 0x1fu);
        if (t != expect_t) {
            return -1;
        }
        if (r->au_len + frag_len > OIPC_RTP_MAX_AU) {
            return -1;
        }
        memcpy(r->au + r->au_len, frag, frag_len);
        r->au_len += frag_len;
        if (end) {
            r->fu_active = 0;
            if (h264_is_ps(expect_t)) {
                size_t i = r->au_len;
                while (i >= OIPC_ANNEXB_LEN) {
                    if (memcmp(r->au + i - OIPC_ANNEXB_LEN, oipc_annexb, OIPC_ANNEXB_LEN) == 0) {
                        store_ps(r, r->au + i, r->au_len - i, 0);
                        break;
                    }
                    i--;
                }
            }
        }
        return 0;
    }
    return -1;
}

static int depayload_h265(struct oipc_rtp *r, const uint8_t *pay, size_t pay_len, int *key_out)
{
    if (pay_len < 2u) {
        return -1;
    }
    int nal_type = (int)((pay[0] >> 1) & 0x3fu);
    *key_out = 0;

    if (nal_type >= 0 && nal_type <= 47) {
        if (h265_is_key_nal(nal_type)) {
            *key_out = 1;
        }
        if (h265_is_ps(nal_type)) {
            if (store_ps(r, pay, pay_len, 1) != 0) {
                return -1;
            }
        }
        return append_annexb_nal(&r->au, &r->au_len, &r->au_cap, pay, pay_len);
    }
    if (nal_type == 48) {
        /* AP */
        size_t off = 2u;
        while (off + 2u <= pay_len) {
            uint16_t sz = (uint16_t)(((uint16_t)pay[off] << 8) | pay[off + 1]);
            off += 2u;
            if (off + sz > pay_len || sz < 2u) {
                return -1;
            }
            const uint8_t *nal = pay + off;
            int t = h265_nal_type(nal, sz);
            if (t < 0) {
                return -1;
            }
            if (h265_is_key_nal(t)) {
                *key_out = 1;
            }
            if (h265_is_ps(t)) {
                if (store_ps(r, nal, sz, 1) != 0) {
                    return -1;
                }
            }
            if (append_annexb_nal(&r->au, &r->au_len, &r->au_cap, nal, sz) != 0) {
                return -1;
            }
            off += sz;
        }
        return off == pay_len ? 0 : -1;
    }
    if (nal_type == 49) {
        /* FU */
        if (pay_len < 3u) {
            return -1;
        }
        uint8_t fu_hdr = pay[2];
        int start = (fu_hdr >> 7) & 1;
        int end = (fu_hdr >> 6) & 1;
        int t = (int)(fu_hdr & 0x3fu);
        const uint8_t *frag = pay + 3u;
        size_t frag_len = pay_len - 3u;

        uint8_t nal_hdr0 = (uint8_t)((pay[0] & 0x81u) | ((unsigned)t << 1));
        uint8_t nal_hdr1 = pay[1];

        if (start && end) {
            uint8_t nal[2048];
            if (2u + frag_len > sizeof nal) {
                return -1;
            }
            nal[0] = nal_hdr0;
            nal[1] = nal_hdr1;
            memcpy(nal + 2, frag, frag_len);
            if (h265_is_key_nal(t)) {
                *key_out = 1;
            }
            if (h265_is_ps(t)) {
                if (store_ps(r, nal, 2u + frag_len, 1) != 0) {
                    return -1;
                }
            }
            return append_annexb_nal(&r->au, &r->au_len, &r->au_cap, nal, 2u + frag_len);
        }
        if (start) {
            r->fu_active = 1;
            r->fu_hdr[0] = nal_hdr0;
            r->fu_hdr[1] = nal_hdr1;
            if (append_annexb_nal(&r->au, &r->au_len, &r->au_cap, r->fu_hdr, 2u) != 0) {
                return -1;
            }
            if (frag_len) {
                if (r->au_len + frag_len > OIPC_RTP_MAX_AU) {
                    return -1;
                }
                memcpy(r->au + r->au_len, frag, frag_len);
                r->au_len += frag_len;
            }
            if (h265_is_key_nal(t)) {
                *key_out = 1;
            }
            return 0;
        }
        if (!r->fu_active) {
            return -1;
        }
        int expect_t = (int)((r->fu_hdr[0] >> 1) & 0x3fu);
        if (t != expect_t) {
            return -1;
        }
        if (r->au_len + frag_len > OIPC_RTP_MAX_AU) {
            return -1;
        }
        memcpy(r->au + r->au_len, frag, frag_len);
        r->au_len += frag_len;
        if (end) {
            r->fu_active = 0;
            if (h265_is_ps(expect_t)) {
                size_t i = r->au_len;
                while (i >= OIPC_ANNEXB_LEN) {
                    if (memcmp(r->au + i - OIPC_ANNEXB_LEN, oipc_annexb, OIPC_ANNEXB_LEN) == 0) {
                        store_ps(r, r->au + i, r->au_len - i, 1);
                        break;
                    }
                    i--;
                }
            }
        }
        return 0;
    }
    return -1;
}

static void clear_frame(struct oipc_rtp *r)
{
    r->frame_active = 0;
    r->frame_marker_seen = 0;
    r->frame_gap = 0;
    r->frame_pkt_count = 0;
    r->au_len = 0;
    r->fu_active = 0;
}

static int frame_seq_ok(const struct oipc_rtp *r)
{
    if (r->frame_pkt_count == 0u) {
        return 1;
    }
    uint16_t min_s = (uint16_t)(((uint16_t)r->frame_pkts[0].data[2] << 8) | r->frame_pkts[0].data[3]);
    uint16_t max_s = min_s;
    for (unsigned i = 1; i < r->frame_pkt_count; i++) {
        const uint8_t *pkt = r->frame_pkts[i].data;
        uint16_t s = (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);
        if (seq_less(s, min_s)) {
            min_s = s;
        }
        if (seq_less(max_s, s)) {
            max_s = s;
        }
    }
    return seq_diff(min_s, max_s) + 1u == r->frame_pkt_count;
}

static int compare_seq_pkt(const void *a, const void *b)
{
    const struct oipc_rtp_pkt *pa = a;
    const struct oipc_rtp_pkt *pb = b;
    uint16_t sa = (uint16_t)(((uint16_t)pa->data[2] << 8) | pa->data[3]);
    uint16_t sb = (uint16_t)(((uint16_t)pb->data[2] << 8) | pb->data[3]);
    if (seq_less(sa, sb)) {
        return -1;
    }
    if (seq_less(sb, sa)) {
        return 1;
    }
    return 0;
}

static void emit_au(struct oipc_rtp *r, int keyframe, int damaged)
{
    if (r->au_len == 0u) {
        return;
    }
    if (damaged) {
        r->wait_keyframe = 1;
        return;
    }
    if (r->wait_keyframe && !keyframe) {
        return;
    }

    uint8_t *out = r->au;
    size_t out_len = r->au_len;
    uint8_t stack[OIPC_RTP_PS_MAX + OIPC_RTP_MAX_AU];
    int need_ps = 0;
    if (keyframe && r->ps_len) {
        if (r->codec == OIPC_RTP_H264) {
            need_ps = !au_has_h264_ps(r->au, r->au_len);
        } else {
            need_ps = !au_has_h265_ps(r->au, r->au_len);
        }
    }
    if (need_ps) {
        if (r->ps_len + r->au_len > sizeof stack) {
            r->wait_keyframe = 1;
            return;
        }
        memcpy(stack, r->ps, r->ps_len);
        memcpy(stack + r->ps_len, r->au, r->au_len);
        out = stack;
        out_len = r->ps_len + r->au_len;
    }

    r->wait_keyframe = 0;
    if (r->on_access_unit) {
        r->on_access_unit(r->on_ctx, out, out_len, keyframe);
    }
}

static void finish_frame(struct oipc_rtp *r)
{
    if (!r->frame_active) {
        return;
    }
    int damaged = r->frame_gap || !frame_seq_ok(r);
    int keyframe = 0;

    if (r->frame_pkt_count > 1u) {
        qsort(r->frame_pkts, r->frame_pkt_count, sizeof r->frame_pkts[0], compare_seq_pkt);
    }

    for (unsigned i = 0; i < r->frame_pkt_count; i++) {
        const uint8_t *pkt = r->frame_pkts[i].data;
        size_t len = r->frame_pkts[i].len;
        size_t pay_len;
        size_t off = rtp_payload_off(pkt, len, &pay_len);
        if (off == 0u) {
            damaged = 1;
            continue;
        }
        int key_part = 0;
        int rc;
        if (r->codec == OIPC_RTP_H264) {
            rc = depayload_h264(r, pkt + off, pay_len, &key_part);
        } else {
            rc = depayload_h265(r, pkt + off, pay_len, &key_part);
        }
        if (rc != 0) {
            damaged = 1;
            r->au_len = 0;
            r->fu_active = 0;
            break;
        }
        if (key_part) {
            keyframe = 1;
        }
    }

    if (r->fu_active) {
        damaged = 1;
    }

    emit_au(r, keyframe, damaged);
    clear_frame(r);
}

static void note_seq_gap(struct oipc_rtp *r)
{
    if (r->frame_active) {
        r->frame_gap = 1;
    }
}

static int push_frame_pkt(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    if (r->frame_pkt_count >= OIPC_RTP_FRAME_PKTS_MAX) {
        r->frame_gap = 1;
        return -1;
    }
    if (len > OIPC_RTP_MAX_PKT) {
        return -1;
    }
    struct oipc_rtp_pkt *slot = &r->frame_pkts[r->frame_pkt_count++];
    memcpy(slot->data, pkt, len);
    slot->len = len;
    return 0;
}

static void process_rtp(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    if (len < OIPC_RTP_HDR_MIN) {
        return;
    }
    if ((pkt[0] >> 6) != 2u) {
        return;
    }
    uint32_t ts = ((uint32_t)pkt[4] << 24) | ((uint32_t)pkt[5] << 16) | ((uint32_t)pkt[6] << 8) |
                pkt[7];
    int marker = (pkt[1] >> 7) & 1;

    if (r->frame_active && ts != r->frame_ts) {
        finish_frame(r);
    }
    if (!r->frame_active) {
        r->frame_ts = ts;
        r->frame_active = 1;
        r->frame_marker_seen = 0;
        r->frame_gap = 0;
        r->frame_pkt_count = 0;
        r->au_len = 0;
        r->fu_active = 0;
    }

    if (push_frame_pkt(r, pkt, len) != 0) {
        r->frame_gap = 1;
    }
    if (marker) {
        r->frame_marker_seen = 1;
        finish_frame(r);
    }
}

static struct oipc_rtp_pkt *find_reorder(struct oipc_rtp *r, uint16_t seq)
{
    for (unsigned i = 0; i < r->reorder_count; i++) {
        uint16_t s = (uint16_t)(((uint16_t)r->reorder[i].data[2] << 8) | r->reorder[i].data[3]);
        if (s == seq) {
            return &r->reorder[i];
        }
    }
    return NULL;
}

static int reorder_insert(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    if (len > OIPC_RTP_MAX_PKT) {
        return -1;
    }
    uint16_t seq = (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);
    if (find_reorder(r, seq)) {
        return 0;
    }
    if (r->reorder_count >= r->reorder_depth) {
        return -1;
    }
    struct oipc_rtp_pkt *slot = &r->reorder[r->reorder_count++];
    memcpy(slot->data, pkt, len);
    slot->len = len;
    return 0;
}

static void reorder_drain(struct oipc_rtp *r)
{
    for (;;) {
        struct oipc_rtp_pkt *slot = find_reorder(r, r->next_seq);
        if (!slot) {
            break;
        }
        uint8_t buf[OIPC_RTP_MAX_PKT];
        size_t len = slot->len;
        memcpy(buf, slot->data, len);
        *slot = r->reorder[--r->reorder_count];
        process_rtp(r, buf, len);
        r->next_seq = seq_after(r->next_seq);
    }
}

static void reorder_skip_to(struct oipc_rtp *r, uint16_t seq)
{
    while (r->next_seq != seq) {
        note_seq_gap(r);
        r->next_seq = seq_after(r->next_seq);
    }
}

static void reorder_advance_on_new_ts(struct oipc_rtp *r, uint16_t seq, uint32_t ts)
{
    if (!r->reorder_count || !seq_less(r->next_seq, seq)) {
        return;
    }
    uint32_t buf_min_ts = UINT32_MAX;
    uint16_t buf_min_seq = 0xffffu;
    int have_min = 0;
    for (unsigned i = 0; i < r->reorder_count; i++) {
        uint32_t t = rtp_ts(r->reorder[i].data);
        uint16_t s = rtp_seq(r->reorder[i].data);
        if (t < buf_min_ts) {
            buf_min_ts = t;
        }
        if (!have_min || seq_less(s, buf_min_seq)) {
            buf_min_seq = s;
            have_min = 1;
        }
    }
    if (ts <= buf_min_ts) {
        return;
    }
    if (have_min && seq_less(buf_min_seq, seq)) {
        reorder_skip_to(r, buf_min_seq);
        reorder_drain(r);
    }
    if (seq_less(r->next_seq, seq)) {
        reorder_skip_to(r, seq);
    }
}

static void reorder_drop_old(struct oipc_rtp *r, uint16_t limit)
{
    unsigned i = 0;
    while (i < r->reorder_count) {
        uint16_t s = (uint16_t)(((uint16_t)r->reorder[i].data[2] << 8) | r->reorder[i].data[3]);
        if (seq_less(s, limit)) {
            r->reorder[i] = r->reorder[--r->reorder_count];
        } else {
            i++;
        }
    }
}

struct oipc_rtp *oipc_rtp_create(const struct oipc_rtp_cfg *cfg)
{
    if (!cfg || !cfg->on_access_unit) {
        return NULL;
    }
  if (cfg->codec != OIPC_RTP_H264 && cfg->codec != OIPC_RTP_H265) {
        return NULL;
    }
    unsigned depth = cfg->reorder_depth ? cfg->reorder_depth : OIPC_RTP_DEFAULT_REORDER;
    if (depth < 1u || depth > OIPC_RTP_REORDER_MAX) {
        return NULL;
    }

    struct oipc_rtp *r = calloc(1, sizeof *r);
    if (!r) {
        return NULL;
    }
    r->codec = cfg->codec;
    r->on_access_unit = cfg->on_access_unit;
    r->on_ctx = cfg->on_ctx;
    r->reorder_depth = depth;
    r->reorder = calloc(depth, sizeof *r->reorder);
    r->frame_pkts = calloc(OIPC_RTP_FRAME_PKTS_MAX, sizeof *r->frame_pkts);
    if (!r->reorder || !r->frame_pkts) {
        oipc_rtp_destroy(r);
        return NULL;
    }
    r->wait_keyframe = 1;
    return r;
}

void oipc_rtp_destroy(struct oipc_rtp *rtp)
{
    if (!rtp) {
        return;
    }
    free(rtp->au);
    free(rtp->reorder);
    free(rtp->frame_pkts);
    free(rtp);
}

void oipc_rtp_reset(struct oipc_rtp *rtp)
{
    if (!rtp) {
        return;
    }
    clear_frame(rtp);
    rtp->reorder_count = 0;
    rtp->have_seq = 0;
    rtp->wait_keyframe = 1;
    rtp->fu_active = 0;
}

void oipc_rtp_flush(struct oipc_rtp *rtp)
{
    if (!rtp) {
        return;
    }
    if (rtp->frame_active && !rtp->frame_marker_seen) {
        rtp->frame_gap = 1;
        finish_frame(rtp);
    }
}

int oipc_rtp_input(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    if (!r || !pkt) {
        return -1;
    }
    if ((pkt[0] >> 6) != 2u || len < OIPC_RTP_HDR_MIN) {
        return -1;
    }
    size_t pay_len;
    if (rtp_payload_off(pkt, len, &pay_len) == 0u) {
        return -1;
    }
    if (pay_len == 0u) {
        return -1;
    }

    uint16_t seq = rtp_seq(pkt);
    uint32_t ts = rtp_ts(pkt);

    if (!r->have_seq) {
        r->next_seq = seq;
        r->have_seq = 1;
    }

    reorder_advance_on_new_ts(r, seq, ts);

    if (seq == r->next_seq) {
        process_rtp(r, pkt, len);
        r->next_seq = seq_after(r->next_seq);
        reorder_drain(r);
        return 0;
    }

    if (seq_less(seq, r->next_seq)) {
        return 0;
    }

    unsigned gap = seq_diff(r->next_seq, seq);
    if (gap > r->reorder_depth) {
        reorder_skip_to(r, seq);
        process_rtp(r, pkt, len);
        r->next_seq = seq_after(r->next_seq);
        reorder_drop_old(r, r->next_seq);
        reorder_drain(r);
        return 0;
    }

    if (reorder_insert(r, pkt, len) != 0) {
        note_seq_gap(r);
        return 0;
    }
    return 0;
}