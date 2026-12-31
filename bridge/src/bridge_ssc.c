#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bridge_ssc.h"

#include <ctype.h>
#include <errno.h>
#include <linux/qrtr.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

/* =========================================================================
 * Qualcomm SSC QMI (SNS_CLIENT_API v01) & SEE Protobuf Constants
 * ========================================================================= */
#define SSC_QMI_SERVICE_ID              400u    /* 0x190 SNS_CLIENT_SVC */
#define SSC_QMI_CTRL_REQ                0x00u
#define SSC_QMI_CTRL_RESP               0x02u
#define SSC_QMI_CTRL_IND                0x04u
#define SSC_QMI_MSG_CLIENT_REQ          0x0020u /* SNS_CLIENT_REQ_V01 */
#define SSC_QMI_MSG_REPORT_IND          0x0021u /* SNS_CLIENT_REPORT_IND_V01 */
#define SSC_QMI_MSG_JUMBO_REPORT_IND    0x0022u /* SNS_CLIENT_JUMBO_REPORT_IND_V01 */
#define SSC_QMI_REQ_MAX_PB              950u    /* SNS_CLIENT_REQ_LEN_MAX_V01 = 1000 */
#define SSC_RX_BUF_SIZE                 65536u

/* Hardcoded Qualcomm SUID Lookup Sensor SUID */
#define SSC_SUID_LOOKUP_LO              0xababababababababULL
#define SSC_SUID_LOOKUP_HI              0xababababababababULL

/* Standard SEE / QSH Protobuf Message IDs */
#define SNS_STD_MSGID_ATTR_REQ          1u
#define SNS_STD_MSGID_FLUSH_REQ         2u
#define SNS_CLIENT_MSGID_DISABLE_REQ    10u
#define SNS_STD_MSGID_ATTR_EVENT        128u
#define SNS_STD_MSGID_FLUSH_EVENT       129u
#define SNS_STD_MSGID_ERROR_EVENT       130u
#define SNS_SUID_MSGID_REQ              512u
#define SNS_STD_SENSOR_MSGID_CONFIG     513u
#define SNS_STD_SENSOR_MSGID_ON_CHANGE  514u
#define SNS_SUID_MSGID_EVENT            768u
#define SNS_STD_SENSOR_MSGID_PHYS_CFG   768u
#define SNS_PROXIMITY_MSGID_EVENT       769u
#define SNS_HALL_MSGID_EVENT            770u
#define SNS_STD_SENSOR_MSGID_EVENT      1025u
#define SNS_PROXIMITY_MSGID_RECURRENT   1031u

/* Standard SEE Attribute IDs */
#define SNS_ATTRID_NAME                 0
#define SNS_ATTRID_VENDOR               1
#define SNS_ATTRID_TYPE                 2
#define SNS_ATTRID_AVAILABLE            3
#define SNS_ATTRID_RATES                6
#define SNS_ATTRID_RESOLUTIONS          7
#define SNS_ATTRID_RANGES               11
#define SNS_ATTRID_STREAM_TYPE          16
#define SNS_ATTRID_RIGID_BODY           19
#define SNS_ATTRID_PHYSICAL_SENSOR      21
#define SNS_ATTRID_SELECTED_RESOLUTION  23
#define SNS_ATTRID_SELECTED_RANGE       24

/* Client processor / delivery modes */
#define SNS_CLIENT_PROC_APSS            1u
#define SNS_CLIENT_DELIVERY_WAKEUP      0u
#define SNS_CLIENT_DELIVERY_NO_WAKEUP   1u

#define SSC_MAX_RATES                   16
#define SSC_MAX_CANDIDATES              16
#define SSC_REFRESH_MIN_INTERVAL_MS     2000LL
#define SSC_REOPEN_BACKOFF_MS           1000LL
#define SSC_DEFAULT_PERIOD_MS           50

typedef struct ssc_suid {
    uint64_t lo;
    uint64_t hi;
} ssc_suid_t;

typedef struct ssc_cand_meta {
    bridge_ssc_info_t info;
    int rigid_body; /* 0 = DISPLAY, 1 = KEYBOARD, 2 = EXTERNAL, -1 = unknown */
    float rates[SSC_MAX_RATES];
    int n_rates;
    bool has_sel_range;
    bool has_sel_res;
    bool from_default_query;
} ssc_cand_meta_t;

typedef struct ssc_slot {
    bridge_ssc_info_t info;
    float rates[SSC_MAX_RATES];
    int n_rates;

    /* Desired state (written under ssc->lock, read by reader thread) */
    bool want_enabled;
    int want_period_ms;
    bool config_dirty;
    bool need_reopen;

    /* Live stream state (owned exclusively by reader thread) */
    int fd;
    bool active;
    bool got_data_since_enable;
    bool tried_on_change_fallback;
    int active_period_ms;
    uint16_t tx_id;
    int64_t last_emit_ns;
    int64_t reopen_after_ms;
} ssc_slot_t;

struct bridge_ssc {
    pthread_mutex_t lock;
    bridge_ssc_sample_cb_t cb;
    void *userdata;

    bool service_found;
    uint32_t qrtr_node;
    uint32_t qrtr_port;
    int64_t last_probe_ms;

    ssc_slot_t slots[BRIDGE_SSC_COUNT];
    bridge_ssc_sample_t latest;
    bool has_any_sample;

    int wake_fd;
    pthread_t reader_thread;
    bool reader_running;
    bool stop_requested;
    uint8_t *rx_buf;
};

/* =========================================================================
 * Time & Small Portable Helpers
 * ========================================================================= */
static int64_t ssc_boottime_ns(void) {
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
    }
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
    }
    return 0;
}

static int64_t ssc_boottime_ms(void) {
    return ssc_boottime_ns() / 1000000LL;
}

static float ssc_fabsf(float v) {
    return (v < 0.0f) ? -v : v;
}

static bool ssc_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

static void ssc_wake_reader(bridge_ssc_t *ssc) {
    if (!ssc || ssc->wake_fd < 0) return;
    uint64_t one = 1u;
    ssize_t r;
    do {
        r = write(ssc->wake_fd, &one, sizeof(one));
    } while (r < 0 && errno == EINTR);
}

static void ssc_drain_wake(int fd) {
    if (fd < 0) return;
    uint64_t v = 0u;
    for (;;) {
        ssize_t r = read(fd, &v, sizeof(v));
        if (r > 0) continue;
        if (r < 0 && errno == EINTR) continue;
        break;
    }
}

/* =========================================================================
 * Strict Bounds-Checked Minimal Protobuf Encoder & Decoder
 * ========================================================================= */
typedef struct pbw {
    uint8_t *buf;
    size_t len;
    size_t cap;
    bool err;
} pbw_t;

typedef struct pbr {
    const uint8_t *p;
    size_t len;
    size_t pos;
} pbr_t;

static void pbw_put(pbw_t *w, const void *src, size_t n) {
    if (w->err || n == 0u) return;
    if (n > w->cap || w->len > w->cap - n) {
        w->err = true;
        return;
    }
    memcpy(w->buf + w->len, src, n);
    w->len += n;
}

static void pbw_varint(pbw_t *w, uint64_t v) {
    uint8_t tmp[10];
    size_t i = 0u;
    do {
        tmp[i] = (uint8_t)(v & 0x7fu);
        v >>= 7u;
        if (v != 0u) tmp[i] |= 0x80u;
        i++;
    } while (v != 0u && i < sizeof(tmp));
    pbw_put(w, tmp, i);
}

static void pbw_tag(pbw_t *w, uint32_t field, uint32_t wire_type) {
    pbw_varint(w, ((uint64_t)field << 3u) | (uint64_t)(wire_type & 7u));
}

static void pbw_u32_varint(pbw_t *w, uint32_t field, uint32_t v) {
    pbw_tag(w, field, 0u);
    pbw_varint(w, (uint64_t)v);
}

static void pbw_fixed32(pbw_t *w, uint32_t field, uint32_t v) {
    uint8_t b[4];
    pbw_tag(w, field, 5u);
    b[0] = (uint8_t)(v & 0xffu);
    b[1] = (uint8_t)((v >> 8u) & 0xffu);
    b[2] = (uint8_t)((v >> 16u) & 0xffu);
    b[3] = (uint8_t)((v >> 24u) & 0xffu);
    pbw_put(w, b, sizeof(b));
}

static void pbw_float(pbw_t *w, uint32_t field, float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    pbw_fixed32(w, field, u);
}

static void pbw_fixed64(pbw_t *w, uint32_t field, uint64_t v) {
    uint8_t b[8];
    pbw_tag(w, field, 1u);
    for (unsigned i = 0u; i < 8u; i++) {
        b[i] = (uint8_t)((v >> (i * 8u)) & 0xffu);
    }
    pbw_put(w, b, sizeof(b));
}

static void pbw_bytes(pbw_t *w, uint32_t field, const void *data, size_t n) {
    pbw_tag(w, field, 2u);
    pbw_varint(w, (uint64_t)n);
    if (n > 0u && data) pbw_put(w, data, n);
}

static bool pbr_varint(pbr_t *r, uint64_t *out) {
    uint64_t v = 0u;
    unsigned shift = 0u;
    while (r->pos < r->len) {
        uint8_t b = r->p[r->pos++];
        if (shift == 63u && b > 1u) return false; /* 64-bit overflow */
        v |= (uint64_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0u) {
            *out = v;
            return true;
        }
        shift += 7u;
        if (shift > 63u) return false;
    }
    return false;
}

