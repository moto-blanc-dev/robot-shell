#include "bridge_dsds.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define QMI_CTRL_REQ  0x00u
#define QMI_CTRL_RESP 0x02u
#define QMI_CTRL_IND  0x04u

#define QMI_SVC_NAS   3u
#define QMI_SVC_WMS   5u
#define QMI_SVC_VOICE 9u
#define QMI_SVC_UIM   11u

/* QMI UIM */
#define QMI_UIM_READ_TRANSPARENT 0x0020u
#define QMI_UIM_READ_RECORD      0x0021u
#define QMI_UIM_GET_CARD_STATUS  0x002Fu
#define QMI_UIM_GET_SLOT_STATUS  0x0047u
#define QMI_UIM_SESSION_PRIMARY_GW   0u
#define QMI_UIM_SESSION_SECONDARY_GW 2u

/* QMI NAS */
#define QMI_NAS_GET_SERVING_SYSTEM 0x0024u
#define QMI_NAS_GET_HOME_NETWORK   0x0025u
#define QMI_NAS_BIND_SUBSCRIPTION  0x0045u
#define QMI_NAS_GET_SYSTEM_INFO    0x004Du
#define QMI_NAS_GET_SIGNAL_INFO    0x004Fu

/* QMI VOICE */
#define QMI_VOICE_IND_REGISTER      0x0003u
#define QMI_VOICE_DIAL_CALL         0x0020u
#define QMI_VOICE_END_CALL          0x0021u
#define QMI_VOICE_ANSWER_CALL       0x0022u
#define QMI_VOICE_BURST_DTMF        0x0028u
#define QMI_VOICE_ALL_CALL_STATUS   0x002Eu
#define QMI_VOICE_GET_ALL_CALL_INFO 0x002Fu
#define QMI_VOICE_BIND_SUBSCRIPTION 0x0044u

/* QMI WMS */
#define QMI_WMS_EVENT_REPORT      0x0001u
#define QMI_WMS_RAW_SEND          0x0020u
#define QMI_WMS_RAW_READ          0x0022u
#define QMI_WMS_DELETE            0x0024u
#define QMI_WMS_LIST_MESSAGES     0x0031u
#define QMI_WMS_BIND_SUBSCRIPTION 0x004Cu

#define DSDS_BUS_SVC   "org.blanc.DualSimData"
#define DSDS_BUS_PATH  "/org/blanc/DualSimData"
#define DSDS_BUS_IFACE "org.blanc.DualSimData"
#define DSDS_STATE_PATH "/run/blanc-dsds-data.json"
#define SLOT2_CALL_PREFIX "qmi-voice://slot2/call/"
#define SLOT2_SMS_PREFIX  "qmi-wms://slot2/"

struct bridge_dsds {
    bridge_ctx_t *ctx;
    pthread_mutex_t cache_lock;
    bool sim2_cached;
    char sim2_iccid[32];
    char sim2_imsi[32];
    char sim2_spn[64];
    char sim2_op_code[16];
    char sim2_mcc[8];
    char sim2_mnc[8];
    char sim2_gid1[65];
    char sim2_gid2[65];
    char sim2_msisdn[64];

    pthread_t ev_thread;
    bool ev_running;
    volatile bool stop;
};

static int64_t dsds_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t next_tx(uint16_t *tx) {
    uint16_t v = (uint16_t)((*tx) + 1u);
    if (v == 0u) v = 1u;
    *tx = v;
    return v;
}

static size_t append_tlv(uint8_t *buf, size_t cap, size_t off, uint8_t t,
                         const void *val, uint16_t len) {
    if (off + 3u + (size_t)len > cap) return off;
    buf[off] = t;
    wr_le16(buf + off + 1u, len);
    if (val && len > 0u) {
        memcpy(buf + off + 3u, val, len);
    }
    return off + 3u + (size_t)len;
}

static bool find_tlv(const uint8_t *pkt, size_t pkt_len, uint8_t want_t,
                     const uint8_t **val_out, uint16_t *len_out) {
    if (pkt_len < 7u) return false;
    uint16_t pay_len = rd_le16(pkt + 5u);
    size_t end = 7u + (size_t)pay_len;
    if (end > pkt_len) end = pkt_len;
    for (size_t off = 7u; off + 3u <= end; ) {
        uint8_t t = pkt[off];
        uint16_t l = rd_le16(pkt + off + 1u);
        if (off + 3u + (size_t)l > end) break;
        if (t == want_t) {
            if (val_out) *val_out = pkt + off + 3u;
            if (len_out) *len_out = l;
            return true;
        }
        off += 3u + (size_t)l;
    }
    return false;
}

static bool qmi_result_ok(const uint8_t *pkt, size_t pkt_len, uint16_t *err_out) {
    const uint8_t *v = NULL;
    uint16_t l = 0;
    if (!find_tlv(pkt, pkt_len, 0x02u, &v, &l) || l < 4u) {
        if (err_out) *err_out = 0xFFFFu;
        return false;
    }
    uint16_t res = rd_le16(v);
    uint16_t err = rd_le16(v + 2u);
    if (err_out) *err_out = err;
    return res == 0u;
}

static bool qrtr_lookup_svc(int fd, uint32_t svc_id, struct sockaddr_qrtr *out_dst) {
    struct qrtr_ctrl_pkt pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
    pkt.server.service = svc_id;
    pkt.server.instance = 0u;

    struct sockaddr_qrtr ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.sq_family = AF_QIPCRTR;
    ctrl.sq_node = 1u;
    ctrl.sq_port = QRTR_PORT_CTRL;

    if (sendto(fd, &pkt, sizeof(pkt), 0, (const struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        return false;
    }

    bool found = false;
    int64_t deadline = dsds_mono_ms() + 800LL;
    for (;;) {
        int64_t rem = deadline - dsds_mono_ms();
        if (rem <= 0) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr <= 0) break;

        struct qrtr_ctrl_pkt rep;
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, &rep, sizeof(rep), 0, (struct sockaddr *)&from, &flen);
        if (n < (ssize_t)sizeof(rep)) continue;
        if (rep.cmd != QRTR_TYPE_NEW_SERVER) continue;
        if (rep.server.service == 0u && rep.server.node == 0u && rep.server.port == 0u) break;
        if (rep.server.service == svc_id && !found) {
            memset(out_dst, 0, sizeof(*out_dst));
            out_dst->sq_family = AF_QIPCRTR;
            out_dst->sq_node = rep.server.node;
            out_dst->sq_port = rep.server.port;
            found = true;
        }
    }
    return found;
}

static bool qmi_exchange(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                         uint16_t msg_id, const uint8_t *tlvs, size_t tlv_len,
                         uint8_t *rx_buf, size_t rx_cap, size_t *rx_len_out,
                         int timeout_ms) {
    if (rx_len_out) *rx_len_out = 0;
    if (fd < 0 || !dst || !tx_io || tlv_len > 1024u) return false;

    uint8_t pkt[7 + 1024];
    uint16_t tx = next_tx(tx_io);
    pkt[0] = QMI_CTRL_REQ;
    wr_le16(pkt + 1u, tx);
    wr_le16(pkt + 3u, msg_id);
    wr_le16(pkt + 5u, (uint16_t)tlv_len);
    if (tlvs && tlv_len > 0u) {
        memcpy(pkt + 7u, tlvs, tlv_len);
    }

    if (sendto(fd, pkt, 7u + tlv_len, 0, (const struct sockaddr *)dst, sizeof(*dst)) < 0) {
        return false;
    }

    int64_t deadline = dsds_mono_ms() + (int64_t)timeout_ms;
    for (;;) {
        int64_t rem = deadline - dsds_mono_ms();
        if (rem <= 0) return false;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return false;

        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, rx_buf, rx_cap, 0, (struct sockaddr *)&from, &flen);
        if (n < 7) continue;
        if (from.sq_port == QRTR_PORT_CTRL) continue;
        if (from.sq_node != dst->sq_node || from.sq_port != dst->sq_port) continue;
        if (rx_buf[0] != QMI_CTRL_RESP) continue;
        if (rd_le16(rx_buf + 1u) != tx || rd_le16(rx_buf + 3u) != msg_id) continue;
        if (rx_len_out) *rx_len_out = (size_t)n;
        return true;
    }
}

/* =========================================================================
 * BCD / EF / Hex / Signal helpers
 * ========================================================================= */
static void decode_bcd_iccid(const uint8_t *raw, size_t len, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    size_t w = 0;
    for (size_t i = 0; i < len && w + 1 < out_sz; i++) {
        uint8_t lo = raw[i] & 0x0Fu;
        uint8_t hi = (raw[i] >> 4) & 0x0Fu;
        if (lo <= 9u && w + 1 < out_sz) out[w++] = (char)('0' + lo);
        if (hi <= 9u && w + 1 < out_sz) out[w++] = (char)('0' + hi);
    }
    out[w] = '\0';
}

static void decode_eid_bytes(const uint8_t *raw, size_t len, char *out, size_t out_sz) {
    static const char kHex[] = "0123456789ABCDEF";
    if (!out || out_sz == 0) return;
    size_t w = 0;
    for (size_t i = 0; i < len && w + 2 < out_sz; i++) {
        out[w++] = kHex[(raw[i] >> 4) & 0x0Fu];
        out[w++] = kHex[raw[i] & 0x0Fu];
    }
    out[w] = '\0';
}

static void decode_ef_imsi(const uint8_t *raw, size_t len, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!raw || len < 2u) return;
    size_t nlen = raw[0];
    if (nlen < 1u || 1u + nlen > len) nlen = len - 1u;
    size_t w = 0;
    uint8_t first = (raw[1] >> 4) & 0x0Fu;
    if (first <= 9u && w + 1 < out_sz) out[w++] = (char)('0' + first);
    for (size_t i = 2u; i < 1u + nlen && w + 1 < out_sz; i++) {
        uint8_t lo = raw[i] & 0x0Fu;
        uint8_t hi = (raw[i] >> 4) & 0x0Fu;
        if (lo <= 9u && w + 1 < out_sz) out[w++] = (char)('0' + lo);
        if (hi <= 9u && w + 1 < out_sz) out[w++] = (char)('0' + hi);
    }
    out[w] = '\0';
}

