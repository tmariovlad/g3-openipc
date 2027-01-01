/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * RTP depacketiser for H.264 (RFC 6184) and H.265 (RFC 7798): in-order RTP
 * after a small reorder window, frame assembly by timestamp and marker bit,
 * Annex-B access units for the hardware decoder. Pictures that come in strips have an assembly of their own, at the end.
 */
#include "oipc_rtp.h"
#include "oipc_fuzz.h"
#include "oipc_strip_ext.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define OIPC_RTP_HDR_MIN 12u
#define OIPC_RTP_MAX_PKT 4096u
#define OIPC_RTP_MAX_AU (4u << 20)
#define OIPC_RTP_PS_MAX 4096u
#define OIPC_RTP_DEFAULT_REORDER 64u
#define OIPC_RTP_REORDER_MAX 256u

#define OIPC_ANNEXB_LEN 4u
static const uint8_t oipc_annexb[OIPC_ANNEXB_LEN] = {0, 0, 0, 1};

#ifdef OIPC_FUZZ_COUNTERS
#define RTP_HIT(F) (oipc_rtp_fuzz_mut()->F++)
#else
#define RTP_HIT(F) ((void)0)
#endif

/* Packets kept for the strips: a few pictures, a keyframe's strip among them. A power of two */
#define OIPC_RTP_STRIP_WINDOW 512u
/* A strip so many pictures behind is no late one: the sender began to count anew. */
#define OIPC_RTP_STRIP_LATE 32

struct oipc_rtp_pkt {
    uint8_t data[OIPC_RTP_MAX_PKT];
    size_t len;
};

struct strip_pkt {
    int used;
    uint64_t seq;     /* not wrapped */
    uint64_t picture; /* the same */
    struct oipc_strip_ext ext;
    size_t pay_off;
    size_t pay_len;
    uint8_t data[OIPC_RTP_MAX_PKT];
};

/* A strip that is whole, but has to wait */
struct strip_wait {
    uint64_t seq; /* its first packet */
    uint64_t picture;
    uint64_t since;
    int strip;
    int timed; /* `since` is known */
};

struct strip_rx {
    struct strip_pkt *pkt; /* OIPC_RTP_STRIP_WINDOW, by sequence number; NULL until strips come */
    uint64_t came[OIPC_RTP_STRIP_WINDOW]; /* the sequence numbers that came, also of packets that were of no use */
    int have_seq;
    int begins;
    uint64_t seq;          /* the newest */
    uint64_t picture;
    uint64_t began;        /* the picture that the stream began with */
    uint64_t done[OIPC_STRIPS_MAX]; /* the newest picture of each strip that came out */
    uint64_t done_seq[OIPC_STRIPS_MAX]; /* and its last packet; before the first strip what was before the stream */
    unsigned fec_k;                     /* see oipc_rtp_strips_repaired() */
    struct strip_wait wait[OIPC_RTP_STRIP_FEC_K]; /* by picture, then by strip */
    unsigned waiting;
    struct oipc_rtp_pkt stray; /* much too old; len 0: none */
    struct oipc_rtp *work; /* puts a strip's packets together; a second one, so that whole pictures have theirs for themselves */
};

struct oipc_rtp {
    enum oipc_rtp_codec codec;
    void (*on_access_unit)(void *, const uint8_t *, size_t, int);
    void *on_ctx;
    unsigned reorder_depth;
    unsigned damaged_run_max;
    unsigned damaged_run;
    unsigned keyframe_wait_max;
    unsigned keyframe_waited;

    int have_seq;
    uint16_t next_seq;
    struct oipc_rtp_pkt *reorder;
    unsigned reorder_count;

    uint32_t frame_ts;
    int frame_active;
    int frame_marker_seen;
    int frame_gap;
    int frame_keyframe;
    int pending_gap;

    uint8_t *au;
    size_t au_len;
    size_t au_cap;

    /*
     * Parameter sets stored by NAL type with explicit length (no start-code scan).
     * H.264: index 0 = SPS (7), 1 = PPS (8).
     * H.265: index 0 = VPS (32), 1 = SPS (33), 2 = PPS (34).
     */
    size_t ps_slot_len[3];
    uint8_t ps_slot[3][OIPC_RTP_PS_MAX / 3u + 1u];

    int wait_keyframe;
    /* After join, reset or sender resync: require first VCL slice before key emit. */
    int strict_key_slice;
    int ts_span_gap;
    int fu_active;
    uint8_t fu_hdr[2];
    size_t fu_nal_off;

    /* H.264 FU-A */
    uint8_t h264_fu_indicator;

    /* Restart confirmation state for very old sequence numbers. */
    int restart_probe_valid;
    uint16_t restart_probe_seq;
    struct oipc_rtp_pkt restart_probe_pkt;

    void (*on_strip)(void *, const struct oipc_rtp_strip *, const uint8_t *, size_t);
    struct strip_rx strips;
};

static uint16_t seq_after(uint16_t s) { return (uint16_t)(s + 1u); }

