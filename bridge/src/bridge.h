#ifndef ROBOT_BRIDGE_H
#define ROBOT_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include <sys/types.h>
#include <systemd/sd-bus.h>

#define BRIDGE_VERSION "1.0.0"
#define BRIDGE_MAX_LINE 262144
#define BRIDGE_MAX_CLIENTS 64

typedef enum {
    BRIDGE_SOCK_AUTH   = 0,
    BRIDGE_SOCK_SYS    = 1,
    BRIDGE_SOCK_HAL    = 2,
    BRIDGE_SOCK_CAMERA = 3,
    BRIDGE_SOCK_COUNT  = 4,
} bridge_sock_kind_t;

/* Subscription topic bitmask */
enum {
    TOPIC_SYS     = 1u << 0,
    TOPIC_FOLD    = 1u << 1,
    TOPIC_DPMS    = 1u << 2,
    TOPIC_HW_KEY  = 1u << 3,
    TOPIC_AUTH    = 1u << 4,
    TOPIC_CALLS   = 1u << 5,
    TOPIC_SMS     = 1u << 6,
    TOPIC_SENSORS = 1u << 7,
    TOPIC_HEALTH  = 1u << 8,
    TOPIC_CAMERA  = 1u << 9,
    TOPIC_NETWORK = 1u << 10,
    TOPIC_GNSS    = 1u << 11,
    TOPIC_PKG     = 1u << 12,
    TOPIC_POLKIT  = 1u << 13,
};

/* Sensor enable bitmask */
enum {
    SENSOR_BIT_ACCEL   = 1u << 0,
    SENSOR_BIT_GYRO    = 1u << 1,
    SENSOR_BIT_LIGHT   = 1u << 2,
    SENSOR_BIT_PROX    = 1u << 3,
    SENSOR_BIT_HINGE   = 1u << 4,
    SENSOR_BIT_MAG     = 1u << 5,
    SENSOR_BIT_GRAVITY = 1u << 6,
    SENSOR_BIT_COUNT   = 7,
};

/* Audio stream constants */
enum {
    BRIDGE_AUDIO_MASTER = 0,
    BRIDGE_AUDIO_MEDIA  = 1,
    BRIDGE_AUDIO_CALL   = 2,
    BRIDGE_AUDIO_ALARM  = 3,
    BRIDGE_AUDIO_RING   = 4,
    BRIDGE_AUDIO_MIC    = 5,
    BRIDGE_AUDIO_COUNT  = 6,
};

/* Display targets (canonical IDs matching robot-wm / Android Composer / display_layout_configuration.xml) */
enum {
    BRIDGE_DISPLAY_INNER  = 0,  /* DSI-2, 2232x2484@120Hz, 9ac3000.dsi.0 */
    BRIDGE_DISPLAY_OUTER  = 1,  /* DSI-1, 1080x2520@120Hz, 9ac0000.dsi.0 */
    BRIDGE_DISPLAY_ALL    = 2,
    BRIDGE_DISPLAY_ACTIVE = 3,
};

typedef struct sbuf {
    char *data;
    size_t len;
    size_t cap;
} sbuf_t;

typedef struct bridge_fold_state {
    bool known;
    bool folded;
    double hinge_angle;
    char active_output[32];
    int width;
    int height;
    int refresh_mhz;
    int cutout_x;
    int cutout_y;
    int cutout_w;
    int cutout_h;
    char dpms_mode[16];
    bool dpms_on;
    char display_control[16]; /* "local" | "android" */
    char inner_power[16];     /* "on" | "doze" | "off" (display 0 / DSI-2) */
    char outer_power[16];     /* "on" | "doze" | "off" (display 1 / DSI-1) */
} bridge_fold_state_t;

typedef struct bridge_ctx bridge_ctx_t;
typedef struct bridge_client bridge_client_t;

struct bridge_client {
    bridge_ctx_t *ctx;
    int fd;
    uint64_t client_id;
    bridge_sock_kind_t kind;
    uid_t peer_uid;
    pid_t peer_pid;
    uint32_t topics;
    uint32_t sensor_mask;
    int sensor_period_ms;
    int sensor_periods_ms[SENSOR_BIT_COUNT];
    bool gnss_active;
    pthread_mutex_t write_lock;
    volatile bool closed;
    pthread_t thread;
    bool active;
};