static bool pbr_fixed32(pbr_t *r, uint32_t *out) {
    if (r->len - r->pos < 4u) return false;
    const uint8_t *p = r->p + r->pos;
    r->pos += 4u;
    *out = (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
    return true;
}

static bool pbr_fixed64(pbr_t *r, uint64_t *out) {
    if (r->len - r->pos < 8u) return false;
    uint64_t v = 0u;
    for (unsigned i = 0u; i < 8u; i++) {
        v |= (uint64_t)r->p[r->pos + i] << (i * 8u);
    }
    r->pos += 8u;
    *out = v;
    return true;
}

static bool pbr_bytes(pbr_t *r, pbr_t *sub) {
    uint64_t n = 0u;
    if (!pbr_varint(r, &n) || n > (uint64_t)(r->len - r->pos)) return false;
    sub->p = r->p + r->pos;
    sub->len = (size_t)n;
    sub->pos = 0u;
    r->pos += (size_t)n;
    return true;
}

static bool pbr_skip(pbr_t *r, uint32_t wire_type) {
    uint64_t tmp64 = 0u;
    uint32_t tmp32 = 0u;
    pbr_t sub;
    switch (wire_type) {
    case 0u: return pbr_varint(r, &tmp64);
    case 1u: return pbr_fixed64(r, &tmp64);
    case 2u: return pbr_bytes(r, &sub);
    case 5u: return pbr_fixed32(r, &tmp32);
    default: return false;
    }
}

static int64_t pb_zigzag_decode(uint64_t u) {
    return (int64_t)((u >> 1u) ^ (uint64_t)(-(int64_t)(u & 1u)));
}

/* =========================================================================
 * SSC Protobuf Message Encoders
 * ========================================================================= */
static size_t ssc_encode_client_req(uint8_t *out, size_t cap,
                                    ssc_suid_t suid, uint32_t msg_id,
                                    uint32_t delivery_type,
                                    const uint8_t *payload, size_t payload_len) {
    uint8_t b_suid[32];
    uint8_t b_susp[32];
    uint8_t b_req[512];

    pbw_t ws = { b_suid, 0u, sizeof(b_suid), false };
    pbw_fixed64(&ws, 1u, suid.lo);
    pbw_fixed64(&ws, 2u, suid.hi);

    pbw_t wu = { b_susp, 0u, sizeof(b_susp), false };
    pbw_u32_varint(&wu, 1u, SNS_CLIENT_PROC_APSS);
    pbw_u32_varint(&wu, 2u, delivery_type);

    pbw_t wr = { b_req, 0u, sizeof(b_req), false };
    if (payload && payload_len > 0u) {
        pbw_bytes(&wr, 2u, payload, payload_len);
    }

    pbw_t w = { out, 0u, cap, false };
    pbw_bytes(&w, 1u, b_suid, ws.len);
    pbw_fixed32(&w, 2u, msg_id);
    pbw_bytes(&w, 3u, b_susp, wu.len);
    pbw_bytes(&w, 4u, b_req, wr.len);

    if (ws.err || wu.err || wr.err || w.err) return 0u;
    return w.len;
}

static size_t ssc_encode_suid_req(uint8_t *out, size_t cap,
                                  const char *data_type, bool default_only) {
    pbw_t w = { out, 0u, cap, false };
    const char *dt = data_type ? data_type : "";
    pbw_bytes(&w, 1u, dt, strlen(dt));
    if (default_only) {
        pbw_u32_varint(&w, 3u, 1u);
    }
    return w.err ? 0u : w.len;
}

static size_t ssc_encode_std_sensor_config(uint8_t *out, size_t cap, float sample_rate_hz) {
    pbw_t w = { out, 0u, cap, false };
    pbw_float(&w, 1u, sample_rate_hz);
    return w.err ? 0u : w.len;
}

/* =========================================================================
 * QMI Framing Helpers (SNS_CLIENT_REQ_V01 / RESP / REPORT_IND / JUMBO)
 * ========================================================================= */
static uint16_t ssc_read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8u);
}

static uint32_t ssc_read_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static void ssc_write_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8u) & 0xffu);
}

static uint16_t ssc_next_tx_id(uint16_t *tx_io) {
    uint16_t tx = (uint16_t)(*tx_io + 1u);
    if (tx == 0u) tx = 1u;
    *tx_io = tx;
    return tx;
}

static bool ssc_send_qmi_req(int fd, const struct sockaddr_qrtr *dst,
                             uint16_t *tx_io, const uint8_t *pb, size_t pb_len) {
    if (fd < 0 || !dst || !pb || pb_len == 0u || pb_len > SSC_QMI_REQ_MAX_PB) {
        return false;
    }

    uint8_t buf[1024];
    uint16_t tx = ssc_next_tx_id(tx_io);
    uint16_t tlv1_len = (uint16_t)(2u + pb_len);
    /* TLV 0x01 (3 + 2 + pb_len) + TLV 0x10 use_jumbo_report (4 bytes) */
    uint16_t total_tlv_len = (uint16_t)(3u + tlv1_len + 4u);
    size_t total_len = 7u + (size_t)total_tlv_len;
    if (total_len > sizeof(buf)) return false;

    buf[0] = SSC_QMI_CTRL_REQ;
    ssc_write_le16(buf + 1u, tx);
    ssc_write_le16(buf + 3u, SSC_QMI_MSG_CLIENT_REQ);
    ssc_write_le16(buf + 5u, total_tlv_len);

    size_t off = 7u;
    buf[off++] = 0x01u;
    ssc_write_le16(buf + off, tlv1_len);
    off += 2u;
    ssc_write_le16(buf + off, (uint16_t)pb_len);
    off += 2u;
    memcpy(buf + off, pb, pb_len);
    off += pb_len;

    buf[off++] = 0x10u; /* optional use_jumbo_report */
    ssc_write_le16(buf + off, 1u);
    off += 2u;
    buf[off++] = 1u;

    for (;;) {
        ssize_t n = sendto(fd, buf, off, 0,
                           (const struct sockaddr *)dst, sizeof(*dst));
        if (n == (ssize_t)off) return true;
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
}

static bool ssc_resp_has_error(const uint8_t *rx, size_t rx_len) {
    if (!rx || rx_len < 7u || rx[0] != SSC_QMI_CTRL_RESP) return false;
    if (ssc_read_le16(rx + 3u) != SSC_QMI_MSG_CLIENT_REQ) return false;
    uint16_t hdr_tlv_len = ssc_read_le16(rx + 5u);
    size_t end = 7u + (size_t)hdr_tlv_len;
    if (end > rx_len) end = rx_len;
    for (size_t i = 7u; i + 3u <= end; ) {
        uint8_t t = rx[i];
        uint16_t l = ssc_read_le16(rx + i + 1u);
        if ((size_t)l > end - (i + 3u)) break;
        if (t == 0x02u && l >= 4u) {
            uint16_t res = ssc_read_le16(rx + i + 3u);
            uint16_t err = ssc_read_le16(rx + i + 5u);
            if (res != 0u || err != 0u) return true;
        } else if (t == 0x11u && l >= 4u) {
            uint32_t sns_err = ssc_read_le32(rx + i + 3u);
            if (sns_err != 0u) return true;
        }
        i += 3u + (size_t)l;
    }
    return false;
}

static bool ssc_extract_ind_pb(const uint8_t *rx, size_t rx_len,
                               const uint8_t **pb_out, size_t *pb_len_out) {
    if (!rx || rx_len < 7u || !pb_out || !pb_len_out) return false;
    if (rx[0] != SSC_QMI_CTRL_IND) return false;
    uint16_t mid = ssc_read_le16(rx + 3u);
    if (mid != SSC_QMI_MSG_REPORT_IND && mid != SSC_QMI_MSG_JUMBO_REPORT_IND) {
        return false;
    }
    uint16_t hdr_tlv_len = ssc_read_le16(rx + 5u);
    size_t end = 7u + (size_t)hdr_tlv_len;
    if (end > rx_len) end = rx_len;

    for (size_t i = 7u; i + 3u <= end; ) {
        uint8_t t = rx[i];
        uint16_t l = ssc_read_le16(rx + i + 1u);
        if ((size_t)l > end - (i + 3u)) break;
        if (t == 0x02u && l > 0u) {
            const uint8_t *val = rx + i + 3u;
            if (l >= 2u) {
                uint16_t p2 = ssc_read_le16(val);
                if ((size_t)p2 + 2u == (size_t)l) {
                    *pb_out = val + 2u;
                    *pb_len_out = (size_t)p2;
                    return true;
                }
            }
            if (l >= 4u) {
                uint32_t p4 = ssc_read_le32(val);
                if ((size_t)p4 + 4u == (size_t)l) {
                    *pb_out = val + 4u;
                    *pb_len_out = (size_t)p4;
                    return true;
                }
            }
            *pb_out = val;
            *pb_len_out = (size_t)l;
            return true;
        }
        i += 3u + (size_t)l;
    }
    return false;
}

/* =========================================================================
 * SSC Protobuf Message Decoders
 * ========================================================================= */
static bool ssc_parse_suid(pbr_t r, ssc_suid_t *out) {
    if (!out) return false;
    out->lo = 0u;
    out->hi = 0u;
    bool got_lo = false, got_hi = false;
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (!pbr_varint(&r, &tag)) return false;
        uint32_t fn = (uint32_t)(tag >> 3u);
        uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 1u) {
            if (!pbr_fixed64(&r, &out->lo)) return false;
            got_lo = true;
        } else if (fn == 2u && wt == 1u) {
            if (!pbr_fixed64(&r, &out->hi)) return false;
            got_hi = true;
        } else {
            if (!pbr_skip(&r, wt)) return false;
        }
    }
    return got_lo || got_hi;
}