static void append_utf8_cp(char *out, size_t out_sz, size_t *w, uint32_t cp) {
    if (cp <= 0x7Fu) {
        if (*w + 1 < out_sz) out[(*w)++] = (char)cp;
    } else if (cp <= 0x7FFu) {
        if (*w + 2 < out_sz) {
            out[(*w)++] = (char)(0xC0u | ((cp >> 6) & 0x1Fu));
            out[(*w)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    } else if (cp <= 0xFFFFu) {
        if (*w + 3 < out_sz) {
            out[(*w)++] = (char)(0xE0u | ((cp >> 12) & 0x0Fu));
            out[(*w)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[(*w)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
}

static void decode_ef_spn(const uint8_t *raw, size_t len, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!raw || len < 2u) return;
    size_t blen = len - 1u;
    const uint8_t *body = raw + 1u;
    while (blen > 0u && body[blen - 1u] == 0xFFu) blen--;
    if (blen == 0u) return;

    size_t w = 0;
    if (body[0] == 0x80u) {
        for (size_t i = 1u; i + 1u < blen; i += 2u) {
            uint16_t cp = (uint16_t)(((uint16_t)body[i] << 8) | body[i + 1u]);
            if (cp == 0xFFFFu || cp == 0x0000u) break;
            append_utf8_cp(out, out_sz, &w, cp);
        }
    } else {
        for (size_t i = 0u; i < blen && w + 1 < out_sz; i++) {
            if (body[i] >= 0x20u && body[i] < 0x7Fu) {
                out[w++] = (char)body[i];
            }
        }
    }
    while (w > 0 && isspace((unsigned char)out[w - 1])) w--;
    out[w] = '\0';
}

static void decode_ef_msisdn(const uint8_t *raw, size_t len, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!raw || len < 14u) return;
    /* Last 14 bytes of EF_MSISDN record: [0]=BCD len (incl TON/NPI), [1]=TON/NPI, [2..11]=BCD */
    const uint8_t *rec = raw + (len - 14u);
    uint8_t bcd_len = rec[0];
    if (bcd_len == 0xFFu || bcd_len < 2u || bcd_len > 11u) return;
    uint8_t ton_npi = rec[1];
    size_t w = 0;
    if ((ton_npi & 0x70u) == 0x10u && w + 1 < out_sz) {
        out[w++] = '+';
    }
    static const char kDtmf[16] = "0123456789*#abc";
    for (size_t i = 0; i < (size_t)(bcd_len - 1u) && w + 1 < out_sz; i++) {
        uint8_t b = rec[2u + i];
        uint8_t lo = b & 0x0Fu;
        uint8_t hi = (b >> 4) & 0x0Fu;
        if (lo < 15u && w + 1 < out_sz) out[w++] = kDtmf[lo];
        if (hi < 15u && w + 1 < out_sz) out[w++] = kDtmf[hi];
    }
    out[w] = '\0';
}

static void decode_non_ff_hex(const uint8_t *raw, size_t len, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!raw || len == 0u) return;
    bool all_ff = true;
    for (size_t i = 0; i < len; i++) {
        if (raw[i] != 0xFFu) { all_ff = false; break; }
    }
    if (all_ff) return;
    static const char kHex[] = "0123456789ABCDEF";
    size_t max_bytes = (out_sz - 1u) / 2u;
    if (len > max_bytes) len = max_bytes;
    for (size_t i = 0; i < len; i++) {
        out[i * 2u]      = kHex[(raw[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = kHex[raw[i] & 0x0Fu];
    }
    out[len * 2u] = '\0';
}

static bool is_clean_printable_ascii(const uint8_t *s, size_t len) {
    if (!s || len == 0u) return false;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < 0x20u || s[i] > 0x7Eu) return false;
    }
    return true;
}

static int hex_nib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static size_t decode_hex_bytes(const char *hex, uint8_t *out, size_t out_cap) {
    if (!hex || !out) return 0;
    size_t n = strlen(hex);
    size_t w = 0;
    for (size_t i = 0; i + 1 < n && w < out_cap; i += 2) {
        int hi = hex_nib(hex[i]);
        int lo = hex_nib(hex[i + 1]);
        if (hi < 0 || lo < 0) return 0;
        out[w++] = (uint8_t)((hi << 4) | lo);
    }
    return w;
}

static void encode_hex_bytes(const uint8_t *in, size_t len, char *out, size_t out_sz) {
    static const char kHex[] = "0123456789ABCDEF";
    if (!out || out_sz == 0) return;
    size_t max_b = (out_sz - 1u) / 2u;
    if (len > max_b) len = max_b;
    for (size_t i = 0; i < len; i++) {
        out[i * 2u]      = kHex[(in[i] >> 4) & 0x0Fu];
        out[i * 2u + 1u] = kHex[in[i] & 0x0Fu];
    }
    out[len * 2u] = '\0';
}

static uint32_t dbm_to_quality(int32_t dbm) {
    if (dbm <= -125) return 0u;
    if (dbm >= -65) return 100u;
    return (uint32_t)(((dbm + 125) * 100) / 60);
}

static int32_t rsrp_to_level(int32_t dbm) {
    if (dbm <= -120) return 0;
    if (dbm < -108) return 1;
    if (dbm < -98) return 2;
    if (dbm < -88) return 3;
    return 4;
}

/* =========================================================================
 * 1. Dual-SIM Data State (org.blanc.DualSimData + /run/blanc-dsds-data.json)
 * ========================================================================= */
void bridge_dsds_read_data_state(dsds_data_state_t *out) {
    memset(out, 0, sizeof(*out));
    out->preferred_data_slot = 0;
    out->wwan_enabled = true;
    out->slot2_mtu = 1500u;

    char buf[1024];
    if (!bridge_read_file_str(DSDS_STATE_PATH, buf, sizeof(buf))) {
        return;
    }
    int slot = 0;
    if (json_get_int(buf, "preferredDataSlot", &slot) && (slot == 0 || slot == 1)) {
        out->preferred_data_slot = slot;
    }
    json_get_bool(buf, "wwanEnabled", &out->wwan_enabled);
    json_get_bool(buf, "slot2Connected", &out->slot2_connected);
    json_get_string(buf, "slot2Interface", out->slot2_iface, sizeof(out->slot2_iface));
    json_get_string(buf, "slot2Apn", out->slot2_apn, sizeof(out->slot2_apn));
    json_get_string(buf, "slot2Ipv4", out->slot2_ipv4, sizeof(out->slot2_ipv4));
    int pfx = 0, mtu = 1500;
    if (json_get_int(buf, "slot2Prefix", &pfx) && pfx > 0) out->slot2_prefix = (uint32_t)pfx;
    json_get_string(buf, "slot2Gateway", out->slot2_gateway, sizeof(out->slot2_gateway));
    json_get_string(buf, "slot2Dns1", out->slot2_dns1, sizeof(out->slot2_dns1));
    json_get_string(buf, "slot2Dns2", out->slot2_dns2, sizeof(out->slot2_dns2));
    if (json_get_int(buf, "slot2Mtu", &mtu) && mtu > 0) out->slot2_mtu = (uint32_t)mtu;
}

bool bridge_dsds_set_preferred_data_slot(bridge_ctx_t *ctx, int slot) {
    if (slot != 0 && slot != 1) return false;
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int ok_val = 0;
    int r = sd_bus_call_method(bus, DSDS_BUS_SVC, DSDS_BUS_PATH, DSDS_BUS_IFACE,
                               "SetPreferredDataSlot", &err, &reply, "i", (int32_t)slot);
    if (r >= 0 && reply) {
        sd_bus_message_read(reply, "b", &ok_val);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return r >= 0 && ok_val != 0;
}

bool bridge_dsds_set_data_enabled(bridge_ctx_t *ctx, bool enabled) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int ok_val = 0;
    int r = sd_bus_call_method(bus, DSDS_BUS_SVC, DSDS_BUS_PATH, DSDS_BUS_IFACE,
                               "SetDataEnabled", &err, &reply, "b", enabled ? 1 : 0);
    if (r >= 0 && reply) {
        sd_bus_message_read(reply, "b", &ok_val);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return r >= 0 && ok_val != 0;
}

/* =========================================================================
 * 2. Direct AF_QIPCRTR QMI UIM & NAS queries (Slot 1 + Slot 2)
 * ========================================================================= */
bool bridge_dsds_query_uim_slots(dsds_uim_slot_meta_t slots_out[2]) {
    memset(slots_out, 0, sizeof(dsds_uim_slot_meta_t) * 2u);
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_qrtr dst;
    if (!qrtr_lookup_svc(fd, QMI_SVC_UIM, &dst)) {
        close(fd);
        return false;
    }

    uint16_t tx = 0;
    uint8_t rx[1024];
    size_t rx_len = 0;
    bool ok = false;
    if (qmi_exchange(fd, &dst, &tx, QMI_UIM_GET_SLOT_STATUS, NULL, 0,
                     rx, sizeof(rx), &rx_len, 800) &&
        qmi_result_ok(rx, rx_len, NULL)) {
        const uint8_t *v = NULL;
        uint16_t l = 0;
        if (find_tlv(rx, rx_len, 0x10u, &v, &l) && l >= 1u) {
            uint8_t nslots = v[0];
            size_t off = 1u;
            for (uint8_t i = 0; i < nslots && off + 10u <= (size_t)l; i++) {
                uint32_t card_st = rd_le32(v + off);
                uint32_t slot_st = rd_le32(v + off + 4u);
                uint8_t logical_slot = v[off + 8u];
                uint8_t iccid_len = v[off + 9u];
                off += 10u;
                if (off + iccid_len > (size_t)l) break;
                if (i < 2u) {
                    slots_out[i].present = (card_st == 1u);
                    slots_out[i].active = (slot_st == 1u);
                    slots_out[i].logical_slot = logical_slot;
                    if (iccid_len > 0u) {
                        decode_bcd_iccid(v + off, iccid_len,
                                         slots_out[i].iccid, sizeof(slots_out[i].iccid));
                    }
                    ok = true;
                }
                off += iccid_len;
            }
        }
        /* TLV 0x11: Physical Slot Information (count, then per-slot: protocol(4), num_apps(1), atr_len(1), atr..., is_euicc(1)) */
        if (find_tlv(rx, rx_len, 0x11u, &v, &l) && l >= 1u) {
            uint8_t nslots = v[0];
            size_t off = 1u;
            for (uint8_t i = 0; i < nslots && off + 6u <= (size_t)l; i++) {
                uint8_t atr_len = v[off + 5u];
                off += 6u;
                if (off + atr_len + 1u > (size_t)l) break;
                off += atr_len;
                uint8_t is_euicc = v[off++];
                if (i < 2u) slots_out[i].is_euicc = (is_euicc != 0u);
            }
        }
        /* TLV 0x12: Slot EID (count, then per-slot: eid_len(1), eid...) */
        if (find_tlv(rx, rx_len, 0x12u, &v, &l) && l >= 1u) {
            uint8_t nslots = v[0];
            size_t off = 1u;
            for (uint8_t i = 0; i < nslots && off + 1u <= (size_t)l; i++) {
                uint8_t elen = v[off++];
                if (off + elen > (size_t)l) break;
                if (i < 2u && elen > 0u) {
                    decode_eid_bytes(v + off, elen, slots_out[i].eid, sizeof(slots_out[i].eid));
                }
                off += elen;
            }
        }
    }

    close(fd);
    return ok;
}

static bool uim_read_transparent(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                                 uint8_t session_type, uint16_t file_id,
                                 const uint8_t *path, uint8_t path_len,
                                 uint8_t *data_out, size_t data_cap, size_t *data_len_out) {
    if (data_len_out) *data_len_out = 0;
    uint8_t tlvs[64];
    size_t off = 0;
    uint8_t sess[2] = { session_type, 0u };
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x01u, sess, sizeof(sess));

    uint8_t fbuf[16];
    if (path_len > 12u) return false;
    wr_le16(fbuf, file_id);
    fbuf[2] = path_len;
    memcpy(fbuf + 3u, path, path_len);
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x02u, fbuf, (uint16_t)(3u + path_len));

    uint8_t rinfo[4] = { 0, 0, 0, 0 };
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x03u, rinfo, sizeof(rinfo));

    uint8_t rx[512];
    size_t rx_len = 0;
    if (!qmi_exchange(fd, dst, tx_io, QMI_UIM_READ_TRANSPARENT, tlvs, off,
                      rx, sizeof(rx), &rx_len, 800) ||
        !qmi_result_ok(rx, rx_len, NULL)) {
        return false;
    }
    const uint8_t *v = NULL;
    uint16_t l = 0;
    if (!find_tlv(rx, rx_len, 0x11u, &v, &l) || l < 2u) return false;
    uint16_t cnt = rd_le16(v);
    if ((size_t)cnt + 2u > (size_t)l) cnt = (uint16_t)(l - 2u);
    if (cnt > data_cap) cnt = (uint16_t)data_cap;
    memcpy(data_out, v + 2u, cnt);
    if (data_len_out) *data_len_out = cnt;
    return cnt > 0u;
}

static bool uim_read_record(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                            uint8_t session_type, uint16_t file_id,
                            const uint8_t *path, uint8_t path_len, uint16_t rec_num,
                            uint8_t *data_out, size_t data_cap, size_t *data_len_out) {
    if (data_len_out) *data_len_out = 0;
    uint8_t tlvs[64];
    size_t off = 0;
    uint8_t sess[2] = { session_type, 0u };
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x01u, sess, sizeof(sess));

    uint8_t fbuf[16];
    if (path_len > 12u) return false;
    wr_le16(fbuf, file_id);
    fbuf[2] = path_len;
    memcpy(fbuf + 3u, path, path_len);
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x02u, fbuf, (uint16_t)(3u + path_len));

    uint8_t rinfo[4];
    wr_le16(rinfo, rec_num);
    wr_le16(rinfo + 2u, 0u);
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x03u, rinfo, sizeof(rinfo));

    uint8_t rx[512];
    size_t rx_len = 0;
    if (!qmi_exchange(fd, dst, tx_io, QMI_UIM_READ_RECORD, tlvs, off,
                      rx, sizeof(rx), &rx_len, 800) ||
        !qmi_result_ok(rx, rx_len, NULL)) {
        return false;
    }
    const uint8_t *v = NULL;
    uint16_t l = 0;
    if (!find_tlv(rx, rx_len, 0x11u, &v, &l) || l < 2u) return false;
    uint16_t cnt = rd_le16(v);
    if ((size_t)cnt + 2u > (size_t)l) cnt = (uint16_t)(l - 2u);
    if (cnt > data_cap) cnt = (uint16_t)data_cap;
    memcpy(data_out, v + 2u, cnt);
    if (data_len_out) *data_len_out = cnt;
    return cnt > 0u;
}

