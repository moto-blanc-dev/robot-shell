#include "bridge.h"

#include <ctype.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FP_SVC      "net.reactivated.Fprint"
#define FP_MGR_PATH "/net/reactivated/Fprint/Manager"
#define FP_MGR_IF   "net.reactivated.Fprint.Manager"
#define FP_DEV_IF   "net.reactivated.Fprint.Device"

static const char *resolve_auth_user(const char *username, char *buf, size_t buf_sz) {
    if (username && username[0]) {
        for (const char *p = username; *p; p++) {
            if (!(isalnum((unsigned char)*p) || *p == '_' || *p == '-' || *p == '.')) {
                return NULL;
            }
        }
        snprintf(buf, buf_sz, "%s", username);
        return buf;
    }
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_name && pw->pw_name[0]) {
        snprintf(buf, buf_sz, "%s", pw->pw_name);
        return buf;
    }
    snprintf(buf, buf_sz, "hcg");
    return buf;
}

/* =========================================================================
 * Linux PAM Password Authentication (password-only stack, zero fprintd hang)
 * ========================================================================= */
typedef struct pam_auth_data {
    const char *password;
} pam_auth_data_t;

static int pam_auth_conv(int num_msg, const struct pam_message **msg,
                         struct pam_response **resp, void *appdata_ptr) {
    if (num_msg <= 0 || num_msg > PAM_MAX_NUM_MSG || !msg || !resp) {
        return PAM_CONV_ERR;
    }
    pam_auth_data_t *ad = appdata_ptr;
    struct pam_response *r = calloc((size_t)num_msg, sizeof(*r));
    if (!r) return PAM_BUF_ERR;

    for (int i = 0; i < num_msg; i++) {
        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
        case PAM_PROMPT_ECHO_ON:
            r[i].resp = strdup(ad && ad->password ? ad->password : "");
            if (!r[i].resp) {
                for (int j = 0; j < i; j++) {
                    if (r[j].resp) {
                        explicit_bzero(r[j].resp, strlen(r[j].resp));
                        free(r[j].resp);
                    }
                }
                free(r);
                return PAM_BUF_ERR;
            }
            break;
        default:
            r[i].resp = NULL;
            break;
        }
    }

    *resp = r;
    return PAM_SUCCESS;
}

static const char *pick_pam_password_service(void) {
    if (access("/etc/pam.d/robot-shell-password", R_OK) == 0) {
        return "robot-shell-password";
    }
    if (access("/etc/pam.d/system-auth", R_OK) == 0) {
        return "system-auth";
    }
    return "login";
}

static bool pam_authenticate_user(bridge_ctx_t *ctx, const char *username, const char *password) {
    if (!password) return false;
    char ubuf[64];
    const char *user = resolve_auth_user(username, ubuf, sizeof(ubuf));
    if (!user) return false;

    size_t pw_len = strlen(password);
    char *pw_copy = malloc(pw_len + 1);
    if (!pw_copy) return false;
    memcpy(pw_copy, password, pw_len + 1);

    pam_auth_data_t ad = { .password = pw_copy };
    struct pam_conv conv = { .conv = pam_auth_conv, .appdata_ptr = &ad };
    pam_handle_t *pamh = NULL;

    const char *svc = pick_pam_password_service();
    bool ok = false;
    if (ctx) pthread_mutex_lock(&ctx->pam_lock);
    int rc = pam_start(svc, user, &conv, &pamh);
    if (rc == PAM_SUCCESS && pamh) {
        rc = pam_authenticate(pamh, PAM_DISALLOW_NULL_AUTHTOK);
        if (rc == PAM_SUCCESS) {
            rc = pam_acct_mgmt(pamh, 0);
            if (rc == PAM_SUCCESS || rc == PAM_NEW_AUTHTOK_REQD) {
                ok = true;
            }
        }
        pam_end(pamh, rc);
    }
    if (ctx) pthread_mutex_unlock(&ctx->pam_lock);

    fprintf(stderr, "[robot-linux-bridge] pam_authenticate service=%s user=%s -> %s (rc=%d)\n",
            svc, user, ok ? "ok" : "denied", rc);

    explicit_bzero(pw_copy, pw_len);
    free(pw_copy);
    return ok;
}

typedef struct pam_chpass_data {
    const char *old_pw;
    const char *new_pw;
    int prompt_index;
} pam_chpass_data_t;

