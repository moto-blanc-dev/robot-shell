#include "bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static sd_bus *open_user_bus_fallback(void) {
    sd_bus *bus = NULL;
    if (sd_bus_open_user(&bus) >= 0 && bus) {
        return bus;
    }
    char addr[128];
    snprintf(addr, sizeof(addr), "unix:path=/run/user/%u/bus", (unsigned)getuid());
    if (sd_bus_new(&bus) < 0) return NULL;
    if (sd_bus_set_address(bus, addr) < 0 ||
        sd_bus_set_bus_client(bus, 1) < 0 ||
        sd_bus_negotiate_creds(bus, 1, SD_BUS_CREDS_EUID) < 0 ||
        sd_bus_start(bus) < 0) {
        sd_bus_unref(bus);
        return NULL;
    }
    return bus;
}

sd_bus *bridge_acquire_sys_bus(bridge_ctx_t *ctx) {
    if (!ctx) return NULL;
    pthread_mutex_lock(&ctx->sys_bus_lock);
    if (ctx->sys_bus && sd_bus_is_open(ctx->sys_bus) <= 0) {
        sd_bus_flush_close_unref(ctx->sys_bus);
        ctx->sys_bus = NULL;
    }
    if (!ctx->sys_bus) {
        if (sd_bus_open_system(&ctx->sys_bus) < 0) {
            ctx->sys_bus = NULL;
        }
    }
    if (!ctx->sys_bus) {
        pthread_mutex_unlock(&ctx->sys_bus_lock);
        return NULL;
    }
    return ctx->sys_bus;
}

void bridge_release_sys_bus(bridge_ctx_t *ctx) {
    if (!ctx) return;
    pthread_mutex_unlock(&ctx->sys_bus_lock);
}

sd_bus *bridge_acquire_user_bus(bridge_ctx_t *ctx) {
    if (!ctx) return NULL;
    pthread_mutex_lock(&ctx->user_bus_lock);
    if (ctx->user_bus && sd_bus_is_open(ctx->user_bus) <= 0) {
        sd_bus_flush_close_unref(ctx->user_bus);
        ctx->user_bus = NULL;
    }
    if (!ctx->user_bus) {
        ctx->user_bus = open_user_bus_fallback();
    }
    if (!ctx->user_bus) {
        pthread_mutex_unlock(&ctx->user_bus_lock);
        return NULL;
    }
    return ctx->user_bus;
}

void bridge_release_user_bus(bridge_ctx_t *ctx) {
    if (!ctx) return;
    pthread_mutex_unlock(&ctx->user_bus_lock);
}

/* =========================================================================
 * Bidirectional System Settings PropertiesChanged Handlers (ev_thread)
 * ========================================================================= */
static void broadcast_sys_domain_change(bridge_ctx_t *ctx, const char *domain, char *data_json) {
    if (!data_json) return;
    sbuf_t sb;
    sbuf_init(&sb, strlen(data_json) + 64);
    sbuf_append(&sb, "{\"event\":\"sys_changed\",\"domain\":");
    sbuf_append_json_str(&sb, domain);
    sbuf_append(&sb, ",\"data\":");
    sbuf_append(&sb, data_json);
    sbuf_append_char(&sb, '}');
    bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_SYS, sb.data);
    sbuf_free(&sb);
    free(data_json);
}

static int64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool has_hal_network_subscribers(bridge_ctx_t *ctx) {
    bool any = false;
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->active && !cl->closed &&
            cl->kind == BRIDGE_SOCK_HAL && (cl->topics & TOPIC_NETWORK)) {
            any = true;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);
    return any;
}

static void emit_wifi_if_changed(bridge_ctx_t *ctx) {
    char *wf = bridge_hal_wifi_fields_json(ctx);
    if (!wf) return;

    sbuf_t obj_sb;
    sbuf_init(&obj_sb, strlen(wf) + 8);
    sbuf_printf(&obj_sb, "{%s}", wf);
    bool en = false, conn = false;
    char ssid[192] = {0}, ip[64] = {0}, mac[32] = {0}, fmac[32] = {0}, mrand[32] = {0};
    json_get_bool(obj_sb.data, "enabled", &en);
    json_get_bool(obj_sb.data, "connected", &conn);
    json_get_string(obj_sb.data, "ssid", ssid, sizeof(ssid));
    json_get_string(obj_sb.data, "ip", ip, sizeof(ip));
    json_get_string(obj_sb.data, "macAddress", mac, sizeof(mac));
    json_get_string(obj_sb.data, "factoryMac", fmac, sizeof(fmac));
    json_get_string(obj_sb.data, "macRandomization", mrand, sizeof(mrand));
    sbuf_free(&obj_sb);

    char key[448];
    snprintf(key, sizeof(key), "%d|%d|%.180s|%.48s|%.24s|%.24s|%.24s",
             en ? 1 : 0, conn ? 1 : 0, ssid, ip, mac, fmac, mrand);
    int64_t now = mono_ms();
    bool core_changed = (strcmp(key, ctx->last_wifi_key) != 0);
    if (!core_changed && (now - ctx->last_wifi_ev_ms < 3000)) {
        free(wf);
        return;
    }

    snprintf(ctx->last_wifi_key, sizeof(ctx->last_wifi_key), "%s", key);
    ctx->last_wifi_ev_ms = now;

    sbuf_t sb;
    sbuf_init(&sb, strlen(wf) + 48);
    sbuf_printf(&sb, "{\"event\":\"wifi_changed\",%s}", wf);
    bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_NETWORK, sb.data);
    sbuf_free(&sb);
    free(wf);
}