static bool uim_check_secondary_ready(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                                      bool *card_present_out, bool *app_ready_out) {
    if (card_present_out) *card_present_out = false;
    if (app_ready_out) *app_ready_out = false;

    uint8_t rx[1024];
    size_t rx_len = 0;
    if (!qmi_exchange(fd, dst, tx_io, QMI_UIM_GET_CARD_STATUS, NULL, 0,
                      rx, sizeof(rx), &rx_len, 800) ||
        !qmi_result_ok(rx, rx_len, NULL)) {
        return false;
    }
    const uint8_t *v = NULL;
    uint16_t l = 0;
    if (!find_tlv(rx, rx_len, 0x10u, &v, &l) || l < 9u) return false;
    /* TLV 0x10: index_gw_pri(2), index_1x_pri(2), index_gw_sec(2), index_1x_sec(2), num_cards(1) */
    uint16_t idx_gw_sec = rd_le16(v + 4u);
    uint8_t num_cards = v[8];
    if (idx_gw_sec == 0xFFFFu) {
        return true;
    }
    uint8_t target_card = (uint8_t)((idx_gw_sec >> 8) & 0xFFu);
    uint8_t target_app = (uint8_t)(idx_gw_sec & 0xFFu);

    size_t off = 9u;
    for (uint8_t c = 0; c < num_cards && off + 6u <= (size_t)l; c++) {
        uint8_t card_state = v[off];
        /* off+1 upin_state, off+2 upin_retries, off+3 upuk_retries, off+4 error_code, off+5 num_apps */
        uint8_t num_apps = v[off + 5u];
        off += 6u;
        if (c == target_card && card_present_out) {
            *card_present_out = (card_state == 1u);
        }
        for (uint8_t a = 0; a < num_apps && off + 7u <= (size_t)l; a++) {
            /* app_type(1), app_state(1), perso_state(1), perso_feat(1), perso_ret(1), perso_unblk(1), aid_len(1) */
            uint8_t app_state = v[off + 1u];
            uint8_t aid_len = v[off + 6u];
            off += 7u;
            if (off + aid_len + 7u > (size_t)l) return true;
            off += aid_len;
            /* upin_replaces(1), pin1_state(1), pin1_ret(1), puk1_ret(1), pin2_state(1), pin2_ret(1), puk2_ret(1) */
            off += 7u;
            if (c == target_card && a == target_app && app_ready_out) {
                /* QMI_UIM_CARD_APPLICATION_STATE_READY = 7 */
                *app_ready_out = (app_state == 7u);
            }
        }
    }
    return true;
}

static void parse_nas_mcc_mnc_bytes(const uint8_t mcc_b[3], const uint8_t mnc_b[3],
                                    char *mcc_out, size_t mcc_sz,
                                    char *mnc_out, size_t mnc_sz) {
    char mcc[4] = {0}, mnc[4] = {0};
    for (int i = 0; i < 3; i++) {
        if (isdigit(mcc_b[i])) mcc[i] = (char)mcc_b[i];
    }
    int mw = 0;
    for (int i = 0; i < 3; i++) {
        if (mnc_b[i] == 0xFFu || mnc_b[i] == '\0') break;
        if (isdigit(mnc_b[i])) mnc[mw++] = (char)mnc_b[i];
    }
    if (mcc[0] && mcc_out && mcc_sz > 0) snprintf(mcc_out, mcc_sz, "%s", mcc);
    if (mnc[0] && mnc_out && mnc_sz > 0) snprintf(mnc_out, mnc_sz, "%s", mnc);
}