static int seq_less(uint16_t a, uint16_t b)
{
    return a != b && (uint16_t)(b - a) < 0x8000u;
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
    size_t payload_len = len - off;
    if (pkt[0] & 0x20u) {
        if (payload_len == 0u) {
            return 0;
        }
        uint8_t pad = pkt[len - 1u];
        if (pad == 0u || (size_t)pad > payload_len) {
            return 0;
        }
        payload_len -= (size_t)pad;
    }
    *pay_len = payload_len;
    return off;
}

static int au_reserve(struct oipc_rtp *r, size_t add_len)
{
    if (add_len == 0u) {
        return 0;
    }
    if (add_len > OIPC_RTP_MAX_AU - r->au_len) {
        return -1;
    }
    size_t need = r->au_len + add_len;
    if (need <= r->au_cap) {
        return 0;
    }
    size_t new_cap = r->au_cap ? r->au_cap : 4096u;
    while (new_cap < need && new_cap < OIPC_RTP_MAX_AU) {
        size_t grown = new_cap * 2u;
        new_cap = grown > OIPC_RTP_MAX_AU ? OIPC_RTP_MAX_AU : grown;
        if (new_cap == OIPC_RTP_MAX_AU) {
            break;
        }
    }
    if (new_cap < need) {
        new_cap = need;
    }
    if (new_cap > OIPC_RTP_MAX_AU) {
        return -1;
    }
    uint8_t *p = realloc(r->au, new_cap);
    if (!p) {
        return -1;
    }
    r->au = p;
    r->au_cap = new_cap;
    return 0;
}

static int au_append(struct oipc_rtp *r, const uint8_t *data, size_t len)
{
    if (len == 0u) {
        return 0;
    }
    if (au_reserve(r, len) != 0) {
        return -1;
    }
    memcpy(r->au + r->au_len, data, len);
    r->au_len += len;
    return 0;
}

static int append_annexb_nal(struct oipc_rtp *r, const uint8_t *nal, size_t nal_len)
{
    if (nal_len == 0u) {
        return 0;
    }
    size_t need = OIPC_ANNEXB_LEN + nal_len;
    if (need > OIPC_RTP_MAX_AU) {
        return -1;
    }
    if (au_append(r, oipc_annexb, OIPC_ANNEXB_LEN) != 0) {
        return -1;
    }
    return au_append(r, nal, nal_len);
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

static int h264_is_vcl(int type) { return type >= 1 && type <= 5; }

static int h265_is_vcl(int type) { return type <= 31; }

static int nal_first_vcl_slice_ok(enum oipc_rtp_codec codec, const uint8_t *nal, size_t len)
{
    if (codec == OIPC_RTP_H264) {
        int t = h264_nal_type(nal, len);
        if (!h264_is_vcl(t)) {
            return 0;
        }
        if (len < 2u) {
            return 0;
        }
        return (nal[1] & 0x80u) != 0u;
    }
    int t = h265_nal_type(nal, len);
    if (!h265_is_vcl(t)) {
        return 0;
    }
    if (len < 3u) {
        return 0;
    }
    return (nal[2] & 0x80u) != 0u;
}

static int au_first_vcl_slice_ok(const struct oipc_rtp *r)
{
    const uint8_t *au = r->au;
    size_t len = r->au_len;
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
        int is_vcl;
        if (r->codec == OIPC_RTP_H264) {
            is_vcl = h264_is_vcl(h264_nal_type(au + i, len - i));
        } else {
            is_vcl = h265_is_vcl(h265_nal_type(au + i, len - i));
        }
        if (is_vcl) {
            return nal_first_vcl_slice_ok(r->codec, au + i, len - i);
        }
        i += r->codec == OIPC_RTP_H264 ? 1u : 2u;
    }
    return 0;
}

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

static int ps_type_slot(int type, int is_h265)
{
    if (is_h265) {
        if (type == 32) {
            return 0;
        }
        if (type == 33) {
            return 1;
        }
        if (type == 34) {
            return 2;
        }
        return -1;
    }
    if (type == 7) {
        return 0;
    }
    if (type == 8) {
        return 1;
    }
    return -1;
}

static size_t ps_cache_bytes(const struct oipc_rtp *r, int is_h265)
{
    size_t total = 0;
    unsigned n = is_h265 ? 3u : 2u;
    for (unsigned i = 0; i < n; i++) {
        if (r->ps_slot_len[i]) {
            total += OIPC_ANNEXB_LEN + r->ps_slot_len[i];
        }
    }
    return total;
}