static void extract_slot_key_part(const char *obj_json, char *out, size_t out_sz) {
    bool avail = false, sim_p = false, sim_r = false, roaming = false, d_en = false, d_conn = false;
    char st[32] = {0}, reg[32] = {0}, op[64] = {0}, op_code[16] = {0}, tech[32] = {0}, apn[64] = {0};
    char sim_iccid[48] = {0}, sim_imsi[48] = {0}, sim_op[16] = {0}, sim_op_name[64] = {0};
    char ip[64] = {0}, dns[64] = {0}, imei[32] = {0};
    if (obj_json && obj_json[0] == '{') {
        json_get_bool(obj_json, "available", &avail);
        json_get_bool(obj_json, "simPresent", &sim_p);
        json_get_bool(obj_json, "simReady", &sim_r);
        json_get_bool(obj_json, "roaming", &roaming);
        json_get_bool(obj_json, "dataEnabled", &d_en);
        json_get_bool(obj_json, "dataConnected", &d_conn);
        json_get_string(obj_json, "state", st, sizeof(st));
        json_get_string(obj_json, "registrationState", reg, sizeof(reg));
        json_get_string(obj_json, "operator", op, sizeof(op));
        json_get_string(obj_json, "operatorCode", op_code, sizeof(op_code));
        json_get_string(obj_json, "simIccid", sim_iccid, sizeof(sim_iccid));
        json_get_string(obj_json, "simImsi", sim_imsi, sizeof(sim_imsi));
        json_get_string(obj_json, "simOperatorCode", sim_op, sizeof(sim_op));
        json_get_string(obj_json, "simOperatorName", sim_op_name, sizeof(sim_op_name));
        json_get_string(obj_json, "accessTech", tech, sizeof(tech));
        json_get_string(obj_json, "apn", apn, sizeof(apn));
        json_get_string(obj_json, "ipv4", ip, sizeof(ip));
        json_get_string(obj_json, "dns", dns, sizeof(dns));
        json_get_string(obj_json, "imei", imei, sizeof(imei));
    }
    snprintf(out, out_sz,
             "%d|%d|%d|%d|%d|%d|%.16s|%.16s|%.32s|%.12s|%.24s|%.24s|%.12s|%.32s|%.16s|%.32s|%.32s|%.32s|%.20s",
             avail ? 1 : 0, sim_p ? 1 : 0, sim_r ? 1 : 0, roaming ? 1 : 0, d_en ? 1 : 0, d_conn ? 1 : 0,
             st, reg, op, op_code, sim_iccid, sim_imsi, sim_op, sim_op_name, tech, apn, ip, dns, imei);
}

static void emit_modem_if_changed(bridge_ctx_t *ctx) {
    char *mf = bridge_hal_modem_fields_json(ctx);
    if (!mf) return;

    sbuf_t obj_sb;
    sbuf_init(&obj_sb, strlen(mf) + 8);
    sbuf_printf(&obj_sb, "{%s}", mf);

    int pref_slot = 0;
    char imei2[32] = {0};
    json_get_int(obj_sb.data, "preferredDataSlot", &pref_slot);
    json_get_string(obj_sb.data, "imei2", imei2, sizeof(imei2));

    char k_top[640] = {0};
    char k_slot1[640] = {0};
    extract_slot_key_part(obj_sb.data, k_top, sizeof(k_top));

    const char *slots_val = json_obj_find_val(obj_sb.data, "slots");
    if (slots_val && *slots_val == '[') {
        const char *p = json_skip_ws(slots_val + 1);
        /* Skip slot 0 object, parse slot 1 object */
        if (*p == '{') {
            p = json_skip_value(p);
            p = json_skip_ws(p);
            if (*p == ',') {
                p = json_skip_ws(p + 1);
                if (*p == '{') {
                    const char *end = json_skip_value(p);
                    if (end > p) {
                        size_t slen = (size_t)(end - p);
                        char *s1_copy = malloc(slen + 1);
                        if (s1_copy) {
                            memcpy(s1_copy, p, slen);
                            s1_copy[slen] = '\0';
                            extract_slot_key_part(s1_copy, k_slot1, sizeof(k_slot1));
                            free(s1_copy);
                        }
                    }
                }
            }
        }
    }
    sbuf_free(&obj_sb);

    char key[1536];
    snprintf(key, sizeof(key), "%d|%.24s|%s||%s", pref_slot, imei2, k_top, k_slot1);
    int64_t now = mono_ms();
    bool core_changed = (strcmp(key, ctx->last_modem_key) != 0);
    if (!core_changed && (now - ctx->last_modem_ev_ms < 3000)) {
        free(mf);
        return;
    }

    snprintf(ctx->last_modem_key, sizeof(ctx->last_modem_key), "%s", key);
    ctx->last_modem_ev_ms = now;

    sbuf_t sb;
    sbuf_init(&sb, strlen(mf) + 48);
    sbuf_printf(&sb, "{\"event\":\"modem_changed\",%s}", mf);
    bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_NETWORK, sb.data);
    sbuf_free(&sb);
    free(mf);
}

void bridge_dbus_trigger_modem_refresh(bridge_ctx_t *ctx) {
    if (!ctx || !ctx->ev_running || ctx->stop_requested) return;
    ctx->modem_refresh_pending = true;
    if (ctx->ev_wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t w = write(ctx->ev_wake_fd, &one, sizeof(one));
        (void)w;
    }
}

static void emit_wifi_ap_if_changed(bridge_ctx_t *ctx) {
    char *apf = bridge_hal_wifi_ap_fields_json(ctx);
    if (!apf) return;

    sbuf_t obj_sb;
    sbuf_init(&obj_sb, strlen(apf) + 8);
    sbuf_printf(&obj_sb, "{%s}", apf);
    bool active = false;
    int clients = 0;
    char st[32] = {0}, ssid[128] = {0}, band[16] = {0}, ip[64] = {0}, sec[32] = {0};
    json_get_bool(obj_sb.data, "active", &active);
    json_get_int(obj_sb.data, "clientCount", &clients);
    json_get_string(obj_sb.data, "state", st, sizeof(st));
    json_get_string(obj_sb.data, "ssid", ssid, sizeof(ssid));
    json_get_string(obj_sb.data, "band", band, sizeof(band));
    json_get_string(obj_sb.data, "ipv4", ip, sizeof(ip));
    json_get_string(obj_sb.data, "security", sec, sizeof(sec));
    sbuf_free(&obj_sb);

    char key[320];
    snprintf(key, sizeof(key), "%d|%.20s|%.96s|%.12s|%.20s|%.48s|%d",
             active ? 1 : 0, st, ssid, band, sec, ip, clients);
    int64_t now = mono_ms();
    bool core_changed = (strcmp(key, ctx->last_wifi_ap_key) != 0);
    if (!core_changed && (now - ctx->last_wifi_ap_ev_ms < 5000)) {
        free(apf);
        return;
    }

    snprintf(ctx->last_wifi_ap_key, sizeof(ctx->last_wifi_ap_key), "%s", key);
    ctx->last_wifi_ap_ev_ms = now;

    sbuf_t sb;
    sbuf_init(&sb, strlen(apf) + 48);
    sbuf_printf(&sb, "{\"event\":\"wifi_ap_changed\",%s}", apf);
    bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_NETWORK, sb.data);
    sbuf_free(&sb);
    free(apf);
}