bool bridge_dsds_query_nas_sub(uint8_t sub_idx, dsds_nas_info_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->reg_state, sizeof(out->reg_state), "unknown");
    snprintf(out->access_tech, sizeof(out->access_tech), "Unknown");
    snprintf(out->access_tech_code, sizeof(out->access_tech_code), "unknown");
    out->signal_dbm = -120;

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_qrtr dst;
    if (!qrtr_lookup_svc(fd, QMI_SVC_NAS, &dst)) {
        close(fd);
        return false;
    }

    uint16_t tx = 0;
    uint8_t bind_tlv[4];
    size_t bind_len = append_tlv(bind_tlv, sizeof(bind_tlv), 0, 0x01u, &sub_idx, 1u);
    uint8_t rx[2048];
    size_t rx_len = 0;
    if (!qmi_exchange(fd, &dst, &tx, QMI_NAS_BIND_SUBSCRIPTION, bind_tlv, bind_len,
                      rx, sizeof(rx), &rx_len, 800) ||
        !qmi_result_ok(rx, rx_len, NULL)) {
        close(fd);
        return false;
    }

    out->valid = true;

    /* 1. Home Network (0x0025) */
    if (qmi_exchange(fd, &dst, &tx, QMI_NAS_GET_HOME_NETWORK, NULL, 0,
                     rx, sizeof(rx), &rx_len, 800) &&
        qmi_result_ok(rx, rx_len, NULL)) {
        const uint8_t *v = NULL;
        uint16_t l = 0;
        if (find_tlv(rx, rx_len, 0x01u, &v, &l) && l >= 5u) {
            uint16_t hmcc = rd_le16(v);
            uint16_t hmnc = rd_le16(v + 2u);
            uint8_t dlen = v[4];
            if (hmcc > 0u && hmcc < 1000u) {
                snprintf(out->home_op_code, sizeof(out->home_op_code), "%03u%02u",
                         (unsigned)hmcc, (unsigned)hmnc);
            }
            if (dlen > 0u && 5u + (size_t)dlen <= (size_t)l &&
                is_clean_printable_ascii(v + 5u, dlen)) {
                size_t cp = dlen < sizeof(out->home_op_name) - 1u ? dlen : sizeof(out->home_op_name) - 1u;
                memcpy(out->home_op_name, v + 5u, cp);
                out->home_op_name[cp] = '\0';
            }
        }
    }

    /* 2. Serving System (0x0024) */
    uint8_t ss_reg = 0u;
    uint8_t ss_rat = 0u;
    bool ss_roam_fallback = false;
    if (qmi_exchange(fd, &dst, &tx, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0,
                     rx, sizeof(rx), &rx_len, 800) &&
        qmi_result_ok(rx, rx_len, NULL)) {
        const uint8_t *v = NULL;
        uint16_t l = 0;
        if (find_tlv(rx, rx_len, 0x01u, &v, &l) && l >= 5u) {
            ss_reg = v[0];
            uint8_t n_rad = v[4];
            for (uint8_t i = 0; i < n_rad && 5u + i < (size_t)l; i++) {
                if (v[5u + i] > ss_rat) ss_rat = v[5u + i];
            }
        }
        if (find_tlv(rx, rx_len, 0x10u, &v, &l) && l >= 1u) {
            /* QMI NAS Serving System roaming indicator: 0=roaming ON, 1=roaming OFF */
            ss_roam_fallback = (v[0] == 0u);
        }
        if (find_tlv(rx, rx_len, 0x12u, &v, &l) && l >= 5u) {
            uint16_t pmcc = rd_le16(v);
            uint16_t pmnc = rd_le16(v + 2u);
            uint8_t dlen = v[4];
            if (pmcc > 0u && pmcc < 1000u) {
                snprintf(out->mcc, sizeof(out->mcc), "%03u", (unsigned)pmcc);
                snprintf(out->mnc, sizeof(out->mnc), "%02u", (unsigned)pmnc);
                snprintf(out->operator_code, sizeof(out->operator_code), "%s%s", out->mcc, out->mnc);
            }
            if (dlen > 0u && 5u + (size_t)dlen <= (size_t)l &&
                is_clean_printable_ascii(v + 5u, dlen)) {
                size_t cp = dlen < sizeof(out->operator_name) - 1u ? dlen : sizeof(out->operator_name) - 1u;
                memcpy(out->operator_name, v + 5u, cp);
                out->operator_name[cp] = '\0';
            }
        }
    }

    /* 3. System Info (0x004D) - authoritative LTE/NR5G/WCDMA/GSM service, roaming, Cell ID, TAC */
    bool have_roam_from_si = false;
    bool nr5g_active = false;
    if (qmi_exchange(fd, &dst, &tx, QMI_NAS_GET_SYSTEM_INFO, NULL, 0,
                     rx, sizeof(rx), &rx_len, 800) &&
        qmi_result_ok(rx, rx_len, NULL)) {
        const uint8_t *v = NULL;
        uint16_t l = 0;

        /* NR5G service status (TLV 0x4A): srv_status==2 -> 5G SA */
        if (find_tlv(rx, rx_len, 0x4Au, &v, &l) && l >= 2u && v[0] == 2u) {
            nr5g_active = true;
        }
        /* LTE sysinfo (TLV 0x19) */
        if (find_tlv(rx, rx_len, 0x19u, &v, &l) && l >= 29u) {
            if (v[4] != 0u) {
                out->roaming = (v[5] != 0u);
                have_roam_from_si = true;
            }
            if (v[11] != 0u) {
                out->cell_id = rd_le32(v + 12u);
            }
            if (v[19] != 0u) {
                parse_nas_mcc_mnc_bytes(v + 20u, v + 23u, out->mcc, sizeof(out->mcc),
                                        out->mnc, sizeof(out->mnc));
                if (out->mcc[0] && out->mnc[0]) {
                    snprintf(out->operator_code, sizeof(out->operator_code), "%s%s", out->mcc, out->mnc);
                }
            }
            if (v[26] != 0u) {
                out->tac = rd_le16(v + 27u);
            }
            /* Check EN-DC availability (TLV 0x4E: 1 byte, or nr5g_avail in TLV 0x55) */
            if (ss_rat == 0u) ss_rat = 8u; /* LTE */
        } else if (find_tlv(rx, rx_len, 0x18u, &v, &l) && l >= 26u) {
            /* WCDMA sysinfo */
            if (v[4] != 0u) {
                out->roaming = (v[5] != 0u);
                have_roam_from_si = true;
            }
            if (v[11] != 0u) out->cell_id = rd_le32(v + 12u);
            if (v[19] != 0u) {
                parse_nas_mcc_mnc_bytes(v + 20u, v + 23u, out->mcc, sizeof(out->mcc),
                                        out->mnc, sizeof(out->mnc));
                if (out->mcc[0] && out->mnc[0]) {
                    snprintf(out->operator_code, sizeof(out->operator_code), "%s%s", out->mcc, out->mnc);
                }
            }
            if (v[8] != 0u) out->tac = rd_le16(v + 9u);
            if (ss_rat == 0u) ss_rat = 5u; /* UMTS */
        } else if (find_tlv(rx, rx_len, 0x17u, &v, &l) && l >= 26u) {
            /* GSM sysinfo */
            if (v[4] != 0u) {
                out->roaming = (v[5] != 0u);
                have_roam_from_si = true;
            }
            if (v[11] != 0u) out->cell_id = rd_le32(v + 12u);
            if (v[19] != 0u) {
                parse_nas_mcc_mnc_bytes(v + 20u, v + 23u, out->mcc, sizeof(out->mcc),
                                        out->mnc, sizeof(out->mnc));
                if (out->mcc[0] && out->mnc[0]) {
                    snprintf(out->operator_code, sizeof(out->operator_code), "%s%s", out->mcc, out->mnc);
                }
            }
            if (v[8] != 0u) out->tac = rd_le16(v + 9u);
            if (ss_rat == 0u) ss_rat = 4u; /* GSM */
        }
    }

    if (!have_roam_from_si) {
        out->roaming = ss_roam_fallback;
    }

    if (ss_reg == 1u) {
        out->registered = true;
        snprintf(out->reg_state, sizeof(out->reg_state), "%s", out->roaming ? "roaming" : "home");
    } else if (ss_reg == 2u) {
        snprintf(out->reg_state, sizeof(out->reg_state), "searching");
    } else if (ss_reg == 3u) {
        snprintf(out->reg_state, sizeof(out->reg_state), "denied");
    }

    /* 4. Signal Info (0x004F) */
    if (qmi_exchange(fd, &dst, &tx, QMI_NAS_GET_SIGNAL_INFO, NULL, 0,
                     rx, sizeof(rx), &rx_len, 800) &&
        qmi_result_ok(rx, rx_len, NULL)) {
        const uint8_t *v = NULL;
        uint16_t l = 0;
        bool got_sig = false;
        /* NR5G signal info (TLV 0x17: int16 rsrp, int16 snr) */
        if (find_tlv(rx, rx_len, 0x17u, &v, &l) && l >= 4u) {
            int16_t rsrp = (int16_t)rd_le16(v);
            if (rsrp != (int16_t)0x8000 && rsrp >= -140 && rsrp <= -44) {
                nr5g_active = true;
                out->signal_dbm = rsrp;
                out->signal_quality = dbm_to_quality(rsrp);
                out->signal_level = rsrp_to_level(rsrp);
                got_sig = true;
            }
        }
        /* LTE signal info (TLV 0x14: int8 rssi, int8 rsrq, int16 rsrp, int16 snr) */
        if (!got_sig && find_tlv(rx, rx_len, 0x14u, &v, &l) && l >= 6u) {
            int16_t rsrp = (int16_t)rd_le16(v + 2u);
            int8_t rssi = (int8_t)v[0];
            int32_t dbm = (rsrp >= -140 && rsrp <= -44) ? rsrp : (int32_t)rssi;
            if (dbm >= -140 && dbm <= -44) {
                out->signal_dbm = dbm;
                out->signal_quality = dbm_to_quality(dbm);
                out->signal_level = rsrp_to_level(dbm);
                got_sig = true;
            }
        }
        /* WCDMA (0x13) / GSM (0x12) */
        if (!got_sig && find_tlv(rx, rx_len, 0x13u, &v, &l) && l >= 1u) {
            int8_t rssi = (int8_t)v[0];
            if (rssi >= -125 && rssi <= -44) {
                out->signal_dbm = rssi;
                out->signal_quality = dbm_to_quality(rssi);
                out->signal_level = rsrp_to_level(rssi);
                got_sig = true;
            }
        }
        if (!got_sig && find_tlv(rx, rx_len, 0x12u, &v, &l) && l >= 1u) {
            int8_t rssi = (int8_t)v[0];
            if (rssi >= -125 && rssi <= -44) {
                out->signal_dbm = rssi;
                out->signal_quality = dbm_to_quality(rssi);
                out->signal_level = rsrp_to_level(rssi);
            }
        }
    }

    if (nr5g_active || ss_rat == 12u) {
        snprintf(out->access_tech, sizeof(out->access_tech), "5G NR");
        snprintf(out->access_tech_code, sizeof(out->access_tech_code), "5gnr");
    } else if (ss_rat == 8u) {
        snprintf(out->access_tech, sizeof(out->access_tech), "LTE");
        snprintf(out->access_tech_code, sizeof(out->access_tech_code), "lte");
    } else if (ss_rat == 5u) {
        snprintf(out->access_tech, sizeof(out->access_tech), "UMTS");
        snprintf(out->access_tech_code, sizeof(out->access_tech_code), "umts");
    } else if (ss_rat == 4u) {
        snprintf(out->access_tech, sizeof(out->access_tech), "GSM");
        snprintf(out->access_tech_code, sizeof(out->access_tech_code), "gsm");
    }

    if (!out->operator_name[0] && out->registered) {
        if (!out->roaming && out->home_op_name[0]) {
            snprintf(out->operator_name, sizeof(out->operator_name), "%s", out->home_op_name);
        } else if (out->operator_code[0]) {
            snprintf(out->operator_name, sizeof(out->operator_name), "%s", out->operator_code);
        }
    }

    close(fd);
    return true;
}