static void ssc_parse_attr_value(pbr_t r, int attr_id, ssc_cand_meta_t *m, int depth) {
    if (depth > 4) return;
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (!pbr_varint(&r, &tag)) return;
        uint32_t fn = (uint32_t)(tag >> 3u);
        uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 2u) {
            pbr_t data;
            if (!pbr_bytes(&r, &data)) return;
            while (data.pos < data.len) {
                uint64_t dtag = 0u;
                if (!pbr_varint(&data, &dtag)) break;
                uint32_t dfn = (uint32_t)(dtag >> 3u);
                uint32_t dwt = (uint32_t)(dtag & 7u);
                if (dfn == 1u && dwt == 2u) {
                    pbr_t sub;
                    if (pbr_bytes(&data, &sub)) {
                        ssc_parse_attr_value(sub, attr_id, m, depth + 1);
                    }
                } else if (dfn == 2u && dwt == 2u) {
                    pbr_t s;
                    if (pbr_bytes(&data, &s)) {
                        char *dst = NULL;
                        size_t dsz = 0u;
                        if (attr_id == SNS_ATTRID_NAME) {
                            dst = m->info.name;
                            dsz = sizeof(m->info.name);
                        } else if (attr_id == SNS_ATTRID_VENDOR) {
                            dst = m->info.vendor;
                            dsz = sizeof(m->info.vendor);
                        } else if (attr_id == SNS_ATTRID_TYPE) {
                            dst = m->info.data_type;
                            dsz = sizeof(m->info.data_type);
                        }
                        if (dst && dsz > 1u) {
                            size_t cpy = (s.len < dsz - 1u) ? s.len : (dsz - 1u);
                            memcpy(dst, s.p, cpy);
                            dst[cpy] = '\0';
                        }
                    }
                } else if (dfn == 3u && dwt == 5u) {
                    uint32_t u = 0u;
                    float f = 0.0f;
                    if (pbr_fixed32(&data, &u)) {
                        memcpy(&f, &u, sizeof(f));
                        if (!isfinite(f)) continue;
                        if (attr_id == SNS_ATTRID_RATES && f > 0.0f) {
                            if (m->n_rates < SSC_MAX_RATES) {
                                m->rates[m->n_rates++] = f;
                            }
                            if (m->info.min_rate_hz <= 0.0f || f < m->info.min_rate_hz) {
                                m->info.min_rate_hz = f;
                            }
                            if (f > m->info.max_rate_hz) {
                                m->info.max_rate_hz = f;
                            }
                        } else if (attr_id == SNS_ATTRID_RESOLUTIONS && f > 0.0f && !m->has_sel_res) {
                            if (m->info.resolution <= 0.0f) m->info.resolution = f;
                        } else if (attr_id == SNS_ATTRID_SELECTED_RESOLUTION && f > 0.0f) {
                            m->info.resolution = f;
                            m->has_sel_res = true;
                        } else if (attr_id == SNS_ATTRID_RANGES && !m->has_sel_range) {
                            float af = ssc_fabsf(f);
                            if (af > m->info.max_range) m->info.max_range = af;
                        } else if (attr_id == SNS_ATTRID_SELECTED_RANGE) {
                            float af = ssc_fabsf(f);
                            if (af > 0.0f) {
                                m->info.max_range = af;
                                m->has_sel_range = true;
                            }
                        }
                    }
                } else if (dfn == 4u && (dwt == 0u || dwt == 1u)) {
                    int64_t sv = 0;
                    bool ok_sv = false;
                    if (dwt == 1u) {
                        uint64_t u = 0u;
                        if (pbr_fixed64(&data, &u)) {
                            memcpy(&sv, &u, sizeof(sv));
                            ok_sv = true;
                        }
                    } else {
                        uint64_t u = 0u;
                        if (pbr_varint(&data, &u)) {
                            sv = pb_zigzag_decode(u);
                            ok_sv = true;
                        }
                    }
                    if (ok_sv) {
                        if (attr_id == SNS_ATTRID_STREAM_TYPE) {
                            m->info.stream_type = (int)sv;
                        } else if (attr_id == SNS_ATTRID_RIGID_BODY) {
                            m->rigid_body = (int)sv;
                        }
                    }
                } else if (dfn == 5u && dwt == 0u) {
                    uint64_t b = 0u;
                    if (pbr_varint(&data, &b)) {
                        if (attr_id == SNS_ATTRID_AVAILABLE) {
                            m->info.available = (b != 0u);
                        } else if (attr_id == SNS_ATTRID_PHYSICAL_SENSOR) {
                            m->info.physical = (b != 0u);
                        }
                    }
                } else {
                    if (!pbr_skip(&data, dwt)) break;
                }
            }
        } else {
            if (!pbr_skip(&r, wt)) return;
        }
    }
}

static void ssc_parse_attr_event(pbr_t r, ssc_cand_meta_t *m) {
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (!pbr_varint(&r, &tag)) return;
        uint32_t fn = (uint32_t)(tag >> 3u);
        uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 2u) {
            pbr_t attr;
            if (!pbr_bytes(&r, &attr)) return;
            int32_t attr_id = -1;
            pbr_t val = { NULL, 0u, 0u };
            while (attr.pos < attr.len) {
                uint64_t atag = 0u;
                if (!pbr_varint(&attr, &atag)) break;
                uint32_t afn = (uint32_t)(atag >> 3u);
                uint32_t awt = (uint32_t)(atag & 7u);
                if (afn == 1u && awt == 0u) {
                    uint64_t u = 0u;
                    if (pbr_varint(&attr, &u)) attr_id = (int32_t)u;
                } else if (afn == 2u && awt == 2u) {
                    (void)pbr_bytes(&attr, &val);
                } else {
                    if (!pbr_skip(&attr, awt)) break;
                }
            }
            if (attr_id >= 0 && val.p) {
                ssc_parse_attr_value(val, attr_id, m, 0);
            }
        } else {
            if (!pbr_skip(&r, wt)) return;
        }
    }
}

static bool ssc_parse_std_sensor_event(pbr_t r, float *vals, int max_vals,
                                       int *n_vals_out, int *status_out) {
    int count = 0;
    int status = 0; /* proto3 default = SNS_STD_SENSOR_SAMPLE_STATUS_UNRELIABLE (0) */
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (!pbr_varint(&r, &tag)) return false;
        uint32_t fn = (uint32_t)(tag >> 3u);
        uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 5u) {
            uint32_t u = 0u;
            if (!pbr_fixed32(&r, &u)) return false;
            float f = 0.0f;
            memcpy(&f, &u, sizeof(f));
            if (count < max_vals) vals[count++] = f;
        } else if (fn == 1u && wt == 2u) {
            /* Packed repeated float */
            pbr_t sub;
            if (!pbr_bytes(&r, &sub)) return false;
            if ((sub.len % 4u) != 0u) return false;
            while (sub.pos < sub.len) {
                uint32_t u = 0u;
                if (!pbr_fixed32(&sub, &u)) return false;
                float f = 0.0f;
                memcpy(&f, &u, sizeof(f));
                if (count < max_vals) vals[count++] = f;
            }
        } else if (fn == 2u && wt == 0u) {
            uint64_t u = 0u;
            if (!pbr_varint(&r, &u)) return false;
            status = (u > 3u) ? 3 : (int)u;
        } else {
            if (!pbr_skip(&r, wt)) return false;
        }
    }
    if (n_vals_out) *n_vals_out = count;
    if (status_out) *status_out = status;
    return count > 0;
}

static bool ssc_parse_proximity_event(pbr_t r, bool *near_out) {
    /* In proto3, a FAR (0) proximity event with default fields serializes as 0 bytes. */
    if (r.len == 0u) {
        if (near_out) *near_out = false;
        return true;
    }
    uint64_t ptype = 0u; /* 0 = FAR (proto3 zero-default), 1 = NEAR */
    while (r.pos < r.len) {
        uint64_t tag = 0u;
        if (!pbr_varint(&r, &tag)) return false;
        uint32_t fn = (uint32_t)(tag >> 3u);
        uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 0u) {
            if (!pbr_varint(&r, &ptype)) return false;
        } else if ((fn == 2u || fn == 3u) && wt == 0u) {
            uint64_t tmp = 0u;
            if (!pbr_varint(&r, &tmp)) return false;
        } else {
            if (!pbr_skip(&r, wt)) return false;
        }
    }
    if (near_out) *near_out = (ptype != 0u);
    return true;
}

static bool ssc_parse_hall_event(pbr_t r, bool *near_out) {
    /* sns_hall_event: field 1 = hall_event_type (0 = FAR, 1 = NEAR) */
    return ssc_parse_proximity_event(r, near_out);
}

/* =========================================================================
 * QRTR Discovery & SUID/Attribute Querying
 * ========================================================================= */