static int on_nm_props_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    if (!has_hal_network_subscribers(ctx)) return 0;

    const char *iface = NULL;
    sd_bus_message_read(m, "s", &iface);

    emit_wifi_if_changed(ctx);
    emit_wifi_ap_if_changed(ctx);
    /* NetworkManager root (WwanEnabled) & Device (Ip4Config/State) also affect cellular state */
    if (!iface || strcmp(iface, "org.freedesktop.NetworkManager.Device.Wireless") != 0) {
        emit_modem_if_changed(ctx);
    }
    return 0;
}

static int on_mm_props_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)m; (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    if (!has_hal_network_subscribers(ctx)) return 0;
    emit_modem_if_changed(ctx);
    return 0;
}

static int on_sys_props_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *iface = NULL;
    if (sd_bus_message_read(m, "s", &iface) < 0 || !iface) return 0;

    if (strcmp(iface, "org.freedesktop.locale1") == 0) {
        broadcast_sys_domain_change(ctx, "locale", bridge_sys_locale_json(ctx));
    } else if (strcmp(iface, "org.freedesktop.timedate1") == 0) {
        broadcast_sys_domain_change(ctx, "time", bridge_sys_time_json(ctx));
    } else if (strcmp(iface, "org.freedesktop.hostname1") == 0) {
        broadcast_sys_domain_change(ctx, "hostname", bridge_sys_hostname_json(ctx));
    }
    return 0;
}

/* =========================================================================
 * D-Bus Event Thread Command Queue
 * ========================================================================= */
static void run_ev_cmd(bridge_ctx_t *ctx, bridge_ev_cmd_t *cmd) {
    bool res = false;
    if (ctx->ev_stopped || ctx->stop_requested) {
        snprintf(cmd->out_error, sizeof(cmd->out_error), "bridge_stopping");
        pthread_mutex_lock(&cmd->mu);
        cmd->result = false;
        cmd->done = true;
        pthread_cond_signal(&cmd->cv);
        pthread_mutex_unlock(&cmd->mu);
        return;
    }
    switch (cmd->type) {
    case BRIDGE_EV_FP_VERIFY_START:
        res = bridge_fp_ev_verify_start(ctx, cmd->client_id, cmd->req_id,
                                        cmd->arg_s1, cmd->arg_s2,
                                        &cmd->out_session_seq,
                                        cmd->out_error, sizeof(cmd->out_error));
        break;
    case BRIDGE_EV_FP_VERIFY_STOP:
        bridge_fp_ev_verify_stop(ctx, cmd->session_seq);
        res = true;
        break;
    case BRIDGE_EV_FP_ENROLL_START:
        res = bridge_fp_ev_enroll_start(ctx, cmd->client_id, cmd->req_id,
                                        cmd->arg_s1, cmd->arg_s2,
                                        &cmd->out_session_seq, &cmd->out_int,
                                        cmd->out_error, sizeof(cmd->out_error));
        break;
    case BRIDGE_EV_FP_ENROLL_STOP:
        bridge_fp_ev_enroll_stop(ctx, cmd->session_seq);
        res = true;
        break;
    case BRIDGE_EV_FP_DELETE:
        res = bridge_fp_ev_delete(ctx, cmd->arg_s1, cmd->arg_s2,
                                  cmd->out_error, sizeof(cmd->out_error));
        break;
    case BRIDGE_EV_FP_DISCONNECT:
        bridge_fp_ev_disconnect(ctx, cmd->client_id);
        res = true;
        break;
    }

    pthread_mutex_lock(&cmd->mu);
    cmd->result = res;
    cmd->done = true;
    pthread_cond_signal(&cmd->cv);
    pthread_mutex_unlock(&cmd->mu);
}

static void drain_ev_cmds(bridge_ctx_t *ctx) {
    for (;;) {
        pthread_mutex_lock(&ctx->ev_cmd_lock);
        bridge_ev_cmd_t *cmd = ctx->ev_cmd_head;
        if (cmd) {
            ctx->ev_cmd_head = cmd->next;
            if (!ctx->ev_cmd_head) ctx->ev_cmd_tail = NULL;
        }
        pthread_mutex_unlock(&ctx->ev_cmd_lock);
        if (!cmd) break;
        run_ev_cmd(ctx, cmd);
    }
}

bool bridge_send_ev_cmd_ex(bridge_ctx_t *ctx, bridge_ev_cmd_type_t type,
                           uint64_t client_id, int64_t req_id, uint64_t session_seq,
                           const char *s1, const char *s2,
                           uint64_t *out_session_seq, int *out_int,
                           char *out_err, size_t out_err_sz) {
    if (out_session_seq) *out_session_seq = 0;
    if (out_int) *out_int = 0;
    if (out_err && out_err_sz > 0) out_err[0] = '\0';
    if (!ctx || !ctx->ev_running || ctx->stop_requested) {
        if (out_err && out_err_sz > 0) snprintf(out_err, out_err_sz, "bridge_stopping");
        return false;
    }
    bridge_ev_cmd_t *cmd = calloc(1, sizeof(*cmd));
    if (!cmd) return false;
    cmd->type = type;
    cmd->client_id = client_id;
    cmd->req_id = req_id;
    cmd->session_seq = session_seq;
    if (s1) snprintf(cmd->arg_s1, sizeof(cmd->arg_s1), "%s", s1);
    if (s2) snprintf(cmd->arg_s2, sizeof(cmd->arg_s2), "%s", s2);
    pthread_mutex_init(&cmd->mu, NULL);
    pthread_cond_init(&cmd->cv, NULL);

    pthread_mutex_lock(&ctx->ev_cmd_lock);
    if (ctx->ev_stopped || ctx->stop_requested) {
        pthread_mutex_unlock(&ctx->ev_cmd_lock);
        pthread_cond_destroy(&cmd->cv);
        pthread_mutex_destroy(&cmd->mu);
        free(cmd);
        if (out_err && out_err_sz > 0) snprintf(out_err, out_err_sz, "bridge_stopping");
        return false;
    }
    if (ctx->ev_cmd_tail) ctx->ev_cmd_tail->next = cmd;
    else ctx->ev_cmd_head = cmd;
    ctx->ev_cmd_tail = cmd;
    pthread_mutex_unlock(&ctx->ev_cmd_lock);

    uint64_t one = 1;
    ssize_t w = write(ctx->ev_wake_fd, &one, sizeof(one));
    (void)w;

    pthread_mutex_lock(&cmd->mu);
    while (!cmd->done) {
        pthread_cond_wait(&cmd->cv, &cmd->mu);
    }
    bool res = cmd->result;
    if (out_session_seq) *out_session_seq = cmd->out_session_seq;
    if (out_int) *out_int = cmd->out_int;
    if (out_err && out_err_sz > 0 && cmd->out_error[0]) {
        snprintf(out_err, out_err_sz, "%s", cmd->out_error);
    }
    pthread_mutex_unlock(&cmd->mu);

    pthread_cond_destroy(&cmd->cv);
    pthread_mutex_destroy(&cmd->mu);
    free(cmd);
    return res;
}