/* Event-thread command queue (for single-threaded ev_sys_bus ownership) */
typedef enum {
    BRIDGE_EV_FP_VERIFY_START = 1,
    BRIDGE_EV_FP_VERIFY_STOP,
    BRIDGE_EV_FP_ENROLL_START,
    BRIDGE_EV_FP_ENROLL_STOP,
    BRIDGE_EV_FP_DELETE,
    BRIDGE_EV_FP_DISCONNECT,
} bridge_ev_cmd_type_t;

typedef struct bridge_ev_cmd {
    bridge_ev_cmd_type_t type;
    uint64_t client_id;
    int64_t req_id;
    uint64_t session_seq;
    char arg_s1[128];
    char arg_s2[128];
    bool done;
    bool result;
    uint64_t out_session_seq;
    int out_int;
    char out_error[64];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    struct bridge_ev_cmd *next;
} bridge_ev_cmd_t;

/* Forward declarations for camera manager, Qualcomm SSC client, DSDS manager, package & polkit managers */
typedef struct bridge_cam_mgr bridge_cam_mgr_t;
typedef struct bridge_ssc bridge_ssc_t;
typedef struct bridge_dsds bridge_dsds_t;
typedef struct bridge_pkg_mgr bridge_pkg_mgr_t;
typedef struct bridge_polkit_mgr bridge_polkit_mgr_t;

/* Direct IIO discovered sensor sysfs paths */
typedef struct bridge_iio_paths {
    bool scanned;
    char accel_dir[256];
    char accel_name[64];
    double accel_scale;
    char gyro_dir[256];
    char gyro_name[64];
    double gyro_scale;
    char light_dir[256];
    char light_name[64];
    bool light_has_input;
    double light_scale;
    char prox_dir[256];
    char prox_name[64];
} bridge_iio_paths_t;

struct bridge_ctx {
    char socket_dir[256];
    char wm_socket_path[256];
    volatile bool stop_requested;

    /* Listening sockets & metadata for inode-verified cleanup */
    int listen_fds[BRIDGE_SOCK_COUNT];
    char sock_paths[BRIDGE_SOCK_COUNT][320];
    ino_t sock_inodes[BRIDGE_SOCK_COUNT];
    dev_t sock_devs[BRIDGE_SOCK_COUNT];

    /* Connected clients table */
    pthread_mutex_t clients_lock;
    bridge_client_t *clients[BRIDGE_MAX_CLIENTS];
    uint64_t next_client_id;

    /* Blocking D-Bus query connections */
    pthread_mutex_t sys_bus_lock;
    sd_bus *sys_bus;
    pthread_mutex_t user_bus_lock;
    sd_bus *user_bus;

    /* D-Bus event thread */
    int ev_wake_fd;
    pthread_t ev_thread;
    bool ev_running;
    bool ev_stopped;
    sd_bus *ev_sys_bus;
    pthread_mutex_t ev_cmd_lock;
    bridge_ev_cmd_t *ev_cmd_head;
    bridge_ev_cmd_t *ev_cmd_tail;

    /* Signal slots owned by ev_thread */
    sd_bus_slot *mm_call_added_slot;
    sd_bus_slot *mm_call_state_slot;
    sd_bus_slot *mm_sms_added_slot;
    sd_bus_slot *mm_sms_props_slot;
    sd_bus_slot *nm_prop_slot;
    sd_bus_slot *nm_dev_prop_slot;
    sd_bus_slot *nm_wifi_prop_slot;
    sd_bus_slot *nm_act_conn_prop_slot;
    sd_bus_slot *mm_prop_slot;
    sd_bus_slot *mm_3gpp_prop_slot;
    sd_bus_slot *mm_sim_prop_slot;
    sd_bus_slot *mm_bearer_prop_slot;
    sd_bus_slot *mm_obj_added_slot;
    sd_bus_slot *mm_obj_removed_slot;
    sd_bus_slot *mm_loc_prop_slot;
    sd_bus_slot *dsds_state_slot;
    sd_bus_slot *locale_prop_slot;
    sd_bus_slot *timedate_prop_slot;
    sd_bus_slot *hostname_prop_slot;
    volatile bool modem_refresh_pending;
    int64_t last_wifi_ev_ms;
    int64_t last_wifi_ap_ev_ms;
    int64_t last_modem_ev_ms;
    char last_wifi_key[448];
    char last_wifi_ap_key[320];
    char last_modem_key[1536];
    char mm_sms_emitted[32][128];
    int mm_sms_emitted_idx;