static bool ssc_discover_qrtr_service(uint32_t *node_out, uint32_t *port_out) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_qrtr me;
    memset(&me, 0, sizeof(me));
    socklen_t me_len = sizeof(me);
    uint32_t local_node = 1u;
    if (getsockname(fd, (struct sockaddr *)&me, &me_len) == 0 && me.sq_node != 0u) {
        local_node = me.sq_node;
    }

    struct sockaddr_qrtr ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.sq_family = AF_QIPCRTR;
    ctrl.sq_node = local_node;
    ctrl.sq_port = QRTR_PORT_CTRL;

    struct qrtr_ctrl_pkt req;
    memset(&req, 0, sizeof(req));
    req.cmd = QRTR_TYPE_NEW_LOOKUP;
    req.server.service = SSC_QMI_SERVICE_ID;
    req.server.instance = 0u;

    if (sendto(fd, &req, sizeof(req), 0, (const struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        close(fd);
        return false;
    }

    bool found = false;
    uint32_t best_node = 0u, best_port = 0u;
    int64_t deadline_ms = ssc_boottime_ms() + 600LL;

    for (;;) {
        int64_t rem_ms = deadline_ms - ssc_boottime_ms();
        if (rem_ms <= 0) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) break;

        struct qrtr_ctrl_pkt rsp;
        memset(&rsp, 0, sizeof(rsp));
        struct sockaddr_qrtr from;
        memset(&from, 0, sizeof(from));
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, &rsp, sizeof(rsp), 0, (struct sockaddr *)&from, &flen);
        if (n < (ssize_t)sizeof(rsp)) continue;
        if (from.sq_port != QRTR_PORT_CTRL) continue;
        if (rsp.cmd != QRTR_TYPE_NEW_SERVER) continue;
        if (rsp.server.service == 0u && rsp.server.node == 0u && rsp.server.port == 0u) {
            break; /* End-of-listing marker */
        }
        if (rsp.server.service == SSC_QMI_SERVICE_ID) {
            found = true;
            best_node = rsp.server.node;
            best_port = rsp.server.port;
        }
    }

    req.cmd = QRTR_TYPE_DEL_LOOKUP;
    (void)sendto(fd, &req, sizeof(req), 0, (const struct sockaddr *)&ctrl, sizeof(ctrl));
    close(fd);

    if (!found) return false;
    if (node_out) *node_out = best_node;
    if (port_out) *port_out = best_port;
    return true;
}

static int ssc_query_suids_for_type(const struct sockaddr_qrtr *dst,
                                    const char *data_type, bool default_only,
                                    ssc_suid_t *out, int max_out,
                                    uint8_t *rx_buf, size_t rx_cap) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;

    uint8_t sreq[96];
    uint8_t creq[256];
    size_t slen = ssc_encode_suid_req(sreq, sizeof(sreq), data_type, default_only);
    size_t clen = (slen > 0u)
        ? ssc_encode_client_req(creq, sizeof(creq),
                                (ssc_suid_t){ SSC_SUID_LOOKUP_LO, SSC_SUID_LOOKUP_HI },
                                SNS_SUID_MSGID_REQ, SNS_CLIENT_DELIVERY_WAKEUP,
                                sreq, slen)
        : 0u;
    uint16_t tx = 0u;
    if (clen == 0u || !ssc_send_qmi_req(fd, dst, &tx, creq, clen)) {
        close(fd);
        return 0;
    }

    int count = 0;
    bool got_event = false;
    int64_t deadline_ms = ssc_boottime_ms() + 300LL;

    while (!got_event) {
        int64_t rem_ms = deadline_ms - ssc_boottime_ms();
        if (rem_ms <= 0) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) break;

        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, rx_buf, rx_cap, 0, (struct sockaddr *)&from, &flen);
        if (n < 7) continue;
        if (from.sq_node != dst->sq_node || from.sq_port != dst->sq_port) continue;
        if (ssc_resp_has_error(rx_buf, (size_t)n)) break;

        const uint8_t *pb = NULL;
        size_t pb_len = 0u;
        if (!ssc_extract_ind_pb(rx_buf, (size_t)n, &pb, &pb_len)) continue;

        pbr_t evm = { pb, pb_len, 0u };
        while (evm.pos < evm.len) {
            uint64_t tag = 0u;
            if (!pbr_varint(&evm, &tag)) break;
            uint32_t fn = (uint32_t)(tag >> 3u);
            uint32_t wt = (uint32_t)(tag & 7u);
            if (fn == 2u && wt == 2u) {
                pbr_t ev;
                if (!pbr_bytes(&evm, &ev)) break;
                uint32_t emid = 0u;
                pbr_t ep = { NULL, 0u, 0u };
                while (ev.pos < ev.len) {
                    uint64_t etag = 0u;
                    if (!pbr_varint(&ev, &etag)) break;
                    uint32_t efn = (uint32_t)(etag >> 3u);
                    uint32_t ewt = (uint32_t)(etag & 7u);
                    if (efn == 1u && ewt == 5u) (void)pbr_fixed32(&ev, &emid);
                    else if (efn == 1u && ewt == 0u) {
                        uint64_t u = 0u;
                        if (pbr_varint(&ev, &u)) emid = (uint32_t)u;
                    } else if (efn == 3u && ewt == 2u) {
                        (void)pbr_bytes(&ev, &ep);
                    } else if (!pbr_skip(&ev, ewt)) {
                        break;
                    }
                }
                if (emid == SNS_SUID_MSGID_EVENT && ep.p) {
                    while (ep.pos < ep.len) {
                        uint64_t stag = 0u;
                        if (!pbr_varint(&ep, &stag)) break;
                        uint32_t sfn = (uint32_t)(stag >> 3u);
                        uint32_t swt = (uint32_t)(stag & 7u);
                        if (sfn == 2u && swt == 2u) {
                            pbr_t sb;
                            if (pbr_bytes(&ep, &sb) && count < max_out) {
                                if (ssc_parse_suid(sb, &out[count])) count++;
                            }
                        } else if (!pbr_skip(&ep, swt)) {
                            break;
                        }
                    }
                    got_event = true;
                }
            } else if (!pbr_skip(&evm, wt)) {
                break;
            }
        }
    }

    close(fd);
    return count;
}

static bool ssc_query_attrs(const struct sockaddr_qrtr *dst, ssc_suid_t suid,
                            ssc_cand_meta_t *meta_out,
                            uint8_t *rx_buf, size_t rx_cap) {
    memset(meta_out, 0, sizeof(*meta_out));
    meta_out->info.suid_lo = suid.lo;
    meta_out->info.suid_hi = suid.hi;
    meta_out->info.stream_type = -1;
    meta_out->rigid_body = -1;

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    uint8_t creq[128];
    size_t clen = ssc_encode_client_req(creq, sizeof(creq), suid,
                                        SNS_STD_MSGID_ATTR_REQ,
                                        SNS_CLIENT_DELIVERY_WAKEUP,
                                        NULL, 0u);
    uint16_t tx = 0u;
    if (clen == 0u || !ssc_send_qmi_req(fd, dst, &tx, creq, clen)) {
        close(fd);
        return false;
    }

    bool got_attr = false;
    int64_t deadline_ms = ssc_boottime_ms() + 250LL;
    while (!got_attr) {
        int64_t rem_ms = deadline_ms - ssc_boottime_ms();
        if (rem_ms <= 0) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) break;

        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, rx_buf, rx_cap, 0, (struct sockaddr *)&from, &flen);
        if (n < 7) continue;
        if (from.sq_node != dst->sq_node || from.sq_port != dst->sq_port) continue;
        if (ssc_resp_has_error(rx_buf, (size_t)n)) break;

        const uint8_t *pb = NULL;
        size_t pb_len = 0u;
        if (!ssc_extract_ind_pb(rx_buf, (size_t)n, &pb, &pb_len)) continue;

        pbr_t evm = { pb, pb_len, 0u };
        ssc_suid_t ev_suid = { 0u, 0u };
        while (evm.pos < evm.len) {
            uint64_t tag = 0u;
            if (!pbr_varint(&evm, &tag)) break;
            uint32_t fn = (uint32_t)(tag >> 3u);
            uint32_t wt = (uint32_t)(tag & 7u);
            if (fn == 1u && wt == 2u) {
                pbr_t sb;
                if (pbr_bytes(&evm, &sb)) (void)ssc_parse_suid(sb, &ev_suid);
            } else if (fn == 2u && wt == 2u) {
                pbr_t ev;
                if (!pbr_bytes(&evm, &ev)) break;
                uint32_t emid = 0u;
                pbr_t ep = { NULL, 0u, 0u };
                while (ev.pos < ev.len) {
                    uint64_t etag = 0u;
                    if (!pbr_varint(&ev, &etag)) break;
                    uint32_t efn = (uint32_t)(etag >> 3u);
                    uint32_t ewt = (uint32_t)(etag & 7u);
                    if (efn == 1u && ewt == 5u) (void)pbr_fixed32(&ev, &emid);
                    else if (efn == 1u && ewt == 0u) {
                        uint64_t u = 0u;
                        if (pbr_varint(&ev, &u)) emid = (uint32_t)u;
                    } else if (efn == 3u && ewt == 2u) {
                        (void)pbr_bytes(&ev, &ep);
                    } else if (!pbr_skip(&ev, ewt)) {
                        break;
                    }
                }
                if (emid == SNS_STD_MSGID_ATTR_EVENT && ep.p &&
                    ev_suid.lo == suid.lo && ev_suid.hi == suid.hi) {
                    ssc_parse_attr_event(ep, meta_out);
                    got_attr = true;
                }
            } else if (!pbr_skip(&evm, wt)) {
                break;
            }
        }
    }

    close(fd);
    return got_attr;
}

static bool ssc_candidate_is_usable(bridge_ssc_type_t type, const ssc_cand_meta_t *m) {
    if (!m->info.available) return false;
    /* Reject non-physical stub/fake sensors (e.g. "Mot Fake Proximity") so we
     * never hand Android PowerManager a dummy proximity sensor when real ADSP
     * sensor registry has not loaded yet. */
    if (!m->info.physical &&
        (ssc_contains_ci(m->info.name, "fake") ||
         ssc_contains_ci(m->info.name, "dummy"))) {
        return false;
    }
    if (type == BRIDGE_SSC_PROX &&
        (ssc_contains_ci(m->info.name, "fake") ||
         ssc_contains_ci(m->info.name, "dummy"))) {
        return false;
    }
    return true;
}