static int store_ps(struct oipc_rtp *r, const uint8_t *nal, size_t nal_len, int is_h265)
{
    if (nal_len == 0u || nal_len > sizeof r->ps_slot[0]) {
        return -1;
    }
    int type = is_h265 ? h265_nal_type(nal, nal_len) : h264_nal_type(nal, nal_len);
    if (type < 0) {
        return -1;
    }
    int slot = ps_type_slot(type, is_h265);
    if (slot < 0) {
        return -1;
    }
    memcpy(r->ps_slot[slot], nal, nal_len);
    r->ps_slot_len[slot] = nal_len;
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
        RTP_HIT(h264_single);
        if (h264_is_key_nal(nal_type)) {
            *key_out = 1;
        }
        if (h264_is_ps(nal_type)) {
            if (store_ps(r, pay, pay_len, 0) != 0) {
                return -1;
            }
        }
        return append_annexb_nal(r, pay, pay_len);
    }
    if (nal_type == 24) {
        RTP_HIT(h264_stap);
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
            if (append_annexb_nal(r, nal, sz) != 0) {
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
        uint8_t nal_hdr = (uint8_t)((pay[0] & 0xe0u) | (unsigned)t);

        if (start) {
            if (r->fu_active) {
                return -1;
            }
            size_t nal_off = r->au_len + OIPC_ANNEXB_LEN;
            if (au_append(r, oipc_annexb, OIPC_ANNEXB_LEN) != 0 || au_append(r, &nal_hdr, 1u) != 0 ||
                au_append(r, frag, frag_len) != 0) {
                return -1;
            }
            if (h264_is_key_nal(t)) {
                *key_out = 1;
            }
            if (!end) {
                r->fu_active = 1;
                r->fu_hdr[0] = nal_hdr;
                r->fu_nal_off = nal_off;
                return 0;
            }
            if (h264_is_ps(t) &&
                store_ps(r, r->au + nal_off, r->au_len - nal_off, 0) != 0) {
                return -1;
            }
            RTP_HIT(h264_fu);
            return 0;
        }
        if (!r->fu_active) {
            return -1;
        }
        int expect_t = (int)(r->fu_hdr[0] & 0x1fu);
        if (t != expect_t) {
            return -1;
        }
        if (au_append(r, frag, frag_len) != 0) {
            return -1;
        }
        if (end) {
            r->fu_active = 0;
            if (h264_is_ps(expect_t) &&
                store_ps(r, r->au + r->fu_nal_off, r->au_len - r->fu_nal_off, 0) != 0) {
                return -1;
            }
            RTP_HIT(h264_fu);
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
        RTP_HIT(h265_single);
        if (h265_is_key_nal(nal_type)) {
            *key_out = 1;
        }
        if (h265_is_ps(nal_type)) {
            if (store_ps(r, pay, pay_len, 1) != 0) {
                return -1;
            }
        }
        return append_annexb_nal(r, pay, pay_len);
    }
    if (nal_type == 48) {
        RTP_HIT(h265_ap);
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
            if (append_annexb_nal(r, nal, sz) != 0) {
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

        if (start) {
            if (r->fu_active) {
                return -1;
            }
            size_t nal_off = r->au_len + OIPC_ANNEXB_LEN;
            if (au_append(r, oipc_annexb, OIPC_ANNEXB_LEN) != 0 || au_append(r, &nal_hdr0, 1u) != 0 ||
                au_append(r, &nal_hdr1, 1u) != 0 || au_append(r, frag, frag_len) != 0) {
                return -1;
            }
            if (h265_is_key_nal(t)) {
                *key_out = 1;
            }
            if (!end) {
                r->fu_active = 1;
                r->fu_hdr[0] = nal_hdr0;
                r->fu_hdr[1] = nal_hdr1;
                r->fu_nal_off = nal_off;
                return 0;
            }
            if (h265_is_ps(t) &&
                store_ps(r, r->au + nal_off, r->au_len - nal_off, 1) != 0) {
                return -1;
            }
            RTP_HIT(h265_fu);
            return 0;
        }
        if (!r->fu_active) {
            return -1;
        }
        int expect_t = (int)((r->fu_hdr[0] >> 1) & 0x3fu);
        if (t != expect_t) {
            return -1;
        }
        if (au_append(r, frag, frag_len) != 0) {
            return -1;
        }
        if (end) {
            r->fu_active = 0;
            if (h265_is_ps(expect_t) &&
                store_ps(r, r->au + r->fu_nal_off, r->au_len - r->fu_nal_off, 1) != 0) {
                return -1;
            }
            RTP_HIT(h265_fu);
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
    r->frame_keyframe = 0;
    r->au_len = 0;
    r->fu_active = 0;
}

static void note_damaged_picture(struct oipc_rtp *r)
{
    r->damaged_run++;
    if (!r->wait_keyframe && r->damaged_run >= r->damaged_run_max) {
        r->wait_keyframe = 1;
        r->keyframe_waited = 0;
    }
}

static int ps_complete(const struct oipc_rtp *r)
{
    return r->ps_slot_len[0] && r->ps_slot_len[1] && (r->codec == OIPC_RTP_H264 || r->ps_slot_len[2]);
}

static void emit_au(struct oipc_rtp *r, int keyframe, int damaged)
{
    int without_keyframe = 0;

    if (damaged) {
        note_damaged_picture(r);
        RTP_HIT(emit_damaged);
        return;
    }
    if (r->au_len == 0u) {
        return;
    }
    if (r->wait_keyframe && !keyframe) {
        if (r->keyframe_wait_max == 0u || !ps_complete(r) || ++r->keyframe_waited < r->keyframe_wait_max) {
            return;
        }
        without_keyframe = 1;
    }
    if (keyframe && r->strict_key_slice && !au_first_vcl_slice_ok(r)) {
        r->wait_keyframe = 1;
        return;
    }

    const uint8_t *out = r->au;
    size_t out_len = r->au_len;
    uint8_t *prefixed = NULL;
    int need_ps = 0;
    int is_h265 = r->codec == OIPC_RTP_H265;
    size_t ps_bytes = ps_cache_bytes(r, is_h265);
    if ((keyframe || without_keyframe) && ps_bytes) {
        if (r->codec == OIPC_RTP_H264) {
            need_ps = !au_has_h264_ps(r->au, r->au_len);
        } else {
            need_ps = !au_has_h265_ps(r->au, r->au_len);
        }
    }
    if (need_ps) {
        size_t total = ps_bytes + r->au_len;
        prefixed = malloc(total);
        if (!prefixed) {
            r->wait_keyframe = 1;
            return;
        }
        size_t off = 0;
        unsigned slots = is_h265 ? 3u : 2u;
        for (unsigned i = 0; i < slots; i++) {
            if (r->ps_slot_len[i] == 0u) {
                continue;
            }
            memcpy(prefixed + off, oipc_annexb, OIPC_ANNEXB_LEN);
            off += OIPC_ANNEXB_LEN;
            memcpy(prefixed + off, r->ps_slot[i], r->ps_slot_len[i]);
            off += r->ps_slot_len[i];
        }
        memcpy(prefixed + off, r->au, r->au_len);
        out = prefixed;
        out_len = total;
    }

    r->wait_keyframe = 0;
    r->keyframe_waited = 0;
    if (keyframe) {
        r->strict_key_slice = 0;
    }
    const unsigned damaged_before = r->damaged_run;
    if (r->on_access_unit) {
        r->on_access_unit(r->on_ctx, out, out_len, keyframe);
    }
    /* The callback may have called oipc_rtp_picture_lost: then this one goes on with the run instead of ending it. */
    if (r->damaged_run == damaged_before) {
        r->damaged_run = 0;
    }
    RTP_HIT(emit_au);
    free(prefixed);
}

static void finish_frame(struct oipc_rtp *r)
{
    if (!r->frame_active) {
        return;
    }
    int saw_marker = r->frame_marker_seen;
    int damaged = r->frame_gap || r->fu_active;
    emit_au(r, r->frame_keyframe, damaged);
    clear_frame(r);
    if (saw_marker) {
        r->ts_span_gap = 0;
    }
}

static void note_seq_gap(struct oipc_rtp *r)
{
    RTP_HIT(seq_gap);
    if (r->frame_active) {
        r->frame_gap = 1;
        r->ts_span_gap = 1;
    } else {
        r->pending_gap = 1;
    }
}

static void process_rtp(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    if (len < OIPC_RTP_HDR_MIN) {
        return;
    }
    if ((pkt[0] >> 6) != 2u) {
        return;
    }
    uint32_t ts = rtp_ts(pkt);
    int marker = (pkt[1] >> 7) & 1;
    size_t pay_len = 0;
    size_t pay_off = rtp_payload_off(pkt, len, &pay_len);

    if (r->frame_active && ts != r->frame_ts) {
        finish_frame(r);
    }
    if (!r->frame_active) {
        r->frame_ts = ts;
        r->frame_active = 1;
        r->frame_marker_seen = 0;
        r->frame_gap = r->pending_gap;
        if (r->ts_span_gap) {
            r->frame_gap = 1;
            r->ts_span_gap = 0;
        }
        r->pending_gap = 0;
        r->frame_keyframe = 0;
        r->au_len = 0;
        r->fu_active = 0;
    }

    if (pay_off == 0u || pay_len == 0u) {
        r->frame_gap = 1;
        r->au_len = 0;
        r->fu_active = 0;
    } else if (!r->frame_gap) {
        int key_part = 0;
        int rc;
        if (r->codec == OIPC_RTP_H264) {
            rc = depayload_h264(r, pkt + pay_off, pay_len, &key_part);
        } else {
            rc = depayload_h265(r, pkt + pay_off, pay_len, &key_part);
        }
        if (rc != 0) {
            r->frame_gap = 1;
            r->au_len = 0;
            r->fu_active = 0;
        } else if (key_part) {
            r->frame_keyframe = 1;
        }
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
    RTP_HIT(reorder_hold);
    return 0;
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

static void reorder_drain(struct oipc_rtp *r)
{
    int drained = 0;
    for (;;) {
        struct oipc_rtp_pkt *slot = find_reorder(r, r->next_seq);
        if (!slot) {
            break;
        }
        drained = 1;
        uint8_t buf[OIPC_RTP_MAX_PKT];
        size_t len = slot->len;
        memcpy(buf, slot->data, len);
        *slot = r->reorder[--r->reorder_count];
        process_rtp(r, buf, len);
        r->next_seq = seq_after(r->next_seq);
    }
    if (drained) {
        RTP_HIT(reorder_drain);
    }
    reorder_drop_old(r, r->next_seq);
}

static void reorder_skip_to(struct oipc_rtp *r, uint16_t seq)
{
    unsigned guard = 0;

    if (!seq_less(r->next_seq, seq)) {
        return;
    }
    while (r->next_seq != seq) {
        if (++guard > 8192u) {
            break;
        }
        note_seq_gap(r);
        r->next_seq = seq_after(r->next_seq);
    }
    if (r->next_seq != seq) {
        r->next_seq = seq;
    }
    reorder_drop_old(r, r->next_seq);
}

static uint16_t reorder_oldest_seq(struct oipc_rtp *r)
{
    uint16_t best = rtp_seq(r->reorder[0].data);
    for (unsigned i = 1; i < r->reorder_count; i++) {
        uint16_t s = rtp_seq(r->reorder[i].data);
        if (seq_less(s, best)) {
            best = s;
        }
    }
    return best;
}

static void restart_probe_clear(struct oipc_rtp *r)
{
    r->restart_probe_valid = 0;
    r->restart_probe_pkt.len = 0;
}

static int restart_probe_store(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    if (len > OIPC_RTP_MAX_PKT) {
        return -1;
    }
    memcpy(r->restart_probe_pkt.data, pkt, len);
    r->restart_probe_pkt.len = len;
    r->restart_probe_seq = rtp_seq(pkt);
    r->restart_probe_valid = 1;
    RTP_HIT(restart_probe);
    return 0;
}

static void restart_resync_at(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    RTP_HIT(restart_resync);
    clear_frame(r);
    r->reorder_count = 0;
    r->ts_span_gap = 0;
    r->pending_gap = 0;
    r->next_seq = rtp_seq(pkt);
    r->wait_keyframe = 1;
    r->strict_key_slice = 1;
    process_rtp(r, pkt, len);
    r->next_seq = seq_after(r->next_seq);
    reorder_drain(r);
}

/*
 * Reorder buffer is full: advance to the oldest buffered sequence, drain,
 * then retry admitting the waiting packet.
 */
static void reorder_yield_oldest(struct oipc_rtp *r)
{
    if (r->reorder_count == 0u) {
        return;
    }
    uint16_t oldest = reorder_oldest_seq(r);
    if (seq_less(r->next_seq, oldest)) {
        reorder_skip_to(r, oldest);
        reorder_drain(r);
    }
}

static int reorder_take_or_process(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    uint16_t seq = rtp_seq(pkt);

    if (seq == r->next_seq) {
        process_rtp(r, pkt, len);
        r->next_seq = seq_after(r->next_seq);
        reorder_drain(r);
        return 0;
    }
    if (seq_less(seq, r->next_seq)) {
        return 0;
    }
    if (reorder_insert(r, pkt, len) == 0) {
        reorder_drain(r);
        return 0;
    }
    reorder_yield_oldest(r);
    if (seq == r->next_seq) {
        process_rtp(r, pkt, len);
        r->next_seq = seq_after(r->next_seq);
        reorder_drain(r);
        return 0;
    }
    if (seq_less(seq, r->next_seq)) {
        return 0;
    }
    if (reorder_insert(r, pkt, len) == 0) {
        reorder_drain(r);
        return 0;
    }
    note_seq_gap(r);
    return 0;
}

/* ---- pictures in strips ---- */

static void strips_release(struct oipc_rtp *r, const uint64_t *upto);

/* Whatever waits comes out. */
static void strips_release_all(struct oipc_rtp *r)
{
    static const uint64_t all[OIPC_STRIPS_MAX] = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};

    strips_release(r, all);
}

/* Forgets all packets. Picture numbers go on above those before, which whoever shows them may still compare with. */
static void strips_begin(struct oipc_rtp *r)
{
    struct strip_rx *s = &r->strips;

    strips_release_all(r);
    for (unsigned i = 0; s->pkt != NULL && i < OIPC_RTP_STRIP_WINDOW; i++) {
        if (s->pkt[i].used) {
            s->pkt[i].used = 0;
        }
    }
    s->have_seq = 0;
    s->stray.len = 0;
    s->begins = 1;
}

static struct strip_pkt *strips_at(struct strip_rx *s, uint64_t seq)
{
    struct strip_pkt *p = &s->pkt[seq % OIPC_RTP_STRIP_WINDOW];

    return p->used && p->seq == seq ? p : NULL;
}

/* The strip that this packet belongs to, if all of it is there: its first packet, and how many there are in *count */
static struct strip_pkt *strips_whole(struct strip_rx *s, const struct strip_pkt *any, unsigned *count)
{
    const uint64_t first = any->seq - any->ext.packet;

    for (unsigned i = 0; i < OIPC_RTP_STRIP_WINDOW; i++) {
        const struct strip_pkt *p = strips_at(s, first + i);

        if (p == NULL || p->picture != any->picture || p->ext.strip != any->ext.strip || p->ext.packet != i) {
            return NULL;
        }
        if (p->ext.last) {
            *count = i + 1u;
            return i >= any->ext.packet ? strips_at(s, first) : NULL;
        }
    }
    return NULL;
}

static void strips_emit(struct oipc_rtp *r, const struct strip_pkt *first, unsigned count)
{
    struct strip_rx *s = &r->strips;
    struct oipc_rtp *w = s->work;
    struct oipc_rtp_strip out;

    s->done[first->ext.strip] = first->picture;
    s->done_seq[first->ext.strip] = first->seq + count - 1u;
    clear_frame(w);
    for (unsigned i = 0; i < count; i++) {
        const struct strip_pkt *p = &s->pkt[(first->seq + i) % OIPC_RTP_STRIP_WINDOW];
        int key = 0;

        if (depayload_h265(w, p->data + p->pay_off, p->pay_len, &key) != 0) {
            RTP_HIT(emit_damaged);
            return;
        }
    }
    if (w->fu_active || w->au_len == 0u) {
        RTP_HIT(emit_damaged);
        return;
    }
    memset(&out, 0, sizeof out);
    out.picture = first->picture;
    out.strip = first->ext.strip;
    out.begins = s->begins;
    out.form.count = first->ext.count;
    out.form.rows = first->ext.rows;
    memcpy(out.form.top, first->ext.top, sizeof out.form.top);
    s->begins = 0;
    RTP_HIT(emit_au);
    r->on_strip(r->on_ctx, &out, w->au, w->au_len);
}

/* A strip between the last one that came out in this place and this one is missing, and its packets can still be repaired. */
static int strips_hoped(const struct strip_rx *s, const struct strip_wait *w)
{
    if (w->picture <= s->began || w->picture == s->done[w->strip] + 1u) {
        return 0;
    }
    for (uint64_t m = w->seq - 1u; m > s->done_seq[w->strip] && s->seq - m < s->fec_k; m--) {
        if (s->came[m % OIPC_RTP_STRIP_WINDOW] != m) {
            return 1;
        }
    }
    return 0;
}

/* Gives out the strips that need not wait any longer, and, if `upto` is not NULL, those up to this picture in each place. */
static void strips_release(struct oipc_rtp *r, const uint64_t *upto)
{
    struct strip_rx *s = &r->strips;
    unsigned held = 0; /* the places in which one still waits, and with it those after it */
    unsigned i = 0;

    while (i < s->waiting) {
        const struct strip_wait w = s->wait[i];
        const struct strip_pkt *first;
        unsigned count = 0;

        if ((upto == NULL || w.picture > upto[w.strip]) && ((held >> w.strip & 1u) != 0u || strips_hoped(s, &w))) {
            held |= 1u << w.strip;
            i++;
            continue;
        }
        s->waiting--;
        memmove(&s->wait[i], &s->wait[i + 1u], (s->waiting - i) * sizeof s->wait[0]);
        first = strips_at(s, w.seq);
        first = first != NULL ? strips_whole(s, first, &count) : NULL;
        if (first != NULL && first->picture > s->done[w.strip]) {
            strips_emit(r, first, count);
        }
    }
}

static void strips_queue(struct oipc_rtp *r, const struct strip_pkt *first)
{
    struct strip_rx *s = &r->strips;
    const struct strip_wait w = {.seq = first->seq, .picture = first->picture, .strip = first->ext.strip};
    unsigned at;

    /* All that wait begin less than fec_k packets behind the newest, so only a stream with wrong numbers gets here. */
    if (s->waiting == OIPC_RTP_STRIP_FEC_K) {
        strips_release_all(r);
    }
    at = s->waiting++;
    while (at > 0u && (s->wait[at - 1u].picture > w.picture || (s->wait[at - 1u].picture == w.picture && s->wait[at - 1u].strip > w.strip))) {
        s->wait[at] = s->wait[at - 1u];
        at--;
    }
    s->wait[at] = w;
}

/* If this is the newest sequence number, others are lost by that. What waited for them goes out, before new packets take the place of its own. */
static void strips_advance(struct oipc_rtp *r, uint64_t seq)
{
    struct strip_rx *s = &r->strips;

    if (seq > s->seq) {
        s->seq = seq;
        strips_release(r, NULL);
    }
}

/* This one is not missing, nor is the strip that it makes whole, which the caller has put in the queue. */
static void strips_came(struct oipc_rtp *r, uint64_t seq)
{
    r->strips.came[seq % OIPC_RTP_STRIP_WINDOW] = seq;
    strips_release(r, NULL);
}

/* A packet without payload says nothing about a strip, but its number is not missing. */
static void strips_empty(struct oipc_rtp *r, const uint8_t *pkt)
{
    struct strip_rx *s = &r->strips;
    const int ahead = (int16_t)(uint16_t)(rtp_seq(pkt) - (uint16_t)s->seq);

    if (s->have_seq && ahead > -(int)OIPC_RTP_STRIP_WINDOW && ahead < (int)OIPC_RTP_STRIP_WINDOW) {
        const uint64_t seq = s->seq + (uint64_t)(int64_t)ahead;

        strips_advance(r, seq);
        strips_came(r, seq);
    }
}

static int strips_open(struct oipc_rtp *r)
{
    struct strip_rx *s = &r->strips;

    if (s->pkt == NULL) {
        s->pkt = calloc(OIPC_RTP_STRIP_WINDOW, sizeof *s->pkt);
    }
    if (s->work == NULL) {
        s->work = calloc(1, sizeof *s->work);
        if (s->work != NULL) {
            s->work->codec = OIPC_RTP_H265;
        }
    }
    return s->pkt != NULL && s->work != NULL ? 0 : -1;
}

static int strips_input(struct oipc_rtp *r, const uint8_t *pkt, size_t len, const struct oipc_strip_ext *ext)
{
    struct strip_rx *s = &r->strips;
    const uint16_t seq16 = rtp_seq(pkt);
    struct strip_pkt *p;
    struct strip_pkt *first;
    unsigned count = 0;
    int ahead;
    int newer;
    uint64_t seq;
    uint64_t picture;

    if (r->on_strip == NULL || r->codec != OIPC_RTP_H265 || strips_open(r) != 0) {
        return 0;
    }
    if (!s->have_seq) {
        /* Multiples of 65536 keep the low bits; the first number is above all before, and never 0. */
        s->seq = (s->seq / 65536u + 2u) * 65536u + seq16;
        s->picture = (s->picture / 65536u + 2u) * 65536u + ext->picture;
        s->began = s->picture;
        memset(s->done, 0, sizeof s->done);
        for (int k = 0; k < OIPC_STRIPS_MAX; k++) {
            s->done_seq[k] = s->seq - 1u;
        }
        s->have_seq = 1;
    }
    ahead = (int16_t)(uint16_t)(seq16 - (uint16_t)s->seq);
    newer = (int16_t)(uint16_t)(ext->picture - (uint16_t)s->picture);
    if (ahead <= -(int)OIPC_RTP_STRIP_WINDOW || newer < -OIPC_RTP_STRIP_LATE) {
        /* Much too old. Two such in a row are another beginning, with the first of them. */
        struct oipc_rtp_pkt before;
        struct oipc_strip_ext before_ext;

        if (s->stray.len == 0u || seq16 != seq_after(rtp_seq(s->stray.data))) {
            memcpy(s->stray.data, pkt, len);
            s->stray.len = len;
            RTP_HIT(restart_probe);
            return 0;
        }
        RTP_HIT(restart_resync);
        before = s->stray;
        strips_begin(r);
        if (oipc_strip_ext_read(before.data, before.len, &before_ext) > 0) {
            (void)strips_input(r, before.data, before.len, &before_ext);
        }
        if (s->have_seq && (int16_t)(uint16_t)(ext->picture - (uint16_t)s->picture) < -OIPC_RTP_STRIP_LATE) {
            return 0; /* the two do not belong together */
        }
        return strips_input(r, pkt, len, ext);
    }
    s->stray.len = 0;
    seq = s->seq + (uint64_t)(int64_t)ahead;
    picture = s->picture + (uint64_t)(int64_t)newer;
    s->picture = newer > 0 ? picture : s->picture;
    strips_advance(r, seq);
    if (picture <= s->done[ext->strip] || strips_at(s, seq) != NULL) {
        strips_came(r, seq);
        return 0; /* came already, or too late */
    }
    p = &s->pkt[seq % OIPC_RTP_STRIP_WINDOW];
    p->used = 1;
    p->seq = seq;
    p->picture = picture;
    p->ext = *ext;
    memcpy(p->data, pkt, len);
    p->pay_off = rtp_payload_off(pkt, len, &p->pay_len);
    first = strips_whole(s, p, &count);
    if (first != NULL) {
        strips_queue(r, first);
    }
    strips_came(r, seq);
    return 0;
}

void oipc_rtp_strips_repaired(struct oipc_rtp *r, unsigned fec_k)
{
    if (r) {
        r->strips.fec_k = fec_k < OIPC_RTP_STRIP_FEC_K ? fec_k : OIPC_RTP_STRIP_FEC_K;
    }
}

uint64_t oipc_rtp_strips_due(struct oipc_rtp *r, uint64_t now_us)
{
    uint64_t upto[OIPC_STRIPS_MAX] = {0, 0, 0, 0};
    uint64_t next = 0u;
    uint64_t most;
    struct strip_rx *s;

    if (!r) {
        return 0u;
    }
    s = &r->strips;
    most = s->fec_k > 8u ? OIPC_RTP_STRIP_WAIT_US * (uint64_t)s->fec_k / 8u : OIPC_RTP_STRIP_WAIT_US;
    for (unsigned i = 0; i < s->waiting; i++) {
        struct strip_wait *w = &s->wait[i];

        if (!w->timed) {
            w->timed = 1;
            w->since = now_us;
        }
        if (now_us - w->since >= most) {
            upto[w->strip] = w->picture; /* they are in the order of the pictures */
        }
    }
    strips_release(r, upto);
    for (unsigned i = 0; i < s->waiting; i++) {
        const uint64_t due = s->wait[i].since + most;

        next = next == 0u || due < next ? due : next;
    }
    return next;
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
    r->on_strip = cfg->on_strip;
    r->strips.begins = 1;
    r->reorder_depth = depth;
    r->damaged_run_max = cfg->damaged_run_max;
    r->keyframe_wait_max = cfg->keyframe_wait_max;
    r->reorder = calloc(depth, sizeof *r->reorder);
    if (!r->reorder) {
        oipc_rtp_destroy(r);
        return NULL;
    }
    r->wait_keyframe = 1;
    r->strict_key_slice = 1;
    return r;
}

void oipc_rtp_destroy(struct oipc_rtp *rtp)
{
    if (!rtp) {
        return;
    }
    oipc_rtp_destroy(rtp->strips.work);
    free(rtp->strips.pkt);
    free(rtp->au);
    free(rtp->reorder);
    free(rtp);
}

void oipc_rtp_picture_lost(struct oipc_rtp *rtp)
{
    if (rtp) {
        note_damaged_picture(rtp);
    }
}

void oipc_rtp_reset(struct oipc_rtp *rtp)
{
    if (!rtp) {
        return;
    }
    RTP_HIT(reset_path);
    clear_frame(rtp);
    rtp->reorder_count = 0;
    rtp->have_seq = 0;
    rtp->wait_keyframe = 1;
    rtp->keyframe_waited = 0;
    rtp->damaged_run = 0;
    rtp->strict_key_slice = 1;
    rtp->fu_active = 0;
    rtp->pending_gap = 0;
    rtp->ts_span_gap = 0;
    restart_probe_clear(rtp);
    strips_begin(rtp);
}

static void reorder_flush(struct oipc_rtp *r)
{
    unsigned guard = 0;

    for (;;) {
        if (r->reorder_count == 0u) {
            return;
        }
        if (++guard > 65536u) {
            r->reorder_count = 0;
            return;
        }
        reorder_drain(r);
        if (r->reorder_count == 0u) {
            return;
        }
        uint16_t oldest = reorder_oldest_seq(r);
        if (!seq_less(r->next_seq, oldest)) {
            return;
        }
        reorder_skip_to(r, oldest);
    }
}

void oipc_rtp_flush(struct oipc_rtp *rtp)
{
    if (!rtp) {
        return;
    }
    RTP_HIT(flush_path);
    int had_reorder = rtp->reorder_count > 0u;
    reorder_flush(rtp);
    if (rtp->frame_active) {
        if (had_reorder && (!rtp->frame_marker_seen || rtp->frame_gap || rtp->fu_active)) {
            rtp->frame_gap = 1;
        }
        finish_frame(rtp);
    }
    strips_release_all(rtp);
}

int oipc_rtp_input(struct oipc_rtp *r, const uint8_t *pkt, size_t len)
{
    if (!r || !pkt) {
        RTP_HIT(input_malformed);
        return -1;
    }
    if (len < OIPC_RTP_HDR_MIN || len > OIPC_RTP_MAX_PKT) {
        RTP_HIT(input_malformed);
        return -1;
    }
    if ((pkt[0] >> 6) != 2u) {
        RTP_HIT(input_malformed);
        return -1;
    }
    size_t pay_len;
    if (rtp_payload_off(pkt, len, &pay_len) == 0u) {
        RTP_HIT(input_malformed);
        return -1;
    }

    {
        struct oipc_strip_ext ext;
        const int strips = oipc_strip_ext_read(pkt, len, &ext);

        if (pay_len == 0u) {
            if (strips > 0 && ext.count > 1) {
                strips_empty(r, pkt);
            }
            RTP_HIT(input_malformed);
            return -1;
        }
        if (strips < 0) {
            RTP_HIT(input_malformed);
            return -1;
        }
        if (strips > 0 && ext.count > 1) {
            return strips_input(r, pkt, len, &ext);
        }
    }

    uint16_t seq = rtp_seq(pkt);

    if (!r->have_seq) {
        r->next_seq = seq;
        r->have_seq = 1;
    }

    if (!seq_less(seq, r->next_seq)) {
        restart_probe_clear(r);
    }

    if (seq == r->next_seq) {
        process_rtp(r, pkt, len);
        r->next_seq = seq_after(r->next_seq);
        reorder_drain(r);
        RTP_HIT(input_ok);
        return 0;
    }

    if (seq_less(seq, r->next_seq)) {
        unsigned behind = seq_diff(seq, r->next_seq);
        if (behind > r->reorder_depth) {
            if (r->restart_probe_valid && seq == seq_after(r->restart_probe_seq)) {
                struct oipc_rtp_pkt first = r->restart_probe_pkt;
                restart_probe_clear(r);
                restart_resync_at(r, first.data, first.len);
                if (seq == r->next_seq) {
                    process_rtp(r, pkt, len);
                    r->next_seq = seq_after(r->next_seq);
                    reorder_drain(r);
                } else if (!seq_less(seq, r->next_seq)) {
                    reorder_take_or_process(r, pkt, len);
                }
            } else {
                restart_probe_store(r, pkt, len);
            }
        }
        RTP_HIT(input_ok);
        return 0;
    }

    unsigned gap = seq_diff(r->next_seq, seq);
    if (gap > r->reorder_depth) {
        if (reorder_insert(r, pkt, len) == 0) {
            uint16_t target = reorder_oldest_seq(r);
            if (!seq_less(r->next_seq, target) || !seq_less(target, seq)) {
                target = seq;
            }
            reorder_skip_to(r, target);
            reorder_drain(r);
            RTP_HIT(input_ok);
            return 0;
        }
        reorder_yield_oldest(r);
        RTP_HIT(input_ok);
        return reorder_take_or_process(r, pkt, len);
    }

    RTP_HIT(input_ok);
    return reorder_take_or_process(r, pkt, len);
}