static int pam_chpass_conv(int num_msg, const struct pam_message **msg,
                           struct pam_response **resp, void *appdata_ptr) {
    if (num_msg <= 0 || num_msg > PAM_MAX_NUM_MSG || !msg || !resp) {
        return PAM_CONV_ERR;
    }
    pam_chpass_data_t *cd = appdata_ptr;
    struct pam_response *r = calloc((size_t)num_msg, sizeof(*r));
    if (!r) return PAM_BUF_ERR;

    for (int i = 0; i < num_msg; i++) {
        if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF || msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
            const char *mtxt = msg[i]->msg ? msg[i]->msg : "";
            bool is_old = false;
            if (strcasestr(mtxt, "current") || strcasestr(mtxt, "old")) {
                is_old = true;
            } else if (strcasestr(mtxt, "new") || strcasestr(mtxt, "retype") || strcasestr(mtxt, "confirm")) {
                is_old = false;
            } else {
                is_old = (cd->prompt_index == 0);
            }
            cd->prompt_index++;
            const char *ans = is_old ? (cd->old_pw ? cd->old_pw : "") : (cd->new_pw ? cd->new_pw : "");
            r[i].resp = strdup(ans);
            if (!r[i].resp) {
                for (int j = 0; j < i; j++) {
                    if (r[j].resp) {
                        explicit_bzero(r[j].resp, strlen(r[j].resp));
                        free(r[j].resp);
                    }
                }
                free(r);
                return PAM_BUF_ERR;
            }
        }
    }

    *resp = r;
    return PAM_SUCCESS;
}

static bool pam_change_user_password(bridge_ctx_t *ctx, const char *username, const char *old_pw, const char *new_pw) {
    if (!old_pw || !new_pw || !new_pw[0]) return false;
    char ubuf[64];
    const char *user = resolve_auth_user(username, ubuf, sizeof(ubuf));
    if (!user) return false;

    size_t old_len = strlen(old_pw);
    size_t new_len = strlen(new_pw);
    char *old_copy = malloc(old_len + 1);
    char *new_copy = malloc(new_len + 1);
    if (!old_copy || !new_copy) {
        free(old_copy);
        free(new_copy);
        return false;
    }
    memcpy(old_copy, old_pw, old_len + 1);
    memcpy(new_copy, new_pw, new_len + 1);

    pam_chpass_data_t cd = { .old_pw = old_copy, .new_pw = new_copy, .prompt_index = 0 };
    struct pam_conv conv = { .conv = pam_chpass_conv, .appdata_ptr = &cd };
    pam_handle_t *pamh = NULL;

    const char *svc = access("/etc/pam.d/passwd", R_OK) == 0 ? "passwd" : pick_pam_password_service();
    bool ok = false;
    if (ctx) pthread_mutex_lock(&ctx->pam_lock);
    int rc = pam_start(svc, user, &conv, &pamh);
    if (rc == PAM_SUCCESS && pamh) {
        rc = pam_chauthtok(pamh, 0);
        ok = (rc == PAM_SUCCESS);
        pam_end(pamh, rc);
    }
    if (ctx) pthread_mutex_unlock(&ctx->pam_lock);

    fprintf(stderr, "[robot-linux-bridge] pam_change_password user=%s -> %s (rc=%d)\n",
            user, ok ? "ok" : "failed", rc);

    explicit_bzero(old_copy, old_len);
    explicit_bzero(new_copy, new_len);
    free(old_copy);
    free(new_copy);
    return ok;
}

/* =========================================================================
 * Goodix Fingerprint (net.reactivated.Fprint on system D-Bus)
 * ========================================================================= */
static void fp_set_err(char *out_err, size_t out_err_sz, const char *msg) {
    if (out_err && out_err_sz > 0) {
        snprintf(out_err, out_err_sz, "%s", msg ? msg : "error");
    }
}

static const char *fp_classify_dbus_error(const sd_bus_error *err, const char *fallback) {
    if (err && err->name) {
        if (strstr(err->name, "NoEnrolledPrints")) return "no_enrolled_prints";
        if (strstr(err->name, "NoSuchDevice")) return "no_device";
        if (strstr(err->name, "AlreadyInUse")) return "busy";
        if (strstr(err->name, "ClaimDevice")) return "busy";
        if (strstr(err->name, "PermissionDenied")) return "permission_denied";
        if (strstr(err->name, "InvalidFingername")) return "invalid_finger";
        if (strstr(err->name, "ServiceUnknown") || strstr(err->name, "NameHasNoOwner")) {
            return "no_device";
        }
    }
    return fallback;
}