static int ssc_candidate_score(const ssc_cand_meta_t *m) {
    int score = 0;
    if (m->info.physical) score += 100;
    if (m->from_default_query) score += 50;
    if (m->rigid_body == 0) score += 20; /* DISPLAY side on foldable */
    if (m->info.name[0]) score += 5;
    return score;
}

static void ssc_apply_defaults(bridge_ssc_type_t type, ssc_cand_meta_t *m) {
    switch (type) {
    case BRIDGE_SSC_ACCEL:
        if (!m->info.name[0]) snprintf(m->info.name, sizeof(m->info.name), "QCOM SSC Accelerometer");
        if (!m->info.vendor[0]) snprintf(m->info.vendor, sizeof(m->info.vendor), "Qualcomm SSC");
        if (m->info.stream_type < 0) m->info.stream_type = 0;
        if (m->info.max_range <= 0.0f) m->info.max_range = 78.4532f;
        if (m->info.resolution <= 0.0f) m->info.resolution = 0.0024f;
        break;
    case BRIDGE_SSC_GYRO:
        if (!m->info.name[0]) snprintf(m->info.name, sizeof(m->info.name), "QCOM SSC Gyroscope");
        if (!m->info.vendor[0]) snprintf(m->info.vendor, sizeof(m->info.vendor), "Qualcomm SSC");
        if (m->info.stream_type < 0) m->info.stream_type = 0;
        if (m->info.max_range <= 0.0f) m->info.max_range = 34.9066f;
        if (m->info.resolution <= 0.0f) m->info.resolution = 0.0011f;
        break;
    case BRIDGE_SSC_MAG:
        if (!m->info.name[0]) snprintf(m->info.name, sizeof(m->info.name), "QCOM SSC Magnetometer");
        if (!m->info.vendor[0]) snprintf(m->info.vendor, sizeof(m->info.vendor), "Qualcomm SSC");
        if (m->info.stream_type < 0) m->info.stream_type = 0;
        if (m->info.max_range <= 0.0f) m->info.max_range = 4912.0f;
        if (m->info.resolution <= 0.0f) m->info.resolution = 0.15f;
        break;
    case BRIDGE_SSC_LIGHT:
        if (!m->info.name[0]) snprintf(m->info.name, sizeof(m->info.name), "QCOM SSC Ambient Light");
        if (!m->info.vendor[0]) snprintf(m->info.vendor, sizeof(m->info.vendor), "Qualcomm SSC");
        if (m->info.stream_type < 0) m->info.stream_type = 1;
        if (m->info.max_range <= 0.0f) m->info.max_range = 40000.0f;
        if (m->info.resolution <= 0.0f) m->info.resolution = 1.0f;
        break;
    case BRIDGE_SSC_PROX:
        if (!m->info.name[0]) snprintf(m->info.name, sizeof(m->info.name), "QCOM SSC Proximity");
        if (!m->info.vendor[0]) snprintf(m->info.vendor, sizeof(m->info.vendor), "Qualcomm SSC");
        if (m->info.stream_type < 0) m->info.stream_type = 1;
        if (m->info.max_range <= 0.0f) m->info.max_range = 5.0f;
        if (m->info.resolution <= 0.0f) m->info.resolution = 5.0f;
        break;
    case BRIDGE_SSC_HINGE:
        if (!m->info.name[0]) snprintf(m->info.name, sizeof(m->info.name), "QCOM SSC Hinge Angle");
        if (!m->info.vendor[0]) snprintf(m->info.vendor, sizeof(m->info.vendor), "Qualcomm SSC");
        if (m->info.stream_type < 0) m->info.stream_type = 1;
        if (m->info.max_range <= 0.0f) m->info.max_range = 180.0f;
        if (m->info.resolution <= 0.0f) m->info.resolution = 1.0f;
        break;
    case BRIDGE_SSC_GRAVITY:
        if (!m->info.name[0]) snprintf(m->info.name, sizeof(m->info.name), "QCOM SSC Gravity");
        if (!m->info.vendor[0]) snprintf(m->info.vendor, sizeof(m->info.vendor), "Qualcomm SSC");
        if (m->info.stream_type < 0) m->info.stream_type = 0;
        if (m->info.max_range <= 0.0f) m->info.max_range = 19.6133f;
        if (m->info.resolution <= 0.0f) m->info.resolution = 0.0024f;
        break;
    default:
        break;
    }
}

static void ssc_discover_slot_type(const struct sockaddr_qrtr *dst,
                                   bridge_ssc_type_t type,
                                   ssc_cand_meta_t *best_out,
                                   uint8_t *rx_buf, size_t rx_cap) {
    static const char *const k_dtypes[BRIDGE_SSC_COUNT][5] = {
        [BRIDGE_SSC_ACCEL]   = { "accel", NULL, NULL, NULL, NULL },
        [BRIDGE_SSC_GYRO]    = { "gyro", NULL, NULL, NULL, NULL },
        [BRIDGE_SSC_MAG]     = { "mag", NULL, NULL, NULL, NULL },
        [BRIDGE_SSC_LIGHT]   = { "ambient_light", "ambient_light_1", "ambient_light_2", NULL, NULL },
        [BRIDGE_SSC_PROX]    = { "proximity", "proximity_1", NULL, NULL, NULL },
        [BRIDGE_SSC_HINGE]   = { "hinge_angle", "mot_hinge", "moto_hinge_angle", "fold_angle", NULL },
        [BRIDGE_SSC_GRAVITY] = { "gravity", "gravity_vector", NULL, NULL, NULL },
    };

    memset(best_out, 0, sizeof(*best_out));
    best_out->info.stream_type = -1;
    best_out->rigid_body = -1;
    int best_score = -1;

    for (int d = 0; k_dtypes[type][d] != NULL; d++) {
        const char *dt = k_dtypes[type][d];
        for (int pass = 0; pass < 2; pass++) {
            bool from_def = (pass == 0);
            ssc_suid_t suids[SSC_MAX_CANDIDATES];
            int n = ssc_query_suids_for_type(dst, dt, from_def, suids, SSC_MAX_CANDIDATES,
                                             rx_buf, rx_cap);
            for (int i = 0; i < n; i++) {
                ssc_cand_meta_t cand;
                if (!ssc_query_attrs(dst, suids[i], &cand, rx_buf, rx_cap)) continue;
                cand.from_default_query = from_def;
                if (!cand.info.data_type[0]) {
                    snprintf(cand.info.data_type, sizeof(cand.info.data_type), "%s", dt);
                }
                if (!ssc_candidate_is_usable(type, &cand)) continue;
                int sc = ssc_candidate_score(&cand);
                if (sc > best_score) {
                    best_score = sc;
                    *best_out = cand;
                }
            }
            /* Only stop after default-only pass if a usable candidate was found;
             * if the default SUID was rejected (e.g. Mot Fake Proximity), retry all SUIDs. */
            if (best_score >= 0) break;
        }
        if (best_score >= 0) break;
    }

    if (best_score >= 0) {
        ssc_apply_defaults(type, best_out);
    }
}

/* =========================================================================
 * Stream Rate Selection & Request Control (Reader Thread Only)
 * ========================================================================= */
static float ssc_pick_sample_rate(const ssc_slot_t *slot, int period_ms) {
    if (period_ms < 5) period_ms = 5;
    if (period_ms > 1000) period_ms = 1000;
    float target_hz = 1000.0f / (float)period_ms;

    if (slot->n_rates > 0) {
        float best_ge = 0.0f;
        float max_r = 0.0f;
        for (int i = 0; i < slot->n_rates; i++) {
            float r = slot->rates[i];
            if (r <= 0.0f) continue;
            if (r > max_r) max_r = r;
            if (r >= target_hz && (best_ge <= 0.0f || r < best_ge)) {
                best_ge = r;
            }
        }
        if (best_ge > 0.0f) return best_ge;
        if (max_r > 0.0f) return max_r;
    }

    if (slot->info.min_rate_hz > 0.0f && target_hz < slot->info.min_rate_hz) {
        target_hz = slot->info.min_rate_hz;
    }
    if (slot->info.max_rate_hz > 0.0f && target_hz > slot->info.max_rate_hz) {
        target_hz = slot->info.max_rate_hz;
    }
    return target_hz;
}