    /* Cached dual-SIM IMEI identity from QMI DMS / ModemManager */
    pthread_mutex_t modem_id_lock;
    char cached_imei1[32];
    char cached_imei2[32];
    char cached_imei_sv[16];
    int64_t last_dms_probe_ms;

    /* GNSS / ModemManager Location + Direct AF_QIPCRTR QMI_LOC fallback state */
    pthread_mutex_t gnss_ctrl_lock;
    pthread_mutex_t gnss_lock;
    pthread_cond_t gnss_cv;
    bool gnss_cv_monotonic;
    bool gnss_started;
    bool gnss_have_saved_state;
    uint32_t gnss_saved_sources;
    bool gnss_saved_signals;
    char gnss_modem_path[256];
    int gnss_interval_ms;
    uint32_t gnss_capabilities;
    uint32_t gnss_enabled_sources;
    int64_t last_gnss_ev_ms;
    char last_gnss_key[512];
    bool gnss_qrtr_active;
    bool gnss_qrtr_poll_stop;
    bool gnss_qrtr_poll_running;
    pthread_t gnss_qrtr_poll_thread;
    pthread_mutex_t gnss_qrtr_io_lock;
    int gnss_qrtr_fd;
    uint32_t gnss_qrtr_node;
    uint32_t gnss_qrtr_port;
    uint16_t gnss_qrtr_tx_id;
    uint32_t gnss_qrtr_bap_txn;

    /* Mainline EV_FF force-feedback haptics state */
    pthread_mutex_t haptics_lock;
    int haptics_ff_fd;
    int haptics_ff_effect_id;
    char haptics_ff_path[128];

    /* PAM serialization lock */
    pthread_mutex_t pam_lock;

    /* fprintd state owned by ev_thread */
    sd_bus_slot *fp_verify_slot;
    sd_bus_slot *fp_verify_finger_slot;
    sd_bus_slot *fp_enroll_slot;
    char fp_device_path[256];
    char fp_selected_finger[64];
    char fp_claimed_user[64];
    uint64_t fp_owner_client_id;
    uint64_t fp_session_seq;
    bool fp_claimed;
    bool fp_verifying;
    bool fp_enrolling;
    int fp_enroll_stages;
    int fp_enroll_done;

    /* robot-wm.sock relay thread & live fold/DPMS state */
    pthread_t wm_thread;
    bool wm_running;
    pthread_mutex_t wm_write_lock;
    int wm_fd;
    pthread_mutex_t fold_lock;
    bridge_fold_state_t fold;
    uint64_t display_control_owner; /* sys.sock client_id owning "android" display_control */

    /* Sensor sampler thread, IIO cache & Qualcomm SSC ADSP client */
    pthread_mutex_t sensor_lock;
    pthread_cond_t sensor_cv;
    pthread_t sensor_thread;
    bool sensor_running;
    bool sensor_dirty;
    int64_t sensor_proxy_absent_until_ms;
    bridge_iio_paths_t iio;
    bridge_ssc_t *ssc;
    bool gravity_lpf_valid;
    double gravity_lpf[3];
    int64_t gravity_lpf_ts_ns;

    /* Audio virtual stream volume cache & voice-call audio routing state */
    pthread_mutex_t audio_lock;
    int stream_volumes[BRIDGE_AUDIO_COUNT];
    bool stream_muted[BRIDGE_AUDIO_COUNT];
    bool call_audio_active;
    bool call_audio_speaker;
    bool call_audio_muted;
    int call_audio_volume_pct;

    /* Dual-SIM Dual-Standby (DSDS) QMI manager */
    bridge_dsds_t *dsds;

    /* Camera stream manager */
    bridge_cam_mgr_t *cam_mgr;

    /* Pacman & AUR (yay@archlinuxcn) package job manager */
    bridge_pkg_mgr_t *pkg_mgr;