static bool fp_get_default_device(sd_bus *bus, char *out_path, size_t out_sz) {
    out_path[0] = '\0';
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = false;
    if (sd_bus_call_method(bus, FP_SVC, FP_MGR_PATH, FP_MGR_IF, "GetDefaultDevice",
                           &err, &reply, "") >= 0 && reply) {
        const char *p = NULL;
        if (sd_bus_message_read(reply, "o", &p) >= 0 && p && p[0]) {
            snprintf(out_path, out_sz, "%s", p);
            ok = true;
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return ok;
}

static uint64_t fp_stop_timeout_usec(const bridge_ctx_t *ctx) {
    return (ctx && ctx->stop_requested) ? 500000ULL : 5000000ULL;
}

static int fp_bus_call_empty(sd_bus *bus, const char *path, const char *member,
                             bool no_auto_start, uint64_t timeout_usec,
                             sd_bus_error *ret_err) {
    sd_bus_message *m = NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_call(bus, &m, FP_SVC, path, FP_DEV_IF, member);
    if (r < 0) return r;
    if (no_auto_start) {
        (void)sd_bus_message_set_auto_start(m, 0);
    }
    r = sd_bus_call(bus, m, timeout_usec, ret_err, &reply);
    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    return r;
}

static void fp_ev_verify_stop_internal(bridge_ctx_t *ctx, uint64_t session_seq, bool release_claim);

static void emit_fp_event(bridge_ctx_t *ctx, uint64_t owner_client_id, uint64_t session_seq,
                          const char *state, const char *msg, int pct,
                          int done_steps, int total_stages, int remaining,
                          const char *finger) {
    sbuf_t sb;
    sbuf_init(&sb, 256);
    sbuf_append(&sb, "{\"event\":\"fp_status\",\"state\":");
    sbuf_append_json_str(&sb, state ? state : "error");
    sbuf_append(&sb, ",\"message\":");
    sbuf_append_json_str(&sb, msg ? msg : "");
    sbuf_printf(&sb, ",\"percent\":%d", pct);
    if (session_seq != 0) {
        sbuf_printf(&sb, ",\"sessionSeq\":%llu", (unsigned long long)session_seq);
    }
    if (total_stages > 0 && done_steps >= 0 && remaining >= 0) {
        sbuf_printf(&sb, ",\"doneSteps\":%d,\"totalStages\":%d,\"remaining\":%d",
                    done_steps, total_stages, remaining);
    }
    if (finger && finger[0] && strcmp(finger, "any") != 0) {
        sbuf_append(&sb, ",\"finger\":");
        sbuf_append_json_str(&sb, finger);
    }
    sbuf_append_char(&sb, '}');

    if (owner_client_id != 0) {
        bridge_send_to_client_id(ctx, owner_client_id, sb.data);
    }
    /* Also deliver to any other auth.sock clients explicitly subscribed to TOPIC_AUTH */
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->active && !cl->closed && cl->kind == BRIDGE_SOCK_AUTH &&
            (cl->topics & TOPIC_AUTH) && cl->client_id != owner_client_id) {
            bridge_client_send_line(cl, sb.data);
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);
    sbuf_free(&sb);
}

static int on_fp_verify_finger_selected(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *finger = NULL;
    if (sd_bus_message_read(m, "s", &finger) < 0 || !finger) return 0;

    if (finger[0] && strcmp(finger, "any") != 0) {
        snprintf(ctx->fp_selected_finger, sizeof(ctx->fp_selected_finger), "%s", finger);
    } else {
        ctx->fp_selected_finger[0] = '\0';
    }
    return 0;
}

static int on_fp_verify_status(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *result = NULL;
    int done = 0;
    if (sd_bus_message_read(m, "sb", &result, &done) < 0 || !result) return 0;

    const char *state = "verify_retry";
    if (strcmp(result, "verify-match") == 0) {
        state = "verify_match";
    } else if (strcmp(result, "verify-no-match") == 0) {
        state = "verify_no_match";
    } else if (strcmp(result, "verify-retry-scan") == 0 ||
               strcmp(result, "verify-swipe-too-short") == 0 ||
               strcmp(result, "verify-too-fast") == 0 ||
               strcmp(result, "verify-finger-not-centered") == 0 ||
               strcmp(result, "verify-remove-and-retry") == 0) {
        state = "verify_retry";
    } else if (done || strstr(result, "error") || strstr(result, "failed") ||
               strcmp(result, "verify-disconnected") == 0) {
        state = "error";
    }

    uint64_t owner = ctx->fp_owner_client_id;
    uint64_t seq = ctx->fp_session_seq;
    char finger_copy[64];
    memcpy(finger_copy, ctx->fp_selected_finger, sizeof(finger_copy));

    bool is_match = (strcmp(state, "verify_match") == 0);
    bool is_no_match = (strcmp(state, "verify_no_match") == 0);
    int pct = is_match ? 100 : 0;

    /* Emit fp_status BEFORE VerifyStop/Release so Android immediately starts
     * PowerManager.wakeUp() + Keyguard dismissal in parallel with fprintd
     * cleanup/QTEE TA teardown (display_power_set runs on its own sys.sock thread). */
    emit_fp_event(ctx, owner, seq, state, result, pct, -1, -1, -1,
                  finger_copy[0] ? finger_copy : NULL);

    if (done) {
        /* Call VerifyStop so fprintd completes check_local_storage() and clears
         * ACTION_VERIFY -> ACTION_NONE. Keep the device claimed across
         * verify_no_match retries so libgoodix_qtee does not unload+reload the
         * 9.1 MiB QTEE TA on every miss; release immediately on match/error. */
        fp_ev_verify_stop_internal(ctx, 0, !is_no_match);
    }
    return 0;
}

static int on_fp_enroll_status(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *result = NULL;
    int done = 0;
    if (sd_bus_message_read(m, "sb", &result, &done) < 0 || !result) return 0;

    int total_stages = ctx->fp_enroll_stages > 0 ? ctx->fp_enroll_stages : 8;
    const char *state = "enroll_retry";

    if (strcmp(result, "enroll-completed") == 0) {
        state = "enroll_completed";
        ctx->fp_enroll_done = total_stages;
    } else if (strcmp(result, "enroll-stage-passed") == 0) {
        state = "enroll_stage";
        ctx->fp_enroll_done++;
    } else if (strcmp(result, "enroll-retry-scan") == 0 ||
               strcmp(result, "enroll-swipe-too-short") == 0 ||
               strcmp(result, "enroll-too-fast") == 0 ||
               strcmp(result, "enroll-finger-not-centered") == 0 ||
               strcmp(result, "enroll-remove-and-retry") == 0) {
        state = "enroll_retry";
    } else if (strcmp(result, "enroll-duplicate") == 0) {
        state = "enroll_duplicate";
    } else if (strcmp(result, "enroll-data-full") == 0) {
        state = "enroll_no_space";
    } else if (done || strstr(result, "failed") || strstr(result, "error") ||
               strstr(result, "disconnected")) {
        state = "error";
    } else {
        state = "enroll_retry";
    }

    int done_steps = ctx->fp_enroll_done;
    int remaining = total_stages - done_steps;
    if (remaining < 0) remaining = 0;
    if (!done && remaining < 1) remaining = 1;

    int pct;
    if (strcmp(state, "enroll_completed") == 0) {
        done_steps = total_stages;
        remaining = 0;
        pct = 100;
    } else {
        pct = (done_steps * 100) / total_stages;
        if (pct > 99) pct = 99;
        if (pct < 0) pct = 0;
    }

    uint64_t owner = ctx->fp_owner_client_id;
    uint64_t seq = ctx->fp_session_seq;

    if (done) {
        /* Call EnrollStop before Release so fprintd clears ACTION_ENROLL cleanly. */
        bridge_fp_ev_enroll_stop(ctx, 0);
    }

    emit_fp_event(ctx, owner, seq, state, result, pct,
                  done_steps, total_stages, remaining, NULL);
    return 0;
}

bool bridge_fp_ev_verify_start(bridge_ctx_t *ctx, uint64_t client_id, int64_t req_id,
                               const char *username, const char *finger,
                               uint64_t *out_session_seq,
                               char *out_err, size_t out_err_sz) {
    if (out_session_seq) *out_session_seq = 0;
    if (!ctx || !ctx->ev_sys_bus) {
        fp_set_err(out_err, out_err_sz, "no_device");
        return false;
    }

    char ubuf[64];
    const char *user = resolve_auth_user(username, ubuf, sizeof(ubuf));
    if (!user) {
        fp_set_err(out_err, out_err_sz, "invalid_user");
        return false;
    }

    bool reuse_claim = (ctx->fp_claimed && !ctx->fp_enrolling && !ctx->fp_verifying &&
                        ctx->fp_device_path[0] != '\0' &&
                        client_id != 0 && ctx->fp_owner_client_id == client_id &&
                        strcmp(ctx->fp_claimed_user, user) == 0);

    const char *f = (finger && finger[0]) ? finger : "any";
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!reuse_claim) {
            bridge_fp_ev_cleanup(ctx);

            if (!fp_get_default_device(ctx->ev_sys_bus, ctx->fp_device_path,
                                       sizeof(ctx->fp_device_path))) {
                fp_set_err(out_err, out_err_sz, "no_device");
                return false;
            }

            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            if (sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, ctx->fp_device_path, FP_DEV_IF,
                                   "Claim", &err, &reply, "s", user) < 0) {
                fp_set_err(out_err, out_err_sz,
                           fp_classify_dbus_error(&err, "fprintd_claim_failed"));
                sd_bus_error_free(&err);
                reply = sd_bus_message_unref(reply);
                return false;
            }
            reply = sd_bus_message_unref(reply);
            sd_bus_error_free(&err);
            ctx->fp_claimed = true;
            ctx->fp_owner_client_id = client_id;
            snprintf(ctx->fp_claimed_user, sizeof(ctx->fp_claimed_user), "%s", user);
        }

        if (++ctx->fp_session_seq == 0) ctx->fp_session_seq = 1;

        if (strcmp(f, "any") != 0) {
            snprintf(ctx->fp_selected_finger, sizeof(ctx->fp_selected_finger), "%s", f);
        } else {
            ctx->fp_selected_finger[0] = '\0';
        }

        ctx->fp_verify_finger_slot = sd_bus_slot_unref(ctx->fp_verify_finger_slot);
        ctx->fp_verify_slot = sd_bus_slot_unref(ctx->fp_verify_slot);

        char rule[512];
        snprintf(rule, sizeof(rule),
                 "type='signal',interface='" FP_DEV_IF "',member='VerifyFingerSelected',path='%s'",
                 ctx->fp_device_path);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->fp_verify_finger_slot, rule,
                         on_fp_verify_finger_selected, ctx);

        snprintf(rule, sizeof(rule),
                 "type='signal',interface='" FP_DEV_IF "',member='VerifyStatus',path='%s'",
                 ctx->fp_device_path);
        sd_bus_add_match(ctx->ev_sys_bus, &ctx->fp_verify_slot, rule, on_fp_verify_status, ctx);

        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_message *reply = NULL;
        if (sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, ctx->fp_device_path, FP_DEV_IF,
                               "VerifyStart", &err, &reply, "s", f) < 0) {
            bool stale_claim = reuse_claim && err.name &&
                (strstr(err.name, "ClaimDevice") || strstr(err.name, "UnknownObject") ||
                 strstr(err.name, "ServiceUnknown") || strstr(err.name, "NameHasNoOwner"));
            if (stale_claim && attempt == 0) {
                sd_bus_error_free(&err);
                reply = sd_bus_message_unref(reply);
                ctx->fp_verify_slot = sd_bus_slot_unref(ctx->fp_verify_slot);
                ctx->fp_verify_finger_slot = sd_bus_slot_unref(ctx->fp_verify_finger_slot);
                ctx->fp_selected_finger[0] = '\0';
                ctx->fp_claimed = false;
                ctx->fp_owner_client_id = 0;
                ctx->fp_claimed_user[0] = '\0';
                ctx->fp_device_path[0] = '\0';
                reuse_claim = false;
                continue;
            }
            fp_set_err(out_err, out_err_sz,
                       fp_classify_dbus_error(&err, "fprintd_verify_start_failed"));
            sd_bus_error_free(&err);
            reply = sd_bus_message_unref(reply);
            bridge_fp_ev_cleanup(ctx);
            return false;
        }
        reply = sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        ctx->fp_verifying = true;
        if (out_session_seq) *out_session_seq = ctx->fp_session_seq;
        /* Emit ok:true directly from ev_thread BEFORE sd_bus_process() so it strictly
         * precedes every fp_status event for this sessionSeq on client's auth.sock. */
        if (client_id != 0) {
            char ok_line[128];
            snprintf(ok_line, sizeof(ok_line),
                     "{\"id\":%lld,\"ok\":true,\"sessionSeq\":%llu}",
                     (long long)req_id, (unsigned long long)ctx->fp_session_seq);
            bridge_send_to_client_id(ctx, client_id, ok_line);
        }
        return true;
    }
    return false;
}