static bool ssc_send_enable_locked_state(int fd, uint16_t *tx_io,
                                         const struct sockaddr_qrtr *dst,
                                         bridge_ssc_type_t type,
                                         const ssc_slot_t *slot,
                                         int period_ms) {
    ssc_suid_t suid = { slot->info.suid_lo, slot->info.suid_hi };
    uint32_t delivery = (type == BRIDGE_SSC_PROX || type == BRIDGE_SSC_HINGE)
        ? SNS_CLIENT_DELIVERY_WAKEUP
        : SNS_CLIENT_DELIVERY_NO_WAKEUP;

    uint8_t cfg_pb[16];
    uint8_t req_pb[256];
    size_t cfg_len = 0u;
    uint32_t msg_id = SNS_STD_SENSOR_MSGID_ON_CHANGE;

    /* On-change sensors (light, proximity, hinge) must use SNS_STD_ON_CHANGE_CONFIG (514)
     * unless explicitly streaming; continuous IMU/mag use SNS_STD_SENSOR_CONFIG (513). */
    bool use_streaming = (slot->info.stream_type == 0);
    if (type == BRIDGE_SSC_LIGHT || type == BRIDGE_SSC_PROX || type == BRIDGE_SSC_HINGE) {
        if (slot->info.stream_type != 0 || slot->tried_on_change_fallback) {
            use_streaming = false;
        }
    }

    if (use_streaming) {
        float hz = ssc_pick_sample_rate(slot, period_ms);
        cfg_len = ssc_encode_std_sensor_config(cfg_pb, sizeof(cfg_pb), hz);
        if (cfg_len == 0u) return false;
        msg_id = SNS_STD_SENSOR_MSGID_CONFIG;
    }

    size_t req_len = ssc_encode_client_req(req_pb, sizeof(req_pb), suid, msg_id,
                                           delivery, cfg_pb, cfg_len);
    if (req_len == 0u) return false;
    return ssc_send_qmi_req(fd, dst, tx_io, req_pb, req_len);
}

static void ssc_close_slot_stream(ssc_slot_t *slot, const struct sockaddr_qrtr *dst) {
    if (slot->fd >= 0) {
        if (dst && dst->sq_port != 0u && slot->info.available) {
            uint8_t req_pb[128];
            ssc_suid_t suid = { slot->info.suid_lo, slot->info.suid_hi };
            size_t rlen = ssc_encode_client_req(req_pb, sizeof(req_pb), suid,
                                                SNS_CLIENT_MSGID_DISABLE_REQ,
                                                SNS_CLIENT_DELIVERY_NO_WAKEUP,
                                                NULL, 0u);
            if (rlen > 0u) {
                (void)ssc_send_qmi_req(slot->fd, dst, &slot->tx_id, req_pb, rlen);
            }
        }
        close(slot->fd);
        slot->fd = -1;
    }
    slot->active = false;
    slot->got_data_since_enable = false;
    slot->active_period_ms = 0;
    slot->last_emit_ns = 0;
}

static void ssc_clear_sample_flag(bridge_ssc_sample_t *s, bridge_ssc_type_t type) {
    switch (type) {
    case BRIDGE_SSC_ACCEL:   s->has_accel   = false; break;
    case BRIDGE_SSC_GYRO:    s->has_gyro    = false; break;
    case BRIDGE_SSC_MAG:     s->has_mag     = false; break;
    case BRIDGE_SSC_LIGHT:   s->has_light   = false; break;
    case BRIDGE_SSC_PROX:    s->has_prox    = false; break;
    case BRIDGE_SSC_HINGE:   s->has_hinge   = false; break;
    case BRIDGE_SSC_GRAVITY: s->has_gravity = false; break;
    default: break;
    }
}

/* =========================================================================
 * Event Application & Reader Thread
 * ========================================================================= */
static bool ssc_apply_event_payload(bridge_ssc_type_t type,
                                    uint32_t emid, pbr_t ep,
                                    bridge_ssc_sample_t *sample) {
    if (emid == SNS_STD_SENSOR_MSGID_PHYS_CFG ||
        emid == SNS_STD_MSGID_ATTR_EVENT ||
        emid == SNS_STD_MSGID_FLUSH_EVENT ||
        emid == SNS_STD_MSGID_ERROR_EVENT) {
        return false;
    }

    if (type == BRIDGE_SSC_PROX &&
        (emid == SNS_PROXIMITY_MSGID_EVENT || emid == SNS_PROXIMITY_MSGID_RECURRENT)) {
        bool near = false;
        if (!ssc_parse_proximity_event(ep, &near)) return false;
        sample->has_prox = true;
        sample->prox_near = near;
        sample->prox_distance_cm = near ? 0.0 : 5.0;
        return true;
    }

    if (type == BRIDGE_SSC_HINGE && emid == SNS_HALL_MSGID_EVENT) {
        bool near = false;
        if (!ssc_parse_hall_event(ep, &near)) return false;
        sample->has_hinge = true;
        sample->hinge_angle = near ? 0.0 : 180.0;
        return true;
    }

    if (emid != SNS_STD_SENSOR_MSGID_EVENT) {
        return false;
    }

    float vals[8];
    int n_vals = 0;
    int status = 0;
    if (!ssc_parse_std_sensor_event(ep, vals, 8, &n_vals, &status)) {
        return false;
    }

    switch (type) {
    case BRIDGE_SSC_ACCEL:
        if (n_vals < 3 || !isfinite(vals[0]) || !isfinite(vals[1]) || !isfinite(vals[2])) return false;
        sample->has_accel = true;
        sample->accel[0] = (double)vals[0];
        sample->accel[1] = (double)vals[1];
        sample->accel[2] = (double)vals[2];
        sample->accel_accuracy = status;
        return true;
    case BRIDGE_SSC_GYRO:
        if (n_vals < 3 || !isfinite(vals[0]) || !isfinite(vals[1]) || !isfinite(vals[2])) return false;
        sample->has_gyro = true;
        sample->gyro[0] = (double)vals[0];
        sample->gyro[1] = (double)vals[1];
        sample->gyro[2] = (double)vals[2];
        sample->gyro_accuracy = status;
        return true;
    case BRIDGE_SSC_MAG:
        if (n_vals < 3 || !isfinite(vals[0]) || !isfinite(vals[1]) || !isfinite(vals[2])) return false;
        sample->has_mag = true;
        sample->mag[0] = (double)vals[0];
        sample->mag[1] = (double)vals[1];
        sample->mag[2] = (double)vals[2];
        sample->mag_accuracy = status;
        return true;
    case BRIDGE_SSC_LIGHT:
        if (n_vals < 1 || !isfinite(vals[0])) return false;
        sample->has_light = true;
        sample->light_lux = (vals[0] < 0.0f) ? 0.0 : (double)vals[0];
        return true;
    case BRIDGE_SSC_PROX:
        if (n_vals < 1 || !isfinite(vals[0])) return false;
        sample->has_prox = true;
        sample->prox_near = (vals[0] <= 0.5f);
        sample->prox_distance_cm = (vals[0] < 0.0f) ? 0.0 : (double)vals[0];
        return true;
    case BRIDGE_SSC_HINGE: {
        if (n_vals < 1 || !isfinite(vals[0])) return false;
        double ang = (double)vals[0];
        if (ang < 0.0) ang = 0.0;
        if (ang > 180.0) ang = 180.0;
        sample->has_hinge = true;
        sample->hinge_angle = ang;
        return true;
    }
    case BRIDGE_SSC_GRAVITY:
        if (n_vals < 3 || !isfinite(vals[0]) || !isfinite(vals[1]) || !isfinite(vals[2])) return false;
        sample->has_gravity = true;
        sample->gravity[0] = (double)vals[0];
        sample->gravity[1] = (double)vals[1];
        sample->gravity[2] = (double)vals[2];
        sample->gravity_accuracy = status;
        return true;
    default:
        return false;
    }
}

static bool ssc_process_ind_packet(bridge_ssc_type_t type,
                                   ssc_suid_t expected_suid,
                                   const uint8_t *rx, size_t rx_len,
                                   bridge_ssc_sample_t *sample,
                                   bool *saw_error_out) {
    if (saw_error_out) *saw_error_out = false;
    const uint8_t *pb = NULL;
    size_t pb_len = 0u;
    if (!ssc_extract_ind_pb(rx, rx_len, &pb, &pb_len)) return false;

    bool has_suid = false;
    ssc_suid_t ev_suid = { 0u, 0u };
    /* First pass if field 1 (suid) appears before events, validate it */
    bool updated = false;
    pbr_t evm = { pb, pb_len, 0u };
    while (evm.pos < evm.len) {
        uint64_t tag = 0u;
        if (!pbr_varint(&evm, &tag)) break;
        uint32_t fn = (uint32_t)(tag >> 3u);
        uint32_t wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 2u) {
            pbr_t sb;
            if (!pbr_bytes(&evm, &sb)) break;
            if (ssc_parse_suid(sb, &ev_suid)) {
                has_suid = true;
                if ((expected_suid.lo != 0u || expected_suid.hi != 0u) &&
                    (ev_suid.lo != expected_suid.lo || ev_suid.hi != expected_suid.hi)) {
                    return false;
                }
            }
        } else if (fn == 2u && wt == 2u) {
            pbr_t ev;
            if (!pbr_bytes(&evm, &ev)) break;
            if (has_suid &&
                (expected_suid.lo != 0u || expected_suid.hi != 0u) &&
                (ev_suid.lo != expected_suid.lo || ev_suid.hi != expected_suid.hi)) {
                return false;
            }
            uint32_t emid = 0u;
            pbr_t ep = { NULL, 0u, 0u };
            while (ev.pos < ev.len) {
                uint64_t etag = 0u;
                if (!pbr_varint(&ev, &etag)) break;
                uint32_t efn = (uint32_t)(etag >> 3u);
                uint32_t ewt = (uint32_t)(etag & 7u);
                if (efn == 1u && ewt == 5u) (void)pbr_fixed32(&ev, &emid);
                else if (efn == 1u && ewt == 0u) {
                    uint64_t u = 0u;
                    if (pbr_varint(&ev, &u)) emid = (uint32_t)u;
                } else if (efn == 3u && ewt == 2u) {
                    (void)pbr_bytes(&ev, &ep);
                } else if (!pbr_skip(&ev, ewt)) {
                    break;
                }
            }
            if (emid == SNS_STD_MSGID_ERROR_EVENT && saw_error_out) {
                *saw_error_out = true;
            }
            if (ep.p && ssc_apply_event_payload(type, emid, ep, sample)) {
                updated = true;
            }
        } else if (!pbr_skip(&evm, wt)) {
            break;
        }
    }
    return updated;
}