bool bridge_send_ev_cmd(bridge_ctx_t *ctx, bridge_ev_cmd_type_t type,
                        uint64_t client_id, const char *s1, const char *s2) {
    return bridge_send_ev_cmd_ex(ctx, type, client_id, 0, 0, s1, s2, NULL, NULL, NULL, 0);
}

static void *ev_thread_main(void *arg) {
    bridge_ctx_t *ctx = arg;

    if (sd_bus_open_system(&ctx->ev_sys_bus) < 0) {
        ctx->ev_sys_bus = NULL;
    }

    if (ctx->ev_sys_bus) {
        bridge_hal_subscribe_modem_signals(ctx, ctx->ev_sys_bus);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->nm_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.NetworkManager'",
                         on_nm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->nm_dev_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.NetworkManager.Device'",
                         on_nm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->nm_wifi_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.NetworkManager.Device.Wireless'",
                         on_nm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->nm_act_conn_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.NetworkManager.Connection.Active'",
                         on_nm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->mm_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.ModemManager1.Modem'",
                         on_mm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->mm_3gpp_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.ModemManager1.Modem.Modem3gpp'",
                         on_mm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->mm_sim_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.ModemManager1.Sim'",
                         on_mm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->mm_bearer_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',arg0='org.freedesktop.ModemManager1.Bearer'",
                         on_mm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->mm_obj_added_slot,
                         "type='signal',interface='org.freedesktop.DBus.ObjectManager',"
                         "member='InterfacesAdded',path='/org/freedesktop/ModemManager1'",
                         on_mm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->mm_obj_removed_slot,
                         "type='signal',interface='org.freedesktop.DBus.ObjectManager',"
                         "member='InterfacesRemoved',path='/org/freedesktop/ModemManager1'",
                         on_mm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->dsds_state_slot,
                         "type='signal',interface='org.blanc.DualSimData',"
                         "member='StateChanged',path='/org/blanc/DualSimData'",
                         on_mm_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->locale_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',path='/org/freedesktop/locale1'",
                         on_sys_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->timedate_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',path='/org/freedesktop/timedate1'",
                         on_sys_props_changed, ctx);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->hostname_prop_slot,
                         "type='signal',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',path='/org/freedesktop/hostname1'",
                         on_sys_props_changed, ctx);
    }

    while (!ctx->stop_requested) {
        drain_ev_cmds(ctx);
        if (ctx->modem_refresh_pending) {
            ctx->modem_refresh_pending = false;
            if (has_hal_network_subscribers(ctx)) {
                emit_modem_if_changed(ctx);
            }
        }

        if (ctx->ev_sys_bus) {
            int r;
            do {
                r = sd_bus_process(ctx->ev_sys_bus, NULL);
            } while (r > 0 && !ctx->stop_requested);
        }
        if (ctx->stop_requested) break;

        struct pollfd pfds[2];
        int nfds = 0;
        pfds[nfds].fd = ctx->ev_wake_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        if (ctx->ev_sys_bus) {
            int fd = sd_bus_get_fd(ctx->ev_sys_bus);
            if (fd >= 0) {
                pfds[nfds].fd = fd;
                pfds[nfds].events = (short)sd_bus_get_events(ctx->ev_sys_bus);
                pfds[nfds].revents = 0;
                nfds++;
            }
        }

        int pr = poll(pfds, (nfds_t)nfds, 250);
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            uint64_t val = 0;
            ssize_t rd = read(ctx->ev_wake_fd, &val, sizeof(val));
            (void)rd;
        }
    }

    pthread_mutex_lock(&ctx->ev_cmd_lock);
    ctx->ev_stopped = true;
    pthread_mutex_unlock(&ctx->ev_cmd_lock);
    drain_ev_cmds(ctx);
    bridge_fp_ev_cleanup(ctx);
    bridge_hal_unsubscribe_modem_signals(ctx);
    ctx->nm_prop_slot = sd_bus_slot_unref(ctx->nm_prop_slot);
    ctx->nm_dev_prop_slot = sd_bus_slot_unref(ctx->nm_dev_prop_slot);
    ctx->nm_wifi_prop_slot = sd_bus_slot_unref(ctx->nm_wifi_prop_slot);
    ctx->nm_act_conn_prop_slot = sd_bus_slot_unref(ctx->nm_act_conn_prop_slot);
    ctx->mm_prop_slot = sd_bus_slot_unref(ctx->mm_prop_slot);
    ctx->mm_3gpp_prop_slot = sd_bus_slot_unref(ctx->mm_3gpp_prop_slot);
    ctx->mm_sim_prop_slot = sd_bus_slot_unref(ctx->mm_sim_prop_slot);
    ctx->mm_bearer_prop_slot = sd_bus_slot_unref(ctx->mm_bearer_prop_slot);
    ctx->mm_obj_added_slot = sd_bus_slot_unref(ctx->mm_obj_added_slot);
    ctx->mm_obj_removed_slot = sd_bus_slot_unref(ctx->mm_obj_removed_slot);
    ctx->dsds_state_slot = sd_bus_slot_unref(ctx->dsds_state_slot);
    ctx->locale_prop_slot = sd_bus_slot_unref(ctx->locale_prop_slot);
    ctx->timedate_prop_slot = sd_bus_slot_unref(ctx->timedate_prop_slot);
    ctx->hostname_prop_slot = sd_bus_slot_unref(ctx->hostname_prop_slot);

    if (ctx->ev_sys_bus) {
        sd_bus_flush_close_unref(ctx->ev_sys_bus);
        ctx->ev_sys_bus = NULL;
    }
    return NULL;
}