static void fp_ev_verify_stop_internal(bridge_ctx_t *ctx, uint64_t session_seq, bool release_claim) {
    if (!ctx || !ctx->ev_sys_bus) return;
    if (session_seq != 0 && session_seq != ctx->fp_session_seq) return;

    uint64_t timeout = fp_stop_timeout_usec(ctx);
    bool was_verifying = ctx->fp_verifying;
    ctx->fp_verifying = false;
    ctx->fp_verify_slot = sd_bus_slot_unref(ctx->fp_verify_slot);
    ctx->fp_verify_finger_slot = sd_bus_slot_unref(ctx->fp_verify_finger_slot);
    ctx->fp_selected_finger[0] = '\0';

    if (was_verifying && ctx->fp_device_path[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        (void)fp_bus_call_empty(ctx->ev_sys_bus, ctx->fp_device_path, "VerifyStop",
                                true, timeout, &err);
        sd_bus_error_free(&err);
    }
    if (release_claim && ctx->fp_claimed && !ctx->fp_enrolling && ctx->fp_device_path[0]) {
        ctx->fp_claimed = false;
        ctx->fp_owner_client_id = 0;
        ctx->fp_claimed_user[0] = '\0';
        sd_bus_error err = SD_BUS_ERROR_NULL;
        (void)fp_bus_call_empty(ctx->ev_sys_bus, ctx->fp_device_path, "Release",
                                true, timeout, &err);
        sd_bus_error_free(&err);
    }
}

void bridge_fp_ev_verify_stop(bridge_ctx_t *ctx, uint64_t session_seq) {
    fp_ev_verify_stop_internal(ctx, session_seq, true);
}

bool bridge_fp_ev_enroll_start(bridge_ctx_t *ctx, uint64_t client_id, int64_t req_id,
                               const char *username, const char *finger,
                               uint64_t *out_session_seq, int *out_total_stages,
                               char *out_err, size_t out_err_sz) {
    if (out_session_seq) *out_session_seq = 0;
    if (out_total_stages) *out_total_stages = 0;
    if (!ctx || !ctx->ev_sys_bus) {
        fp_set_err(out_err, out_err_sz, "no_device");
        return false;
    }
    bridge_fp_ev_cleanup(ctx);

    if (!fp_get_default_device(ctx->ev_sys_bus, ctx->fp_device_path, sizeof(ctx->fp_device_path))) {
        fp_set_err(out_err, out_err_sz, "no_device");
        return false;
    }

    char ubuf[64];
    const char *user = resolve_auth_user(username, ubuf, sizeof(ubuf));
    if (!user) {
        fp_set_err(out_err, out_err_sz, "invalid_user");
        return false;
    }

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, ctx->fp_device_path, FP_DEV_IF,
                           "Claim", &err, &reply, "s", user) < 0) {
        fp_set_err(out_err, out_err_sz, fp_classify_dbus_error(&err, "fprintd_claim_failed"));
        sd_bus_error_free(&err);
        reply = sd_bus_message_unref(reply);
        return false;
    }
    reply = sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    ctx->fp_claimed = true;
    ctx->fp_owner_client_id = client_id;
    snprintf(ctx->fp_claimed_user, sizeof(ctx->fp_claimed_user), "%s", user);
    if (++ctx->fp_session_seq == 0) ctx->fp_session_seq = 1;

    int32_t stages = 8;
    /* fprintd uses hyphenated property names ("num-enroll-stages"), which
     * sd_bus_get_property_trivial() rejects via member_name_is_valid(); use
     * org.freedesktop.DBus.Properties.Get("ss") directly instead. */
    if (sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, ctx->fp_device_path,
                           "org.freedesktop.DBus.Properties", "Get",
                           &err, &reply, "ss", FP_DEV_IF, "num-enroll-stages") >= 0 && reply) {
        int32_t v = 0;
        if (sd_bus_message_read(reply, "v", "i", &v) >= 0 && v > 0) {
            stages = v;
        }
    }
    reply = sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    ctx->fp_enroll_stages = stages > 0 ? stages : 8;
    ctx->fp_enroll_done = 0;

    char rule[512];
    snprintf(rule, sizeof(rule),
             "type='signal',interface='" FP_DEV_IF "',member='EnrollStatus',path='%s'",
             ctx->fp_device_path);
    sd_bus_add_match(ctx->ev_sys_bus, &ctx->fp_enroll_slot, rule, on_fp_enroll_status, ctx);

    const char *f = (finger && finger[0]) ? finger : "right-index-finger";
    if (sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, ctx->fp_device_path, FP_DEV_IF,
                           "EnrollStart", &err, &reply, "s", f) < 0) {
        fp_set_err(out_err, out_err_sz, fp_classify_dbus_error(&err, "fprintd_enroll_start_failed"));
        sd_bus_error_free(&err);
        reply = sd_bus_message_unref(reply);
        bridge_fp_ev_cleanup(ctx);
        return false;
    }
    reply = sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    ctx->fp_enrolling = true;
    if (out_session_seq) *out_session_seq = ctx->fp_session_seq;
    if (out_total_stages) *out_total_stages = ctx->fp_enroll_stages;
    /* Emit ok:true directly from ev_thread BEFORE sd_bus_process() so it strictly
     * precedes every fp_status event for this sessionSeq on client's auth.sock. */
    if (client_id != 0) {
        char ok_line[160];
        snprintf(ok_line, sizeof(ok_line),
                 "{\"id\":%lld,\"ok\":true,\"sessionSeq\":%llu,\"totalStages\":%d}",
                 (long long)req_id, (unsigned long long)ctx->fp_session_seq,
                 ctx->fp_enroll_stages > 0 ? ctx->fp_enroll_stages : 8);
        bridge_send_to_client_id(ctx, client_id, ok_line);
    }
    return true;
}