bool bridge_dsds_query_slot2(bridge_ctx_t *ctx, const char *imei2, const char *imei_sv,
                             const dsds_data_state_t *data_st, dsds_slot_info_t *out) {
    memset(out, 0, sizeof(*out));
    out->slot_index = 1;
    snprintf(out->state, sizeof(out->state), "unavailable");
    snprintf(out->sim_state, sizeof(out->sim_state), "absent");
    snprintf(out->reg_state, sizeof(out->reg_state), "unknown");
    snprintf(out->access_tech, sizeof(out->access_tech), "Unknown");
    snprintf(out->access_tech_code, sizeof(out->access_tech_code), "unknown");
    out->signal_dbm = -120;
    out->mtu = 1500u;
    if (imei2 && imei2[0]) snprintf(out->imei, sizeof(out->imei), "%s", imei2);
    if (imei_sv && imei_sv[0]) snprintf(out->imei_sv, sizeof(out->imei_sv), "%s", imei_sv);

    dsds_uim_slot_meta_t uim_slots[2];
    if (!bridge_dsds_query_uim_slots(uim_slots)) {
        return false;
    }

    out->available = true;
    out->present = true;
    out->is_euicc = uim_slots[1].is_euicc;
    if (uim_slots[1].eid[0]) snprintf(out->sim_eid, sizeof(out->sim_eid), "%s", uim_slots[1].eid);

    if (!uim_slots[1].present || !uim_slots[1].iccid[0]) {
        if (ctx && ctx->dsds) {
            pthread_mutex_lock(&ctx->dsds->cache_lock);
            ctx->dsds->sim2_cached = false;
            ctx->dsds->sim2_iccid[0] = '\0';
            pthread_mutex_unlock(&ctx->dsds->cache_lock);
        }
        snprintf(out->state, sizeof(out->state), "disabled");
        return true;
    }

    out->sim_present = true;
    snprintf(out->sim_iccid, sizeof(out->sim_iccid), "%s", uim_slots[1].iccid);

    bool need_ef_read = true;
    if (ctx && ctx->dsds) {
        pthread_mutex_lock(&ctx->dsds->cache_lock);
        if (ctx->dsds->sim2_cached &&
            strcmp(ctx->dsds->sim2_iccid, uim_slots[1].iccid) == 0 &&
            ctx->dsds->sim2_imsi[0]) {
            snprintf(out->sim_imsi, sizeof(out->sim_imsi), "%s", ctx->dsds->sim2_imsi);
            snprintf(out->sim_operator_name, sizeof(out->sim_operator_name), "%s", ctx->dsds->sim2_spn);
            snprintf(out->sim_operator_code, sizeof(out->sim_operator_code), "%s", ctx->dsds->sim2_op_code);
            snprintf(out->sim_mcc, sizeof(out->sim_mcc), "%s", ctx->dsds->sim2_mcc);
            snprintf(out->sim_mnc, sizeof(out->sim_mnc), "%s", ctx->dsds->sim2_mnc);
            snprintf(out->sim_gid1, sizeof(out->sim_gid1), "%s", ctx->dsds->sim2_gid1);
            snprintf(out->sim_gid2, sizeof(out->sim_gid2), "%s", ctx->dsds->sim2_gid2);
            snprintf(out->phone_number, sizeof(out->phone_number), "%s", ctx->dsds->sim2_msisdn);
            out->sim_ready = true;
            need_ef_read = false;
        }
        pthread_mutex_unlock(&ctx->dsds->cache_lock);
    }

    if (need_ef_read) {
        int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd >= 0) {
            struct sockaddr_qrtr uim_dst;
            if (qrtr_lookup_svc(fd, QMI_SVC_UIM, &uim_dst)) {
                uint16_t tx = 0;
                bool card_p = false, app_r = false;
                (void)uim_check_secondary_ready(fd, &uim_dst, &tx, &card_p, &app_r);
                out->sim_ready = app_r;

                static const uint8_t kPathDfAdf[4] = { 0x00u, 0x3Fu, 0xFFu, 0x7Fu };
                uint8_t buf[128];
                size_t blen = 0;

                if (uim_read_transparent(fd, &uim_dst, &tx, QMI_UIM_SESSION_SECONDARY_GW,
                                         0x6F07u, kPathDfAdf, sizeof(kPathDfAdf),
                                         buf, sizeof(buf), &blen)) {
                    decode_ef_imsi(buf, blen, out->sim_imsi, sizeof(out->sim_imsi));
                    if (out->sim_imsi[0]) out->sim_ready = true;
                }
                if (uim_read_transparent(fd, &uim_dst, &tx, QMI_UIM_SESSION_SECONDARY_GW,
                                         0x6F46u, kPathDfAdf, sizeof(kPathDfAdf),
                                         buf, sizeof(buf), &blen)) {
                    decode_ef_spn(buf, blen, out->sim_operator_name, sizeof(out->sim_operator_name));
                }
                uint8_t mnc_len = 2u;
                if (uim_read_transparent(fd, &uim_dst, &tx, QMI_UIM_SESSION_SECONDARY_GW,
                                         0x6FADu, kPathDfAdf, sizeof(kPathDfAdf),
                                         buf, sizeof(buf), &blen) && blen >= 4u) {
                    uint8_t ml = buf[3] & 0x0Fu;
                    if (ml == 2u || ml == 3u) mnc_len = ml;
                }
                if (strlen(out->sim_imsi) >= (size_t)(3u + mnc_len)) {
                    memcpy(out->sim_mcc, out->sim_imsi, 3u);
                    out->sim_mcc[3] = '\0';
                    memcpy(out->sim_mnc, out->sim_imsi + 3u, mnc_len);
                    out->sim_mnc[mnc_len] = '\0';
                    snprintf(out->sim_operator_code, sizeof(out->sim_operator_code),
                             "%s%s", out->sim_mcc, out->sim_mnc);
                }
                if (uim_read_transparent(fd, &uim_dst, &tx, QMI_UIM_SESSION_SECONDARY_GW,
                                         0x6F3Eu, kPathDfAdf, sizeof(kPathDfAdf),
                                         buf, sizeof(buf), &blen)) {
                    decode_non_ff_hex(buf, blen, out->sim_gid1, sizeof(out->sim_gid1));
                }
                if (uim_read_transparent(fd, &uim_dst, &tx, QMI_UIM_SESSION_SECONDARY_GW,
                                         0x6F3Fu, kPathDfAdf, sizeof(kPathDfAdf),
                                         buf, sizeof(buf), &blen)) {
                    decode_non_ff_hex(buf, blen, out->sim_gid2, sizeof(out->sim_gid2));
                }
                if (uim_read_record(fd, &uim_dst, &tx, QMI_UIM_SESSION_SECONDARY_GW,
                                    0x6F40u, kPathDfAdf, sizeof(kPathDfAdf), 1u,
                                    buf, sizeof(buf), &blen)) {
                    decode_ef_msisdn(buf, blen, out->phone_number, sizeof(out->phone_number));
                }

                if (out->sim_ready && out->sim_imsi[0] && ctx && ctx->dsds) {
                    pthread_mutex_lock(&ctx->dsds->cache_lock);
                    ctx->dsds->sim2_cached = true;
                    snprintf(ctx->dsds->sim2_iccid, sizeof(ctx->dsds->sim2_iccid), "%s", out->sim_iccid);
                    snprintf(ctx->dsds->sim2_imsi, sizeof(ctx->dsds->sim2_imsi), "%s", out->sim_imsi);
                    snprintf(ctx->dsds->sim2_spn, sizeof(ctx->dsds->sim2_spn), "%s", out->sim_operator_name);
                    snprintf(ctx->dsds->sim2_op_code, sizeof(ctx->dsds->sim2_op_code), "%s", out->sim_operator_code);
                    snprintf(ctx->dsds->sim2_mcc, sizeof(ctx->dsds->sim2_mcc), "%s", out->sim_mcc);
                    snprintf(ctx->dsds->sim2_mnc, sizeof(ctx->dsds->sim2_mnc), "%s", out->sim_mnc);
                    snprintf(ctx->dsds->sim2_gid1, sizeof(ctx->dsds->sim2_gid1), "%s", out->sim_gid1);
                    snprintf(ctx->dsds->sim2_gid2, sizeof(ctx->dsds->sim2_gid2), "%s", out->sim_gid2);
                    snprintf(ctx->dsds->sim2_msisdn, sizeof(ctx->dsds->sim2_msisdn), "%s", out->phone_number);
                    pthread_mutex_unlock(&ctx->dsds->cache_lock);
                }
            }
            close(fd);
        }
    }

    snprintf(out->sim_state, sizeof(out->sim_state), "%s",
             out->sim_ready ? "ready" : "initializing");

    dsds_nas_info_t nas;
    if (bridge_dsds_query_nas_sub(1u, &nas) && nas.valid) {
        out->roaming = nas.roaming;
        snprintf(out->reg_state, sizeof(out->reg_state), "%s", nas.reg_state);
        snprintf(out->operator_code, sizeof(out->operator_code), "%s", nas.operator_code);
        snprintf(out->mcc, sizeof(out->mcc), "%s", nas.mcc);
        snprintf(out->mnc, sizeof(out->mnc), "%s", nas.mnc);
        snprintf(out->access_tech, sizeof(out->access_tech), "%s", nas.access_tech);
        snprintf(out->access_tech_code, sizeof(out->access_tech_code), "%s", nas.access_tech_code);
        out->signal_quality = nas.signal_quality;
        out->signal_dbm = nas.signal_dbm;
        out->signal_level = nas.signal_level;
        out->cell_id = nas.cell_id;
        out->tac = nas.tac;

        if (!out->sim_operator_name[0] && nas.home_op_name[0]) {
            snprintf(out->sim_operator_name, sizeof(out->sim_operator_name), "%s", nas.home_op_name);
        }
        if (nas.registered) {
            if (!nas.roaming && out->sim_operator_name[0]) {
                snprintf(out->operator_name, sizeof(out->operator_name), "%s", out->sim_operator_name);
            } else if (nas.operator_name[0]) {
                snprintf(out->operator_name, sizeof(out->operator_name), "%s", nas.operator_name);
            } else if (nas.operator_code[0]) {
                snprintf(out->operator_name, sizeof(out->operator_name), "%s", nas.operator_code);
            }
        }

        if (data_st && data_st->slot2_connected) {
            snprintf(out->state, sizeof(out->state), "connected");
        } else if (nas.registered) {
            snprintf(out->state, sizeof(out->state), "registered");
        } else if (strcmp(nas.reg_state, "searching") == 0) {
            snprintf(out->state, sizeof(out->state), "searching");
        } else {
            snprintf(out->state, sizeof(out->state), "enabled");
        }
    } else {
        snprintf(out->state, sizeof(out->state), "enabled");
    }

    if (data_st) {
        out->data_enabled = data_st->wwan_enabled && (data_st->preferred_data_slot == 1);
        out->data_connected = data_st->slot2_connected;
        snprintf(out->apn, sizeof(out->apn), "%s", data_st->slot2_apn);
        snprintf(out->ipv4, sizeof(out->ipv4), "%s", data_st->slot2_ipv4);
        out->prefix = data_st->slot2_prefix;
        snprintf(out->gateway, sizeof(out->gateway), "%s", data_st->slot2_gateway);
        snprintf(out->dns1, sizeof(out->dns1), "%s", data_st->slot2_dns1);
        snprintf(out->dns2, sizeof(out->dns2), "%s", data_st->slot2_dns2);
        out->mtu = data_st->slot2_mtu ? data_st->slot2_mtu : 1500u;
        snprintf(out->iface, sizeof(out->iface), "%s", data_st->slot2_iface);
    }

    return true;
}