    /* Polkit AuthenticationAgent manager */
    bridge_polkit_mgr_t *polkit_mgr;
};

/* --- bridge_json.c --- */
void sbuf_init(sbuf_t *b, size_t initial_cap);
void sbuf_free(sbuf_t *b);
char *sbuf_detach(sbuf_t *b);
void sbuf_append_n(sbuf_t *b, const char *s, size_t n);
void sbuf_append(sbuf_t *b, const char *s);
void sbuf_append_char(sbuf_t *b, char c);
void sbuf_printf(sbuf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sbuf_append_json_str(sbuf_t *b, const char *s);
void sbuf_append_base64(sbuf_t *b, const uint8_t *data, size_t len);

const char *json_skip_ws(const char *p);
bool json_parse_string_at(const char **pp, char *out, size_t out_sz);
const char *json_skip_value(const char *p);
const char *json_obj_find_val(const char *obj_start, const char *key);
bool json_get_string(const char *json, const char *key, char *out, size_t out_sz);
bool json_get_string_any_occ(const char *json, const char *key, char *out, size_t out_sz);
bool json_get_int(const char *json, const char *key, int *out);
bool json_get_int64(const char *json, const char *key, int64_t *out);
bool json_get_double(const char *json, const char *key, double *out);
bool json_get_bool(const char *json, const char *key, bool *out);
bool json_array_contains(const char *arr_start, const char *needle);
int json_parse_string_array(const char *arr_start, char ***out_items, int max_items);
int json_parse_string_map(const char *obj_start, char ***out_keys, char ***out_vals, int max_pairs);

/* --- bridge_server.c --- */
bool bridge_client_send_line(bridge_client_t *c, const char *json_line);
bool bridge_client_send_line_fd(bridge_client_t *c, const char *json_line, int fd_to_send);
bool bridge_client_send_ok(bridge_client_t *c, int64_t id, const char *extra_fields_json);
bool bridge_client_send_err(bridge_client_t *c, int64_t id, const char *error_msg);
void bridge_send_to_client_id(bridge_ctx_t *ctx, uint64_t client_id, const char *json_line);
void bridge_broadcast(bridge_ctx_t *ctx, bridge_sock_kind_t kind, uint32_t topic_bit, const char *json_line);
int bridge_run_server(bridge_ctx_t *ctx);

/* --- bridge_dbus.c --- */
bool bridge_dbus_start(bridge_ctx_t *ctx);
void bridge_dbus_stop(bridge_ctx_t *ctx);
void bridge_dbus_trigger_modem_refresh(bridge_ctx_t *ctx);
sd_bus *bridge_acquire_sys_bus(bridge_ctx_t *ctx);
void bridge_release_sys_bus(bridge_ctx_t *ctx);
sd_bus *bridge_acquire_user_bus(bridge_ctx_t *ctx);
void bridge_release_user_bus(bridge_ctx_t *ctx);
bool bridge_send_ev_cmd(bridge_ctx_t *ctx, bridge_ev_cmd_type_t type,
                        uint64_t client_id, const char *s1, const char *s2);
bool bridge_send_ev_cmd_ex(bridge_ctx_t *ctx, bridge_ev_cmd_type_t type,
                           uint64_t client_id, int64_t req_id, uint64_t session_seq,
                           const char *s1, const char *s2,
                           uint64_t *out_session_seq, int *out_int,
                           char *out_err, size_t out_err_sz);
bool bridge_wm_send_json(bridge_ctx_t *ctx, const char *json_cmd);
bool bridge_wm_send_json_persistent(bridge_ctx_t *ctx, const char *json_cmd);
void bridge_fold_get_snapshot(bridge_ctx_t *ctx, bridge_fold_state_t *out);
char *bridge_fold_event_json(const bridge_fold_state_t *st, bool as_event, int64_t reply_id);
char *bridge_dpms_event_json(const bridge_fold_state_t *st, const char *reason);
char *bridge_display_state_fields_json(const bridge_fold_state_t *st);

/* --- bridge_auth.c --- */
void bridge_auth_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                        const char *cmd, const char *req_json);
void bridge_auth_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id);
bool bridge_fp_ev_verify_start(bridge_ctx_t *ctx, uint64_t client_id, int64_t req_id,
                               const char *username, const char *finger,
                               uint64_t *out_session_seq,
                               char *out_err, size_t out_err_sz);