void bridge_fp_ev_enroll_stop(bridge_ctx_t *ctx, uint64_t session_seq) {
    if (!ctx || !ctx->ev_sys_bus) return;
    if (session_seq != 0 && session_seq != ctx->fp_session_seq) return;

    uint64_t timeout = fp_stop_timeout_usec(ctx);
    bool was_enrolling = ctx->fp_enrolling;
    ctx->fp_enrolling = false;
    ctx->fp_enroll_slot = sd_bus_slot_unref(ctx->fp_enroll_slot);

    if (was_enrolling && ctx->fp_device_path[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        (void)fp_bus_call_empty(ctx->ev_sys_bus, ctx->fp_device_path, "EnrollStop",
                                true, timeout, &err);
        sd_bus_error_free(&err);
    }
    if (ctx->fp_claimed && !ctx->fp_verifying && ctx->fp_device_path[0]) {
        ctx->fp_claimed = false;
        ctx->fp_owner_client_id = 0;
        ctx->fp_claimed_user[0] = '\0';
        sd_bus_error err = SD_BUS_ERROR_NULL;
        (void)fp_bus_call_empty(ctx->ev_sys_bus, ctx->fp_device_path, "Release",
                                true, timeout, &err);
        sd_bus_error_free(&err);
    }
}

bool bridge_fp_ev_delete(bridge_ctx_t *ctx, const char *username, const char *finger,
                         char *out_err, size_t out_err_sz) {
    if (!ctx || !ctx->ev_sys_bus) {
        fp_set_err(out_err, out_err_sz, "no_device");
        return false;
    }
    /* Release any active verify/enroll claim held by ev_sys_bus to avoid AlreadyInUse */
    bridge_fp_ev_cleanup(ctx);

    char dev[256] = {0};
    if (!fp_get_default_device(ctx->ev_sys_bus, dev, sizeof(dev))) {
        fp_set_err(out_err, out_err_sz, "no_device");
        return false;
    }
    char ubuf[64];
    const char *user = resolve_auth_user(username, ubuf, sizeof(ubuf));
    if (!user) {
        fp_set_err(out_err, out_err_sz, "invalid_user");
        return false;
    }

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = false;
    if (sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, dev, FP_DEV_IF, "Claim", &err, &reply,
                           "s", user) < 0) {
        fp_set_err(out_err, out_err_sz, fp_classify_dbus_error(&err, "fprintd_claim_failed"));
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        return false;
    }
    sd_bus_message_unref(reply);
    reply = NULL;
    sd_bus_error_free(&err);

    int r;
    if (finger && finger[0] && strcmp(finger, "all") != 0 && strcmp(finger, "any") != 0) {
        r = sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, dev, FP_DEV_IF, "DeleteEnrolledFinger",
                               &err, &reply, "s", finger);
    } else {
        r = sd_bus_call_method(ctx->ev_sys_bus, FP_SVC, dev, FP_DEV_IF, "DeleteEnrolledFingers2",
                               &err, &reply, "");
    }
    if (r >= 0) {
        ok = true;
    } else {
        fp_set_err(out_err, out_err_sz, fp_classify_dbus_error(&err, "fprintd_delete_failed"));
    }
    sd_bus_message_unref(reply);
    reply = NULL;
    sd_bus_error_free(&err);

    (void)fp_bus_call_empty(ctx->ev_sys_bus, dev, "Release",
                            true, fp_stop_timeout_usec(ctx), &err);
    sd_bus_error_free(&err);
    return ok;
}