void bridge_dsds_append_slot_json(sbuf_t *sb, const dsds_slot_info_t *st) {
    sbuf_printf(sb,
                "{\"slot\":%d,\"available\":%s,\"present\":%s,\"state\":",
                st->slot_index,
                st->available ? "true" : "false",
                st->present ? "true" : "false");
    sbuf_append_json_str(sb, st->state);
    sbuf_printf(sb, ",\"simPresent\":%s,\"simReady\":%s,\"simIsEuicc\":%s,\"simState\":",
                st->sim_present ? "true" : "false",
                st->sim_ready ? "true" : "false",
                st->is_euicc ? "true" : "false");
    sbuf_append_json_str(sb, st->sim_state);
    sbuf_append(sb, ",\"simIccid\":");
    sbuf_append_json_str(sb, st->sim_iccid);
    sbuf_append(sb, ",\"simImsi\":");
    sbuf_append_json_str(sb, st->sim_imsi);
    sbuf_append(sb, ",\"simEid\":");
    sbuf_append_json_str(sb, st->sim_eid);
    sbuf_append(sb, ",\"simOperatorName\":");
    sbuf_append_json_str(sb, st->sim_operator_name);
    sbuf_append(sb, ",\"simOperatorCode\":");
    sbuf_append_json_str(sb, st->sim_operator_code);
    sbuf_append(sb, ",\"simMcc\":");
    sbuf_append_json_str(sb, st->sim_mcc);
    sbuf_append(sb, ",\"simMnc\":");
    sbuf_append_json_str(sb, st->sim_mnc);
    sbuf_append(sb, ",\"simGid1\":");
    sbuf_append_json_str(sb, st->sim_gid1);
    sbuf_append(sb, ",\"simGid2\":");
    sbuf_append_json_str(sb, st->sim_gid2);
    sbuf_append(sb, ",\"operator\":");
    sbuf_append_json_str(sb, st->operator_name);
    sbuf_append(sb, ",\"operatorCode\":");
    sbuf_append_json_str(sb, st->operator_code);
    sbuf_append(sb, ",\"mcc\":");
    sbuf_append_json_str(sb, st->mcc);
    sbuf_append(sb, ",\"mnc\":");
    sbuf_append_json_str(sb, st->mnc);
    sbuf_append(sb, ",\"registrationState\":");
    sbuf_append_json_str(sb, st->reg_state);
    sbuf_printf(sb, ",\"roaming\":%s,\"accessTech\":", st->roaming ? "true" : "false");
    sbuf_append_json_str(sb, st->access_tech);
    sbuf_append(sb, ",\"accessTechCode\":");
    sbuf_append_json_str(sb, st->access_tech_code);
    sbuf_printf(sb, ",\"signalQuality\":%u,\"signalDbm\":%d,\"signalLevel\":%d,"
                    "\"cellId\":%u,\"tac\":%u,"
                    "\"dataEnabled\":%s,\"dataConnected\":%s,\"apn\":",
                st->signal_quality, st->signal_dbm, st->signal_level,
                st->cell_id, st->tac,
                st->data_enabled ? "true" : "false",
                st->data_connected ? "true" : "false");
    sbuf_append_json_str(sb, st->apn);
    sbuf_append(sb, ",\"ipv4\":");
    sbuf_append_json_str(sb, st->ipv4);
    sbuf_printf(sb, ",\"prefix\":%u,\"gateway\":", st->prefix);
    sbuf_append_json_str(sb, st->gateway);
    sbuf_append(sb, ",\"dns\":");
    sbuf_append_json_str(sb, st->dns1);
    sbuf_append(sb, ",\"dns2\":");
    sbuf_append_json_str(sb, st->dns2);
    sbuf_printf(sb, ",\"mtu\":%u,\"interface\":", st->mtu ? st->mtu : 1500u);
    sbuf_append_json_str(sb, st->iface);
    sbuf_append(sb, ",\"phoneNumber\":");
    sbuf_append_json_str(sb, st->phone_number);
    sbuf_append(sb, ",\"imei\":");
    sbuf_append_json_str(sb, st->imei);
    sbuf_append(sb, ",\"imeiSv\":");
    sbuf_append_json_str(sb, st->imei_sv);
    sbuf_append_char(sb, '}');
}

/* =========================================================================
 * 3. Slot 2 Voice (QMI_VOICE sub=1)
 * ========================================================================= */
bool bridge_dsds_is_slot2_call_path(const char *path) {
    return path && strncmp(path, SLOT2_CALL_PREFIX, strlen(SLOT2_CALL_PREFIX)) == 0;
}

static bool parse_slot2_call_id(const char *path, uint8_t *id_out) {
    if (!bridge_dsds_is_slot2_call_path(path)) return false;
    const char *p = path + strlen(SLOT2_CALL_PREFIX);
    if (!isdigit((unsigned char)*p)) return false;
    unsigned long v = strtoul(p, NULL, 10);
    if (v == 0 || v > 255) return false;
    *id_out = (uint8_t)v;
    return true;
}

static const char *qmi_voice_state_str(uint8_t st) {
    switch (st) {
    case 0x01u: return "dialing";
    case 0x02u: return "ringing_in";
    case 0x03u: return "active";
    case 0x04u: return "dialing";
    case 0x05u: return "ringing_out";
    case 0x06u: return "held";
    case 0x07u: return "waiting";
    case 0x08u:
    case 0x09u: return "terminated";
    case 0x0Au:
    case 0x0Bu: return "ringing_in";
    default:    return "unknown";
    }
}

static const char *qmi_voice_dir_str(uint8_t dir) {
    if (dir == 0x01u) return "outgoing";
    if (dir == 0x02u) return "incoming";
    return "unknown";
}

static int open_bound_voice_sub1(struct sockaddr_qrtr *dst_out, uint16_t *tx_io) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (!qrtr_lookup_svc(fd, QMI_SVC_VOICE, dst_out)) {
        close(fd);
        return -1;
    }
    uint8_t sub = 1u;
    uint8_t tlv[4];
    size_t tlen = append_tlv(tlv, sizeof(tlv), 0, 0x01u, &sub, 1u);
    uint8_t rx[256];
    size_t rx_len = 0;
    if (!qmi_exchange(fd, dst_out, tx_io, QMI_VOICE_BIND_SUBSCRIPTION, tlv, tlen,
                      rx, sizeof(rx), &rx_len, 800) ||
        !qmi_result_ok(rx, rx_len, NULL)) {
        close(fd);
        return -1;
    }
    return fd;
}

typedef struct qmi_voice_call_rec {
    uint8_t id;
    uint8_t state;
    uint8_t dir;
    bool mpty;
    char number[64];
} qmi_voice_call_rec_t;

static size_t parse_qmi_voice_calls(const uint8_t *pkt, size_t pkt_len,
                                    uint8_t info_tlv, uint8_t num_tlv,
                                    qmi_voice_call_rec_t *out, size_t cap) {
    size_t count = 0;
    const uint8_t *v = NULL;
    uint16_t l = 0;
    if (find_tlv(pkt, pkt_len, info_tlv, &v, &l) && l >= 1u) {
        uint8_t n = v[0];
        size_t off = 1u;
        for (uint8_t i = 0; i < n && off + 7u <= (size_t)l && count < cap; i++) {
            qmi_voice_call_rec_t *c = &out[count++];
            memset(c, 0, sizeof(*c));
            c->id    = v[off + 0u];
            c->state = v[off + 1u];
            /* off+2 = type */
            c->dir   = v[off + 3u];
            /* off+4 = mode */
            c->mpty  = (v[off + 5u] != 0u);
            off += 7u;
        }
    }
    if (count > 0 && find_tlv(pkt, pkt_len, num_tlv, &v, &l) && l >= 1u) {
        uint8_t n = v[0];
        size_t off = 1u;
        for (uint8_t i = 0; i < n && off + 3u <= (size_t)l; i++) {
            uint8_t cid = v[off];
            /* off+1 = presentation indicator */
            uint8_t nlen = v[off + 2u];
            off += 3u;
            if (off + nlen > (size_t)l) break;
            for (size_t j = 0; j < count; j++) {
                if (out[j].id == cid) {
                    size_t cp = nlen < sizeof(out[j].number) - 1u ? nlen : sizeof(out[j].number) - 1u;
                    memcpy(out[j].number, v + off, cp);
                    out[j].number[cp] = '\0';
                    break;
                }
            }
            off += nlen;
        }
    }
    return count;
}

static void append_slot2_call_json(sbuf_t *sb, const qmi_voice_call_rec_t *c) {
    char cpath[64];
    snprintf(cpath, sizeof(cpath), "%s%u", SLOT2_CALL_PREFIX, (unsigned)c->id);
    const char *st = qmi_voice_state_str(c->state);
    const char *reason = (strcmp(st, "terminated") == 0) ? "terminated"
                       : (strcmp(st, "ringing_in") == 0 ? "incoming_new"
                       : (strcmp(st, "active") == 0 ? "accepted" : "outgoing_started"));
    sbuf_append(sb, "{\"slot\":1,\"path\":");
    sbuf_append_json_str(sb, cpath);
    sbuf_append(sb, ",\"number\":");
    sbuf_append_json_str(sb, c->number);
    sbuf_printf(sb, ",\"direction\":\"%s\",\"state\":\"%s\",\"stateReason\":\"%s\",\"multiparty\":%s}",
                qmi_voice_dir_str(c->dir), st, reason, c->mpty ? "true" : "false");
}

void bridge_dsds_voice_list_json(sbuf_t *sb, bool *first_io) {
    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_voice_sub1(&dst, &tx);
    if (fd < 0) return;

    uint8_t rx[1024];
    size_t rx_len = 0;
    if (qmi_exchange(fd, &dst, &tx, QMI_VOICE_GET_ALL_CALL_INFO, NULL, 0,
                     rx, sizeof(rx), &rx_len, 1000) &&
        qmi_result_ok(rx, rx_len, NULL)) {
        qmi_voice_call_rec_t calls[16];
        size_t n = parse_qmi_voice_calls(rx, rx_len, 0x10u, 0x11u, calls, 16);
        for (size_t i = 0; i < n; i++) {
            if (!(*first_io)) sbuf_append_char(sb, ',');
            *first_io = false;
            append_slot2_call_json(sb, &calls[i]);
        }
    }
    close(fd);
}

bool bridge_dsds_voice_dial(const char *number, char *path_out, size_t path_sz) {
    if (!number || !number[0]) return false;
    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_voice_sub1(&dst, &tx);
    if (fd < 0) return false;

    uint8_t tlvs[128];
    size_t nlen = strlen(number);
    if (nlen > 64u) nlen = 64u;
    size_t off = append_tlv(tlvs, sizeof(tlvs), 0, 0x01u, number, (uint16_t)nlen);

    uint8_t rx[512];
    size_t rx_len = 0;
    bool ok = qmi_exchange(fd, &dst, &tx, QMI_VOICE_DIAL_CALL, tlvs, off,
                           rx, sizeof(rx), &rx_len, 4000) &&
              qmi_result_ok(rx, rx_len, NULL);
    if (ok && path_out && path_sz > 0) {
        const uint8_t *v = NULL;
        uint16_t l = 0;
        uint8_t cid = 1u;
        if (find_tlv(rx, rx_len, 0x10u, &v, &l) && l >= 1u) {
            cid = v[0];
        }
        snprintf(path_out, path_sz, "%s%u", SLOT2_CALL_PREFIX, (unsigned)cid);
    }
    close(fd);
    return ok;
}

bool bridge_dsds_voice_answer(const char *path) {
    uint8_t cid = 0;
    if (!parse_slot2_call_id(path, &cid)) return false;
    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_voice_sub1(&dst, &tx);
    if (fd < 0) return false;

    uint8_t tlvs[8];
    size_t off = append_tlv(tlvs, sizeof(tlvs), 0, 0x01u, &cid, 1u);
    uint8_t rx[256];
    size_t rx_len = 0;
    bool ok = qmi_exchange(fd, &dst, &tx, QMI_VOICE_ANSWER_CALL, tlvs, off,
                           rx, sizeof(rx), &rx_len, 3000) &&
              qmi_result_ok(rx, rx_len, NULL);
    close(fd);
    return ok;
}