/* =========================================================================
 * robot-wm.sock Relay Thread (Fold State, DPMS, Hardware Keys)
 * ========================================================================= */
void bridge_fold_get_snapshot(bridge_ctx_t *ctx, bridge_fold_state_t *out) {
    if (!ctx || !out) return;
    pthread_mutex_lock(&ctx->fold_lock);
    *out = ctx->fold;
    pthread_mutex_unlock(&ctx->fold_lock);
}

char *bridge_fold_event_json(const bridge_fold_state_t *st, bool as_event, int64_t reply_id) {
    sbuf_t sb;
    sbuf_init(&sb, 384);
    if (as_event) {
        sbuf_append(&sb, "{\"event\":\"fold_changed\",");
    } else {
        sbuf_printf(&sb, "{\"id\":%lld,\"ok\":true,", (long long)reply_id);
    }
    sbuf_printf(&sb, "\"folded\":%s,\"hingeAngle\":%.1f,\"activeOutput\":",
                st->folded ? "true" : "false", st->hinge_angle);
    sbuf_append_json_str(&sb, st->active_output[0] ? st->active_output : (st->folded ? "DSI-1" : "DSI-2"));
    sbuf_printf(&sb, ",\"width\":%d,\"height\":%d,\"refreshMhz\":%d,"
                     "\"cutout\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d},"
                     "\"displayControl\":",
                st->width, st->height, st->refresh_mhz,
                st->cutout_x, st->cutout_y, st->cutout_w, st->cutout_h);
    sbuf_append_json_str(&sb, st->display_control[0] ? st->display_control : "local");
    sbuf_append(&sb, ",\"innerPower\":");
    sbuf_append_json_str(&sb, st->inner_power[0] ? st->inner_power : "on");
    sbuf_append(&sb, ",\"outerPower\":");
    sbuf_append_json_str(&sb, st->outer_power[0] ? st->outer_power : "off");
    sbuf_append_char(&sb, '}');
    return sbuf_detach(&sb);
}

char *bridge_dpms_event_json(const bridge_fold_state_t *st, const char *reason) {
    sbuf_t sb;
    sbuf_init(&sb, 224);
    sbuf_append(&sb, "{\"event\":\"dpms_changed\",\"mode\":");
    sbuf_append_json_str(&sb, st->dpms_mode[0] ? st->dpms_mode : (st->dpms_on ? "on" : "off"));
    sbuf_printf(&sb, ",\"on\":%s,\"innerPower\":", st->dpms_on ? "true" : "false");
    sbuf_append_json_str(&sb, st->inner_power[0] ? st->inner_power : "on");
    sbuf_append(&sb, ",\"outerPower\":");
    sbuf_append_json_str(&sb, st->outer_power[0] ? st->outer_power : "off");
    sbuf_append(&sb, ",\"reason\":");
    sbuf_append_json_str(&sb, reason ? reason : "ipc");
    sbuf_append_char(&sb, '}');
    return sbuf_detach(&sb);
}

char *bridge_display_state_fields_json(const bridge_fold_state_t *st) {
    const char *ctrl = st->display_control[0] ? st->display_control : "local";
    const char *inner_p = st->inner_power[0] ? st->inner_power : "on";
    const char *outer_p = st->outer_power[0] ? st->outer_power : "off";
    const char *dpms_m = st->dpms_mode[0] ? st->dpms_mode : (st->dpms_on ? "on" : "off");
    const char *active_out = st->active_output[0] ? st->active_output : (st->folded ? "DSI-1" : "DSI-2");

    sbuf_t sb;
    sbuf_init(&sb, 512);
    sbuf_append(&sb, "\"displayControl\":");
    sbuf_append_json_str(&sb, ctrl);
    sbuf_printf(&sb, ",\"folded\":%s,\"hingeAngle\":%.1f,\"activeOutput\":",
                st->folded ? "true" : "false", st->hinge_angle);
    sbuf_append_json_str(&sb, active_out);
    sbuf_append(&sb, ",\"dpmsMode\":");
    sbuf_append_json_str(&sb, dpms_m);
    sbuf_printf(&sb, ",\"dpmsOn\":%s,\"innerPower\":", st->dpms_on ? "true" : "false");
    sbuf_append_json_str(&sb, inner_p);
    sbuf_append(&sb, ",\"outerPower\":");
    sbuf_append_json_str(&sb, outer_p);
    sbuf_append(&sb, ",\"displays\":[{\"id\":0,\"name\":\"inner\",\"output\":\"DSI-2\","
                     "\"width\":2232,\"height\":2484,\"refreshMhz\":120000,"
                     "\"cutout\":{\"x\":2080,\"y\":0,\"w\":152,\"h\":116},\"power\":");
    sbuf_append_json_str(&sb, inner_p);
    sbuf_append(&sb, "},{\"id\":1,\"name\":\"outer\",\"output\":\"DSI-1\","
                     "\"width\":1080,\"height\":2520,\"refreshMhz\":120000,"
                     "\"cutout\":{\"x\":502,\"y\":0,\"w\":76,\"h\":116},\"power\":");
    sbuf_append_json_str(&sb, outer_p);
    sbuf_append(&sb, "}]");
    return sbuf_detach(&sb);
}

