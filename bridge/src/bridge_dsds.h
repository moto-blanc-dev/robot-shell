#ifndef ROBOT_BRIDGE_DSDS_H
#define ROBOT_BRIDGE_DSDS_H

#include "bridge.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct dsds_data_state {
    int preferred_data_slot; /* 0 = Slot 1 (Primary), 1 = Slot 2 (Secondary) */
    bool wwan_enabled;
    bool slot2_connected;
    char slot2_iface[64];
    char slot2_apn[128];
    char slot2_ipv4[64];
    uint32_t slot2_prefix;
    char slot2_gateway[64];
    char slot2_dns1[64];
    char slot2_dns2[64];
    uint32_t slot2_mtu;
} dsds_data_state_t;

typedef struct dsds_uim_slot_meta {
    bool present;
    bool active;
    uint8_t logical_slot;
    bool is_euicc;
    char iccid[32];
    char eid[48];
} dsds_uim_slot_meta_t;

typedef struct dsds_nas_info {
    bool valid;
    bool registered;
    bool roaming;
    char reg_state[24];        /* "home", "roaming", "searching", "denied", "unknown" */
    char operator_name[64];
    char operator_code[16];
    char mcc[8];
    char mnc[8];
    char home_op_name[64];
    char home_op_code[16];
    char access_tech[24];      /* "5G NR", "LTE", "UMTS", "GSM", "Unknown" */
    char access_tech_code[16]; /* "5gnr", "lte", "umts", "gsm", "unknown" */
    uint32_t signal_quality;   /* 0..100 */
    int32_t signal_dbm;
    int32_t signal_level;      /* 0..4 */
    uint32_t cell_id;
    uint32_t tac;
} dsds_nas_info_t;

typedef struct dsds_slot_info {
    int slot_index;            /* 0 = Slot 1, 1 = Slot 2 */
    bool available;
    bool present;
    bool sim_present;
    bool sim_ready;
    bool is_euicc;
    char state[24];
    char sim_state[16];
    char sim_iccid[32];
    char sim_imsi[32];
    char sim_eid[48];
    char sim_operator_name[64];
    char sim_operator_code[16];
    char sim_mcc[8];
    char sim_mnc[8];
    char sim_gid1[65];
    char sim_gid2[65];
    char phone_number[64];

    bool roaming;
    char reg_state[24];
    char operator_name[64];
    char operator_code[16];
    char mcc[8];
    char mnc[8];
    char access_tech[24];
    char access_tech_code[16];
    uint32_t signal_quality;
    int32_t signal_dbm;
    int32_t signal_level;
    uint32_t cell_id;
    uint32_t tac;

    bool data_enabled;
    bool data_connected;
    char apn[128];
    char ipv4[64];
    uint32_t prefix;
    char gateway[64];
    char dns1[64];
    char dns2[64];
    uint32_t mtu;
    char iface[64];
    char imei[32];
    char imei_sv[16];
} dsds_slot_info_t;

/* Lifecycle (manages background QMI VOICE/WMS/NAS listener for Slot 2) */
void bridge_dsds_init(bridge_ctx_t *ctx);
void bridge_dsds_shutdown(bridge_ctx_t *ctx);

/* Data state & preferred data slot control (via org.blanc.DualSimData) */
void bridge_dsds_read_data_state(dsds_data_state_t *out);
bool bridge_dsds_set_preferred_data_slot(bridge_ctx_t *ctx, int slot);
bool bridge_dsds_set_data_enabled(bridge_ctx_t *ctx, bool enabled);

/* Direct AF_QIPCRTR UIM/NAS queries for DSDS enrichment */
bool bridge_dsds_query_uim_slots(dsds_uim_slot_meta_t slots_out[2]);
bool bridge_dsds_query_nas_sub(uint8_t sub_idx, dsds_nas_info_t *out);
bool bridge_dsds_query_slot2(bridge_ctx_t *ctx, const char *imei2, const char *imei_sv,
                             const dsds_data_state_t *data_st, dsds_slot_info_t *out);
void bridge_dsds_append_slot_json(sbuf_t *sb, const dsds_slot_info_t *st);

/* Slot 2 Voice (QMI_VOICE sub=1) */
bool bridge_dsds_is_slot2_call_path(const char *path);
void bridge_dsds_voice_list_json(sbuf_t *sb, bool *first_io);
bool bridge_dsds_voice_dial(const char *number, char *path_out, size_t path_sz);
bool bridge_dsds_voice_answer(const char *path);
bool bridge_dsds_voice_hangup(const char *path);
bool bridge_dsds_voice_dtmf(const char *path, const char *tones);

/* Slot 2 SMS (QMI_WMS sub=1) */
bool bridge_dsds_is_slot2_sms_path(const char *path);
void bridge_dsds_sms_list_json(sbuf_t *sb, bool *first_io);
bool bridge_dsds_sms_send(const char *number, const char *text, const char *pdu_hex);
bool bridge_dsds_sms_delete(const char *path);

#endif /* ROBOT_BRIDGE_DSDS_H */