bool bridge_dsds_voice_hangup(const char *path) {
    uint8_t cid = 0;
    if (!parse_slot2_call_id(path, &cid)) return false;
    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_voice_sub1(&dst, &tx);
    if (fd < 0) return false;

    uint8_t tlvs[8];
    size_t off = append_tlv(tlvs, sizeof(tlvs), 0, 0x01u, &cid, 1u);
    uint8_t rx[256];
    size_t rx_len = 0;
    bool ok = qmi_exchange(fd, &dst, &tx, QMI_VOICE_END_CALL, tlvs, off,
                           rx, sizeof(rx), &rx_len, 3000) &&
              qmi_result_ok(rx, rx_len, NULL);
    close(fd);
    return ok;
}

bool bridge_dsds_voice_dtmf(const char *path, const char *tones) {
    uint8_t cid = 0;
    if (!parse_slot2_call_id(path, &cid) || !tones || !tones[0]) return false;
    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_voice_sub1(&dst, &tx);
    if (fd < 0) return false;

    size_t tlen = strlen(tones);
    if (tlen > 32u) tlen = 32u;
    uint8_t body[40];
    body[0] = cid;
    body[1] = (uint8_t)tlen;
    memcpy(body + 2u, tones, tlen);

    uint8_t tlvs[64];
    size_t off = append_tlv(tlvs, sizeof(tlvs), 0, 0x01u, body, (uint16_t)(2u + tlen));
    uint8_t rx[256];
    size_t rx_len = 0;
    bool ok = qmi_exchange(fd, &dst, &tx, QMI_VOICE_BURST_DTMF, tlvs, off,
                           rx, sizeof(rx), &rx_len, 2000) &&
              qmi_result_ok(rx, rx_len, NULL);
    close(fd);
    return ok;
}

/* =========================================================================
 * 4. Slot 2 SMS (QMI_WMS sub=1)
 * ========================================================================= */
bool bridge_dsds_is_slot2_sms_path(const char *path) {
    return path && strncmp(path, SLOT2_SMS_PREFIX, strlen(SLOT2_SMS_PREFIX)) == 0;
}

static int open_bound_wms_sub1(struct sockaddr_qrtr *dst_out, uint16_t *tx_io) {
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (!qrtr_lookup_svc(fd, QMI_SVC_WMS, dst_out)) {
        close(fd);
        return -1;
    }
    uint8_t sub = 1u;
    uint8_t tlv[4];
    size_t tlen = append_tlv(tlv, sizeof(tlv), 0, 0x01u, &sub, 1u);
    uint8_t rx[256];
    size_t rx_len = 0;
    if (!qmi_exchange(fd, dst_out, tx_io, QMI_WMS_BIND_SUBSCRIPTION, tlv, tlen,
                      rx, sizeof(rx), &rx_len, 800) ||
        !qmi_result_ok(rx, rx_len, NULL)) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Minimal UCS-2 SMS-SUBMIT PDU builder for non-Android callers that omit pduHex */
static size_t build_simple_submit_pdu(const char *number, const char *utf8_text,
                                      uint8_t *out, size_t out_cap) {
    if (!number || !utf8_text || out_cap < 32u) return 0;
    char digits[32];
    size_t nd = 0;
    bool intl = (number[0] == '+');
    for (size_t i = 0; number[i] && nd + 1 < sizeof(digits); i++) {
        if (isdigit((unsigned char)number[i])) digits[nd++] = number[i];
    }
    digits[nd] = '\0';
    if (nd == 0) return 0;

    size_t w = 0;
    out[w++] = 0x00u; /* Default SIM SMSC */
    out[w++] = 0x11u; /* SMS-SUBMIT, VPF=relative */
    out[w++] = 0x00u; /* TP-MR */
    out[w++] = (uint8_t)nd;
    out[w++] = intl ? 0x91u : 0x81u;
    for (size_t i = 0; i < nd && w < out_cap; i += 2) {
        uint8_t d0 = (uint8_t)(digits[i] - '0');
        uint8_t d1 = (i + 1 < nd) ? (uint8_t)(digits[i + 1] - '0') : 0x0Fu;
        out[w++] = (uint8_t)((d1 << 4) | d0);
    }
    if (w + 4u >= out_cap) return 0;
    out[w++] = 0x00u; /* TP-PID */
    out[w++] = 0x08u; /* TP-DCS: UCS-2 */
    out[w++] = 0xAAu; /* TP-VP: 4 days */
    size_t udl_pos = w++;
    size_t udl = 0;
    const unsigned char *p = (const unsigned char *)utf8_text;
    while (*p && udl + 2u <= 140u && w + 2u <= out_cap) {
        uint32_t cp = 0;
        if ((*p & 0x80u) == 0) {
            cp = *p++;
        } else if ((*p & 0xE0u) == 0xC0u && p[1]) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
            p += 2;
        } else if ((*p & 0xF0u) == 0xE0u && p[1] && p[2]) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
            p += 3;
        } else {
            p++;
            continue;
        }
        if (cp <= 0xFFFFu) {
            out[w++] = (uint8_t)((cp >> 8) & 0xFFu);
            out[w++] = (uint8_t)(cp & 0xFFu);
            udl += 2u;
        }
    }
    out[udl_pos] = (uint8_t)udl;
    return w;
}

bool bridge_dsds_sms_send(const char *number, const char *text, const char *pdu_hex) {
    uint8_t raw[320];
    size_t raw_len = 0;

    if (pdu_hex && pdu_hex[0]) {
        /* Android IRadioMessaging passes pure TPDU hex (without SMSC byte); prepend 0x00 */
        raw[0] = 0x00u;
        size_t tpdu_len = decode_hex_bytes(pdu_hex, raw + 1u, sizeof(raw) - 1u);
        if (tpdu_len == 0u) return false;
        raw_len = 1u + tpdu_len;
    } else {
        raw_len = build_simple_submit_pdu(number, text ? text : "", raw, sizeof(raw));
        if (raw_len == 0u) return false;
    }

    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_wms_sub1(&dst, &tx);
    if (fd < 0) return false;

    uint8_t body[3 + 320];
    body[0] = 0x06u; /* QMI_WMS_MESSAGE_FORMAT_GSM_WCDMA_POINT_TO_POINT */
    wr_le16(body + 1u, (uint16_t)raw_len);
    memcpy(body + 3u, raw, raw_len);

    uint8_t tlvs[384];
    size_t off = append_tlv(tlvs, sizeof(tlvs), 0, 0x01u, body, (uint16_t)(3u + raw_len));

    uint8_t rx[256];
    size_t rx_len = 0;
    bool ok = qmi_exchange(fd, &dst, &tx, QMI_WMS_RAW_SEND, tlvs, off,
                           rx, sizeof(rx), &rx_len, 10000) &&
              qmi_result_ok(rx, rx_len, NULL);
    close(fd);
    return ok;
}

bool bridge_dsds_sms_delete(const char *path) {
    if (!bridge_dsds_is_slot2_sms_path(path)) return false;
    const char *p = path + strlen(SLOT2_SMS_PREFIX);
    unsigned storage = 0, idx = 0;
    if (sscanf(p, "%u/%u", &storage, &idx) != 2 || storage > 1u) {
        return true; /* transfer-route messages aren't stored on modem */
    }
    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_wms_sub1(&dst, &tx);
    if (fd < 0) return false;

    uint8_t st = (uint8_t)storage;
    uint8_t idx_le[4];
    wr_le32(idx_le, (uint32_t)idx);
    uint8_t mode = 1u; /* GW */
    uint8_t tlvs[32];
    size_t off = 0;
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x01u, &st, 1u);
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x10u, idx_le, 4u);
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x12u, &mode, 1u);

    uint8_t rx[128];
    size_t rx_len = 0;
    bool ok = qmi_exchange(fd, &dst, &tx, QMI_WMS_DELETE, tlvs, off,
                           rx, sizeof(rx), &rx_len, 2000) &&
              qmi_result_ok(rx, rx_len, NULL);
    close(fd);
    return ok;
}

static bool wms_raw_read_on_fd(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                               uint8_t storage, uint32_t index,
                               uint8_t *pdu_out, size_t pdu_cap, size_t *pdu_len_out) {
    if (pdu_len_out) *pdu_len_out = 0;
    uint8_t id_buf[5];
    id_buf[0] = storage;
    wr_le32(id_buf + 1u, index);
    uint8_t mode = 1u; /* GW */

    uint8_t tlvs[32];
    size_t off = 0;
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x01u, id_buf, sizeof(id_buf));
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x10u, &mode, 1u);

    uint8_t rx[1024];
    size_t rx_len = 0;
    if (!qmi_exchange(fd, dst, tx_io, QMI_WMS_RAW_READ, tlvs, off,
                      rx, sizeof(rx), &rx_len, 2000) ||
        !qmi_result_ok(rx, rx_len, NULL)) {
        return false;
    }
    const uint8_t *v = NULL;
    uint16_t l = 0;
    /* TLV 0x01: tag(1), format(1), raw_len(2), raw_data... */
    if (!find_tlv(rx, rx_len, 0x01u, &v, &l) || l < 4u) return false;
    uint8_t fmt = v[1];
    uint16_t rlen = rd_le16(v + 2u);
    if (fmt != 0x06u || (size_t)rlen + 4u > (size_t)l) return false;
    if (rlen > pdu_cap) rlen = (uint16_t)pdu_cap;
    memcpy(pdu_out, v + 4u, rlen);
    if (pdu_len_out) *pdu_len_out = rlen;
    return rlen > 0u;
}

static void wms_delete_on_fd(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                             uint8_t storage, uint32_t index) {
    uint8_t idx_le[4];
    wr_le32(idx_le, index);
    uint8_t mode = 1u;
    uint8_t tlvs[32];
    size_t off = 0;
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x01u, &storage, 1u);
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x10u, idx_le, 4u);
    off = append_tlv(tlvs, sizeof(tlvs), off, 0x12u, &mode, 1u);
    uint8_t rx[128];
    size_t rx_len = 0;
    (void)qmi_exchange(fd, dst, tx_io, QMI_WMS_DELETE, tlvs, off,
                       rx, sizeof(rx), &rx_len, 1000);
}