void bridge_fp_ev_verify_stop(bridge_ctx_t *ctx, uint64_t session_seq);
bool bridge_fp_ev_enroll_start(bridge_ctx_t *ctx, uint64_t client_id, int64_t req_id,
                               const char *username, const char *finger,
                               uint64_t *out_session_seq, int *out_total_stages,
                               char *out_err, size_t out_err_sz);
void bridge_fp_ev_enroll_stop(bridge_ctx_t *ctx, uint64_t session_seq);
bool bridge_fp_ev_delete(bridge_ctx_t *ctx, const char *username, const char *finger,
                         char *out_err, size_t out_err_sz);
void bridge_fp_ev_disconnect(bridge_ctx_t *ctx, uint64_t client_id);
void bridge_fp_ev_cleanup(bridge_ctx_t *ctx);

/* --- bridge_polkit.c --- */
bool bridge_polkit_init(bridge_ctx_t *ctx);
void bridge_polkit_shutdown(bridge_ctx_t *ctx);
void bridge_polkit_notify_locale_changed(bridge_ctx_t *ctx);
void bridge_polkit_on_subscribe(bridge_ctx_t *ctx, bridge_client_t *c);
void bridge_polkit_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id);
bool bridge_polkit_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                          const char *cmd, const char *req_json);
int bridge_polkit_run_session_relay(const char *socket_dir);

/* --- bridge_sys.c --- */
char *bridge_sys_locale_json(bridge_ctx_t *ctx);
char *bridge_sys_time_json(bridge_ctx_t *ctx);
char *bridge_sys_hostname_json(bridge_ctx_t *ctx);
bool bridge_sys_flashlight_set(bool enabled, float intensity);
bool bridge_sys_flashlight_get(void);
void bridge_sys_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                       const char *cmd, const char *req_json);
void bridge_sys_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id);

/* --- bridge_systemd.c --- */
bool bridge_systemd_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                           const char *cmd, const char *req_json);

/* --- bridge_pkg.c --- */
bool bridge_pkg_init(bridge_ctx_t *ctx);
void bridge_pkg_shutdown(bridge_ctx_t *ctx);
bool bridge_pkg_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                       const char *cmd, const char *req_json);

/* --- bridge_hal.c --- */
void bridge_hal_subscribe_modem_signals(bridge_ctx_t *ctx, sd_bus *ev_sys_bus);
void bridge_hal_unsubscribe_modem_signals(bridge_ctx_t *ctx);
char *bridge_hal_wifi_fields_json(bridge_ctx_t *ctx);
char *bridge_hal_wifi_ap_fields_json(bridge_ctx_t *ctx);
char *bridge_hal_modem_fields_json(bridge_ctx_t *ctx);
void bridge_hal_start_sensors(bridge_ctx_t *ctx);
void bridge_hal_stop_sensors(bridge_ctx_t *ctx);
void bridge_hal_notify_sensor_change(bridge_ctx_t *ctx);
void bridge_hal_on_client_disconnect(bridge_ctx_t *ctx, bridge_client_t *c);
void bridge_hal_shutdown(bridge_ctx_t *ctx);
void bridge_hal_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                       const char *cmd, const char *req_json);

/* --- bridge_camera.c --- */
bool bridge_camera_init(bridge_ctx_t *ctx);
void bridge_camera_shutdown(bridge_ctx_t *ctx);
void bridge_camera_on_client_disconnect(bridge_ctx_t *ctx, uint64_t client_id);
void bridge_camera_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                          const char *cmd, const char *req_json);

/* Shared helper utilities (bridge_sys.c / bridge_hal.c) */
bool bridge_read_file_str(const char *path, char *out, size_t out_sz);
bool bridge_read_file_ll(const char *path, long long *val);
bool bridge_read_file_double(const char *path, double *val);
bool bridge_write_sysfs_str(const char *path, const char *str);
bool bridge_write_file_trunc(const char *path, const char *str);
bool bridge_exec_capture(char *const argv[], char *out, size_t out_sz);
bool bridge_exec_quiet(char *const argv[]);

#endif /* ROBOT_BRIDGE_H */