static int connect_wm_socket(const char *path) {
    if (!path || !path[0]) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool send_all_nosig(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

static bool wm_send_json_internal(bridge_ctx_t *ctx, const char *json_cmd, bool allow_oneshot) {
    if (!ctx || !json_cmd || !json_cmd[0]) return false;
    size_t len = strlen(json_cmd);
    char *line = malloc(len + 2);
    if (!line) return false;
    memcpy(line, json_cmd, len);
    if (line[len - 1] != '\n') {
        line[len++] = '\n';
    }
    line[len] = '\0';

    bool ok = false;
    pthread_mutex_lock(&ctx->wm_write_lock);
    if (ctx->wm_fd >= 0) {
        ok = send_all_nosig(ctx->wm_fd, line, len);
    }
    pthread_mutex_unlock(&ctx->wm_write_lock);

    if (!ok && allow_oneshot) {
        /* Fallback one-shot connection when relay thread hasn't connected yet */
        int fd = connect_wm_socket(ctx->wm_socket_path);
        if (fd >= 0) {
            ok = send_all_nosig(fd, line, len);
            /* Brief wait for reply so robot-wm processes command before close */
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            if (ok && poll(&pfd, 1, 250) > 0) {
                char tmp[512];
                ssize_t r = recv(fd, tmp, sizeof(tmp), 0);
                (void)r;
            }
            close(fd);
        }
    }

    free(line);
    return ok;
}

bool bridge_wm_send_json(bridge_ctx_t *ctx, const char *json_cmd) {
    return wm_send_json_internal(ctx, json_cmd, true);
}

bool bridge_wm_send_json_persistent(bridge_ctx_t *ctx, const char *json_cmd) {
    /* Wait briefly if wm_thread is still completing initial connect */
    for (int i = 0; i < 10; i++) {
        if (wm_send_json_internal(ctx, json_cmd, false)) return true;
        if (ctx->stop_requested) break;
        usleep(50000);
    }
    return false;
}

static void parse_wm_fold_fields(const char *line, bridge_fold_state_t *st) {
    bool folded = st->folded;
    if (json_get_bool(line, "folded", &folded)) {
        st->folded = folded;
        st->hinge_angle = folded ? 0.0 : 180.0;
        st->known = true;
    }
    char out_name[32] = {0};
    if (json_get_string(line, "active_output", out_name, sizeof(out_name)) && out_name[0]) {
        snprintf(st->active_output, sizeof(st->active_output), "%s", out_name);
    }
    int v = 0;
    if (json_get_int(line, "width", &v) && v > 0) st->width = v;
    if (json_get_int(line, "height", &v) && v > 0) st->height = v;
    if (json_get_int(line, "refresh_mhz", &v) && v > 0) st->refresh_mhz = v;

    const char *cutout = json_obj_find_val(line, "cutout");
    if (cutout && *cutout == '{') {
        int cx = 0, cy = 0, cw = 0, ch = 0;
        if (json_get_int(cutout, "x", &cx)) st->cutout_x = cx;
        if (json_get_int(cutout, "y", &cy)) st->cutout_y = cy;
        if (json_get_int(cutout, "w", &cw)) st->cutout_w = cw;
        if (json_get_int(cutout, "h", &ch)) st->cutout_h = ch;
    }
}

static bool valid_power_mode(const char *m) {
    return m && (strcmp(m, "on") == 0 || strcmp(m, "doze") == 0 || strcmp(m, "off") == 0);
}

static void sync_dpms_from_panel_power(bridge_fold_state_t *st) {
    bool inner_active = (strcmp(st->inner_power, "off") != 0);
    bool outer_active = (strcmp(st->outer_power, "off") != 0);
    if (inner_active && !outer_active) {
        snprintf(st->active_output, sizeof(st->active_output), "DSI-2");
        snprintf(st->dpms_mode, sizeof(st->dpms_mode), "%s", st->inner_power);
        st->dpms_on = true;
    } else if (outer_active && !inner_active) {
        snprintf(st->active_output, sizeof(st->active_output), "DSI-1");
        snprintf(st->dpms_mode, sizeof(st->dpms_mode), "%s", st->outer_power);
        st->dpms_on = true;
    } else if (!inner_active && !outer_active) {
        snprintf(st->dpms_mode, sizeof(st->dpms_mode), "off");
        st->dpms_on = false;
    }
}

static void handle_wm_line(bridge_ctx_t *ctx, const char *line) {
    if (!line || line[0] != '{') return;

    char ev[64] = {0};
    char cmd[64] = {0};
    bool has_ev = json_get_string(line, "event", ev, sizeof(ev));
    bool has_cmd = json_get_string(line, "cmd", cmd, sizeof(cmd));

    if (has_cmd && strcmp(cmd, "get_state") == 0) {
        char ctrl[16] = {0}, ip[16] = {0}, op[16] = {0}, dm[16] = {0};
        bool dm_on = true;
        bool has_ctrl = json_get_string(line, "display_control", ctrl, sizeof(ctrl));
        bool has_ip = json_get_string(line, "inner_power", ip, sizeof(ip));
        bool has_op = json_get_string(line, "outer_power", op, sizeof(op));
        bool has_dm = json_get_string(line, "dpms_mode", dm, sizeof(dm));
        bool has_dmon = json_get_bool(line, "dpms_on", &dm_on);

        pthread_mutex_lock(&ctx->fold_lock);
        if (has_ctrl && (strcmp(ctrl, "android") == 0 || strcmp(ctrl, "local") == 0)) {
            snprintf(ctx->fold.display_control, sizeof(ctx->fold.display_control), "%s", ctrl);
        }
        if (has_ip && valid_power_mode(ip)) {
            snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "%s", ip);
        }
        if (has_op && valid_power_mode(op)) {
            snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "%s", op);
        }
        if (has_dm && valid_power_mode(dm)) {
            snprintf(ctx->fold.dpms_mode, sizeof(ctx->fold.dpms_mode), "%s", dm);
        }
        if (has_dmon) ctx->fold.dpms_on = dm_on;
        pthread_mutex_unlock(&ctx->fold_lock);
        return;
    }

    if (has_cmd && strcmp(cmd, "set_display_control") == 0) {
        char mode[16] = {0};
        if (json_get_string(line, "mode", mode, sizeof(mode)) &&
            (strcmp(mode, "android") == 0 || strcmp(mode, "local") == 0)) {
            pthread_mutex_lock(&ctx->fold_lock);
            snprintf(ctx->fold.display_control, sizeof(ctx->fold.display_control), "%s", mode);
            if (strcmp(mode, "local") == 0) ctx->display_control_owner = 0;
            pthread_mutex_unlock(&ctx->fold_lock);
        }
        return;
    }

    if (has_cmd && strcmp(cmd, "display_power") == 0) {
        char ip[16] = {0}, op[16] = {0};
        bool has_ip = json_get_string(line, "inner", ip, sizeof(ip));
        bool has_op = json_get_string(line, "outer", op, sizeof(op));
        if (has_ip || has_op) {
            pthread_mutex_lock(&ctx->fold_lock);
            if (has_ip && valid_power_mode(ip)) snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "%s", ip);
            if (has_op && valid_power_mode(op)) snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "%s", op);
            sync_dpms_from_panel_power(&ctx->fold);
            pthread_mutex_unlock(&ctx->fold_lock);
        }
        return;
    }

    if ((has_ev && strcmp(ev, "fold_changed") == 0) ||
        (has_cmd && strcmp(cmd, "get_fold_state") == 0)) {
        bridge_fold_state_t snap;
        pthread_mutex_lock(&ctx->fold_lock);
        parse_wm_fold_fields(line, &ctx->fold);
        if (strcmp(ctx->fold.display_control, "local") == 0) {
            const char *active_mode = ctx->fold.dpms_on
                ? (ctx->fold.dpms_mode[0] ? ctx->fold.dpms_mode : "on") : "off";
            if (strcmp(ctx->fold.active_output, "DSI-1") == 0) {
                snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "%s", active_mode);
                snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "off");
            } else {
                snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "%s", active_mode);
                snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "off");
            }
        }
        snap = ctx->fold;
        pthread_mutex_unlock(&ctx->fold_lock);

        if (has_ev) {
            char *ev_json = bridge_fold_event_json(&snap, true, 0);
            bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_FOLD, ev_json);
            bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_FOLD, ev_json);
            free(ev_json);
        }
        bridge_hal_notify_sensor_change(ctx);
        return;
    }

    if (has_ev && strcmp(ev, "display_power_changed") == 0) {
        int disp_id = -1;
        char disp_name[16] = {0}, out_name[32] = {0}, mode[16] = "off";
        char inner_m[16] = {0}, outer_m[16] = {0}, reason[32] = "ipc";
        bool has_id = json_get_int(line, "id", &disp_id);
        json_get_string(line, "display", disp_name, sizeof(disp_name));
        json_get_string(line, "output", out_name, sizeof(out_name));
        json_get_string(line, "mode", mode, sizeof(mode));
        bool has_inner = json_get_string(line, "inner", inner_m, sizeof(inner_m));
        bool has_outer = json_get_string(line, "outer", outer_m, sizeof(outer_m));
        json_get_string(line, "reason", reason, sizeof(reason));

        if (!has_id) {
            disp_id = (strcmp(disp_name, "outer") == 0 || strcmp(out_name, "DSI-1") == 0)
                ? BRIDGE_DISPLAY_OUTER : BRIDGE_DISPLAY_INNER;
        }
        if (!disp_name[0]) snprintf(disp_name, sizeof(disp_name), "%s", disp_id == BRIDGE_DISPLAY_OUTER ? "outer" : "inner");
        if (!out_name[0]) snprintf(out_name, sizeof(out_name), "%s", disp_id == BRIDGE_DISPLAY_OUTER ? "DSI-1" : "DSI-2");

        bridge_fold_state_t snap;
        pthread_mutex_lock(&ctx->fold_lock);
        if (has_inner && valid_power_mode(inner_m)) {
            snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "%s", inner_m);
        } else if (disp_id == BRIDGE_DISPLAY_INNER && valid_power_mode(mode)) {
            snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "%s", mode);
        }
        if (has_outer && valid_power_mode(outer_m)) {
            snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "%s", outer_m);
        } else if (disp_id == BRIDGE_DISPLAY_OUTER && valid_power_mode(mode)) {
            snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "%s", mode);
        }
        sync_dpms_from_panel_power(&ctx->fold);
        snap = ctx->fold;
        pthread_mutex_unlock(&ctx->fold_lock);

        sbuf_t sb;
        sbuf_init(&sb, 256);
        sbuf_printf(&sb, "{\"event\":\"display_power_changed\",\"id\":%d,\"display\":", disp_id);
        sbuf_append_json_str(&sb, disp_name);
        sbuf_append(&sb, ",\"output\":");
        sbuf_append_json_str(&sb, out_name);
        sbuf_append(&sb, ",\"mode\":");
        sbuf_append_json_str(&sb, valid_power_mode(mode) ? mode : "off");
        sbuf_append(&sb, ",\"inner\":");
        sbuf_append_json_str(&sb, snap.inner_power);
        sbuf_append(&sb, ",\"outer\":");
        sbuf_append_json_str(&sb, snap.outer_power);
        sbuf_append(&sb, ",\"reason\":");
        sbuf_append_json_str(&sb, reason);
        sbuf_append_char(&sb, '}');
        bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_DPMS, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (has_ev && strcmp(ev, "dpms_changed") == 0) {
        char mode[16] = "on";
        char reason[32] = "ipc";
        bool on = true;
        json_get_string(line, "mode", mode, sizeof(mode));
        json_get_string(line, "reason", reason, sizeof(reason));
        if (!json_get_bool(line, "on", &on)) {
            on = (strcmp(mode, "off") != 0);
        }

        bridge_fold_state_t snap;
        pthread_mutex_lock(&ctx->fold_lock);
        snprintf(ctx->fold.dpms_mode, sizeof(ctx->fold.dpms_mode), "%s", mode);
        ctx->fold.dpms_on = on;
        if (!on) {
            snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "off");
            snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "off");
        } else if (strcmp(ctx->fold.display_control, "local") == 0) {
            if (strcmp(ctx->fold.active_output, "DSI-1") == 0) {
                snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "%s", mode);
                snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "off");
            } else {
                snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "%s", mode);
                snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "off");
            }
        }
        snap = ctx->fold;
        pthread_mutex_unlock(&ctx->fold_lock);

        char *ev_json = bridge_dpms_event_json(&snap, reason);
        bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_DPMS, ev_json);
        free(ev_json);
        return;
    }

    if (has_ev && strcmp(ev, "hw_key") == 0) {
        char key[32] = {0};
        char action[32] = {0};
        int keycode = 0;
        int64_t ts_ms = 0;
        json_get_string(line, "key", key, sizeof(key));
        json_get_string(line, "action", action, sizeof(action));
        json_get_int(line, "keycode", &keycode);
        json_get_int64(line, "timestamp_ms", &ts_ms);

        sbuf_t sb;
        sbuf_init(&sb, 192);
        sbuf_append(&sb, "{\"event\":\"hw_key\",\"key\":");
        sbuf_append_json_str(&sb, key);
        sbuf_append(&sb, ",\"action\":");
        sbuf_append_json_str(&sb, action);
        sbuf_printf(&sb, ",\"keycode\":%d,\"timestampMs\":%lld}", keycode, (long long)ts_ms);
        bridge_broadcast(ctx, BRIDGE_SOCK_SYS, TOPIC_HW_KEY, sb.data);
        sbuf_free(&sb);
    }
}