void bridge_dsds_sms_list_json(sbuf_t *sb, bool *first_io) {
    struct sockaddr_qrtr dst;
    uint16_t tx = 0;
    int fd = open_bound_wms_sub1(&dst, &tx);
    if (fd < 0) return;

    for (uint8_t storage = 0; storage <= 1u; storage++) {
        uint8_t mode = 1u;
        uint8_t tlvs[24];
        size_t off = 0;
        off = append_tlv(tlvs, sizeof(tlvs), off, 0x01u, &storage, 1u);
        off = append_tlv(tlvs, sizeof(tlvs), off, 0x12u, &mode, 1u);

        uint8_t rx[1024];
        size_t rx_len = 0;
        if (!qmi_exchange(fd, &dst, &tx, QMI_WMS_LIST_MESSAGES, tlvs, off,
                          rx, sizeof(rx), &rx_len, 1500) ||
            !qmi_result_ok(rx, rx_len, NULL)) {
            continue;
        }
        const uint8_t *v = NULL;
        uint16_t l = 0;
        /* TLV 0x01: u32 count, then entries: u32 index, u8 tag */
        if (!find_tlv(rx, rx_len, 0x01u, &v, &l) || l < 4u) continue;
        uint32_t cnt = rd_le32(v);
        for (uint32_t i = 0; i < cnt && 4u + (size_t)(i + 1u) * 5u <= (size_t)l && i < 32u; i++) {
            uint32_t idx = rd_le32(v + 4u + (size_t)i * 5u);
            uint8_t tag = v[4u + (size_t)i * 5u + 4u];
            if (tag > 1u) continue; /* 0=MT_READ, 1=MT_NOT_READ */
            uint8_t pdu[320];
            size_t pdu_len = 0;
            if (!wms_raw_read_on_fd(fd, &dst, &tx, storage, idx, pdu, sizeof(pdu), &pdu_len)) {
                continue;
            }
            char hex[648], spath[64];
            encode_hex_bytes(pdu, pdu_len, hex, sizeof(hex));
            snprintf(spath, sizeof(spath), "%s%u/%u", SLOT2_SMS_PREFIX, (unsigned)storage, (unsigned)idx);
            if (!(*first_io)) sbuf_append_char(sb, ',');
            *first_io = false;
            sbuf_append(sb, "{\"slot\":1,\"path\":");
            sbuf_append_json_str(sb, spath);
            sbuf_append(sb, ",\"number\":\"\",\"text\":\"\",\"timestamp\":\"\","
                            "\"state\":\"received\",\"pduType\":\"deliver\",\"pduHex\":");
            sbuf_append_json_str(sb, hex);
            sbuf_append_char(sb, '}');
        }
    }
    close(fd);
}

/* =========================================================================
 * 5. Background Slot 2 QMI Event Listener (VOICE + WMS + periodic NAS refresh)
 * ========================================================================= */
static void broadcast_slot2_sms_pdu(bridge_ctx_t *ctx, const char *spath,
                                    const uint8_t *pdu, size_t pdu_len) {
    if (!ctx || !pdu || pdu_len == 0u) return;
    char hex[648];
    encode_hex_bytes(pdu, pdu_len, hex, sizeof(hex));
    sbuf_t sb;
    sbuf_init(&sb, strlen(hex) + 192);
    sbuf_append(&sb, "{\"event\":\"sms_received\",\"sms\":{\"slot\":1,\"path\":");
    sbuf_append_json_str(&sb, spath);
    sbuf_append(&sb, ",\"number\":\"\",\"text\":\"\",\"timestamp\":\"\","
                     "\"state\":\"received\",\"pduType\":\"deliver\",\"pduHex\":");
    sbuf_append_json_str(&sb, hex);
    sbuf_append(&sb, "}}");
    bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_SMS, sb.data);
    sbuf_free(&sb);
}

static bool has_hal_subscribers_for(bridge_ctx_t *ctx, uint32_t topic_bit) {
    bool any = false;
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->active && !cl->closed &&
            cl->kind == BRIDGE_SOCK_HAL && (cl->topics & topic_bit)) {
            any = true;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);
    return any;
}

static void *dsds_ev_thread_main(void *arg) {
    bridge_dsds_t *dsds = arg;
    bridge_ctx_t *ctx = dsds->ctx;

    int voice_fd = -1, wms_fd = -1;
    struct sockaddr_qrtr voice_dst, wms_dst;
    uint16_t voice_tx = 0, wms_tx = 0;
    int64_t last_reconnect_ms = 0;
    int64_t last_nas_poll_ms = 0;

    while (!dsds->stop && !ctx->stop_requested) {
        int64_t now = dsds_mono_ms();
        if ((voice_fd < 0 || wms_fd < 0) && (now - last_reconnect_ms >= 5000LL)) {
            last_reconnect_ms = now;
            if (voice_fd < 0) {
                voice_fd = open_bound_voice_sub1(&voice_dst, &voice_tx);
                if (voice_fd >= 0) {
                    /* Register Call Notification Events (TLV 0x13 = 1) */
                    uint8_t en = 1u, tlv[4], rx[128];
                    size_t tlen = append_tlv(tlv, sizeof(tlv), 0, 0x13u, &en, 1u);
                    size_t rx_len = 0;
                    (void)qmi_exchange(voice_fd, &voice_dst, &voice_tx, QMI_VOICE_IND_REGISTER,
                                       tlv, tlen, rx, sizeof(rx), &rx_len, 800);
                }
            }
            if (wms_fd < 0) {
                wms_fd = open_bound_wms_sub1(&wms_dst, &wms_tx);
                if (wms_fd >= 0) {
                    /* Register New MT Message Indicator (TLV 0x10 = 1) */
                    uint8_t en = 1u, tlv[4], rx[128];
                    size_t tlen = append_tlv(tlv, sizeof(tlv), 0, 0x10u, &en, 1u);
                    size_t rx_len = 0;
                    (void)qmi_exchange(wms_fd, &wms_dst, &wms_tx, QMI_WMS_EVENT_REPORT,
                                       tlv, tlen, rx, sizeof(rx), &rx_len, 800);
                }
            }
        }

        struct pollfd pfds[2];
        int nfds = 0;
        int voice_pidx = -1, wms_pidx = -1;
        if (voice_fd >= 0) {
            voice_pidx = nfds;
            pfds[nfds].fd = voice_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (wms_fd >= 0) {
            wms_pidx = nfds;
            pfds[nfds].fd = wms_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }

        int pr = (nfds > 0) ? poll(pfds, (nfds_t)nfds, 1000) : (usleep(500000), 0);
        if (dsds->stop || ctx->stop_requested) break;

        if (pr > 0 && voice_pidx >= 0 && (pfds[voice_pidx].revents & (POLLIN | POLLERR | POLLHUP))) {
            uint8_t rx[1024];
            struct sockaddr_qrtr from;
            socklen_t flen = sizeof(from);
            ssize_t n = recvfrom(voice_fd, rx, sizeof(rx), 0, (struct sockaddr *)&from, &flen);
            if (n <= 0) {
                close(voice_fd);
                voice_fd = -1;
            } else if (n >= 7 && from.sq_port != QRTR_PORT_CTRL &&
                       rx[0] == QMI_CTRL_IND && rd_le16(rx + 3u) == QMI_VOICE_ALL_CALL_STATUS) {
                qmi_voice_call_rec_t calls[16];
                size_t nc = parse_qmi_voice_calls(rx, (size_t)n, 0x01u, 0x10u, calls, 16);
                for (size_t i = 0; i < nc; i++) {
                    sbuf_t sb;
                    sbuf_init(&sb, 256);
                    sbuf_append(&sb, "{\"event\":\"call_state\",\"call\":");
                    append_slot2_call_json(&sb, &calls[i]);
                    sbuf_append_char(&sb, '}');
                    bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_CALLS, sb.data);
                    sbuf_free(&sb);
                }
            }
        }

        if (pr > 0 && wms_pidx >= 0 && (pfds[wms_pidx].revents & (POLLIN | POLLERR | POLLHUP))) {
            uint8_t rx[1024];
            struct sockaddr_qrtr from;
            socklen_t flen = sizeof(from);
            ssize_t n = recvfrom(wms_fd, rx, sizeof(rx), 0, (struct sockaddr *)&from, &flen);
            if (n <= 0) {
                close(wms_fd);
                wms_fd = -1;
            } else if (n >= 7 && from.sq_port != QRTR_PORT_CTRL &&
                       rx[0] == QMI_CTRL_IND && rd_le16(rx + 3u) == QMI_WMS_EVENT_REPORT) {
                const uint8_t *v = NULL;
                uint16_t l = 0;
                /* Case A: Transfer-route MT message (TLV 0x11: ack_ind(1), tx_id(4), fmt(1), len(2), raw...) */
                if (find_tlv(rx, (size_t)n, 0x11u, &v, &l) && l >= 8u) {
                    uint32_t tx_id = rd_le32(v + 1u);
                    uint8_t fmt = v[5];
                    uint16_t rlen = rd_le16(v + 6u);
                    if (fmt == 0x06u && (size_t)rlen + 8u <= (size_t)l && rlen > 0u) {
                        char spath[64];
                        snprintf(spath, sizeof(spath), "%str/%u", SLOT2_SMS_PREFIX, (unsigned)tx_id);
                        broadcast_slot2_sms_pdu(ctx, spath, v + 8u, rlen);
                    }
                } else if (find_tlv(rx, (size_t)n, 0x10u, &v, &l) && l >= 5u) {
                    /* Case B: Stored MT message (TLV 0x10: storage(1), index(4)) */
                    uint8_t storage = v[0];
                    uint32_t idx = rd_le32(v + 1u);
                    uint8_t pdu[320];
                    size_t pdu_len = 0;
                    if (wms_raw_read_on_fd(wms_fd, &wms_dst, &wms_tx, storage, idx,
                                           pdu, sizeof(pdu), &pdu_len)) {
                        char spath[64];
                        snprintf(spath, sizeof(spath), "%s%u/%u", SLOT2_SMS_PREFIX,
                                 (unsigned)storage, (unsigned)idx);
                        broadcast_slot2_sms_pdu(ctx, spath, pdu, pdu_len);
                        wms_delete_on_fd(wms_fd, &wms_dst, &wms_tx, storage, idx);
                    }
                }
            }
        }

        /* Gentle 5s refresh of Slot 2 NAS/SIM state when Android Radio HAL is subscribed */
        now = dsds_mono_ms();
        if (now - last_nas_poll_ms >= 5000LL) {
            last_nas_poll_ms = now;
            if (has_hal_subscribers_for(ctx, TOPIC_NETWORK)) {
                bridge_dbus_trigger_modem_refresh(ctx);
            }
        }
    }

    if (voice_fd >= 0) close(voice_fd);
    if (wms_fd >= 0) close(wms_fd);
    return NULL;
}

void bridge_dsds_init(bridge_ctx_t *ctx) {
    if (!ctx || ctx->dsds) return;
    bridge_dsds_t *dsds = calloc(1, sizeof(*dsds));
    if (!dsds) return;
    dsds->ctx = ctx;
    pthread_mutex_init(&dsds->cache_lock, NULL);
    ctx->dsds = dsds;
    if (pthread_create(&dsds->ev_thread, NULL, dsds_ev_thread_main, dsds) == 0) {
        dsds->ev_running = true;
    }
}

void bridge_dsds_shutdown(bridge_ctx_t *ctx) {
    if (!ctx || !ctx->dsds) return;
    bridge_dsds_t *dsds = ctx->dsds;
    dsds->stop = true;
    if (dsds->ev_running) {
        pthread_join(dsds->ev_thread, NULL);
        dsds->ev_running = false;
    }
    pthread_mutex_destroy(&dsds->cache_lock);
    free(dsds);
    ctx->dsds = NULL;
}