static void ssc_reconcile_streams(bridge_ssc_t *ssc, int *next_timeout_ms_out) {
    int next_timeout = -1;
    int64_t now_ms = ssc_boottime_ms();

    struct sockaddr_qrtr dst;
    memset(&dst, 0, sizeof(dst));
    bool svc_ok = false;

    pthread_mutex_lock(&ssc->lock);
    svc_ok = ssc->service_found;
    dst.sq_family = AF_QIPCRTR;
    dst.sq_node = ssc->qrtr_node;
    dst.sq_port = ssc->qrtr_port;

    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        ssc_slot_t *sl = &ssc->slots[i];
        bool want = sl->want_enabled && sl->info.available && svc_ok && !ssc->stop_requested;
        int period = sl->want_period_ms > 0 ? sl->want_period_ms : SSC_DEFAULT_PERIOD_MS;

        if (!want) {
            if (sl->fd >= 0 || sl->active) {
                ssc_close_slot_stream(sl, svc_ok ? &dst : NULL);
                ssc_clear_sample_flag(&ssc->latest, (bridge_ssc_type_t)i);
            }
            sl->config_dirty = false;
            sl->need_reopen = false;
            continue;
        }

        if (sl->need_reopen && sl->fd >= 0) {
            close(sl->fd);
            sl->fd = -1;
            sl->active = false;
            sl->active_period_ms = 0;
            sl->need_reopen = false;
            sl->config_dirty = true;
        }

        if (sl->fd < 0) {
            if (sl->reopen_after_ms > now_ms) {
                int rem = (int)(sl->reopen_after_ms - now_ms);
                if (next_timeout < 0 || rem < next_timeout) next_timeout = rem;
                continue;
            }
            int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (fd < 0) {
                sl->reopen_after_ms = now_ms + SSC_REOPEN_BACKOFF_MS;
                if (next_timeout < 0 || SSC_REOPEN_BACKOFF_MS < next_timeout) {
                    next_timeout = (int)SSC_REOPEN_BACKOFF_MS;
                }
                continue;
            }
            sl->fd = fd;
            sl->tx_id = 0u;
            sl->config_dirty = true;
        }

        if (sl->config_dirty || !sl->active ||
            (sl->info.stream_type == 0 && sl->active_period_ms != period)) {
            if (ssc_send_enable_locked_state(sl->fd, &sl->tx_id, &dst,
                                             (bridge_ssc_type_t)i, sl, period)) {
                sl->active = true;
                sl->active_period_ms = period;
                sl->config_dirty = false;
            } else {
                ssc_close_slot_stream(sl, NULL);
                sl->reopen_after_ms = now_ms + SSC_REOPEN_BACKOFF_MS;
                if (next_timeout < 0 || SSC_REOPEN_BACKOFF_MS < next_timeout) {
                    next_timeout = (int)SSC_REOPEN_BACKOFF_MS;
                }
            }
        }
    }
    pthread_mutex_unlock(&ssc->lock);

    if (next_timeout_ms_out) *next_timeout_ms_out = next_timeout;
}

static void *ssc_reader_main(void *arg) {
    bridge_ssc_t *ssc = (bridge_ssc_t *)arg;

    for (;;) {
        int poll_timeout_ms = -1;
        ssc_reconcile_streams(ssc, &poll_timeout_ms);

        struct pollfd pfds[BRIDGE_SSC_COUNT + 1];
        int slot_map[BRIDGE_SSC_COUNT + 1];
        nfds_t nfds = 0u;

        pfds[nfds].fd = ssc->wake_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        slot_map[nfds] = -1;
        nfds++;

        bool stopping = false;
        struct sockaddr_qrtr expected_dst;
        memset(&expected_dst, 0, sizeof(expected_dst));

        pthread_mutex_lock(&ssc->lock);
        stopping = ssc->stop_requested;
        expected_dst.sq_node = ssc->qrtr_node;
        expected_dst.sq_port = ssc->qrtr_port;
        for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
            if (ssc->slots[i].fd >= 0) {
                pfds[nfds].fd = ssc->slots[i].fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                slot_map[nfds] = i;
                nfds++;
            }
        }
        pthread_mutex_unlock(&ssc->lock);

        if (stopping) break;

        int pr = poll(pfds, nfds, poll_timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;

        if (pfds[0].revents & POLLIN) {
            ssc_drain_wake(ssc->wake_fd);
        }

        for (nfds_t p = 1u; p < nfds; p++) {
            if (pfds[p].revents == 0) continue;
            int idx = slot_map[p];
            if (idx < 0 || idx >= BRIDGE_SSC_COUNT) continue;

            if (pfds[p].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                pthread_mutex_lock(&ssc->lock);
                ssc_close_slot_stream(&ssc->slots[idx], NULL);
                ssc->slots[idx].reopen_after_ms = ssc_boottime_ms() + SSC_REOPEN_BACKOFF_MS;
                pthread_mutex_unlock(&ssc->lock);
                continue;
            }

            if (!(pfds[p].revents & POLLIN)) continue;

            /* Drain all queued datagrams for this sensor fd */
            for (;;) {
                struct sockaddr_qrtr from;
                memset(&from, 0, sizeof(from));
                socklen_t flen = sizeof(from);
                ssize_t n = recvfrom(pfds[p].fd, ssc->rx_buf, SSC_RX_BUF_SIZE, 0,
                                     (struct sockaddr *)&from, &flen);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    pthread_mutex_lock(&ssc->lock);
                    ssc_close_slot_stream(&ssc->slots[idx], NULL);
                    ssc->slots[idx].reopen_after_ms = ssc_boottime_ms() + SSC_REOPEN_BACKOFF_MS;
                    pthread_mutex_unlock(&ssc->lock);
                    break;
                }
                if (n < 7) continue;
                if (from.sq_port == QRTR_PORT_CTRL) continue;
                if (from.sq_node != expected_dst.sq_node ||
                    from.sq_port != expected_dst.sq_port) {
                    continue;
                }
                if (ssc->rx_buf[0] == SSC_QMI_CTRL_RESP) {
                    if (ssc_resp_has_error(ssc->rx_buf, (size_t)n)) {
                        bool need_wake_resp = false;
                        pthread_mutex_lock(&ssc->lock);
                        if (ssc->slots[idx].want_enabled &&
                            !ssc->slots[idx].got_data_since_enable &&
                            !ssc->slots[idx].tried_on_change_fallback &&
                            ssc->slots[idx].info.stream_type == 0) {
                            ssc->slots[idx].tried_on_change_fallback = true;
                            ssc->slots[idx].info.stream_type = 1;
                            ssc->slots[idx].config_dirty = true;
                            need_wake_resp = true;
                        }
                        pthread_mutex_unlock(&ssc->lock);
                        if (need_wake_resp) ssc_wake_reader(ssc);
                    }
                    continue;
                }
                if (ssc->rx_buf[0] != SSC_QMI_CTRL_IND) continue;

                bool emit = false;
                bool need_wake = false;
                bridge_ssc_sample_t snap;
                bridge_ssc_sample_cb_t cb = NULL;
                void *ud = NULL;

                pthread_mutex_lock(&ssc->lock);
                ssc_suid_t slot_suid = {
                    ssc->slots[idx].info.suid_lo,
                    ssc->slots[idx].info.suid_hi
                };
                bool saw_err = false;
                if (ssc->slots[idx].want_enabled &&
                    ssc_process_ind_packet((bridge_ssc_type_t)idx, slot_suid,
                                           ssc->rx_buf, (size_t)n, &ssc->latest,
                                           &saw_err)) {
                    int64_t now_ns = ssc_boottime_ns();
                    ssc->slots[idx].got_data_since_enable = true;
                    ssc->latest.ts_ns = now_ns;
                    ssc->has_any_sample = true;

                    bool on_change = (ssc->slots[idx].info.stream_type != 0);
                    int pms = ssc->slots[idx].active_period_ms > 0
                        ? ssc->slots[idx].active_period_ms : SSC_DEFAULT_PERIOD_MS;
                    int64_t min_gap_ns = (int64_t)pms * 750000LL; /* 75% of period */

                    if (on_change ||
                        ssc->slots[idx].last_emit_ns == 0 ||
                        (now_ns - ssc->slots[idx].last_emit_ns) >= min_gap_ns) {
                        ssc->slots[idx].last_emit_ns = now_ns;
                        snap = ssc->latest;
                        cb = ssc->cb;
                        ud = ssc->userdata;
                        emit = (cb != NULL);
                    }
                } else if (saw_err && ssc->slots[idx].want_enabled &&
                           !ssc->slots[idx].got_data_since_enable &&
                           !ssc->slots[idx].tried_on_change_fallback &&
                           ssc->slots[idx].info.stream_type == 0) {
                    /* Automatic fallback from STD_CONFIG (513) -> ON_CHANGE (514) */
                    ssc->slots[idx].tried_on_change_fallback = true;
                    ssc->slots[idx].info.stream_type = 1;
                    ssc->slots[idx].config_dirty = true;
                    need_wake = true;
                }
                pthread_mutex_unlock(&ssc->lock);

                if (need_wake) {
                    ssc_wake_reader(ssc);
                }
                if (emit) {
                    cb(BRIDGE_SSC_BIT(idx), &snap, ud);
                }
            }
        }
    }

    /* Cleanly send DISABLE_REQ and close every open sensor QRTR fd on exit */
    pthread_mutex_lock(&ssc->lock);
    struct sockaddr_qrtr dst;
    memset(&dst, 0, sizeof(dst));
    dst.sq_family = AF_QIPCRTR;
    dst.sq_node = ssc->qrtr_node;
    dst.sq_port = ssc->qrtr_port;
    bool svc_ok = ssc->service_found;
    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        ssc_close_slot_stream(&ssc->slots[i], svc_ok ? &dst : NULL);
    }
    pthread_mutex_unlock(&ssc->lock);
    return NULL;
}