static void *wm_thread_main(void *arg) {
    bridge_ctx_t *ctx = arg;
    char *buf = malloc(BRIDGE_MAX_LINE);
    if (!buf) return NULL;

    while (!ctx->stop_requested) {
        int fd = connect_wm_socket(ctx->wm_socket_path);
        if (fd < 0) {
            for (int i = 0; i < 10 && !ctx->stop_requested; i++) {
                usleep(50000);
            }
            continue;
        }

        pthread_mutex_lock(&ctx->wm_write_lock);
        ctx->wm_fd = fd;
        const char *init_cmds = "{\"cmd\":\"subscribe\",\"format\":\"json\"}\n"
                                "{\"cmd\":\"get_fold_state\"}\n"
                                "{\"cmd\":\"get_state\"}\n";
        send_all_nosig(fd, init_cmds, strlen(init_cmds));
        pthread_mutex_unlock(&ctx->wm_write_lock);

        size_t len = 0;
        while (!ctx->stop_requested) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, 250);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pr == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (!(pfd.revents & POLLIN)) continue;

            if (len + 1 >= BRIDGE_MAX_LINE) {
                len = 0;
            }
            ssize_t n = recv(fd, buf + len, BRIDGE_MAX_LINE - 1 - len, 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            len += (size_t)n;
            buf[len] = '\0';

            char *start = buf;
            char *nl = NULL;
            while ((nl = strchr(start, '\n')) != NULL) {
                *nl = '\0';
                if (nl > start && nl[-1] == '\r') nl[-1] = '\0';
                handle_wm_line(ctx, start);
                start = nl + 1;
            }
            size_t rem = len - (size_t)(start - buf);
            if (rem > 0 && start != buf) {
                memmove(buf, start, rem);
            }
            len = rem;
            buf[len] = '\0';
        }

        pthread_mutex_lock(&ctx->wm_write_lock);
        ctx->wm_fd = -1;
        pthread_mutex_unlock(&ctx->wm_write_lock);
        close(fd);
    }

    free(buf);
    return NULL;
}