void bridge_fp_ev_disconnect(bridge_ctx_t *ctx, uint64_t client_id) {
    if (!ctx || client_id == 0) return;
    if (ctx->fp_owner_client_id == client_id) {
        bridge_fp_ev_cleanup(ctx);
    }
}

void bridge_fp_ev_cleanup(bridge_ctx_t *ctx) {
    bridge_fp_ev_verify_stop(ctx, 0);
    bridge_fp_ev_enroll_stop(ctx, 0);
}

void bridge_auth_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id) {
    if (!ctx || client_id == 0) return;
    bridge_polkit_on_client_disconnect(ctx, client_id);
    bridge_send_ev_cmd_ex(ctx, BRIDGE_EV_FP_DISCONNECT, client_id, 0, 0, NULL, NULL,
                          NULL, NULL, NULL, 0);
}

/* =========================================================================
 * auth.sock Command Dispatcher
 * ========================================================================= */
void bridge_auth_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                        const char *cmd, const char *req_json) {
    if (strcmp(cmd, "ping") == 0) {
        bridge_client_send_ok(c, id, "\"pong\":true,\"version\":\"" BRIDGE_VERSION "\"");
        return;
    }

    if (strcmp(cmd, "subscribe") == 0) {
        const char *topics_arr = json_obj_find_val(req_json, "topics");
        bool want_polkit = false;
        if (topics_arr && *topics_arr == '[') {
            if (json_array_contains(topics_arr, "auth") || json_array_contains(topics_arr, "fp")) {
                c->topics |= TOPIC_AUTH;
            }
            if (json_array_contains(topics_arr, "polkit")) {
                c->topics |= TOPIC_POLKIT;
                want_polkit = true;
            }
        } else {
            c->topics |= TOPIC_AUTH;
        }
        bridge_client_send_ok(c, id, NULL);
        if (want_polkit) {
            bridge_polkit_on_subscribe(ctx, c);
        }
        return;
    }

    if (bridge_polkit_handle(ctx, c, id, cmd, req_json)) {
        return;
    }

    if (strcmp(cmd, "pam_status") == 0) {
        char req_user[64] = {0}, ubuf[64] = {0};
        json_get_string(req_json, "user", req_user, sizeof(req_user));
        const char *user = resolve_auth_user(req_user, ubuf, sizeof(ubuf));
        if (!user) {
            bridge_client_send_err(c, id, "invalid username");
            return;
        }
        bool has_pw = false, locked = false;
        char *argv[] = { "passwd", "-S", (char *)user, NULL };
        char out[256] = {0};
        if (bridge_exec_capture(argv, out, sizeof(out))) {
            char u_tok[64] = {0}, st_tok[16] = {0};
            if (sscanf(out, "%63s %15s", u_tok, st_tok) == 2) {
                if (strcmp(st_tok, "P") == 0 || strcmp(st_tok, "PS") == 0) has_pw = true;
                else if (strcmp(st_tok, "L") == 0 || strcmp(st_tok, "LK") == 0) locked = true;
            }
        }
        sbuf_t sb;
        sbuf_init(&sb, 160);
        sbuf_printf(&sb, "\"hasPassword\":%s,\"locked\":%s,\"user\":",
                    has_pw ? "true" : "false", locked ? "true" : "false");
        sbuf_append_json_str(&sb, user);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "pam_authenticate") == 0) {
        char user[64] = {0};
        char pw[512] = {0};
        json_get_string(req_json, "user", user, sizeof(user));
        if (!json_get_string(req_json, "password", pw, sizeof(pw))) {
            bridge_client_send_err(c, id, "missing password");
            return;
        }
        bool auth = pam_authenticate_user(ctx, user, pw);
        explicit_bzero(pw, sizeof(pw));
        bridge_client_send_ok(c, id, auth ? "\"authenticated\":true" : "\"authenticated\":false");
        return;
    }

    if (strcmp(cmd, "pam_change_password") == 0) {
        char user[64] = {0};
        char old_pw[512] = {0};
        char new_pw[512] = {0};
        json_get_string(req_json, "user", user, sizeof(user));
        if (!json_get_string(req_json, "oldPassword", old_pw, sizeof(old_pw)) ||
            !json_get_string(req_json, "newPassword", new_pw, sizeof(new_pw))) {
            explicit_bzero(old_pw, sizeof(old_pw));
            explicit_bzero(new_pw, sizeof(new_pw));
            bridge_client_send_err(c, id, "missing oldPassword or newPassword");
            return;
        }
        bool changed = pam_change_user_password(ctx, user, old_pw, new_pw);
        explicit_bzero(old_pw, sizeof(old_pw));
        explicit_bzero(new_pw, sizeof(new_pw));
        bridge_client_send_ok(c, id, changed ? "\"changed\":true" : "\"changed\":false");
        return;
    }

    if (strcmp(cmd, "fp_list") == 0) {
        char req_user[64] = {0}, ubuf[64] = {0};
        json_get_string(req_json, "user", req_user, sizeof(req_user));
        const char *user = resolve_auth_user(req_user, ubuf, sizeof(ubuf));
        if (!user) {
            bridge_client_send_err(c, id, "invalid username");
            return;
        }
        bool avail = false;
        sbuf_t fingers;
        sbuf_init(&fingers, 128);
        sbuf_append_char(&fingers, '[');

        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            char dev[256] = {0};
            if (fp_get_default_device(bus, dev, sizeof(dev))) {
                avail = true;
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                if (sd_bus_call_method(bus, FP_SVC, dev, FP_DEV_IF, "ListEnrolledFingers",
                                       &err, &reply, "s", user) >= 0 &&
                    sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
                    const char *f = NULL;
                    bool first = true;
                    while (sd_bus_message_read_basic(reply, 's', &f) > 0) {
                        if (!first) sbuf_append_char(&fingers, ',');
                        first = false;
                        sbuf_append_json_str(&fingers, f);
                    }
                    sd_bus_message_exit_container(reply);
                }
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        sbuf_append_char(&fingers, ']');

        sbuf_t sb;
        sbuf_init(&sb, fingers.len + 64);
        sbuf_printf(&sb, "\"available\":%s,\"fingers\":%s",
                    avail ? "true" : "false", fingers.data);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        sbuf_free(&fingers);
        return;
    }

    if (strcmp(cmd, "fp_verify_start") == 0) {
        char user[64] = {0}, finger[64] = {0}, err_msg[64] = {0};
        json_get_string(req_json, "user", user, sizeof(user));
        json_get_string(req_json, "finger", finger, sizeof(finger));
        if (!bridge_send_ev_cmd_ex(ctx, BRIDGE_EV_FP_VERIFY_START, c->client_id, id, 0,
                                   user, finger, NULL, NULL, err_msg, sizeof(err_msg))) {
            bridge_client_send_err(c, id, err_msg[0] ? err_msg : "fprintd_verify_start_failed");
        }
        return;
    }

    if (strcmp(cmd, "fp_verify_stop") == 0) {
        int64_t seq = 0;
        json_get_int64(req_json, "sessionSeq", &seq);
        bridge_send_ev_cmd_ex(ctx, BRIDGE_EV_FP_VERIFY_STOP, c->client_id, id,
                              seq > 0 ? (uint64_t)seq : 0, NULL, NULL,
                              NULL, NULL, NULL, 0);
        bridge_client_send_ok(c, id, NULL);
        return;
    }

    if (strcmp(cmd, "fp_enroll_start") == 0) {
        char user[64] = {0}, finger[64] = {0}, err_msg[64] = {0};
        json_get_string(req_json, "user", user, sizeof(user));
        json_get_string(req_json, "finger", finger, sizeof(finger));
        if (!bridge_send_ev_cmd_ex(ctx, BRIDGE_EV_FP_ENROLL_START, c->client_id, id, 0,
                                   user, finger, NULL, NULL, err_msg, sizeof(err_msg))) {
            bridge_client_send_err(c, id, err_msg[0] ? err_msg : "fprintd_enroll_start_failed");
        }
        return;
    }

    if (strcmp(cmd, "fp_enroll_stop") == 0) {
        int64_t seq = 0;
        json_get_int64(req_json, "sessionSeq", &seq);
        bridge_send_ev_cmd_ex(ctx, BRIDGE_EV_FP_ENROLL_STOP, c->client_id, id,
                              seq > 0 ? (uint64_t)seq : 0, NULL, NULL,
                              NULL, NULL, NULL, 0);
        bridge_client_send_ok(c, id, NULL);
        return;
    }

    if (strcmp(cmd, "fp_delete") == 0) {
        char user[64] = {0}, finger[64] = {0}, err_msg[64] = {0};
        json_get_string(req_json, "user", user, sizeof(user));
        json_get_string(req_json, "finger", finger, sizeof(finger));
        if (bridge_send_ev_cmd_ex(ctx, BRIDGE_EV_FP_DELETE, c->client_id, id, 0,
                                  user, finger, NULL, NULL, err_msg, sizeof(err_msg))) {
            bridge_client_send_ok(c, id, NULL);
        } else {
            bridge_client_send_err(c, id, err_msg[0] ? err_msg : "fprintd_delete_failed");
        }
        return;
    }

    bridge_client_send_err(c, id, "unknown auth command");
}