/* =========================================================================
 * Public API Implementation
 * ========================================================================= */
int bridge_ssc_refresh(bridge_ssc_t *ssc, bool force) {
    if (!ssc) return 0;

    int64_t now_ms = ssc_boottime_ms();
    int cached_count = 0;
    bool already_avail[BRIDGE_SSC_COUNT] = {0};

    pthread_mutex_lock(&ssc->lock);
    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        if (ssc->slots[i].info.available) {
            cached_count++;
            already_avail[i] = true;
        }
    }
    if (!force && (cached_count >= BRIDGE_SSC_COUNT ||
                   (ssc->last_probe_ms > 0 &&
                    (now_ms - ssc->last_probe_ms) < SSC_REFRESH_MIN_INTERVAL_MS))) {
        pthread_mutex_unlock(&ssc->lock);
        return cached_count;
    }
    ssc->last_probe_ms = now_ms;
    pthread_mutex_unlock(&ssc->lock);

    /* Perform QRTR discovery & SUID/attribute queries outside ssc->lock */
    uint32_t node = 0u, port = 0u;
    bool svc_ok = ssc_discover_qrtr_service(&node, &port);

    ssc_cand_meta_t found[BRIDGE_SSC_COUNT];
    bool probed[BRIDGE_SSC_COUNT] = {0};
    memset(found, 0, sizeof(found));
    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        found[i].info.stream_type = -1;
        found[i].rigid_body = -1;
    }

    if (svc_ok) {
        uint8_t *probe_rx = (uint8_t *)malloc(SSC_RX_BUF_SIZE);
        if (probe_rx) {
            struct sockaddr_qrtr dst;
            memset(&dst, 0, sizeof(dst));
            dst.sq_family = AF_QIPCRTR;
            dst.sq_node = node;
            dst.sq_port = port;

            for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
                if (!force && already_avail[i]) continue;
                probed[i] = true;
                ssc_discover_slot_type(&dst, (bridge_ssc_type_t)i,
                                       &found[i], probe_rx, SSC_RX_BUF_SIZE);
            }
            free(probe_rx);
        }
    }

    int avail_count = 0;
    bool need_wake = false;

    pthread_mutex_lock(&ssc->lock);
    bool endpoint_changed = (ssc->service_found != svc_ok ||
                             ssc->qrtr_node != node ||
                             ssc->qrtr_port != port);
    ssc->service_found = svc_ok;
    ssc->qrtr_node = node;
    ssc->qrtr_port = port;

    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        ssc_slot_t *sl = &ssc->slots[i];
        bool suid_changed = false;
        if (!svc_ok) {
            suid_changed = sl->info.available;
            memset(&sl->info, 0, sizeof(sl->info));
            sl->info.stream_type = -1;
            sl->n_rates = 0;
        } else if (probed[i]) {
            suid_changed = (sl->info.available != found[i].info.available ||
                            sl->info.suid_lo != found[i].info.suid_lo ||
                            sl->info.suid_hi != found[i].info.suid_hi);
            sl->info = found[i].info;
            sl->n_rates = found[i].n_rates;
            memcpy(sl->rates, found[i].rates, sizeof(sl->rates));
        }
        if (sl->info.available) avail_count++;
        if ((endpoint_changed || suid_changed) && (sl->want_enabled || sl->active)) {
            sl->config_dirty = true;
            sl->need_reopen = true;
            sl->tried_on_change_fallback = false;
            need_wake = true;
        } else if (suid_changed) {
            sl->tried_on_change_fallback = false;
        }
    }
    pthread_mutex_unlock(&ssc->lock);

    if (need_wake) ssc_wake_reader(ssc);
    return avail_count;
}

bridge_ssc_t *bridge_ssc_init(bridge_ssc_sample_cb_t cb, void *userdata) {
    bridge_ssc_t *ssc = (bridge_ssc_t *)calloc(1u, sizeof(*ssc));
    if (!ssc) return NULL;

    ssc->cb = cb;
    ssc->userdata = userdata;
    ssc->wake_fd = -1;
    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        ssc->slots[i].fd = -1;
        ssc->slots[i].info.stream_type = -1;
        ssc->slots[i].want_period_ms = SSC_DEFAULT_PERIOD_MS;
    }

    if (pthread_mutex_init(&ssc->lock, NULL) != 0) {
        free(ssc);
        return NULL;
    }

    ssc->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ssc->wake_fd < 0) {
        pthread_mutex_destroy(&ssc->lock);
        free(ssc);
        return NULL;
    }

    ssc->rx_buf = (uint8_t *)malloc(SSC_RX_BUF_SIZE);
    if (!ssc->rx_buf) {
        close(ssc->wake_fd);
        pthread_mutex_destroy(&ssc->lock);
        free(ssc);
        return NULL;
    }

    /* Best-effort initial discovery; 0 sensors is non-fatal (supports hot refresh) */
    (void)bridge_ssc_refresh(ssc, true);

    if (pthread_create(&ssc->reader_thread, NULL, ssc_reader_main, ssc) != 0) {
        free(ssc->rx_buf);
        close(ssc->wake_fd);
        pthread_mutex_destroy(&ssc->lock);
        free(ssc);
        return NULL;
    }
    ssc->reader_running = true;
    return ssc;
}

void bridge_ssc_destroy(bridge_ssc_t *ssc) {
    if (!ssc) return;

    pthread_mutex_lock(&ssc->lock);
    ssc->stop_requested = true;
    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        ssc->slots[i].want_enabled = false;
    }
    pthread_mutex_unlock(&ssc->lock);

    ssc_wake_reader(ssc);

    if (ssc->reader_running) {
        pthread_join(ssc->reader_thread, NULL);
        ssc->reader_running = false;
    }

    if (ssc->wake_fd >= 0) {
        close(ssc->wake_fd);
        ssc->wake_fd = -1;
    }
    free(ssc->rx_buf);
    ssc->rx_buf = NULL;
    pthread_mutex_destroy(&ssc->lock);
    free(ssc);
}

bool bridge_ssc_has_sensor(bridge_ssc_t *ssc, bridge_ssc_type_t type) {
    if (!ssc || (int)type < 0 || type >= BRIDGE_SSC_COUNT) return false;
    pthread_mutex_lock(&ssc->lock);
    bool avail = ssc->slots[type].info.available;
    pthread_mutex_unlock(&ssc->lock);
    return avail;
}

uint32_t bridge_ssc_available_mask(bridge_ssc_t *ssc) {
    if (!ssc) return 0u;
    uint32_t mask = 0u;
    pthread_mutex_lock(&ssc->lock);
    for (int i = 0; i < BRIDGE_SSC_COUNT; i++) {
        if (ssc->slots[i].info.available) mask |= BRIDGE_SSC_BIT(i);
    }
    pthread_mutex_unlock(&ssc->lock);
    return mask;
}

bool bridge_ssc_get_info(bridge_ssc_t *ssc, bridge_ssc_type_t type,
                         bridge_ssc_info_t *out) {
    if (!ssc || !out || (int)type < 0 || type >= BRIDGE_SSC_COUNT) return false;
    pthread_mutex_lock(&ssc->lock);
    bool avail = ssc->slots[type].info.available;
    if (avail) {
        *out = ssc->slots[type].info;
    } else {
        memset(out, 0, sizeof(*out));
    }
    pthread_mutex_unlock(&ssc->lock);
    return avail;
}

bool bridge_ssc_set_active(bridge_ssc_t *ssc, bridge_ssc_type_t type,
                           bool enabled, int period_ms) {
    if (!ssc || (int)type < 0 || type >= BRIDGE_SSC_COUNT) return false;
    if (period_ms <= 0) period_ms = SSC_DEFAULT_PERIOD_MS;
    if (period_ms < 5) period_ms = 5;
    if (period_ms > 2000) period_ms = 2000;

    bool ok = false;
    bool wake = false;

    pthread_mutex_lock(&ssc->lock);
    ssc_slot_t *sl = &ssc->slots[type];
    if (sl->want_enabled != enabled ||
        (enabled && sl->want_period_ms != period_ms)) {
        sl->want_enabled = enabled;
        sl->want_period_ms = period_ms;
        sl->config_dirty = true;
        sl->reopen_after_ms = 0;
        if (!enabled && type == BRIDGE_SSC_PROX) {
            ssc->latest.has_prox = false;
            ssc->latest.prox_near = false;
            ssc->latest.prox_distance_cm = 5.0;
        }
        if (sl->info.available || sl->active) {
            wake = true;
        }
    }
    ok = sl->info.available || !enabled;
    pthread_mutex_unlock(&ssc->lock);

    if (wake) ssc_wake_reader(ssc);
    return ok;
}

bool bridge_ssc_get_latest(bridge_ssc_t *ssc, bridge_ssc_sample_t *out) {
    if (!ssc || !out) return false;
    pthread_mutex_lock(&ssc->lock);
    bool any = ssc->has_any_sample;
    *out = ssc->latest;
    pthread_mutex_unlock(&ssc->lock);
    return any;
}