bool bridge_dbus_start(bridge_ctx_t *ctx) {
    if (!ctx) return false;
    ctx->ev_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ctx->wm_fd = -1;

    /* Default unfolded blanc geometry until robot-wm reports live Hall state */
    pthread_mutex_lock(&ctx->fold_lock);
    ctx->fold.known = false;
    ctx->fold.folded = false;
    ctx->fold.hinge_angle = 180.0;
    snprintf(ctx->fold.active_output, sizeof(ctx->fold.active_output), "DSI-2");
    ctx->fold.width = 2232;
    ctx->fold.height = 2484;
    ctx->fold.refresh_mhz = 120000;
    ctx->fold.cutout_x = 2080;
    ctx->fold.cutout_y = 0;
    ctx->fold.cutout_w = 152;
    ctx->fold.cutout_h = 116;
    snprintf(ctx->fold.dpms_mode, sizeof(ctx->fold.dpms_mode), "on");
    ctx->fold.dpms_on = true;
    snprintf(ctx->fold.display_control, sizeof(ctx->fold.display_control), "local");
    snprintf(ctx->fold.inner_power, sizeof(ctx->fold.inner_power), "on");
    snprintf(ctx->fold.outer_power, sizeof(ctx->fold.outer_power), "off");
    ctx->display_control_owner = 0;
    pthread_mutex_unlock(&ctx->fold_lock);

    if (sd_bus_open_system(&ctx->sys_bus) < 0) ctx->sys_bus = NULL;
    ctx->user_bus = open_user_bus_fallback();

    if (pthread_create(&ctx->ev_thread, NULL, ev_thread_main, ctx) == 0) {
        ctx->ev_running = true;
    }
    if (pthread_create(&ctx->wm_thread, NULL, wm_thread_main, ctx) == 0) {
        ctx->wm_running = true;
    }
    return true;
}

void bridge_dbus_stop(bridge_ctx_t *ctx) {
    if (!ctx) return;

    if (ctx->ev_running) {
        if (ctx->ev_wake_fd >= 0) {
            uint64_t one = 1;
            ssize_t w = write(ctx->ev_wake_fd, &one, sizeof(one));
            (void)w;
        }
        pthread_join(ctx->ev_thread, NULL);
        ctx->ev_running = false;
    }

    if (ctx->wm_running) {
        pthread_mutex_lock(&ctx->wm_write_lock);
        if (ctx->wm_fd >= 0) {
            shutdown(ctx->wm_fd, SHUT_RDWR);
        }
        pthread_mutex_unlock(&ctx->wm_write_lock);
        pthread_join(ctx->wm_thread, NULL);
        ctx->wm_running = false;
    }

    pthread_mutex_lock(&ctx->sys_bus_lock);
    if (ctx->sys_bus) {
        sd_bus_flush_close_unref(ctx->sys_bus);
        ctx->sys_bus = NULL;
    }
    pthread_mutex_unlock(&ctx->sys_bus_lock);

    pthread_mutex_lock(&ctx->user_bus_lock);
    if (ctx->user_bus) {
        sd_bus_flush_close_unref(ctx->user_bus);
        ctx->user_bus = NULL;
    }
    pthread_mutex_unlock(&ctx->user_bus_lock);

    if (ctx->ev_wake_fd >= 0) {
        close(ctx->ev_wake_fd);
        ctx->ev_wake_fd = -1;
    }
}
