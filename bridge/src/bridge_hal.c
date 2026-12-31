#include "bridge.h"
#include "bridge_dsds.h"
#include "bridge_ssc.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/qrtr.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define QMI_DMS_SERVICE_ID              2u
#define QMI_DMS_MSG_GET_IDS             0x0025u
#define QMI_DMS_MSG_BIND_SUBSCRIPTION   0x0054u
#define QMI_DMS_SUBS_PRIMARY            1u
#define QMI_DMS_SUBS_SECONDARY          2u

#define QMI_LOC_SERVICE_ID              16u
#define QMI_LOC_CLIENT_REV_V02          2u
#define QMI_LOC_SESSION_ID              1u
#define QMI_LOC_RECURRENCE_PERIODIC     1u
#define QMI_LOC_MSG_INFORM_CLIENT_REV   0x0020u
#define QMI_LOC_MSG_START               0x0022u
#define QMI_LOC_MSG_STOP                0x0023u
#define QMI_LOC_MSG_GET_BEST_AVAIL_POS  0x0067u
#define QMI_CTRL_REQ                    0x00u
#define QMI_CTRL_RESP                   0x02u
#define QMI_CTRL_IND                    0x04u

/* =========================================================================
 * Constants: ModemManager, callaudiod, NetworkManager, BlueZ
 * ========================================================================= */
#define MM_SVC          "org.freedesktop.ModemManager1"
#define MM_PATH         "/org/freedesktop/ModemManager1"
#define MM_MODEM_IF     "org.freedesktop.ModemManager1.Modem"
#define MM_3GPP_IF      "org.freedesktop.ModemManager1.Modem.Modem3gpp"
#define MM_LOCATION_IF  "org.freedesktop.ModemManager1.Modem.Location"
#define MM_VOICE_IF     "org.freedesktop.ModemManager1.Modem.Voice"
#define MM_CALL_IF      "org.freedesktop.ModemManager1.Call"
#define MM_MSG_IF       "org.freedesktop.ModemManager1.Modem.Messaging"
#define MM_SMS_IF       "org.freedesktop.ModemManager1.Sms"
#define MM_SIM_IF       "org.freedesktop.ModemManager1.Sim"
#define MM_BEARER_IF    "org.freedesktop.ModemManager1.Bearer"
#define CALLAUDIO_SVC   "org.mobian_project.CallAudio"
#define CALLAUDIO_PATH  "/org/mobian_project/CallAudio"
#define CALLAUDIO_IF    "org.mobian_project.CallAudio"

#define MM_LOC_SRC_NONE        0u
#define MM_LOC_SRC_3GPP_LAC_CI (1u << 0)
#define MM_LOC_SRC_GPS_RAW     (1u << 1)
#define MM_LOC_SRC_GPS_NMEA    (1u << 2)
#define MM_LOC_SRC_CDMA_BS     (1u << 3)
#define MM_LOC_SRC_GPS_UNMAN   (1u << 4)
#define MM_LOC_SRC_AGPS_MSA    (1u << 5)
#define MM_LOC_SRC_AGPS_MSB    (1u << 6)
#define MM_LOC_GPS_MASK        (MM_LOC_SRC_GPS_RAW | MM_LOC_SRC_GPS_NMEA | \
                                MM_LOC_SRC_AGPS_MSA | MM_LOC_SRC_AGPS_MSB)

#define NM_SVC          "org.freedesktop.NetworkManager"
#define NM_PATH         "/org/freedesktop/NetworkManager"
#define NM_IFACE        "org.freedesktop.NetworkManager"
#define NM_DEV_IF       "org.freedesktop.NetworkManager.Device"
#define NM_WIFI_IF      "org.freedesktop.NetworkManager.Device.Wireless"
#define NM_AP_IF        "org.freedesktop.NetworkManager.AccessPoint"
#define NM_IP4_IF       "org.freedesktop.NetworkManager.IP4Config"
#define NM_ACT_CONN_IF  "org.freedesktop.NetworkManager.Connection.Active"
#define NM_SET_PATH     "/org/freedesktop/NetworkManager/Settings"
#define NM_SET_IF       "org.freedesktop.NetworkManager.Settings"
#define NM_CONN_IF      "org.freedesktop.NetworkManager.Settings.Connection"
#define NM_DEV_WIFI     2u
#define NM_DEV_MODEM    8u
#define LINUX_AP_CONN_ID "linux-hotspot"
#define LEGACY_AP_CONN_ID "blanc-hotspot"

#define BLUEZ_SVC        "org.bluez"
#define BLUEZ_ADAPTER_IF "org.bluez.Adapter1"
#define BLUEZ_DEVICE_IF  "org.bluez.Device1"
#define BLUEZ_BATTERY_IF "org.bluez.Battery1"
#define DBUS_OBJMGR_IF   "org.freedesktop.DBus.ObjectManager"

/* =========================================================================
 * 1. Battery / Health (/sys/class/power_supply + UPower)
 * ========================================================================= */
static char *read_health_fields_json(bridge_ctx_t *ctx) {
    long long capacity = 0, voltage_uv = 0, current_ua = 0, power_uw = 0, temp_dc = 0;
    char status[64] = "Unknown";
    char health[64] = "Unknown";
    bool usb_online = false, wls_online = false;
    int64_t t_empty = 0, t_full = 0;

    DIR *dir = opendir("/sys/class/power_supply");
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char base[320], p[384], type[64];
            snprintf(base, sizeof(base), "/sys/class/power_supply/%s", de->d_name);
            snprintf(p, sizeof(p), "%s/type", base);
            if (!bridge_read_file_str(p, type, sizeof(type))) continue;

            if (strcmp(type, "Battery") == 0) {
                snprintf(p, sizeof(p), "%s/capacity", base);    bridge_read_file_ll(p, &capacity);
                snprintf(p, sizeof(p), "%s/status", base);      bridge_read_file_str(p, status, sizeof(status));
                snprintf(p, sizeof(p), "%s/voltage_now", base); bridge_read_file_ll(p, &voltage_uv);
                snprintf(p, sizeof(p), "%s/current_now", base); bridge_read_file_ll(p, &current_ua);
                snprintf(p, sizeof(p), "%s/power_now", base);   bridge_read_file_ll(p, &power_uw);
                snprintf(p, sizeof(p), "%s/temp", base);        bridge_read_file_ll(p, &temp_dc);
                snprintf(p, sizeof(p), "%s/health", base);      bridge_read_file_str(p, health, sizeof(health));
            } else if (strcmp(type, "USB") == 0 || strcmp(type, "Mains") == 0) {
                long long on = 0;
                snprintf(p, sizeof(p), "%s/online", base);
                if (bridge_read_file_ll(p, &on) && on > 0) usb_online = true;
            } else if (strcmp(type, "Wireless") == 0) {
                long long on = 0;
                snprintf(p, sizeof(p), "%s/online", base);
                if (bridge_read_file_ll(p, &on) && on > 0) wls_online = true;
            }
        }
        closedir(dir);
    }

    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_get_property_trivial(bus, "org.freedesktop.UPower",
                                    "/org/freedesktop/UPower/devices/DisplayDevice",
                                    "org.freedesktop.UPower.Device", "TimeToEmpty",
                                    &err, 'x', &t_empty);
        sd_bus_error_free(&err);
        sd_bus_get_property_trivial(bus, "org.freedesktop.UPower",
                                    "/org/freedesktop/UPower/devices/DisplayDevice",
                                    "org.freedesktop.UPower.Device", "TimeToFull",
                                    &err, 'x', &t_full);
        sd_bus_error_free(&err);
        bridge_release_sys_bus(ctx);
    }

    bool charging = (strcmp(status, "Charging") == 0 || strcmp(status, "Full") == 0);
    sbuf_t sb;
    sbuf_init(&sb, 384);
    sbuf_printf(&sb, "\"capacity\":%lld,\"status\":", capacity);
    sbuf_append_json_str(&sb, status);
    sbuf_printf(&sb, ",\"charging\":%s,\"usbOnline\":%s,\"wirelessOnline\":%s,"
                     "\"voltageUv\":%lld,\"currentUa\":%lld,\"powerUw\":%lld,"
                     "\"tempDeciC\":%lld,\"health\":",
                charging ? "true" : "false",
                usb_online ? "true" : "false",
                wls_online ? "true" : "false",
                voltage_uv, current_ua, power_uw, temp_dc);
    sbuf_append_json_str(&sb, health);
    sbuf_printf(&sb, ",\"timeToEmptySec\":%lld,\"timeToFullSec\":%lld",
                (long long)t_empty, (long long)t_full);
    return sbuf_detach(&sb);
}

/* =========================================================================
 * 2. Sensors (Channel-verified IIO + iio-sensor-proxy + Hinge Angle)
 * ========================================================================= */
static int64_t boottime_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
    }
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static bool file_readable(const char *dir, const char *file) {
    char p[320];
    snprintf(p, sizeof(p), "%s/%s", dir, file);
    return access(p, R_OK) == 0;
}

static void scan_iio_devices(bridge_iio_paths_t *iio) {
    memset(iio, 0, sizeof(*iio));
    iio->scanned = true;
    iio->accel_scale = 1.0;
    iio->gyro_scale = 1.0;
    iio->light_scale = 1.0;

    DIR *d = opendir("/sys/bus/iio/devices");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "iio:device", 10) != 0) continue;
        char base[256], name_p[320], name[64] = {0};
        snprintf(base, sizeof(base), "/sys/bus/iio/devices/%.200s", de->d_name);
        snprintf(name_p, sizeof(name_p), "%s/name", base);
        bridge_read_file_str(name_p, name, sizeof(name));

        if (!iio->accel_dir[0] &&
            file_readable(base, "in_accel_x_raw") &&
            file_readable(base, "in_accel_y_raw") &&
            file_readable(base, "in_accel_z_raw")) {
            snprintf(iio->accel_dir, sizeof(iio->accel_dir), "%s", base);
            snprintf(iio->accel_name, sizeof(iio->accel_name), "%s", name[0] ? name : "Linux IIO Accel");
            char sp[320];
            snprintf(sp, sizeof(sp), "%s/in_accel_scale", base);
            double sc = 1.0;
            if (bridge_read_file_double(sp, &sc) && sc > 0.0) iio->accel_scale = sc;
        }
        if (!iio->gyro_dir[0] &&
            file_readable(base, "in_anglvel_x_raw") &&
            file_readable(base, "in_anglvel_y_raw") &&
            file_readable(base, "in_anglvel_z_raw")) {
            snprintf(iio->gyro_dir, sizeof(iio->gyro_dir), "%s", base);
            snprintf(iio->gyro_name, sizeof(iio->gyro_name), "%s", name[0] ? name : "Linux IIO Gyro");
            char sp[320];
            snprintf(sp, sizeof(sp), "%s/in_anglvel_scale", base);
            double sc = 1.0;
            if (bridge_read_file_double(sp, &sc) && sc > 0.0) iio->gyro_scale = sc;
        }
        if (!iio->light_dir[0] &&
            (file_readable(base, "in_illuminance_input") || file_readable(base, "in_illuminance_raw"))) {
            snprintf(iio->light_dir, sizeof(iio->light_dir), "%s", base);
            snprintf(iio->light_name, sizeof(iio->light_name), "%s", name[0] ? name : "Linux IIO Light");
            iio->light_has_input = file_readable(base, "in_illuminance_input");
            char sp[320];
            snprintf(sp, sizeof(sp), "%s/in_illuminance_scale", base);
            double sc = 1.0;
            if (bridge_read_file_double(sp, &sc) && sc > 0.0) iio->light_scale = sc;
        }
        if (!iio->prox_dir[0] && file_readable(base, "in_proximity_raw")) {
            snprintf(iio->prox_dir, sizeof(iio->prox_dir), "%s", base);
            snprintf(iio->prox_name, sizeof(iio->prox_name), "%s", name[0] ? name : "Linux IIO Proximity");
        }
    }
    closedir(d);
}

typedef struct sensor_sample {
    int64_t ts_ns;
    bool has_accel;
    double accel[3];
    int accel_accuracy;
    bool has_gyro;
    double gyro[3];
    int gyro_accuracy;
    bool has_mag;
    double mag[3];
    int mag_accuracy;
    bool has_gravity;
    double gravity[3];
    int gravity_accuracy;
    bool has_light;
    double light_lux;
    bool has_prox;
    bool prox_near;
    double prox_distance_cm;
    double hinge_angle;
    bool folded;
    char orientation[32];
} sensor_sample_t;

static void update_gravity_lpf(bridge_ctx_t *ctx, const double accel[3],
                               int64_t ts_ns, double out_g[3]) {
    pthread_mutex_lock(&ctx->sensor_lock);
    if (!ctx->gravity_lpf_valid || ts_ns <= 0 || ctx->gravity_lpf_ts_ns <= 0) {
        ctx->gravity_lpf[0] = accel[0];
        ctx->gravity_lpf[1] = accel[1];
        ctx->gravity_lpf[2] = accel[2];
        ctx->gravity_lpf_valid = true;
    } else {
        double dt = (double)(ts_ns - ctx->gravity_lpf_ts_ns) * 1e-9;
        double alpha = (dt > 0.0 && dt < 2.0) ? (0.25 / (0.25 + dt)) : 0.0;
        for (int i = 0; i < 3; i++) {
            ctx->gravity_lpf[i] = alpha * ctx->gravity_lpf[i] + (1.0 - alpha) * accel[i];
        }
    }
    ctx->gravity_lpf_ts_ns = ts_ns;
    out_g[0] = ctx->gravity_lpf[0];
    out_g[1] = ctx->gravity_lpf[1];
    out_g[2] = ctx->gravity_lpf[2];
    pthread_mutex_unlock(&ctx->sensor_lock);
}

static bool has_gravity_subscribers(bridge_ctx_t *ctx) {
    bool wanted = false;
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->active && !cl->closed && cl->kind == BRIDGE_SOCK_HAL &&
            (cl->topics & TOPIC_SENSORS) && (cl->sensor_mask & SENSOR_BIT_GRAVITY)) {
            wanted = true;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);
    return wanted;
}

static void sample_sensors(bridge_ctx_t *ctx, sensor_sample_t *out) {
    memset(out, 0, sizeof(*out));
    out->ts_ns = boottime_ns();
    out->accel_accuracy = 3;
    out->gyro_accuracy = 3;
    out->mag_accuracy = 3;
    out->gravity_accuracy = 3;
    out->prox_distance_cm = 5.0;
    snprintf(out->orientation, sizeof(out->orientation), "normal");

    bridge_fold_state_t fold;
    bridge_fold_get_snapshot(ctx, &fold);
    out->folded = fold.folded;
    out->hinge_angle = fold.hinge_angle;

    /* Primary: Qualcomm SSC ADSP sensors when discovered & sampled */
    if (ctx->ssc) {
        bridge_ssc_sample_t ssc_s;
        if (bridge_ssc_get_latest(ctx->ssc, &ssc_s)) {
            if (ssc_s.ts_ns > 0) out->ts_ns = ssc_s.ts_ns;
            if (ssc_s.has_accel) {
                out->has_accel = true;
                out->accel[0] = ssc_s.accel[0];
                out->accel[1] = ssc_s.accel[1];
                out->accel[2] = ssc_s.accel[2];
                out->accel_accuracy = ssc_s.accel_accuracy;
            }
            if (ssc_s.has_gyro) {
                out->has_gyro = true;
                out->gyro[0] = ssc_s.gyro[0];
                out->gyro[1] = ssc_s.gyro[1];
                out->gyro[2] = ssc_s.gyro[2];
                out->gyro_accuracy = ssc_s.gyro_accuracy;
            }
            if (ssc_s.has_mag) {
                out->has_mag = true;
                out->mag[0] = ssc_s.mag[0];
                out->mag[1] = ssc_s.mag[1];
                out->mag[2] = ssc_s.mag[2];
                out->mag_accuracy = ssc_s.mag_accuracy;
            }
            if (ssc_s.has_gravity) {
                out->has_gravity = true;
                out->gravity[0] = ssc_s.gravity[0];
                out->gravity[1] = ssc_s.gravity[1];
                out->gravity[2] = ssc_s.gravity[2];
                out->gravity_accuracy = ssc_s.gravity_accuracy;
            }
            if (ssc_s.has_light) {
                out->has_light = true;
                out->light_lux = ssc_s.light_lux;
            }
            if (ssc_s.has_prox) {
                out->has_prox = true;
                out->prox_near = ssc_s.prox_near;
                out->prox_distance_cm = ssc_s.prox_distance_cm;
            }
            if (ssc_s.has_hinge) {
                out->hinge_angle = ssc_s.hinge_angle;
            }
        }
    }

    bridge_iio_paths_t iio;
    pthread_mutex_lock(&ctx->sensor_lock);
    if (!ctx->iio.scanned) scan_iio_devices(&ctx->iio);
    iio = ctx->iio;
    pthread_mutex_unlock(&ctx->sensor_lock);

    if (!out->has_accel && iio.accel_dir[0]) {
        char px[320], py[320], pz[320];
        snprintf(px, sizeof(px), "%s/in_accel_x_raw", iio.accel_dir);
        snprintf(py, sizeof(py), "%s/in_accel_y_raw", iio.accel_dir);
        snprintf(pz, sizeof(pz), "%s/in_accel_z_raw", iio.accel_dir);
        double rx = 0, ry = 0, rz = 0;
        if (bridge_read_file_double(px, &rx) &&
            bridge_read_file_double(py, &ry) &&
            bridge_read_file_double(pz, &rz)) {
            out->has_accel = true;
            out->accel[0] = rx * iio.accel_scale;
            out->accel[1] = ry * iio.accel_scale;
            out->accel[2] = rz * iio.accel_scale;
        }
    }
    if (!out->has_gyro && iio.gyro_dir[0]) {
        char px[320], py[320], pz[320];
        snprintf(px, sizeof(px), "%s/in_anglvel_x_raw", iio.gyro_dir);
        snprintf(py, sizeof(py), "%s/in_anglvel_y_raw", iio.gyro_dir);
        snprintf(pz, sizeof(pz), "%s/in_anglvel_z_raw", iio.gyro_dir);
        double rx = 0, ry = 0, rz = 0;
        if (bridge_read_file_double(px, &rx) &&
            bridge_read_file_double(py, &ry) &&
            bridge_read_file_double(pz, &rz)) {
            out->has_gyro = true;
            out->gyro[0] = rx * iio.gyro_scale;
            out->gyro[1] = ry * iio.gyro_scale;
            out->gyro[2] = rz * iio.gyro_scale;
        }
    }
    if (!out->has_light && iio.light_dir[0]) {
        char pl[320];
        snprintf(pl, sizeof(pl), "%s/%s", iio.light_dir,
                 iio.light_has_input ? "in_illuminance_input" : "in_illuminance_raw");
        double v = 0;
        if (bridge_read_file_double(pl, &v)) {
            out->has_light = true;
            out->light_lux = iio.light_has_input ? v : (v * iio.light_scale);
        }
    }
    if (!out->has_prox && iio.prox_dir[0]) {
        char pp[320];
        snprintf(pp, sizeof(pp), "%s/in_proximity_raw", iio.prox_dir);
        long long v = 0;
        if (bridge_read_file_ll(pp, &v)) {
            out->has_prox = true;
            out->prox_near = (v > 0);
            out->prox_distance_cm = out->prox_near ? 0.0 : 5.0;
        }
    }

    /* Fallback to iio-sensor-proxy ONLY if direct IIO sensors are absent AND
     * avoid hammering D-Bus when iio-sensor-proxy is not running (cache absence 60s). */
    int64_t now_ms = out->ts_ns / 1000000LL;
    bool skip_proxy = false;
    pthread_mutex_lock(&ctx->sensor_lock);
    if (ctx->sensor_proxy_absent_until_ms > now_ms) skip_proxy = true;
    pthread_mutex_unlock(&ctx->sensor_lock);

    if (!skip_proxy && !out->has_accel && !out->has_light && !out->has_prox) {
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            const char *svc = "net.hadess.SensorProxy";
            const char *path = "/net/hadess/SensorProxy";
            int has_acc = 0, has_als = 0, has_prox = 0, prox_near = 0;
            double lux = 0.0;
            char *orient = NULL;
            if (sd_bus_get_property_trivial(bus, svc, path, svc, "HasAccelerometer", &err, 'b', &has_acc) >= 0) {
                sd_bus_error_free(&err);
                if (has_acc) {
                    if (sd_bus_get_property_string(bus, svc, path, svc, "AccelerometerOrientation", &err, &orient) >= 0 && orient) {
                        snprintf(out->orientation, sizeof(out->orientation), "%s", orient);
                        free(orient);
                    }
                    sd_bus_error_free(&err);
                }
                if (sd_bus_get_property_trivial(bus, svc, path, svc, "HasAmbientLight", &err, 'b', &has_als) >= 0 && has_als) {
                    sd_bus_error_free(&err);
                    if (sd_bus_get_property_trivial(bus, svc, path, svc, "LightLevel", &err, 'd', &lux) >= 0) {
                        out->has_light = true;
                        out->light_lux = lux;
                    }
                }
                sd_bus_error_free(&err);
                if (sd_bus_get_property_trivial(bus, svc, path, svc, "HasProximity", &err, 'b', &has_prox) >= 0 && has_prox) {
                    sd_bus_error_free(&err);
                    if (sd_bus_get_property_trivial(bus, svc, path, svc, "ProximityNear", &err, 'b', &prox_near) >= 0) {
                        out->has_prox = true;
                        out->prox_near = (prox_near != 0);
                    }
                }
            } else {
                pthread_mutex_lock(&ctx->sensor_lock);
                ctx->sensor_proxy_absent_until_ms = now_ms + 60000LL;
                pthread_mutex_unlock(&ctx->sensor_lock);
            }
            sd_bus_error_free(&err);
            bridge_release_sys_bus(ctx);
        }
    }
    if (!out->has_gravity && out->has_accel) {
        update_gravity_lpf(ctx, out->accel, out->ts_ns, out->gravity);
        out->has_gravity = true;
        out->gravity_accuracy = out->accel_accuracy;
    }

    /* Hardware proximity sensor (stk_stk3bfx) sits on the outer cover display (DSI-1).
     * When unfolded (inner display DSI-2 active) or before fold state is known, the
     * cover display faces away into the user's hand/desk, so report FAR (5.0 cm)
     * rather than falsely blanking the inner screen during calls. */
    if (!fold.known || !fold.folded) {
        out->has_prox = true;
        out->prox_near = false;
        out->prox_distance_cm = 5.0;
    }
}

static void append_sensor_fields(sbuf_t *sb, const sensor_sample_t *s) {
    sbuf_printf(sb, "\"tsNs\":%lld,"
                    "\"accel\":[%.4f,%.4f,%.4f],\"hasAccel\":%s,\"accelAccuracy\":%d,"
                    "\"gyro\":[%.4f,%.4f,%.4f],\"hasGyro\":%s,\"gyroAccuracy\":%d,"
                    "\"mag\":[%.4f,%.4f,%.4f],\"hasMag\":%s,\"magAccuracy\":%d,"
                    "\"gravity\":[%.4f,%.4f,%.4f],\"hasGravity\":%s,\"gravityAccuracy\":%d,"
                    "\"lightLux\":%.2f,\"hasLight\":%s,"
                    "\"proximityNear\":%s,\"hasProximity\":%s,\"proximityDistanceCm\":%.2f,"
                    "\"hingeAngle\":%.1f,\"folded\":%s,\"orientation\":",
                (long long)s->ts_ns,
                s->accel[0], s->accel[1], s->accel[2],
                s->has_accel ? "true" : "false", s->accel_accuracy,
                s->gyro[0], s->gyro[1], s->gyro[2],
                s->has_gyro ? "true" : "false", s->gyro_accuracy,
                s->mag[0], s->mag[1], s->mag[2],
                s->has_mag ? "true" : "false", s->mag_accuracy,
                s->gravity[0], s->gravity[1], s->gravity[2],
                s->has_gravity ? "true" : "false", s->gravity_accuracy,
                s->light_lux, s->has_light ? "true" : "false",
                s->prox_near ? "true" : "false", s->has_prox ? "true" : "false",
                s->prox_distance_cm,
                s->hinge_angle, s->folded ? "true" : "false");
    sbuf_append_json_str(sb, s->orientation);
}

static void on_ssc_sample(uint32_t updated_mask,
                          const bridge_ssc_sample_t *ssc_s,
                          void *userdata) {
    bridge_ctx_t *ctx = (bridge_ctx_t *)userdata;
    if (!ctx || !ssc_s || ctx->stop_requested) return;

    bridge_fold_state_t fold;
    bridge_fold_get_snapshot(ctx, &fold);

    sensor_sample_t s;
    memset(&s, 0, sizeof(s));
    s.ts_ns = (ssc_s->ts_ns > 0) ? ssc_s->ts_ns : boottime_ns();
    s.accel_accuracy = ssc_s->accel_accuracy;
    s.gyro_accuracy = ssc_s->gyro_accuracy;
    s.mag_accuracy = ssc_s->mag_accuracy;
    s.gravity_accuracy = ssc_s->gravity_accuracy;
    s.prox_distance_cm = ssc_s->has_prox ? ssc_s->prox_distance_cm : 5.0;
    s.folded = fold.folded;
    s.hinge_angle = (fold.known && fold.folded)
        ? 0.0
        : (ssc_s->has_hinge ? ssc_s->hinge_angle : fold.hinge_angle);
    snprintf(s.orientation, sizeof(s.orientation), "normal");

    /* Emit only sensors updated by this SSC event so continuous channels keep
     * their native rates without re-emitting stale values from other channels. */
    if ((updated_mask & BRIDGE_SSC_BIT(BRIDGE_SSC_ACCEL)) && ssc_s->has_accel) {
        s.has_accel = true;
        s.accel[0] = ssc_s->accel[0];
        s.accel[1] = ssc_s->accel[1];
        s.accel[2] = ssc_s->accel[2];
        if (!bridge_ssc_has_sensor(ctx->ssc, BRIDGE_SSC_GRAVITY) &&
            has_gravity_subscribers(ctx)) {
            update_gravity_lpf(ctx, s.accel, s.ts_ns, s.gravity);
            s.has_gravity = true;
            s.gravity_accuracy = ssc_s->accel_accuracy;
        }
    }
    if ((updated_mask & BRIDGE_SSC_BIT(BRIDGE_SSC_GYRO)) && ssc_s->has_gyro) {
        s.has_gyro = true;
        s.gyro[0] = ssc_s->gyro[0];
        s.gyro[1] = ssc_s->gyro[1];
        s.gyro[2] = ssc_s->gyro[2];
    }
    if ((updated_mask & BRIDGE_SSC_BIT(BRIDGE_SSC_MAG)) && ssc_s->has_mag) {
        s.has_mag = true;
        s.mag[0] = ssc_s->mag[0];
        s.mag[1] = ssc_s->mag[1];
        s.mag[2] = ssc_s->mag[2];
    }
    if ((updated_mask & BRIDGE_SSC_BIT(BRIDGE_SSC_GRAVITY)) && ssc_s->has_gravity) {
        s.has_gravity = true;
        s.gravity[0] = ssc_s->gravity[0];
        s.gravity[1] = ssc_s->gravity[1];
        s.gravity[2] = ssc_s->gravity[2];
        s.gravity_accuracy = ssc_s->gravity_accuracy;
    }
    if ((updated_mask & BRIDGE_SSC_BIT(BRIDGE_SSC_LIGHT)) && ssc_s->has_light) {
        s.has_light = true;
        s.light_lux = ssc_s->light_lux;
    }
    if ((updated_mask & BRIDGE_SSC_BIT(BRIDGE_SSC_PROX)) && ssc_s->has_prox) {
        s.has_prox = true;
        if (!fold.known || !fold.folded) {
            s.prox_near = false;
            s.prox_distance_cm = 5.0;
        } else {
            s.prox_near = ssc_s->prox_near;
            s.prox_distance_cm = ssc_s->prox_distance_cm;
        }
    }

    sbuf_t sb;
    sbuf_init(&sb, 512);
    sbuf_append(&sb, "{\"event\":\"sensor_sample\",");
    append_sensor_fields(&sb, &s);
    sbuf_append_char(&sb, '}');
    bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_SENSORS, sb.data);
    sbuf_free(&sb);
}

static void sync_ssc_active_sensors(bridge_ctx_t *ctx) {
    if (!ctx || !ctx->ssc) return;

    static const uint32_t k_bits[BRIDGE_SSC_COUNT] = {
        [BRIDGE_SSC_ACCEL]   = SENSOR_BIT_ACCEL,
        [BRIDGE_SSC_GYRO]    = SENSOR_BIT_GYRO,
        [BRIDGE_SSC_MAG]     = SENSOR_BIT_MAG,
        [BRIDGE_SSC_LIGHT]   = SENSOR_BIT_LIGHT,
        [BRIDGE_SSC_PROX]    = SENSOR_BIT_PROX,
        [BRIDGE_SSC_HINGE]   = SENSOR_BIT_HINGE,
        [BRIDGE_SSC_GRAVITY] = SENSOR_BIT_GRAVITY,
    };
    static const int k_pidx[BRIDGE_SSC_COUNT] = {
        [BRIDGE_SSC_ACCEL]   = 0,
        [BRIDGE_SSC_GYRO]    = 1,
        [BRIDGE_SSC_LIGHT]   = 2,
        [BRIDGE_SSC_PROX]    = 3,
        [BRIDGE_SSC_HINGE]   = 4,
        [BRIDGE_SSC_MAG]     = 5,
        [BRIDGE_SSC_GRAVITY] = 6,
    };

    bool active[BRIDGE_SSC_COUNT] = {0};
    int period[BRIDGE_SSC_COUNT];
    for (int t = 0; t < BRIDGE_SSC_COUNT; t++) period[t] = 2000;

    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (!cl || !cl->active || cl->closed || cl->kind != BRIDGE_SOCK_HAL) continue;
        if (!(cl->topics & TOPIC_SENSORS) || cl->sensor_mask == 0) continue;
        int fallback_p = cl->sensor_period_ms > 0 ? cl->sensor_period_ms : 50;
        for (int t = 0; t < BRIDGE_SSC_COUNT; t++) {
            if (cl->sensor_mask & k_bits[t]) {
                int p = cl->sensor_periods_ms[k_pidx[t]];
                if (p <= 0) p = fallback_p;
                active[t] = true;
                if (p < period[t]) period[t] = p;
            }
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);

    /* Hardware proximity sensor (stk_stk3bfx) is physically on the outer cover display
     * (DSI-1). Only power it on while folded so the rear-facing sensor cannot falsely
     * trigger NEAR and turn off the inner display when unfolded. */
    bridge_fold_state_t fold;
    bridge_fold_get_snapshot(ctx, &fold);
    if (!fold.known || !fold.folded) {
        active[BRIDGE_SSC_PROX] = false;
    }

    uint32_t wanted_ssc_mask = 0u;
    for (int t = 0; t < BRIDGE_SSC_COUNT; t++) {
        if (active[t]) wanted_ssc_mask |= BRIDGE_SSC_BIT(t);
    }
    if (wanted_ssc_mask != 0u) {
        uint32_t avail_mask = bridge_ssc_available_mask(ctx->ssc);
        if ((wanted_ssc_mask & ~avail_mask) != 0u) {
            (void)bridge_ssc_refresh(ctx->ssc, false);
        }
    }

    /* If Android requested gravity but ADSP SSC has no native gravity SUID,
     * stream accel at the requested period so on_ssc_sample synthesizes LPF gravity. */
    if (active[BRIDGE_SSC_GRAVITY] && !bridge_ssc_has_sensor(ctx->ssc, BRIDGE_SSC_GRAVITY)) {
        active[BRIDGE_SSC_ACCEL] = true;
        if (period[BRIDGE_SSC_GRAVITY] < period[BRIDGE_SSC_ACCEL]) {
            period[BRIDGE_SSC_ACCEL] = period[BRIDGE_SSC_GRAVITY];
        }
    }

    for (int t = 0; t < BRIDGE_SSC_COUNT; t++) {
        (void)bridge_ssc_set_active(ctx->ssc, (bridge_ssc_type_t)t, active[t], period[t]);
    }
}

static void *sensor_thread_main(void *arg) {
    bridge_ctx_t *ctx = arg;
    int64_t last_health_ms = 0;

    while (!ctx->stop_requested) {
        bool any_sensor = false;
        bool any_health = false;
        uint32_t combined_mask = 0;
        int min_period = 1000;

        pthread_mutex_lock(&ctx->clients_lock);
        for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
            bridge_client_t *cl = ctx->clients[i];
            if (!cl || !cl->active || cl->closed || cl->kind != BRIDGE_SOCK_HAL) continue;
            if ((cl->topics & TOPIC_SENSORS) && cl->sensor_mask != 0) {
                any_sensor = true;
                combined_mask |= cl->sensor_mask;
                int p = cl->sensor_period_ms > 0 ? cl->sensor_period_ms : 100;
                if (p < min_period) min_period = p;
            }
            if (cl->topics & TOPIC_HEALTH) {
                any_health = true;
            }
        }
        pthread_mutex_unlock(&ctx->clients_lock);

        pthread_mutex_lock(&ctx->sensor_lock);
        bool dirty = ctx->sensor_dirty;
        ctx->sensor_dirty = false;
        bool has_hw_iio = (ctx->iio.accel_dir[0] || ctx->iio.gyro_dir[0] ||
                           ctx->iio.light_dir[0] || ctx->iio.prox_dir[0]);
        pthread_mutex_unlock(&ctx->sensor_lock);

        /* Continuous polling is ONLY needed when real continuous IIO sensors exist AND are enabled.
         * Hinge angle is strictly on-change: emit immediately on dirty/fold_changed, 0% CPU at rest! */
        bool need_continuous_poll = any_sensor && has_hw_iio &&
                                    ((combined_mask & (SENSOR_BIT_ACCEL | SENSOR_BIT_GYRO |
                                                       SENSOR_BIT_GRAVITY | SENSOR_BIT_LIGHT |
                                                       SENSOR_BIT_PROX)) != 0);
        bool need_ssc_retry = any_sensor && ctx->ssc &&
                              ((combined_mask & (SENSOR_BIT_ACCEL | SENSOR_BIT_GYRO |
                                                 SENSOR_BIT_GRAVITY | SENSOR_BIT_MAG |
                                                 SENSOR_BIT_LIGHT | SENSOR_BIT_PROX)) != 0) &&
                              ((bridge_ssc_available_mask(ctx->ssc) & BRIDGE_SSC_BIT(BRIDGE_SSC_ACCEL)) == 0u);
        if (dirty || need_ssc_retry) {
            sync_ssc_active_sensors(ctx);
        }

        if (!any_sensor && !any_health) {
            pthread_mutex_lock(&ctx->sensor_lock);
            if (!ctx->stop_requested && !ctx->sensor_dirty) {
                pthread_cond_wait(&ctx->sensor_cv, &ctx->sensor_lock);
            }
            pthread_mutex_unlock(&ctx->sensor_lock);
            continue;
        }

        if (any_sensor && (dirty || need_continuous_poll)) {
            sensor_sample_t s;
            sample_sensors(ctx, &s);
            sbuf_t sb;
            sbuf_init(&sb, 512);
            sbuf_append(&sb, "{\"event\":\"sensor_sample\",");
            append_sensor_fields(&sb, &s);
            sbuf_append_char(&sb, '}');
            bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_SENSORS, sb.data);
            sbuf_free(&sb);
        }

        if (any_health) {
            int64_t now_ms = boottime_ns() / 1000000LL;
            if (last_health_ms == 0 || now_ms - last_health_ms >= 15000) {
                last_health_ms = now_ms;
                char *hf = read_health_fields_json(ctx);
                if (hf) {
                    sbuf_t sb;
                    sbuf_init(&sb, strlen(hf) + 48);
                    sbuf_printf(&sb, "{\"event\":\"health_changed\",%s}", hf);
                    bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_HEALTH, sb.data);
                    sbuf_free(&sb);
                    free(hf);
                }
            }
        }

        pthread_mutex_lock(&ctx->sensor_lock);
        if (!ctx->stop_requested && !ctx->sensor_dirty) {
            if (!need_continuous_poll && !need_ssc_retry && !any_health) {
                pthread_cond_wait(&ctx->sensor_cv, &ctx->sensor_lock);
            } else {
                int wait_ms = need_continuous_poll ? min_period : (need_ssc_retry ? 2000 : 5000);
                if (wait_ms < 15) wait_ms = 15;
                if (wait_ms > 5000) wait_ms = 5000;
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec += wait_ms / 1000;
                ts.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec++;
                    ts.tv_nsec -= 1000000000L;
                }
                pthread_cond_timedwait(&ctx->sensor_cv, &ctx->sensor_lock, &ts);
            }
        }
        pthread_mutex_unlock(&ctx->sensor_lock);
    }
    return NULL;
}

void bridge_hal_start_sensors(bridge_ctx_t *ctx) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->sensor_lock);
    scan_iio_devices(&ctx->iio);
    pthread_mutex_unlock(&ctx->sensor_lock);
    ctx->ssc = bridge_ssc_init(on_ssc_sample, ctx);
    if (pthread_create(&ctx->sensor_thread, NULL, sensor_thread_main, ctx) == 0) {
        ctx->sensor_running = true;
    }
}

void bridge_hal_stop_sensors(bridge_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->sensor_running) {
        bridge_hal_notify_sensor_change(ctx);
        pthread_join(ctx->sensor_thread, NULL);
        ctx->sensor_running = false;
    }
    if (ctx->ssc) {
        bridge_ssc_destroy(ctx->ssc);
        ctx->ssc = NULL;
    }
}

void bridge_hal_notify_sensor_change(bridge_ctx_t *ctx) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->sensor_lock);
    ctx->sensor_dirty = true;
    pthread_cond_broadcast(&ctx->sensor_cv);
    pthread_mutex_unlock(&ctx->sensor_lock);
}

/* =========================================================================
 * 3. ModemManager + callaudiod
 * ========================================================================= */
static const char *mm_modem_state_str(int32_t st) {
    switch (st) {
    case -1: return "failed";
    case 1:  return "initializing";
    case 2:  return "locked";
    case 3:  return "disabled";
    case 4:  return "disabling";
    case 5:  return "enabling";
    case 6:  return "enabled";
    case 7:  return "searching";
    case 8:  return "registered";
    case 9:  return "disconnecting";
    case 10: return "connecting";
    case 11: return "connected";
    default: return "unknown";
    }
}

static const char *mm_access_tech_str(uint32_t mask) {
    if (mask & (1u << 15)) return "5G NR";
    if (mask & (1u << 14)) return "LTE";
    if (mask & ((1u << 8) | (1u << 7) | (1u << 6))) return "HSPA+";
    if (mask & (1u << 5)) return "UMTS";
    if (mask & (1u << 4)) return "EDGE";
    if (mask & ((1u << 1) | (1u << 2) | (1u << 3))) return "GSM";
    if (mask & ((1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13))) return "CDMA";
    return "Unknown";
}

static const char *mm_access_tech_code(uint32_t mask) {
    if (mask & (1u << 15)) return "5gnr";
    if (mask & (1u << 14)) return "lte";
    if (mask & ((1u << 8) | (1u << 7) | (1u << 6))) return "hspa";
    if (mask & (1u << 5)) return "umts";
    if (mask & (1u << 4)) return "edge";
    if (mask & ((1u << 1) | (1u << 2) | (1u << 3))) return "gsm";
    if (mask & ((1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13))) return "cdma";
    return "unknown";
}

static const char *mm_reg_state_str(uint32_t reg) {
    switch (reg) {
    case 1: return "home";
    case 2: return "searching";
    case 3: return "denied";
    case 5: return "roaming";
    case 6: return "home";      /* HOME_SMS_ONLY */
    case 7: return "roaming";   /* ROAMING_SMS_ONLY */
    case 8: return "searching"; /* EMERGENCY_ONLY */
    case 9: return "home";      /* HOME_CSFB_NOT_PREFERRED */
    case 10: return "roaming";  /* ROAMING_CSFB_NOT_PREFERRED */
    default: return "unknown";
    }
}

static int signal_pct_to_dbm(uint32_t pct) {
    if (pct == 0) return -120;
    if (pct > 100) pct = 100;
    return -113 + (int)((pct * 62u) / 100u);
}

static int signal_pct_to_level(uint32_t pct) {
    if (pct == 0) return 0;
    if (pct < 25) return 1;
    if (pct < 50) return 2;
    if (pct < 75) return 3;
    return 4;
}

typedef struct mm_bearer_info {
    bool connected;
    char iface[64];
    char apn[128];
    char ip[64];
    uint32_t prefix;
    char gateway[64];
    char dns1[64];
    char dns2[64];
    uint32_t mtu;
} mm_bearer_info_t;

static void read_mm_bearer_details(sd_bus *bus, const char *modem_path, mm_bearer_info_t *out) {
    memset(out, 0, sizeof(*out));
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_get_property(bus, MM_SVC, modem_path, MM_MODEM_IF, "Bearers", &err, &reply, "ao") < 0 || !reply) {
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        return;
    }
    mm_bearer_info_t fallback;
    memset(&fallback, 0, sizeof(fallback));
    bool have_fallback = false;
    if (sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
        const char *bpath = NULL;
        while (sd_bus_message_read_basic(reply, 'o', &bpath) > 0 && bpath && bpath[0]) {
            mm_bearer_info_t cur;
            memset(&cur, 0, sizeof(cur));

            sd_bus_error berr = SD_BUS_ERROR_NULL;
            int conn = 0;
            sd_bus_get_property_trivial(bus, MM_SVC, bpath, MM_BEARER_IF, "Connected", &berr, 'b', &conn);
            sd_bus_error_free(&berr);
            cur.connected = (conn != 0);

            char *ifstr = NULL;
            if (sd_bus_get_property_string(bus, MM_SVC, bpath, MM_BEARER_IF, "Interface", &berr, &ifstr) >= 0 && ifstr) {
                snprintf(cur.iface, sizeof(cur.iface), "%s", ifstr);
                free(ifstr);
            }
            sd_bus_error_free(&berr);

            sd_bus_message *prep = NULL;
            if (sd_bus_get_property(bus, MM_SVC, bpath, MM_BEARER_IF, "Properties", &berr, &prep, "a{sv}") >= 0 && prep) {
                if (sd_bus_message_enter_container(prep, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(prep, 'e', "sv") > 0) {
                        const char *k = NULL;
                        sd_bus_message_read_basic(prep, 's', &k);
                        if (k && strcmp(k, "apn") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(prep, "v", "s", &v) >= 0 && v) {
                                snprintf(cur.apn, sizeof(cur.apn), "%s", v);
                            }
                        } else {
                            sd_bus_message_skip(prep, "v");
                        }
                        sd_bus_message_exit_container(prep);
                    }
                    sd_bus_message_exit_container(prep);
                }
            }
            sd_bus_message_unref(prep);
            sd_bus_error_free(&berr);

            sd_bus_message *iprep = NULL;
            if (sd_bus_get_property(bus, MM_SVC, bpath, MM_BEARER_IF, "Ip4Config", &berr, &iprep, "a{sv}") >= 0 && iprep) {
                if (sd_bus_message_enter_container(iprep, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(iprep, 'e', "sv") > 0) {
                        const char *k = NULL;
                        sd_bus_message_read_basic(iprep, 's', &k);
                        if (k && strcmp(k, "address") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(iprep, "v", "s", &v) >= 0 && v)
                                snprintf(cur.ip, sizeof(cur.ip), "%s", v);
                        } else if (k && strcmp(k, "gateway") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(iprep, "v", "s", &v) >= 0 && v)
                                snprintf(cur.gateway, sizeof(cur.gateway), "%s", v);
                        } else if (k && strcmp(k, "dns1") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(iprep, "v", "s", &v) >= 0 && v)
                                snprintf(cur.dns1, sizeof(cur.dns1), "%s", v);
                        } else if (k && strcmp(k, "dns2") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(iprep, "v", "s", &v) >= 0 && v)
                                snprintf(cur.dns2, sizeof(cur.dns2), "%s", v);
                        } else if (k && strcmp(k, "prefix") == 0) {
                            uint32_t u = 0;
                            if (sd_bus_message_read(iprep, "v", "u", &u) >= 0)
                                cur.prefix = u;
                        } else if (k && strcmp(k, "mtu") == 0) {
                            uint32_t u = 0;
                            if (sd_bus_message_read(iprep, "v", "u", &u) >= 0)
                                cur.mtu = u;
                        } else {
                            sd_bus_message_skip(iprep, "v");
                        }
                        sd_bus_message_exit_container(iprep);
                    }
                    sd_bus_message_exit_container(iprep);
                }
            }
            sd_bus_message_unref(iprep);
            sd_bus_error_free(&berr);

            if (cur.connected) {
                *out = cur;
                break;
            }
            if (!have_fallback || (!fallback.apn[0] && cur.apn[0]) || (!fallback.ip[0] && cur.ip[0])) {
                fallback = cur;
                have_fallback = true;
            }
        }
        sd_bus_message_exit_container(reply);
    }
    if (!out->connected && have_fallback) {
        *out = fallback;
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

static void read_mm_bearer_info(sd_bus *bus, const char *modem_path,
                                bool *connected_out, char *iface_out, size_t iface_sz,
                                char *apn_out, size_t apn_sz, char *ip_out, size_t ip_sz) {
    mm_bearer_info_t b;
    read_mm_bearer_details(bus, modem_path, &b);
    if (connected_out) *connected_out = b.connected;
    if (iface_out && iface_sz > 0) snprintf(iface_out, iface_sz, "%s", b.iface);
    if (apn_out && apn_sz > 0) snprintf(apn_out, apn_sz, "%s", b.apn);
    if (ip_out && ip_sz > 0) snprintf(ip_out, ip_sz, "%s", b.ip);
}

static const char *mm_call_dir_str(int32_t d) {
    return d == 1 ? "incoming" : (d == 2 ? "outgoing" : "unknown");
}

static const char *mm_call_state_str(int32_t st) {
    switch (st) {
    case 1: return "dialing";
    case 2: return "ringing_out";
    case 3: return "ringing_in";
    case 4: return "active";
    case 5: return "held";
    case 6: return "waiting";
    case 7: return "terminated";
    default: return "unknown";
    }
}

static const char *mm_call_reason_str(int32_t r) {
    switch (r) {
    case 1: return "outgoing_started";
    case 2: return "incoming_new";
    case 3: return "accepted";
    case 4: return "terminated";
    case 5: return "refused_or_busy";
    case 6: return "error";
    case 7: return "audio_setup_failed";
    case 8: return "transferred";
    case 9: return "deflected";
    default: return "unknown";
    }
}

static const char *mm_sms_state_str(uint32_t st) {
    switch (st) {
    case 1: return "stored";
    case 2: return "receiving";
    case 3: return "received";
    case 4: return "sending";
    case 5: return "sent";
    default: return "unknown";
    }
}

static const char *mm_sms_pdu_str(uint32_t p) {
    switch (p) {
    case 1: return "deliver";
    case 2: return "submit";
    case 3: return "status_report";
    default: return "unknown";
    }
}

static bool find_primary_modem(sd_bus *bus, char *out_path, size_t out_sz) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool found = false;
    if (sd_bus_call_method(bus, MM_SVC, MM_PATH, DBUS_OBJMGR_IF,
                           "GetManagedObjects", &err, &reply, "") < 0) {
        goto out;
    }
    if (sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}") < 0) goto out;
    while (sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0 && !found) {
        const char *path = NULL;
        sd_bus_message_read_basic(reply, 'o', &path);
        if (sd_bus_message_enter_container(reply, 'a', "{sa{sv}}") >= 0) {
            while (sd_bus_message_enter_container(reply, 'e', "sa{sv}") > 0) {
                const char *iface = NULL;
                sd_bus_message_read_basic(reply, 's', &iface);
                if (iface && strcmp(iface, MM_MODEM_IF) == 0 && path) {
                    snprintf(out_path, out_sz, "%s", path);
                    found = true;
                }
                sd_bus_message_skip(reply, "a{sv}");
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

static char *read_call_json_on_bus(sd_bus *bus, const char *call_path) {
    if (!bus || !call_path || !call_path[0]) return strdup("{}");
    sd_bus_error err = SD_BUS_ERROR_NULL;
    char *number = NULL;
    int32_t direction = 0, state = 0, reason = 0;
    int multiparty = 0;

    sd_bus_get_property_string(bus, MM_SVC, call_path, MM_CALL_IF, "Number", &err, &number);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, call_path, MM_CALL_IF, "Direction", &err, 'i', &direction);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, call_path, MM_CALL_IF, "State", &err, 'i', &state);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, call_path, MM_CALL_IF, "StateReason", &err, 'i', &reason);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, call_path, MM_CALL_IF, "Multiparty", &err, 'b', &multiparty);
    sd_bus_error_free(&err);

    sbuf_t sb;
    sbuf_init(&sb, 256);
    sbuf_append(&sb, "{\"slot\":0,\"path\":");
    sbuf_append_json_str(&sb, call_path);
    sbuf_append(&sb, ",\"number\":");
    sbuf_append_json_str(&sb, number ? number : "");
    sbuf_printf(&sb, ",\"direction\":\"%s\",\"state\":\"%s\",\"stateReason\":\"%s\",\"multiparty\":%s}",
                mm_call_dir_str(direction), mm_call_state_str(state),
                mm_call_reason_str(reason), multiparty ? "true" : "false");
    free(number);
    return sbuf_detach(&sb);
}

static char *read_sms_json_with_meta(sd_bus *bus, const char *sms_path,
                                     uint32_t *state_out, uint32_t *pdu_out) {
    if (state_out) *state_out = 0;
    if (pdu_out) *pdu_out = 0;
    if (!bus || !sms_path || !sms_path[0]) return strdup("{}");
    sd_bus_error err = SD_BUS_ERROR_NULL;
    char *number = NULL, *text = NULL, *ts = NULL;
    uint32_t state = 0, pdu = 0;

    sd_bus_get_property_string(bus, MM_SVC, sms_path, MM_SMS_IF, "Number", &err, &number);
    sd_bus_error_free(&err);
    sd_bus_get_property_string(bus, MM_SVC, sms_path, MM_SMS_IF, "Text", &err, &text);
    sd_bus_error_free(&err);
    sd_bus_get_property_string(bus, MM_SVC, sms_path, MM_SMS_IF, "Timestamp", &err, &ts);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, sms_path, MM_SMS_IF, "State", &err, 'u', &state);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, sms_path, MM_SMS_IF, "PduType", &err, 'u', &pdu);
    sd_bus_error_free(&err);

    if (state_out) *state_out = state;
    if (pdu_out) *pdu_out = pdu;

    sbuf_t sb;
    sbuf_init(&sb, 512);
    sbuf_append(&sb, "{\"slot\":0,\"path\":");
    sbuf_append_json_str(&sb, sms_path);
    sbuf_append(&sb, ",\"number\":");
    sbuf_append_json_str(&sb, number ? number : "");
    sbuf_append(&sb, ",\"text\":");
    sbuf_append_json_str(&sb, text ? text : "");
    sbuf_append(&sb, ",\"timestamp\":");
    sbuf_append_json_str(&sb, ts ? ts : "");
    sbuf_printf(&sb, ",\"state\":\"%s\",\"pduType\":\"%s\"}",
                mm_sms_state_str(state), mm_sms_pdu_str(pdu));
    free(number);
    free(text);
    free(ts);
    return sbuf_detach(&sb);
}

static char *read_sms_json_on_bus(sd_bus *bus, const char *sms_path) {
    return read_sms_json_with_meta(bus, sms_path, NULL, NULL);
}

static bool mm_sms_already_emitted(const bridge_ctx_t *ctx, const char *sms_path) {
    if (!ctx || !sms_path || !sms_path[0]) return true;
    for (int i = 0; i < 32; i++) {
        if (ctx->mm_sms_emitted[i][0] && strcmp(ctx->mm_sms_emitted[i], sms_path) == 0) {
            return true;
        }
    }
    return false;
}

static void mm_sms_mark_emitted(bridge_ctx_t *ctx, const char *sms_path) {
    if (!ctx || !sms_path || !sms_path[0]) return;
    int idx = ctx->mm_sms_emitted_idx % 32;
    snprintf(ctx->mm_sms_emitted[idx], sizeof(ctx->mm_sms_emitted[idx]), "%s", sms_path);
    ctx->mm_sms_emitted_idx = (idx + 1) % 32;
}

static void maybe_broadcast_received_sms(bridge_ctx_t *ctx, const char *sms_path) {
    if (!ctx || !ctx->ev_sys_bus || !sms_path || !sms_path[0]) return;
    if (mm_sms_already_emitted(ctx, sms_path)) return;

    uint32_t state = 0, pdu = 0;
    char *sj = read_sms_json_with_meta(ctx->ev_sys_bus, sms_path, &state, &pdu);
    if (!sj) return;

    /* Multipart SMS arrives in State=2 ("receiving") with empty Text until all parts
     * are reassembled and ModemManager transitions State -> 3 ("received"). Wait for
     * State=3 before emitting sms_received so Android receives the full body. */
    if (state == 3u && pdu != 2u) {
        mm_sms_mark_emitted(ctx, sms_path);
        sbuf_t sb;
        sbuf_init(&sb, strlen(sj) + 32);
        sbuf_printf(&sb, "{\"event\":\"sms_received\",\"sms\":%s}", sj);
        bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_SMS, sb.data);
        sbuf_free(&sb);
    }
    free(sj);
}

static int on_mm_call_added(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *call_path = NULL;
    if (sd_bus_message_read(m, "o", &call_path) < 0 || !call_path) return 0;
    char *cj = read_call_json_on_bus(ctx->ev_sys_bus, call_path);
    if (cj) {
        sbuf_t sb;
        sbuf_init(&sb, strlen(cj) + 32);
        sbuf_printf(&sb, "{\"event\":\"call_state\",\"call\":%s}", cj);
        bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_CALLS, sb.data);
        sbuf_free(&sb);
        free(cj);
    }
    return 0;
}

static int on_mm_call_state_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *call_path = sd_bus_message_get_path(m);
    if (!call_path) return 0;
    char *cj = read_call_json_on_bus(ctx->ev_sys_bus, call_path);
    if (cj) {
        sbuf_t sb;
        sbuf_init(&sb, strlen(cj) + 32);
        sbuf_printf(&sb, "{\"event\":\"call_state\",\"call\":%s}", cj);
        bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_CALLS, sb.data);
        sbuf_free(&sb);
        free(cj);
    }
    return 0;
}

static int on_mm_sms_added(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *sms_path = NULL;
    int received = 0;
    if (sd_bus_message_read(m, "ob", &sms_path, &received) < 0 || !sms_path || !received) return 0;
    maybe_broadcast_received_sms(ctx, sms_path);
    return 0;
}

static int on_mm_sms_props_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    const char *sms_path = sd_bus_message_get_path(m);
    if (!sms_path || !sms_path[0]) return 0;
    maybe_broadcast_received_sms(ctx, sms_path);
    return 0;
}

/* =========================================================================
 * 3b. GNSS / GPS (ModemManager1.Modem.Location over System D-Bus)
 * ========================================================================= */
typedef struct gnss_fix {
    bool has_fix;
    bool has_raw_latlon;
    double latitude;
    double longitude;
    bool has_altitude;
    double altitude;
    bool has_speed;
    double speed_mps;
    bool has_bearing;
    double bearing_deg;
    bool has_accuracy;
    double accuracy_m;
    bool has_vert_accuracy;
    double vert_accuracy_m;
    int satellites;
    double hdop;
    char utc[64];
    char raw_utc[64];
    int64_t timestamp_ms;
    int64_t elapsed_realtime_ns;
    char nmea[4096];
} gnss_fix_t;

static int64_t realtime_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool has_hal_gnss_subscribers(bridge_ctx_t *ctx) {
    bool any = false;
    pthread_mutex_lock(&ctx->clients_lock);
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
        bridge_client_t *cl = ctx->clients[i];
        if (cl && cl->active && !cl->closed &&
            cl->kind == BRIDGE_SOCK_HAL && (cl->topics & TOPIC_GNSS)) {
            any = true;
            break;
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);
    return any;
}

static int parse_two_digits(const char *s) {
    if (!s || !isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1])) return -1;
    return (s[0] - '0') * 10 + (s[1] - '0');
}

static bool parse_nmea_hhmmss(const char *s, int *hh, int *mm, int *ss, int *ms) {
    if (!s || strlen(s) < 6) return false;
    int h = parse_two_digits(s);
    int m = parse_two_digits(s + 2);
    int sec = parse_two_digits(s + 4);
    if (h < 0 || h > 23 || m < 0 || m > 59 || sec < 0 || sec > 60) return false;
    int msec = 0;
    if (s[6] == '.') {
        int mult = 100;
        for (const char *p = s + 7; *p && isdigit((unsigned char)*p) && mult >= 1; p++) {
            msec += (*p - '0') * mult;
            mult /= 10;
        }
    }
    *hh = h;
    *mm = m;
    *ss = sec;
    *ms = msec;
    return true;
}

static bool parse_nmea_ddmmyy(const char *s, int *year, int *month, int *day) {
    if (!s || strlen(s) < 6) return false;
    int d = parse_two_digits(s);
    int mo = parse_two_digits(s + 2);
    int yy = parse_two_digits(s + 4);
    if (d < 1 || d > 31 || mo < 1 || mo > 12 || yy < 0) return false;
    *day = d;
    *month = mo;
    *year = (yy >= 80) ? (1900 + yy) : (2000 + yy);
    return true;
}

static bool parse_iso8601_utc(const char *s, char *utc_out, size_t utc_sz, int64_t *ts_ms_out) {
    if (!s || !s[0]) return false;
    int yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(s, "%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hh, &mm, &ss) == 6 &&
        yr >= 1970 && mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31 &&
        hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59 && ss >= 0 && ss <= 60) {
        int ms = 0;
        const char *dot = strchr(s, '.');
        if (dot) {
            int mult = 100;
            for (const char *p = dot + 1; *p && isdigit((unsigned char)*p) && mult >= 1; p++) {
                ms += (*p - '0') * mult;
                mult /= 10;
            }
        }
        struct tm tmv;
        memset(&tmv, 0, sizeof(tmv));
        tmv.tm_year = yr - 1900;
        tmv.tm_mon = mo - 1;
        tmv.tm_mday = dy;
        tmv.tm_hour = hh;
        tmv.tm_min = mm;
        tmv.tm_sec = ss;
        time_t ep = timegm(&tmv);
        if (ep >= 0) {
            if (ts_ms_out) *ts_ms_out = (int64_t)ep * 1000LL + ms;
            if (utc_out && utc_sz > 0) {
                if (ms > 0) {
                    snprintf(utc_out, utc_sz, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                             yr, mo, dy, hh, mm, ss, ms);
                } else {
                    snprintf(utc_out, utc_sz, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                             yr, mo, dy, hh, mm, ss);
                }
            }
            return true;
        }
    }
    return false;
}

static void format_utc_from_parts(bool has_date, int yr, int mo, int dy,
                                  int hh, int mm, int ss, int ms,
                                  char *utc_out, size_t utc_sz, int64_t *ts_ms_out) {
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    time_t now_s = time(NULL);
    if (has_date) {
        tmv.tm_year = yr - 1900;
        tmv.tm_mon = mo - 1;
        tmv.tm_mday = dy;
    } else {
        gmtime_r(&now_s, &tmv);
    }
    tmv.tm_hour = hh;
    tmv.tm_min = mm;
    tmv.tm_sec = ss;
    time_t ep = timegm(&tmv);
    if (!has_date && ep >= 0) {
        /* Handle UTC midnight rollover when GPS_RAW only supplies hhmmss */
        if (ep - now_s > 43200) ep -= 86400;
        else if (now_s - ep > 43200) ep += 86400;
        gmtime_r(&ep, &tmv);
    }
    if (ep >= 0) {
        if (ts_ms_out) *ts_ms_out = (int64_t)ep * 1000LL + ms;
        if (utc_out && utc_sz > 0) {
            if (ms > 0) {
                snprintf(utc_out, utc_sz, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                         tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                         tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
            } else {
                snprintf(utc_out, utc_sz, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                         tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                         tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
            }
        }
    }
}

static bool parse_nmea_coord(const char *val, const char *hemi, bool is_lon, double *out) {
    if (!val || !val[0] || !hemi || !hemi[0] || !out) return false;
    char h = (char)toupper((unsigned char)hemi[0]);
    if (is_lon) {
        if (h != 'E' && h != 'W') return false;
    } else {
        if (h != 'N' && h != 'S') return false;
    }
    char *end = NULL;
    double raw = strtod(val, &end);
    if (end == val || !isfinite(raw) || raw < 0.0) return false;
    int deg = (int)(raw / 100.0);
    double mins = raw - (double)deg * 100.0;
    if (mins < 0.0 || mins >= 60.0) return false;
    double dec = (double)deg + mins / 60.0;
    if (h == 'S' || h == 'W') dec = -dec;
    if (is_lon && (dec < -180.0 || dec > 180.0)) return false;
    if (!is_lon && (dec < -90.0 || dec > 90.0)) return false;
    *out = dec;
    return true;
}

static bool verify_nmea_checksum(const char *sentence) {
    if (!sentence || sentence[0] != '$') return false;
    const char *star = strchr(sentence, '*');
    if (!star) return true; /* No checksum field present */
    if (!isxdigit((unsigned char)star[1]) || !isxdigit((unsigned char)star[2])) return false;
    uint8_t calc = 0;
    for (const char *p = sentence + 1; p < star; p++) {
        calc ^= (uint8_t)(*p);
    }
    char hex[3] = { star[1], star[2], '\0' };
    unsigned long expected = strtoul(hex, NULL, 16);
    return calc == (uint8_t)expected;
}

static int split_nmea_fields(char *line, char **fields, int max_fields) {
    int n = 0;
    char *p = line;
    while (p && n < max_fields) {
        fields[n++] = p;
        char *comma = strchr(p, ',');
        if (!comma) break;
        *comma = '\0';
        p = comma + 1;
    }
    return n;
}

static void parse_nmea_into_fix(gnss_fix_t *f) {
    if (!f || !f->nmea[0]) return;

    bool have_nmea_time = false, have_nmea_date = false;
    int nhh = 0, nmm = 0, nss = 0, nms = 0;
    int nyr = 0, nmo = 0, ndy = 0;
    bool nmea_saw_fix = false;
    bool nmea_saw_void = false;

    const char *p = f->nmea;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\r' && *eol != '\n') eol++;
        size_t len = (size_t)(eol - p);
        if (len >= 6 && p[0] == '$') {
            char line[256];
            if (len >= sizeof(line)) len = sizeof(line) - 1;
            memcpy(line, p, len);
            line[len] = '\0';

            if (verify_nmea_checksum(line)) {
                char *star = strchr(line, '*');
                if (star) *star = '\0';

                char *fld[24];
                int nf = split_nmea_fields(line, fld, 24);
                if (nf >= 3 && strlen(fld[0]) >= 6) {
                    const char *stype = fld[0] + strlen(fld[0]) - 3;
                    if (strcmp(stype, "RMC") == 0 && nf >= 10) {
                        if (parse_nmea_hhmmss(fld[1], &nhh, &nmm, &nss, &nms)) {
                            have_nmea_time = true;
                        }
                        if (parse_nmea_ddmmyy(fld[9], &nyr, &nmo, &ndy)) {
                            have_nmea_date = true;
                        }
                        if (fld[2][0] == 'A') {
                            nmea_saw_fix = true;
                            double lat = 0.0, lon = 0.0;
                            if (!f->has_raw_latlon &&
                                parse_nmea_coord(fld[3], fld[4], false, &lat) &&
                                parse_nmea_coord(fld[5], fld[6], true, &lon)) {
                                f->latitude = lat;
                                f->longitude = lon;
                                f->has_fix = true;
                            }
                            if (fld[7][0]) {
                                char *end = NULL;
                                double knots = strtod(fld[7], &end);
                                if (end != fld[7] && isfinite(knots) && knots >= 0.0) {
                                    f->speed_mps = knots * 0.514444444;
                                    f->has_speed = true;
                                }
                            }
                            if (fld[8][0]) {
                                char *end = NULL;
                                double brg = strtod(fld[8], &end);
                                if (end != fld[8] && isfinite(brg) && brg >= 0.0 && brg <= 360.0) {
                                    f->bearing_deg = brg;
                                    f->has_bearing = true;
                                }
                            }
                        } else if (fld[2][0] == 'V') {
                            nmea_saw_void = true;
                        }
                    } else if (strcmp(stype, "GGA") == 0 && nf >= 10) {
                        if (!have_nmea_time && parse_nmea_hhmmss(fld[1], &nhh, &nmm, &nss, &nms)) {
                            have_nmea_time = true;
                        }
                        int qual = fld[6][0] ? atoi(fld[6]) : 0;
                        if (fld[7][0]) {
                            int sats = atoi(fld[7]);
                            if (sats >= 0 && sats <= 128) f->satellites = sats;
                        }
                        if (fld[8][0]) {
                            char *end = NULL;
                            double hd = strtod(fld[8], &end);
                            if (end != fld[8] && isfinite(hd) && hd > 0.0 && hd < 99.9) {
                                f->hdop = hd;
                                f->accuracy_m = hd * 5.0;
                                f->has_accuracy = true;
                            }
                        }
                        if (qual >= 1) {
                            nmea_saw_fix = true;
                            double lat = 0.0, lon = 0.0;
                            if (!f->has_raw_latlon &&
                                parse_nmea_coord(fld[2], fld[3], false, &lat) &&
                                parse_nmea_coord(fld[4], fld[5], true, &lon)) {
                                f->latitude = lat;
                                f->longitude = lon;
                                f->has_fix = true;
                            }
                            if (!f->has_altitude && fld[9][0]) {
                                char *end = NULL;
                                double alt = strtod(fld[9], &end);
                                if (end != fld[9] && isfinite(alt)) {
                                    f->altitude = alt;
                                    f->has_altitude = true;
                                }
                            }
                        } else {
                            nmea_saw_void = true;
                        }
                    } else if (strcmp(stype, "GSA") == 0 && nf >= 18) {
                        if (!f->has_accuracy && fld[16][0]) {
                            char *end = NULL;
                            double hd = strtod(fld[16], &end);
                            if (end != fld[16] && isfinite(hd) && hd > 0.0 && hd < 99.9) {
                                f->hdop = hd;
                                f->accuracy_m = hd * 5.0;
                                f->has_accuracy = true;
                            }
                        }
                        if (fld[17][0]) {
                            char *end = NULL;
                            double vd = strtod(fld[17], &end);
                            if (end != fld[17] && isfinite(vd) && vd > 0.0 && vd < 99.9) {
                                f->vert_accuracy_m = vd * 5.0;
                                f->has_vert_accuracy = true;
                            }
                        }
                    }
                }
            }
        }
        p = eol;
        while (*p == '\r' || *p == '\n') p++;
    }

    /* Guard against zeroed (0,0) GPS_RAW when NMEA explicitly reports void/no-fix */
    if (f->has_raw_latlon && nmea_saw_void && !nmea_saw_fix &&
        fabs(f->latitude) < 1e-9 && fabs(f->longitude) < 1e-9) {
        f->has_fix = false;
    }

    /* Resolve UTC string and epoch milliseconds cleanly from GPS_RAW + NMEA */
    if (f->raw_utc[0]) {
        if (!parse_iso8601_utc(f->raw_utc, f->utc, sizeof(f->utc), &f->timestamp_ms)) {
            int rh = 0, rm = 0, rs = 0, rms = 0;
            if (parse_nmea_hhmmss(f->raw_utc, &rh, &rm, &rs, &rms)) {
                format_utc_from_parts(have_nmea_date, nyr, nmo, ndy, rh, rm, rs, rms,
                                      f->utc, sizeof(f->utc), &f->timestamp_ms);
            } else {
                snprintf(f->utc, sizeof(f->utc), "%s", f->raw_utc);
            }
        }
    } else if (have_nmea_time) {
        format_utc_from_parts(have_nmea_date, nyr, nmo, ndy, nhh, nmm, nss, nms,
                              f->utc, sizeof(f->utc), &f->timestamp_ms);
    }
}

static void finalize_gnss_fix(gnss_fix_t *f) {
    if (!f) return;
    f->elapsed_realtime_ns = boottime_ns();
    if (f->nmea[0]) {
        parse_nmea_into_fix(f);
    } else if (f->raw_utc[0]) {
        if (!parse_iso8601_utc(f->raw_utc, f->utc, sizeof(f->utc), &f->timestamp_ms)) {
            int rh = 0, rm = 0, rs = 0, rms = 0;
            if (parse_nmea_hhmmss(f->raw_utc, &rh, &rm, &rs, &rms)) {
                format_utc_from_parts(false, 0, 0, 0, rh, rm, rs, rms,
                                      f->utc, sizeof(f->utc), &f->timestamp_ms);
            } else {
                snprintf(f->utc, sizeof(f->utc), "%s", f->raw_utc);
            }
        }
    }
    if (f->has_fix && f->timestamp_ms <= 0) {
        f->timestamp_ms = realtime_ms();
    }
    if (!isfinite(f->latitude)) f->latitude = 0.0;
    if (!isfinite(f->longitude)) f->longitude = 0.0;
    if (!isfinite(f->altitude)) { f->altitude = 0.0; f->has_altitude = false; }
    if (!isfinite(f->speed_mps)) { f->speed_mps = 0.0; f->has_speed = false; }
    if (!isfinite(f->bearing_deg)) { f->bearing_deg = 0.0; f->has_bearing = false; }
    if (!isfinite(f->accuracy_m)) { f->accuracy_m = 0.0; f->has_accuracy = false; }
    if (!isfinite(f->vert_accuracy_m)) { f->vert_accuracy_m = 0.0; f->has_vert_accuracy = false; }
    if (!isfinite(f->hdop)) f->hdop = 0.0;
}

static bool parse_mm_location_dict(sd_bus_message *m, gnss_fix_t *out) {
    memset(out, 0, sizeof(*out));
    if (sd_bus_message_enter_container(m, 'a', "{uv}") < 0) return false;
    bool got_any = false;
    while (sd_bus_message_enter_container(m, 'e', "uv") > 0) {
        uint32_t src = 0;
        if (sd_bus_message_read_basic(m, 'u', &src) < 0) {
            sd_bus_message_exit_container(m);
            break;
        }
        char vtype = 0;
        const char *vcont = NULL;
        if (sd_bus_message_peek_type(m, &vtype, &vcont) > 0 && vtype == 'v' && vcont) {
            if (src == MM_LOC_SRC_GPS_RAW && strcmp(vcont, "a{sv}") == 0) {
                if (sd_bus_message_enter_container(m, 'v', "a{sv}") >= 0) {
                    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
                        bool got_lat = false, got_lon = false;
                        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                            const char *k = NULL;
                            sd_bus_message_read_basic(m, 's', &k);
                            if (k && strcmp(k, "latitude") == 0) {
                                double v = 0.0;
                                if (sd_bus_message_read(m, "v", "d", &v) >= 0 &&
                                    isfinite(v) && v >= -90.0 && v <= 90.0) {
                                    out->latitude = v;
                                    got_lat = true;
                                }
                            } else if (k && strcmp(k, "longitude") == 0) {
                                double v = 0.0;
                                if (sd_bus_message_read(m, "v", "d", &v) >= 0 &&
                                    isfinite(v) && v >= -180.0 && v <= 180.0) {
                                    out->longitude = v;
                                    got_lon = true;
                                }
                            } else if (k && strcmp(k, "altitude") == 0) {
                                double v = 0.0;
                                if (sd_bus_message_read(m, "v", "d", &v) >= 0 && isfinite(v)) {
                                    out->altitude = v;
                                    out->has_altitude = true;
                                }
                            } else if (k && strcmp(k, "utc-time") == 0) {
                                const char *s = NULL;
                                if (sd_bus_message_read(m, "v", "s", &s) >= 0 && s && s[0]) {
                                    snprintf(out->raw_utc, sizeof(out->raw_utc), "%s", s);
                                }
                            } else {
                                sd_bus_message_skip(m, "v");
                            }
                            sd_bus_message_exit_container(m);
                        }
                        sd_bus_message_exit_container(m);
                        if (got_lat && got_lon) {
                            out->has_raw_latlon = true;
                            out->has_fix = true;
                            got_any = true;
                        }
                    }
                    sd_bus_message_exit_container(m);
                }
            } else if (src == MM_LOC_SRC_GPS_NMEA && strcmp(vcont, "s") == 0) {
                const char *ns = NULL;
                if (sd_bus_message_read(m, "v", "s", &ns) >= 0 && ns && ns[0]) {
                    snprintf(out->nmea, sizeof(out->nmea), "%s", ns);
                    got_any = true;
                }
            } else {
                sd_bus_message_skip(m, "v");
            }
        } else {
            sd_bus_message_skip(m, "v");
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
    finalize_gnss_fix(out);
    return got_any;
}

static char *gnss_fix_fields_json(const gnss_fix_t *f, bool available, bool active) {
    sbuf_t sb;
    sbuf_init(&sb, 512 + strlen(f->nmea));
    sbuf_printf(&sb, "\"available\":%s,\"active\":%s,\"hasFix\":%s,"
                     "\"latitude\":%.7f,\"longitude\":%.7f,"
                     "\"hasAltitude\":%s,\"altitude\":%.2f,"
                     "\"hasSpeed\":%s,\"speedMps\":%.3f,"
                     "\"hasBearing\":%s,\"bearingDeg\":%.2f,"
                     "\"hasAccuracy\":%s,\"accuracyM\":%.2f,"
                     "\"hasVerticalAccuracy\":%s,\"verticalAccuracyM\":%.2f,"
                     "\"satellites\":%d,\"hdop\":%.2f,\"utc\":",
                available ? "true" : "false",
                active ? "true" : "false",
                f->has_fix ? "true" : "false",
                f->latitude, f->longitude,
                f->has_altitude ? "true" : "false", f->altitude,
                f->has_speed ? "true" : "false", f->speed_mps,
                f->has_bearing ? "true" : "false", f->bearing_deg,
                f->has_accuracy ? "true" : "false", f->accuracy_m,
                f->has_vert_accuracy ? "true" : "false", f->vert_accuracy_m,
                f->satellites, f->hdop);
    sbuf_append_json_str(&sb, f->utc);
    sbuf_printf(&sb, ",\"timestampMs\":%lld,\"elapsedRealtimeNs\":%lld,\"nmea\":",
                (long long)f->timestamp_ms, (long long)f->elapsed_realtime_ns);
    sbuf_append_json_str(&sb, f->nmea);
    return sbuf_detach(&sb);
}

static uint32_t fnv1a_32(const char *s) {
    uint32_t h = 2166136261u;
    if (!s) return h;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static bool query_mm_location_on_bus(sd_bus *bus, const char *modem_path, gnss_fix_t *out) {
    memset(out, 0, sizeof(*out));
    out->elapsed_realtime_ns = boottime_ns();
    if (!bus || !modem_path || !modem_path[0]) return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = false;
    if (sd_bus_call_method(bus, MM_SVC, modem_path, MM_LOCATION_IF, "GetLocation",
                           &err, &reply, "") >= 0 && reply) {
        parse_mm_location_dict(reply, out);
        ok = true;
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    if (!ok) {
        sd_bus_message *prop = NULL;
        if (sd_bus_get_property(bus, MM_SVC, modem_path, MM_LOCATION_IF, "Location",
                                &err, &prop, "a{uv}") >= 0 && prop) {
            parse_mm_location_dict(prop, out);
            ok = true;
        }
        sd_bus_message_unref(prop);
        sd_bus_error_free(&err);
    }
    return ok;
}

static int on_mm_location_props_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_err) {
    (void)ret_err;
    bridge_ctx_t *ctx = userdata;
    if (!has_hal_gnss_subscribers(ctx)) return 0;

    const char *iface = NULL;
    if (sd_bus_message_read(m, "s", &iface) < 0 || !iface ||
        strcmp(iface, MM_LOCATION_IF) != 0) {
        return 0;
    }

    gnss_fix_t fix;
    memset(&fix, 0, sizeof(fix));
    bool got_inline = false;
    bool loc_invalidated = false;

    if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
            const char *k = NULL;
            sd_bus_message_read_basic(m, 's', &k);
            if (k && strcmp(k, "Location") == 0) {
                char vt = 0;
                const char *vc = NULL;
                if (sd_bus_message_peek_type(m, &vt, &vc) > 0 && vt == 'v' && vc &&
                    strcmp(vc, "a{uv}") == 0) {
                    if (sd_bus_message_enter_container(m, 'v', "a{uv}") >= 0) {
                        parse_mm_location_dict(m, &fix);
                        got_inline = true;
                        sd_bus_message_exit_container(m);
                    }
                } else {
                    sd_bus_message_skip(m, "v");
                    loc_invalidated = true;
                }
            } else {
                sd_bus_message_skip(m, "v");
            }
            sd_bus_message_exit_container(m);
        }
        sd_bus_message_exit_container(m);
    }

    if (sd_bus_message_enter_container(m, 'a', "s") >= 0) {
        const char *inv = NULL;
        while (sd_bus_message_read_basic(m, 's', &inv) > 0) {
            if (inv && strcmp(inv, "Location") == 0) loc_invalidated = true;
        }
        sd_bus_message_exit_container(m);
    }

    if (!got_inline && loc_invalidated) {
        const char *mpath = sd_bus_message_get_path(m);
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            char fallback_modem[256] = {0};
            if ((!mpath || !mpath[0]) && find_primary_modem(bus, fallback_modem, sizeof(fallback_modem))) {
                mpath = fallback_modem;
            }
            if (mpath && mpath[0]) {
                got_inline = query_mm_location_on_bus(bus, mpath, &fix);
            }
            bridge_release_sys_bus(ctx);
        }
    }

    if (!got_inline || (!fix.has_fix && !fix.nmea[0])) return 0;

    char key[512];
    snprintf(key, sizeof(key), "%d|%.6f|%.6f|%.1f|%.32s|%zu|%08x",
             fix.has_fix ? 1 : 0, fix.latitude, fix.longitude, fix.altitude,
             fix.utc, strlen(fix.nmea), fnv1a_32(fix.nmea));

    int64_t now_ms = fix.elapsed_realtime_ns / 1000000LL;
    bool active = false;
    bool skip = false;
    pthread_mutex_lock(&ctx->gnss_lock);
    active = ctx->gnss_started;
    if (strcmp(key, ctx->last_gnss_key) == 0 && (now_ms - ctx->last_gnss_ev_ms) < 500) {
        skip = true;
    } else {
        snprintf(ctx->last_gnss_key, sizeof(ctx->last_gnss_key), "%s", key);
        ctx->last_gnss_ev_ms = now_ms;
    }
    pthread_mutex_unlock(&ctx->gnss_lock);

    if (skip) return 0;

    char *fields = gnss_fix_fields_json(&fix, true, active);
    if (fields) {
        sbuf_t sb;
        sbuf_init(&sb, strlen(fields) + 48);
        sbuf_printf(&sb, "{\"event\":\"gnss_location\",%s}", fields);
        bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_GNSS, sb.data);
        sbuf_free(&sb);
        free(fields);
    }
    return 0;
}

static void gnss_disable_on_modem_locked(bridge_ctx_t *ctx) {
    char saved_modem[256] = {0};
    bool saved_sig = ctx->gnss_have_saved_state ? ctx->gnss_saved_signals : false;
    snprintf(saved_modem, sizeof(saved_modem), "%s", ctx->gnss_modem_path);
    ctx->gnss_started = false;
    ctx->gnss_have_saved_state = false;
    ctx->gnss_enabled_sources &= ~MM_LOC_GPS_MASK;

    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return;

    char modem[256] = {0};
    if (!find_primary_modem(bus, modem, sizeof(modem)) && saved_modem[0]) {
        snprintf(modem, sizeof(modem), "%s", saved_modem);
    }
    if (modem[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        uint32_t cur_enabled = 0;
        sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_LOCATION_IF, "Enabled",
                                    &err, 'u', &cur_enabled);
        sd_bus_error_free(&err);
        uint32_t target = cur_enabled & ~MM_LOC_GPS_MASK;
        sd_bus_message *reply = NULL;
        sd_bus_call_method(bus, MM_SVC, modem, MM_LOCATION_IF, "Setup",
                           &err, &reply, "ub", target, saved_sig ? 1 : 0);
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        ctx->gnss_enabled_sources = target;
    }
    bridge_release_sys_bus(ctx);
}

/* =========================================================================
 * 3c. Direct AF_QIPCRTR QMI_LOC GNSS Fallback (SM8845 / MPSS.DE.9.0)
 *
 * On SM8845 MPSS.DE.9.0, ModemManager's QMI_LOC_REG_EVENTS (0x0021) fails
 * with QMI protocol error 48 (InvalidArgument), whereas direct non-root
 * AF_QIPCRTR QMI_LOC INFORM_CLIENT_REV (0x0020) + START (0x0022) +
 * GET_BEST_AVAILABLE_POSITION (0x0067) + STOP (0x0023) succeeds cleanly.
 * ========================================================================= */
static uint16_t qmi_read_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t qmi_read_le32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t qmi_read_le64(const uint8_t *p) {
    return (uint64_t)qmi_read_le32(p) | ((uint64_t)qmi_read_le32(p + 4) << 32);
}

static float qmi_read_le_f32(const uint8_t *p) {
    uint32_t u = qmi_read_le32(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static double qmi_read_le_f64(const uint8_t *p) {
    uint64_t u = qmi_read_le64(p);
    double d = 0.0;
    memcpy(&d, &u, sizeof(d));
    return d;
}

static void qmi_write_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void qmi_write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void format_utc_from_epoch_ms(int64_t epoch_ms, char *utc_out, size_t utc_sz) {
    if (!utc_out || utc_sz == 0) return;
    if (epoch_ms <= 0) {
        utc_out[0] = '\0';
        return;
    }
    time_t sec = (time_t)(epoch_ms / 1000LL);
    int ms = (int)(epoch_ms % 1000LL);
    if (ms < 0) {
        ms += 1000;
        sec--;
    }
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    if (!gmtime_r(&sec, &tmv)) {
        utc_out[0] = '\0';
        return;
    }
    if (ms > 0) {
        snprintf(utc_out, utc_sz, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
    } else {
        snprintf(utc_out, utc_sz, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }
}

static bool parse_qmi_result_tlv(const uint8_t *buf, size_t len,
                                 uint16_t *res_out, uint16_t *err_out) {
    if (!buf || len < 7) return false;
    uint16_t pay_len = qmi_read_le16(buf + 5);
    size_t end = 7u + (size_t)pay_len;
    if (end > len) end = len;
    for (size_t off = 7u; off + 3u <= end; ) {
        uint8_t t = buf[off];
        uint16_t l = qmi_read_le16(buf + off + 1u);
        if (off + 3u + (size_t)l > end) break;
        if (t == 0x02u && l >= 4u) {
            if (res_out) *res_out = qmi_read_le16(buf + off + 3u);
            if (err_out) *err_out = qmi_read_le16(buf + off + 5u);
            return true;
        }
        off += 3u + (size_t)l;
    }
    return false;
}

static bool parse_qmi_loc_bap_ind(const uint8_t *buf, size_t len,
                                  uint32_t expected_txn, gnss_fix_t *out,
                                  bool *matched_txn_out) {
    if (matched_txn_out) *matched_txn_out = false;
    if (!buf || len < 7u || !out) return false;
    if (buf[0] != QMI_CTRL_IND) return false;
    if (qmi_read_le16(buf + 3u) != QMI_LOC_MSG_GET_BEST_AVAIL_POS) return false;

    uint16_t pay_len = qmi_read_le16(buf + 5u);
    size_t end = 7u + (size_t)pay_len;
    if (end > len) end = len;

    bool got_status = false, got_txn = false;
    bool got_lat = false, got_lon = false;
    bool got_hor_unc = false, got_alt_ellip = false, got_alt_msl = false;
    bool got_vert_unc = false, got_utc_ms = false;
    bool got_speed = false, got_heading = false, got_heading_unc = false;
    bool got_hdop = false;

    uint32_t status = 1u, txn_id = 0u;
    double lat = 0.0, lon = 0.0;
    float hor_unc = 0.0f, alt_ellip = 0.0f, alt_msl = 0.0f, vert_unc = 0.0f;
    float speed_h = 0.0f, heading = 0.0f, heading_unc = 0.0f, hdop = 0.0f;
    uint64_t utc_ms = 0u;

    for (size_t off = 7u; off + 3u <= end; ) {
        uint8_t t = buf[off];
        uint16_t l = qmi_read_le16(buf + off + 1u);
        if (off + 3u + (size_t)l > end) break;
        const uint8_t *v = buf + off + 3u;
        off += 3u + (size_t)l;

        switch (t) {
        case 0x01u:
            if (l == 4u) { status = qmi_read_le32(v); got_status = true; }
            break;
        case 0x10u:
            if (l == 4u) { txn_id = qmi_read_le32(v); got_txn = true; }
            break;
        case 0x11u:
            if (l == 8u) { lat = qmi_read_le_f64(v); got_lat = true; }
            break;
        case 0x12u:
            if (l == 8u) { lon = qmi_read_le_f64(v); got_lon = true; }
            break;
        case 0x13u:
            if (l == 4u) { hor_unc = qmi_read_le_f32(v); got_hor_unc = true; }
            break;
        case 0x14u:
            if (l == 4u) { alt_ellip = qmi_read_le_f32(v); got_alt_ellip = true; }
            break;
        case 0x15u:
            if (l == 4u) { vert_unc = qmi_read_le_f32(v); got_vert_unc = true; }
            break;
        case 0x16u:
            if (l == 8u) { utc_ms = qmi_read_le64(v); got_utc_ms = true; }
            break;
        case 0x1eu:
            if (l == 4u) { speed_h = qmi_read_le_f32(v); got_speed = true; }
            break;
        case 0x20u:
            if (l == 4u) { alt_msl = qmi_read_le_f32(v); got_alt_msl = true; }
            break;
        case 0x25u:
            if (l == 4u) { heading = qmi_read_le_f32(v); got_heading = true; }
            break;
        case 0x26u:
            if (l == 4u) { heading_unc = qmi_read_le_f32(v); got_heading_unc = true; }
            break;
        case 0x29u:
            if (l == 12u) { hdop = qmi_read_le_f32(v + 4u); got_hdop = true; }
            break;
        default:
            break;
        }
    }

    if (expected_txn != 0u && got_txn && txn_id != expected_txn) {
        return false;
    }
    if (matched_txn_out) *matched_txn_out = true;

    memset(out, 0, sizeof(*out));
    out->elapsed_realtime_ns = boottime_ns();

    /* Strict indoor no-fix guard: SM8845 returns status=0 with lat=0, lon=0,
     * horUncCircular=9999000.0m, vertUnc=6000.0m prior to satellite lock. */
    bool valid_fix = got_status && status == 0u &&
                     got_lat && got_lon &&
                     isfinite(lat) && isfinite(lon) &&
                     lat >= -90.0 && lat <= 90.0 &&
                     lon >= -180.0 && lon <= 180.0 &&
                     !(fabs(lat) < 1e-9 && fabs(lon) < 1e-9) &&
                     (!got_hor_unc || (isfinite(hor_unc) && hor_unc >= 0.0f && hor_unc < 100000.0f));
    if (!valid_fix) {
        return true;
    }

    out->has_fix = true;
    out->has_raw_latlon = true;
    out->latitude = lat;
    out->longitude = lon;

    if (got_hor_unc && isfinite(hor_unc) && hor_unc > 0.0f && hor_unc < 100000.0f) {
        out->has_accuracy = true;
        out->accuracy_m = (double)hor_unc;
    }

    bool alt_unc_ok = !got_vert_unc || (isfinite(vert_unc) && vert_unc >= 0.0f && vert_unc < 5000.0f);
    if (alt_unc_ok) {
        if (got_alt_ellip && isfinite(alt_ellip) && alt_ellip > -1000.0f && alt_ellip < 100000.0f) {
            out->has_altitude = true;
            out->altitude = (double)alt_ellip;
        } else if (got_alt_msl && isfinite(alt_msl) && alt_msl > -1000.0f && alt_msl < 100000.0f) {
            out->has_altitude = true;
            out->altitude = (double)alt_msl;
        }
        if (got_vert_unc && isfinite(vert_unc) && vert_unc > 0.0f && vert_unc < 5000.0f) {
            out->has_vert_accuracy = true;
            out->vert_accuracy_m = (double)vert_unc;
        }
    }

    if (got_speed && isfinite(speed_h) && speed_h >= 0.0f && speed_h < 1000.0f) {
        out->has_speed = true;
        out->speed_mps = (double)speed_h;
    }

    if (got_heading && isfinite(heading) && heading >= 0.0f && heading <= 360.0f &&
        (!got_heading_unc || (isfinite(heading_unc) && heading_unc < 90.0f))) {
        out->has_bearing = true;
        out->bearing_deg = (double)heading;
    }

    if (got_hdop && isfinite(hdop) && hdop > 0.0f && hdop < 99.9f) {
        out->hdop = (double)hdop;
        if (!out->has_accuracy) {
            out->has_accuracy = true;
            out->accuracy_m = (double)hdop * 5.0;
        }
    }

    if (got_utc_ms && utc_ms >= 1577836800000ULL && utc_ms <= 4102444800000ULL) {
        out->timestamp_ms = (int64_t)utc_ms;
    } else {
        out->timestamp_ms = realtime_ms();
    }
    format_utc_from_epoch_ms(out->timestamp_ms, out->utc, sizeof(out->utc));
    return true;
}

static bool qrtr_discover_service(int fd, uint32_t service_id, uint32_t prefer_inst,
                                  struct sockaddr_qrtr *out) {
    if (fd < 0 || !out) return false;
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
    req.server.service = service_id;
    req.server.instance = 0u; /* Wildcard matches any instance */

    if (sendto(fd, &req, sizeof(req), 0, (const struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
        return false;
    }

    bool found = false;
    uint32_t best_inst = 0u, best_node = 0u, best_port = 0u;
    int64_t deadline_ms = (boottime_ns() / 1000000LL) + 1000LL;

    for (;;) {
        int64_t rem_ms = deadline_ms - (boottime_ns() / 1000000LL);
        if (rem_ms <= 0) break;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) break;

        struct qrtr_ctrl_pkt rsp;
        memset(&rsp, 0, sizeof(rsp));
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, &rsp, sizeof(rsp), 0, (struct sockaddr *)&from, &flen);
        if (n < (ssize_t)sizeof(rsp)) continue;
        if (from.sq_port != QRTR_PORT_CTRL) continue;
        if (rsp.cmd != QRTR_TYPE_NEW_SERVER) continue;

        if (rsp.server.service == 0u && rsp.server.node == 0u && rsp.server.port == 0u) {
            break; /* End-of-listing terminator */
        }
        if (rsp.server.service == service_id) {
            if (!found || (prefer_inst != 0u && rsp.server.instance == prefer_inst) ||
                ((prefer_inst == 0u || best_inst != prefer_inst) && rsp.server.instance > best_inst)) {
                found = true;
                best_inst = rsp.server.instance;
                best_node = rsp.server.node;
                best_port = rsp.server.port;
            }
        }
    }

    /* Unregister lookup observer so ctrl notifications do not interleave with QMI data */
    req.cmd = QRTR_TYPE_DEL_LOOKUP;
    (void)sendto(fd, &req, sizeof(req), 0, (const struct sockaddr *)&ctrl, sizeof(ctrl));

    if (!found) return false;
    memset(out, 0, sizeof(*out));
    out->sq_family = AF_QIPCRTR;
    out->sq_node = best_node;
    out->sq_port = best_port;
    return true;
}

static bool qrtr_loc_discover(int fd, struct sockaddr_qrtr *loc_out) {
    return qrtr_discover_service(fd, QMI_LOC_SERVICE_ID, QMI_LOC_CLIENT_REV_V02, loc_out);
}

static uint16_t qrtr_next_tx_id(uint16_t *tx_id_io) {
    uint16_t tx = (uint16_t)(*tx_id_io + 1u);
    if (tx == 0u) tx = 1u;
    *tx_id_io = tx;
    return tx;
}

static bool qrtr_loc_send_qmi(int fd, const struct sockaddr_qrtr *dst, uint16_t tx,
                              uint16_t mid, const uint8_t *tlvs, uint16_t tlv_len,
                              int *err_out) {
    if (fd < 0 || !dst || tlv_len > 240u) {
        if (err_out) *err_out = EINVAL;
        return false;
    }
    uint8_t buf[256];
    buf[0] = QMI_CTRL_REQ;
    qmi_write_le16(buf + 1u, tx);
    qmi_write_le16(buf + 3u, mid);
    qmi_write_le16(buf + 5u, tlv_len);
    if (tlv_len > 0u && tlvs) {
        memcpy(buf + 7u, tlvs, tlv_len);
    }
    for (;;) {
        ssize_t n = sendto(fd, buf, 7u + (size_t)tlv_len, 0,
                           (const struct sockaddr *)dst, sizeof(*dst));
        if (n >= 0) return true;
        if (errno == EINTR) continue;
        if (err_out) *err_out = errno;
        return false;
    }
}

static bool qrtr_loc_send_and_ack(int fd, const struct sockaddr_qrtr *dst,
                                  uint16_t *tx_id_io, uint16_t mid,
                                  const uint8_t *tlvs, uint16_t tlv_len,
                                  int timeout_ms) {
    uint16_t tx = qrtr_next_tx_id(tx_id_io);
    if (!qrtr_loc_send_qmi(fd, dst, tx, mid, tlvs, tlv_len, NULL)) return false;

    int64_t deadline_ms = (boottime_ns() / 1000000LL) + (int64_t)timeout_ms;
    for (;;) {
        int64_t rem_ms = deadline_ms - (boottime_ns() / 1000000LL);
        if (rem_ms <= 0) return false;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) return false;

        uint8_t rx[1024];
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, rx, sizeof(rx), 0, (struct sockaddr *)&from, &flen);
        if (n < 7) continue;
        if (from.sq_port == QRTR_PORT_CTRL) continue;
        if (from.sq_node != dst->sq_node || from.sq_port != dst->sq_port) continue;

        if (rx[0] == QMI_CTRL_RESP &&
            qmi_read_le16(rx + 1u) == tx &&
            qmi_read_le16(rx + 3u) == mid) {
            uint16_t res = 1u, err = 1u;
            return parse_qmi_result_tlv(rx, (size_t)n, &res, &err) && res == 0u && err == 0u;
        }
    }
}

static bool qrtr_loc_send_inform_rev(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_id_io) {
    uint8_t tlvs[7];
    tlvs[0] = 0x01u;
    qmi_write_le16(tlvs + 1u, 4u);
    qmi_write_le32(tlvs + 3u, QMI_LOC_CLIENT_REV_V02);
    return qrtr_loc_send_and_ack(fd, dst, tx_id_io, QMI_LOC_MSG_INFORM_CLIENT_REV,
                                 tlvs, (uint16_t)sizeof(tlvs), 500);
}

static bool qrtr_loc_send_start(int fd, const struct sockaddr_qrtr *dst,
                                uint16_t *tx_id_io, int interval_ms) {
    uint32_t min_interval = (interval_ms < 1000) ? 1000u : (uint32_t)interval_ms;
    if (min_interval > 60000u) min_interval = 60000u;

    uint8_t tlvs[18];
    /* TLV 0x01: sessionId (u8 = 1) */
    tlvs[0] = 0x01u;
    qmi_write_le16(tlvs + 1u, 1u);
    tlvs[3] = QMI_LOC_SESSION_ID;
    /* TLV 0x10: fixRecurrence (u32 = 1 periodic) */
    tlvs[4] = 0x10u;
    qmi_write_le16(tlvs + 5u, 4u);
    qmi_write_le32(tlvs + 7u, QMI_LOC_RECURRENCE_PERIODIC);
    /* TLV 0x13: minInterval (u32 ms) */
    tlvs[11] = 0x13u;
    qmi_write_le16(tlvs + 12u, 4u);
    qmi_write_le32(tlvs + 14u, min_interval);

    return qrtr_loc_send_and_ack(fd, dst, tx_id_io, QMI_LOC_MSG_START,
                                 tlvs, (uint16_t)sizeof(tlvs), 1000);
}

static void qrtr_loc_send_stop(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_id_io) {
    uint8_t tlvs[4];
    tlvs[0] = 0x01u;
    qmi_write_le16(tlvs + 1u, 1u);
    tlvs[3] = QMI_LOC_SESSION_ID;
    (void)qrtr_loc_send_and_ack(fd, dst, tx_id_io, QMI_LOC_MSG_STOP,
                                tlvs, (uint16_t)sizeof(tlvs), 300);
}

static bool qrtr_loc_query_bap_fd(int fd, const struct sockaddr_qrtr *dst,
                                  uint16_t *tx_id_io, uint32_t *txn_id_io,
                                  int timeout_ms, gnss_fix_t *out, bool *fatal_io_out) {
    if (fatal_io_out) *fatal_io_out = false;
    if (fd < 0 || !dst || !tx_id_io || !txn_id_io || !out) return false;

    uint32_t txn = ++(*txn_id_io);
    if (txn == 0u) txn = ++(*txn_id_io);

    uint8_t tlvs[7];
    tlvs[0] = 0x01u;
    qmi_write_le16(tlvs + 1u, 4u);
    qmi_write_le32(tlvs + 3u, txn);

    uint16_t tx = qrtr_next_tx_id(tx_id_io);
    int send_err = 0;
    if (!qrtr_loc_send_qmi(fd, dst, tx, QMI_LOC_MSG_GET_BEST_AVAIL_POS,
                           tlvs, (uint16_t)sizeof(tlvs), &send_err)) {
        if (fatal_io_out && send_err != EAGAIN && send_err != EWOULDBLOCK) {
            *fatal_io_out = true;
        }
        return false;
    }

    int64_t deadline_ms = (boottime_ns() / 1000000LL) + (int64_t)timeout_ms;
    for (;;) {
        int64_t rem_ms = deadline_ms - (boottime_ns() / 1000000LL);
        if (rem_ms <= 0) return false;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (fatal_io_out) *fatal_io_out = true;
            return false;
        }
        if (pr == 0) return false;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            if (fatal_io_out) *fatal_io_out = true;
            return false;
        }

        uint8_t rx[1024];
        struct sockaddr_qrtr from;
        socklen_t flen = sizeof(from);
        ssize_t n = recvfrom(fd, rx, sizeof(rx), 0, (struct sockaddr *)&from, &flen);
        if (n < 7) continue;
        if (from.sq_port == QRTR_PORT_CTRL) continue;
        if (from.sq_node != dst->sq_node || from.sq_port != dst->sq_port) continue;

        uint8_t cf = rx[0];
        uint16_t rtx = qmi_read_le16(rx + 1u);
        uint16_t rmid = qmi_read_le16(rx + 3u);
        if (cf == QMI_CTRL_RESP && rmid == QMI_LOC_MSG_GET_BEST_AVAIL_POS && rtx == tx) {
            uint16_t res = 1u, err = 1u;
            if (!parse_qmi_result_tlv(rx, (size_t)n, &res, &err) || res != 0u || err != 0u) {
                return false;
            }
            continue; /* Now wait for the cf=0x04 indication */
        }
        if (cf == QMI_CTRL_IND && rmid == QMI_LOC_MSG_GET_BEST_AVAIL_POS) {
            bool matched = false;
            if (parse_qmi_loc_bap_ind(rx, (size_t)n, txn, out, &matched) && matched) {
                return true;
            }
        }
    }
}

static bool qrtr_loc_open_and_start_locked(bridge_ctx_t *ctx, int interval_ms) {
    if (ctx->gnss_qrtr_fd >= 0) {
        struct sockaddr_qrtr dst = {
            .sq_family = AF_QIPCRTR,
            .sq_node = ctx->gnss_qrtr_node,
            .sq_port = ctx->gnss_qrtr_port,
        };
        if (qrtr_loc_send_start(ctx->gnss_qrtr_fd, &dst, &ctx->gnss_qrtr_tx_id, interval_ms)) {
            return true;
        }
        close(ctx->gnss_qrtr_fd);
        ctx->gnss_qrtr_fd = -1;
    }

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_qrtr loc;
    if (!qrtr_loc_discover(fd, &loc)) {
        close(fd);
        return false;
    }

    uint16_t tx_id = 0u;
    if (!qrtr_loc_send_inform_rev(fd, &loc, &tx_id) ||
        !qrtr_loc_send_start(fd, &loc, &tx_id, interval_ms)) {
        close(fd);
        return false;
    }

    ctx->gnss_qrtr_fd = fd;
    ctx->gnss_qrtr_node = loc.sq_node;
    ctx->gnss_qrtr_port = loc.sq_port;
    ctx->gnss_qrtr_tx_id = tx_id;
    return true;
}

static void qrtr_loc_stop_and_close_locked(bridge_ctx_t *ctx) {
    if (ctx->gnss_qrtr_fd < 0) return;
    struct sockaddr_qrtr dst = {
        .sq_family = AF_QIPCRTR,
        .sq_node = ctx->gnss_qrtr_node,
        .sq_port = ctx->gnss_qrtr_port,
    };
    qrtr_loc_send_stop(ctx->gnss_qrtr_fd, &dst, &ctx->gnss_qrtr_tx_id);
    close(ctx->gnss_qrtr_fd);
    ctx->gnss_qrtr_fd = -1;
    ctx->gnss_qrtr_node = 0u;
    ctx->gnss_qrtr_port = 0u;
}

static bool qrtr_loc_query_bap_oneshot(gnss_fix_t *out, int timeout_ms, bool *available_out) {
    if (available_out) *available_out = false;
    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    struct sockaddr_qrtr loc;
    if (!qrtr_loc_discover(fd, &loc)) {
        close(fd);
        return false;
    }
    if (available_out) *available_out = true;

    uint16_t tx_id = 0u;
    uint32_t txn_id = 0u;
    bool ok = false;
    if (qrtr_loc_send_inform_rev(fd, &loc, &tx_id)) {
        ok = qrtr_loc_query_bap_fd(fd, &loc, &tx_id, &txn_id, timeout_ms, out, NULL);
    }
    close(fd);
    return ok;
}

static void gnss_broadcast_fix_if_new(bridge_ctx_t *ctx, const gnss_fix_t *fix) {
    if (!ctx || !fix || !fix->has_fix) return;
    if (!has_hal_gnss_subscribers(ctx)) return;

    char key[512];
    snprintf(key, sizeof(key), "%d|%.6f|%.6f|%.1f|%.32s|%zu|%08x",
             fix->has_fix ? 1 : 0, fix->latitude, fix->longitude, fix->altitude,
             fix->utc, strlen(fix->nmea), fnv1a_32(fix->nmea));

    int64_t now_ms = fix->elapsed_realtime_ns / 1000000LL;
    bool active = false;
    bool skip = false;
    pthread_mutex_lock(&ctx->gnss_lock);
    active = ctx->gnss_started;
    if (strcmp(key, ctx->last_gnss_key) == 0 && (now_ms - ctx->last_gnss_ev_ms) < 500) {
        skip = true;
    } else {
        snprintf(ctx->last_gnss_key, sizeof(ctx->last_gnss_key), "%s", key);
        ctx->last_gnss_ev_ms = now_ms;
    }
    pthread_mutex_unlock(&ctx->gnss_lock);

    if (skip) return;

    char *fields = gnss_fix_fields_json(fix, true, active);
    if (fields) {
        sbuf_t sb;
        sbuf_init(&sb, strlen(fields) + 48);
        sbuf_printf(&sb, "{\"event\":\"gnss_location\",%s}", fields);
        bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_GNSS, sb.data);
        sbuf_free(&sb);
        free(fields);
    }
}

static void *gnss_qrtr_poll_thread_main(void *arg) {
    bridge_ctx_t *ctx = arg;

    for (;;) {
        pthread_mutex_lock(&ctx->gnss_lock);
        if (ctx->stop_requested || ctx->gnss_qrtr_poll_stop || !ctx->gnss_qrtr_active) {
            pthread_mutex_unlock(&ctx->gnss_lock);
            break;
        }
        int wait_ms = ctx->gnss_interval_ms;
        if (wait_ms < 1000) wait_ms = 1000;
        if (wait_ms > 60000) wait_ms = 60000;

        struct timespec ts;
        clock_gettime(ctx->gnss_cv_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
        ts.tv_sec += wait_ms / 1000;
        ts.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&ctx->gnss_cv, &ctx->gnss_lock, &ts);

        bool should_stop = ctx->stop_requested || ctx->gnss_qrtr_poll_stop || !ctx->gnss_qrtr_active;
        int interval_ms = ctx->gnss_interval_ms;
        pthread_mutex_unlock(&ctx->gnss_lock);
        if (should_stop) break;

        gnss_fix_t fix;
        memset(&fix, 0, sizeof(fix));
        bool got_bap = false;

        pthread_mutex_lock(&ctx->gnss_qrtr_io_lock);
        if (ctx->gnss_qrtr_fd < 0) {
            (void)qrtr_loc_open_and_start_locked(ctx, interval_ms);
        }
        if (ctx->gnss_qrtr_fd >= 0) {
            struct sockaddr_qrtr dst = {
                .sq_family = AF_QIPCRTR,
                .sq_node = ctx->gnss_qrtr_node,
                .sq_port = ctx->gnss_qrtr_port,
            };
            bool fatal_io = false;
            got_bap = qrtr_loc_query_bap_fd(ctx->gnss_qrtr_fd, &dst,
                                            &ctx->gnss_qrtr_tx_id, &ctx->gnss_qrtr_bap_txn,
                                            1500, &fix, &fatal_io);
            if (fatal_io) {
                close(ctx->gnss_qrtr_fd);
                ctx->gnss_qrtr_fd = -1;
            }
        }
        pthread_mutex_unlock(&ctx->gnss_qrtr_io_lock);

        if (got_bap && fix.has_fix) {
            gnss_broadcast_fix_if_new(ctx, &fix);
        }
    }

    return NULL;
}

static void gnss_stop_backend(bridge_ctx_t *ctx) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->gnss_ctrl_lock);

    pthread_mutex_lock(&ctx->gnss_lock);
    bool was_started = ctx->gnss_started;
    bool was_qrtr = ctx->gnss_qrtr_active;
    bool join_poll = ctx->gnss_qrtr_poll_running;
    pthread_t poll_tid = ctx->gnss_qrtr_poll_thread;

    ctx->gnss_started = false;
    ctx->gnss_qrtr_active = false;
    ctx->gnss_qrtr_poll_stop = true;
    ctx->gnss_qrtr_poll_running = false;
    ctx->gnss_enabled_sources &= ~MM_LOC_GPS_MASK;
    pthread_cond_broadcast(&ctx->gnss_cv);

    if (was_started && !was_qrtr) {
        gnss_disable_on_modem_locked(ctx);
    } else {
        ctx->gnss_have_saved_state = false;
    }
    pthread_mutex_unlock(&ctx->gnss_lock);

    if (join_poll) {
        pthread_join(poll_tid, NULL);
    }

    pthread_mutex_lock(&ctx->gnss_qrtr_io_lock);
    qrtr_loc_stop_and_close_locked(ctx);
    pthread_mutex_unlock(&ctx->gnss_qrtr_io_lock);

    pthread_mutex_unlock(&ctx->gnss_ctrl_lock);
}

void bridge_hal_subscribe_modem_signals(bridge_ctx_t *ctx, sd_bus *ev_sys_bus) {
    if (!ctx || !ev_sys_bus) return;
    sd_bus_add_match(ev_sys_bus, &ctx->mm_call_added_slot,
                     "type='signal',interface='" MM_VOICE_IF "',member='CallAdded'",
                     on_mm_call_added, ctx);
    sd_bus_add_match(ev_sys_bus, &ctx->mm_call_state_slot,
                     "type='signal',interface='" MM_CALL_IF "',member='StateChanged'",
                     on_mm_call_state_changed, ctx);
    sd_bus_add_match(ev_sys_bus, &ctx->mm_sms_added_slot,
                     "type='signal',interface='" MM_MSG_IF "',member='Added'",
                     on_mm_sms_added, ctx);
    sd_bus_add_match(ev_sys_bus, &ctx->mm_sms_props_slot,
                     "type='signal',interface='org.freedesktop.DBus.Properties',"
                     "member='PropertiesChanged',arg0='" MM_SMS_IF "'",
                     on_mm_sms_props_changed, ctx);
    sd_bus_add_match(ev_sys_bus, &ctx->mm_loc_prop_slot,
                     "type='signal',interface='org.freedesktop.DBus.Properties',"
                     "member='PropertiesChanged',arg0='" MM_LOCATION_IF "'",
                     on_mm_location_props_changed, ctx);
}

void bridge_hal_unsubscribe_modem_signals(bridge_ctx_t *ctx) {
    if (!ctx) return;
    ctx->mm_call_added_slot = sd_bus_slot_unref(ctx->mm_call_added_slot);
    ctx->mm_call_state_slot = sd_bus_slot_unref(ctx->mm_call_state_slot);
    ctx->mm_sms_added_slot  = sd_bus_slot_unref(ctx->mm_sms_added_slot);
    ctx->mm_sms_props_slot  = sd_bus_slot_unref(ctx->mm_sms_props_slot);
    ctx->mm_loc_prop_slot   = sd_bus_slot_unref(ctx->mm_loc_prop_slot);
}

static bool read_prop_object_path(sd_bus *bus, const char *svc, const char *path,
                                  const char *iface, const char *prop,
                                  char *out, size_t out_sz);
static bool find_nm_device(sd_bus *bus, uint32_t want_type, char *out_path, size_t out_sz);
static void read_ip4_details(sd_bus *bus, const char *ip4_path,
                             char *ip_out, size_t ip_sz, uint32_t *prefix_out,
                             char *gw_out, size_t gw_sz, char *dns_out, size_t dns_sz);

static void read_mm_sim_bytes_hex(sd_bus *bus, const char *sim_path, const char *prop,
                                  char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!bus || !sim_path || !sim_path[0] || !prop) return;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_get_property(bus, MM_SVC, sim_path, MM_SIM_IF, prop, &err, &reply, "ay") >= 0 && reply) {
        const void *ptr = NULL;
        size_t len = 0;
        if (sd_bus_message_read_array(reply, 'y', &ptr, &len) >= 0 && ptr && len > 0) {
            const uint8_t *bytes = (const uint8_t *)ptr;
            bool all_ff = true;
            for (size_t i = 0; i < len; i++) {
                if (bytes[i] != 0xFFu) {
                    all_ff = false;
                    break;
                }
            }
            if (!all_ff) {
                static const char kHex[] = "0123456789ABCDEF";
                size_t max_bytes = (out_sz - 1) / 2;
                if (len > max_bytes) len = max_bytes;
                for (size_t i = 0; i < len; i++) {
                    out[i * 2]     = kHex[(bytes[i] >> 4) & 0x0Fu];
                    out[i * 2 + 1] = kHex[bytes[i] & 0x0Fu];
                }
                out[len * 2] = '\0';
            }
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

static void filter_digits_copy(const char *src, size_t src_len, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    size_t w = 0;
    for (size_t i = 0; i < src_len && src[i] != '\0' && w + 1 < out_sz; i++) {
        if (isdigit((unsigned char)src[i])) {
            out[w++] = src[i];
        }
    }
    out[w] = '\0';
}

static bool is_valid_imei_str(const char *s) {
    if (!s) return false;
    size_t len = strlen(s);
    if (len < 14 || len > 16) return false;
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool qrtr_dms_exchange(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                              uint16_t msg_id, const uint8_t *tlv, size_t tlv_len,
                              uint8_t *rx_buf, size_t rx_cap, size_t *rx_len_out) {
    if (rx_len_out) *rx_len_out = 0;
    if (fd < 0 || !dst || !tx_io || tlv_len > 256u) return false;

    uint8_t pkt[7 + 256];
    uint16_t tx = qrtr_next_tx_id(tx_io);
    pkt[0] = QMI_CTRL_REQ;
    qmi_write_le16(pkt + 1u, tx);
    qmi_write_le16(pkt + 3u, msg_id);
    qmi_write_le16(pkt + 5u, (uint16_t)tlv_len);
    if (tlv && tlv_len > 0u) {
        memcpy(pkt + 7u, tlv, tlv_len);
    }

    if (sendto(fd, pkt, 7u + tlv_len, 0, (const struct sockaddr *)dst, sizeof(*dst)) < 0) {
        return false;
    }

    int64_t deadline_ms = (boottime_ns() / 1000000LL) + 600LL;
    for (;;) {
        int64_t rem = deadline_ms - (boottime_ns() / 1000000LL);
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
        if (qmi_read_le16(rx_buf + 1u) != tx) continue;
        if (qmi_read_le16(rx_buf + 3u) != msg_id) continue;
        if (rx_len_out) *rx_len_out = (size_t)n;
        return true;
    }
}

static bool qrtr_dms_bind_sub(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                              uint32_t sub_type) {
    uint8_t tlv[7];
    tlv[0] = 0x01u; /* subscription_type */
    qmi_write_le16(tlv + 1u, 4u);
    qmi_write_le32(tlv + 3u, sub_type);

    uint8_t rx[256];
    size_t rx_len = 0;
    if (!qrtr_dms_exchange(fd, dst, tx_io, QMI_DMS_MSG_BIND_SUBSCRIPTION,
                           tlv, sizeof(tlv), rx, sizeof(rx), &rx_len)) {
        return false;
    }
    uint16_t res = 1u, err = 0u;
    return parse_qmi_result_tlv(rx, rx_len, &res, &err) && res == 0u;
}

static bool qrtr_dms_get_ids(int fd, const struct sockaddr_qrtr *dst, uint16_t *tx_io,
                             char *imei_out, size_t imei_sz, char *sv_out, size_t sv_sz) {
    if (imei_out && imei_sz > 0) imei_out[0] = '\0';
    if (sv_out && sv_sz > 0) sv_out[0] = '\0';

    uint8_t rx[512];
    size_t rx_len = 0;
    if (!qrtr_dms_exchange(fd, dst, tx_io, QMI_DMS_MSG_GET_IDS,
                           NULL, 0u, rx, sizeof(rx), &rx_len)) {
        return false;
    }
    uint16_t res = 1u, err = 0u;
    if (!parse_qmi_result_tlv(rx, rx_len, &res, &err) || res != 0u) {
        return false;
    }

    uint16_t pay_len = qmi_read_le16(rx + 5u);
    size_t end = 7u + (size_t)pay_len;
    if (end > rx_len) end = rx_len;

    for (size_t off = 7u; off + 3u <= end; ) {
        uint8_t t = rx[off];
        uint16_t l = qmi_read_le16(rx + off + 1u);
        if (off + 3u + (size_t)l > end) break;
        const char *v = (const char *)(rx + off + 3u);
        off += 3u + (size_t)l;

        if (t == 0x11u && imei_out && imei_sz > 0 && l > 0u) {
            filter_digits_copy(v, (size_t)l, imei_out, imei_sz);
        } else if (t == 0x13u && sv_out && sv_sz > 0 && l > 0u) {
            filter_digits_copy(v, (size_t)l, sv_out, sv_sz);
        }
    }
    return imei_out && is_valid_imei_str(imei_out);
}

static void qrtr_dms_query_dual_imeis(char *imei1_out, size_t sz1,
                                      char *imei2_out, size_t sz2,
                                      char *sv_out, size_t sv_sz) {
    if (imei1_out && sz1 > 0) imei1_out[0] = '\0';
    if (imei2_out && sz2 > 0) imei2_out[0] = '\0';
    if (sv_out && sv_sz > 0) sv_out[0] = '\0';

    int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;

    struct sockaddr_qrtr dst;
    if (!qrtr_discover_service(fd, QMI_DMS_SERVICE_ID, 0u, &dst)) {
        close(fd);
        return;
    }

    uint16_t tx = 0u;
    char tmp_imei[32] = {0}, tmp_sv[16] = {0};

    /* Slot 1 (Primary subscription) */
    (void)qrtr_dms_bind_sub(fd, &dst, &tx, QMI_DMS_SUBS_PRIMARY);
    if (qrtr_dms_get_ids(fd, &dst, &tx, tmp_imei, sizeof(tmp_imei), tmp_sv, sizeof(tmp_sv))) {
        if (imei1_out && sz1 > 0) snprintf(imei1_out, sz1, "%s", tmp_imei);
        if (sv_out && sv_sz > 0 && tmp_sv[0]) snprintf(sv_out, sv_sz, "%s", tmp_sv);
    }

    /* Slot 2 (Secondary subscription on dual-SIM Qualcomm modems) */
    if (qrtr_dms_bind_sub(fd, &dst, &tx, QMI_DMS_SUBS_SECONDARY)) {
        char tmp_imei2[32] = {0}, tmp_sv2[16] = {0};
        if (qrtr_dms_get_ids(fd, &dst, &tx, tmp_imei2, sizeof(tmp_imei2), tmp_sv2, sizeof(tmp_sv2))) {
            if (imei2_out && sz2 > 0 &&
                (!imei1_out || !imei1_out[0] || strcmp(tmp_imei2, imei1_out) != 0)) {
                snprintf(imei2_out, sz2, "%s", tmp_imei2);
            }
            if (sv_out && sv_sz > 0 && !sv_out[0] && tmp_sv2[0]) {
                snprintf(sv_out, sv_sz, "%s", tmp_sv2);
            }
        }
    }

    close(fd);
}

static void bridge_get_modem_imeis(bridge_ctx_t *ctx, const char *mm_imei,
                                   char *imei1_out, size_t sz1,
                                   char *imei2_out, size_t sz2,
                                   char *sv_out, size_t sv_sz) {
    if (imei1_out && sz1 > 0) imei1_out[0] = '\0';
    if (imei2_out && sz2 > 0) imei2_out[0] = '\0';
    if (sv_out && sv_sz > 0) sv_out[0] = '\0';

    char mm_clean[32] = {0};
    if (mm_imei && mm_imei[0]) {
        filter_digits_copy(mm_imei, strlen(mm_imei), mm_clean, sizeof(mm_clean));
    }

    bool need_probe = false;
    int64_t now_ms = boottime_ns() / 1000000LL;

    pthread_mutex_lock(&ctx->modem_id_lock);
    if (!ctx->cached_imei1[0] && is_valid_imei_str(mm_clean)) {
        snprintf(ctx->cached_imei1, sizeof(ctx->cached_imei1), "%s", mm_clean);
    }
    if ((!ctx->cached_imei1[0] || !ctx->cached_imei2[0]) &&
        (ctx->last_dms_probe_ms == 0 || (now_ms - ctx->last_dms_probe_ms) >= 5000LL)) {
        ctx->last_dms_probe_ms = now_ms;
        need_probe = true;
    }
    pthread_mutex_unlock(&ctx->modem_id_lock);

    if (need_probe) {
        char q1[32] = {0}, q2[32] = {0}, qsv[16] = {0};
        qrtr_dms_query_dual_imeis(q1, sizeof(q1), q2, sizeof(q2), qsv, sizeof(qsv));
        pthread_mutex_lock(&ctx->modem_id_lock);
        if (is_valid_imei_str(q1)) {
            snprintf(ctx->cached_imei1, sizeof(ctx->cached_imei1), "%s", q1);
        }
        if (is_valid_imei_str(q2)) {
            snprintf(ctx->cached_imei2, sizeof(ctx->cached_imei2), "%s", q2);
        }
        if (qsv[0]) {
            snprintf(ctx->cached_imei_sv, sizeof(ctx->cached_imei_sv), "%s", qsv);
        }
        pthread_mutex_unlock(&ctx->modem_id_lock);
    }

    pthread_mutex_lock(&ctx->modem_id_lock);
    if (imei1_out && sz1 > 0) snprintf(imei1_out, sz1, "%s", ctx->cached_imei1);
    if (imei2_out && sz2 > 0) snprintf(imei2_out, sz2, "%s", ctx->cached_imei2);
    if (sv_out && sv_sz > 0) snprintf(sv_out, sv_sz, "%s", ctx->cached_imei_sv);
    pthread_mutex_unlock(&ctx->modem_id_lock);
}

static void init_empty_dsds_slot(dsds_slot_info_t *st, int slot_index,
                                 const char *imei, const char *imei_sv) {
    memset(st, 0, sizeof(*st));
    st->slot_index = slot_index;
    snprintf(st->state, sizeof(st->state), "unavailable");
    snprintf(st->sim_state, sizeof(st->sim_state), "absent");
    snprintf(st->reg_state, sizeof(st->reg_state), "unknown");
    snprintf(st->access_tech, sizeof(st->access_tech), "Unknown");
    snprintf(st->access_tech_code, sizeof(st->access_tech_code), "unknown");
    st->signal_dbm = -120;
    st->mtu = 1500u;
    if (imei && imei[0]) snprintf(st->imei, sizeof(st->imei), "%s", imei);
    if (imei_sv && imei_sv[0]) snprintf(st->imei_sv, sizeof(st->imei_sv), "%s", imei_sv);
}

char *bridge_hal_modem_fields_json(bridge_ctx_t *ctx) {
    char imei1[32] = {0}, imei2[32] = {0}, imei_sv[16] = {0};
    dsds_data_state_t data_st;
    bridge_dsds_read_data_state(&data_st);

    dsds_uim_slot_meta_t uim_meta[2];
    bool have_uim = bridge_dsds_query_uim_slots(uim_meta);

    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    char modem[256] = {0};
    bool have_mm_modem = (bus != NULL) && find_primary_modem(bus, modem, sizeof(modem));

    if (!have_mm_modem) {
        if (bus) bridge_release_sys_bus(ctx);
        bridge_get_modem_imeis(ctx, NULL, imei1, sizeof(imei1), imei2, sizeof(imei2),
                               imei_sv, sizeof(imei_sv));

        dsds_slot_info_t slot1, slot2;
        init_empty_dsds_slot(&slot1, 0, imei1, imei_sv);
        if (have_uim) {
            slot1.is_euicc = uim_meta[0].is_euicc;
            if (uim_meta[0].eid[0]) snprintf(slot1.sim_eid, sizeof(slot1.sim_eid), "%s", uim_meta[0].eid);
            if (uim_meta[0].present && uim_meta[0].iccid[0]) {
                slot1.sim_present = true;
                snprintf(slot1.sim_state, sizeof(slot1.sim_state), "initializing");
                snprintf(slot1.sim_iccid, sizeof(slot1.sim_iccid), "%s", uim_meta[0].iccid);
            }
        }
        bridge_dsds_query_slot2(ctx, imei2, imei_sv, &data_st, &slot2);

        const dsds_slot_info_t *dds = (data_st.preferred_data_slot == 1) ? &slot2 : &slot1;
        sbuf_t sb;
        sbuf_init(&sb, 2048);
        sbuf_printf(&sb,
                    "\"available\":false,\"present\":false,\"state\":\"unavailable\","
                    "\"simPresent\":%s,\"simReady\":false,\"simState\":",
                    slot1.sim_present ? "true" : "false");
        sbuf_append_json_str(&sb, slot1.sim_state);
        sbuf_append(&sb, ",\"simIccid\":");
        sbuf_append_json_str(&sb, slot1.sim_iccid);
        sbuf_append(&sb, ",\"simImsi\":\"\",\"simOperatorName\":\"\","
                         "\"simOperatorCode\":\"\",\"simMcc\":\"\",\"simMnc\":\"\","
                         "\"simGid1\":\"\",\"simGid2\":\"\",\"operator\":\"\",\"operatorCode\":\"\","
                         "\"mcc\":\"\",\"mnc\":\"\",\"registrationState\":\"unknown\",\"roaming\":false,"
                         "\"accessTech\":\"Unknown\",\"accessTechCode\":\"unknown\","
                         "\"signalQuality\":0,\"signalDbm\":-120,\"signalLevel\":0,"
                         "\"dataEnabled\":");
        sbuf_printf(&sb, "%s,\"dataConnected\":%s,\"apn\":",
                    data_st.wwan_enabled ? "true" : "false",
                    dds->data_connected ? "true" : "false");
        sbuf_append_json_str(&sb, dds->apn);
        sbuf_append(&sb, ",\"ipv4\":");
        sbuf_append_json_str(&sb, dds->ipv4);
        sbuf_printf(&sb, ",\"prefix\":%u,\"gateway\":", dds->prefix);
        sbuf_append_json_str(&sb, dds->gateway);
        sbuf_append(&sb, ",\"dns\":");
        sbuf_append_json_str(&sb, dds->dns1);
        sbuf_append(&sb, ",\"dns2\":");
        sbuf_append_json_str(&sb, dds->dns2);
        sbuf_printf(&sb, ",\"mtu\":%u,\"interface\":", dds->mtu ? dds->mtu : 1500u);
        sbuf_append_json_str(&sb, dds->iface);
        sbuf_append(&sb, ",\"phoneNumber\":\"\",\"imei\":");
        sbuf_append_json_str(&sb, imei1);
        sbuf_append(&sb, ",\"imei2\":");
        sbuf_append_json_str(&sb, imei2);
        sbuf_append(&sb, ",\"imeiSv\":");
        sbuf_append_json_str(&sb, imei_sv);
        sbuf_printf(&sb, ",\"preferredDataSlot\":%d,\"slots\":[", data_st.preferred_data_slot);
        bridge_dsds_append_slot_json(&sb, &slot1);
        sbuf_append_char(&sb, ',');
        bridge_dsds_append_slot_json(&sb, &slot2);
        sbuf_append_char(&sb, ']');
        return sbuf_detach(&sb);
    }

    sd_bus_error err = SD_BUS_ERROR_NULL;
    int32_t state = 0;
    uint32_t access_tech = 0, reg_state = 0, sig_quality = 0;
    int sig_recent = 0, wwan_enabled = 0;
    char *op_name = NULL, *op_code = NULL, *imei = NULL, *iccid = NULL, *imsi = NULL;
    char *sim_op_name = NULL, *sim_op_code = NULL;
    char sim_gid1[65] = {0}, sim_gid2[65] = {0};
    char sim_path[256] = {0}, phone[64] = {0};

    sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_MODEM_IF, "State", &err, 'i', &state);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_MODEM_IF, "AccessTechnologies", &err, 'u', &access_tech);
    sd_bus_error_free(&err);

    sd_bus_message *sq_rep = NULL;
    if (sd_bus_get_property(bus, MM_SVC, modem, MM_MODEM_IF, "SignalQuality", &err, &sq_rep, "(ub)") >= 0 && sq_rep) {
        sd_bus_message_read(sq_rep, "(ub)", &sig_quality, &sig_recent);
    }
    sd_bus_message_unref(sq_rep);
    sd_bus_error_free(&err);

    sd_bus_message *own_rep = NULL;
    if (sd_bus_get_property(bus, MM_SVC, modem, MM_MODEM_IF, "OwnNumbers", &err, &own_rep, "as") >= 0 && own_rep) {
        if (sd_bus_message_enter_container(own_rep, 'a', "s") >= 0) {
            const char *num = NULL;
            if (sd_bus_message_read_basic(own_rep, 's', &num) > 0 && num) {
                snprintf(phone, sizeof(phone), "%s", num);
            }
            sd_bus_message_exit_container(own_rep);
        }
    }
    sd_bus_message_unref(own_rep);
    sd_bus_error_free(&err);

    sd_bus_message *sim_rep = NULL;
    if (sd_bus_get_property(bus, MM_SVC, modem, MM_MODEM_IF, "Sim", &err, &sim_rep, "o") >= 0 && sim_rep) {
        const char *sp = NULL;
        if (sd_bus_message_read(sim_rep, "o", &sp) >= 0 && sp) snprintf(sim_path, sizeof(sim_path), "%s", sp);
    }
    sd_bus_message_unref(sim_rep);
    sd_bus_error_free(&err);

    sd_bus_get_property_string(bus, MM_SVC, modem, MM_3GPP_IF, "OperatorName", &err, &op_name);
    sd_bus_error_free(&err);
    sd_bus_get_property_string(bus, MM_SVC, modem, MM_3GPP_IF, "OperatorCode", &err, &op_code);
    sd_bus_error_free(&err);
    sd_bus_get_property_string(bus, MM_SVC, modem, MM_3GPP_IF, "Imei", &err, &imei);
    sd_bus_error_free(&err);
    sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_3GPP_IF, "RegistrationState", &err, 'u', &reg_state);
    sd_bus_error_free(&err);

    if (!imei || !imei[0]) {
        free(imei);
        imei = NULL;
        sd_bus_get_property_string(bus, MM_SVC, modem, MM_MODEM_IF, "EquipmentIdentifier", &err, &imei);
        sd_bus_error_free(&err);
    }

    bool is_roaming = (reg_state == 5 || reg_state == 7 || reg_state == 10);
    bool is_home_reg = (reg_state == 1 || reg_state == 6 || reg_state == 9);
    bool sim_present = (sim_path[0] != '\0' && strcmp(sim_path, "/") != 0);
    if (sim_present) {
        sd_bus_get_property_string(bus, MM_SVC, sim_path, MM_SIM_IF, "OperatorName", &err, &sim_op_name);
        sd_bus_error_free(&err);
        sd_bus_get_property_string(bus, MM_SVC, sim_path, MM_SIM_IF, "OperatorIdentifier", &err, &sim_op_code);
        sd_bus_error_free(&err);
        sd_bus_get_property_string(bus, MM_SVC, sim_path, MM_SIM_IF, "SimIdentifier", &err, &iccid);
        sd_bus_error_free(&err);
        sd_bus_get_property_string(bus, MM_SVC, sim_path, MM_SIM_IF, "Imsi", &err, &imsi);
        sd_bus_error_free(&err);
        read_mm_sim_bytes_hex(bus, sim_path, "Gid1", sim_gid1, sizeof(sim_gid1));
        read_mm_sim_bytes_hex(bus, sim_path, "Gid2", sim_gid2, sizeof(sim_gid2));
        if ((!op_name || !op_name[0]) && is_home_reg && sim_op_name && sim_op_name[0]) {
            free(op_name);
            op_name = strdup(sim_op_name);
        }
    }

    mm_bearer_info_t bearer;
    read_mm_bearer_details(bus, modem, &bearer);
    /* Fallback to NetworkManager modem device Ip4Config when MM bearer lacks gateway/dns/prefix */
    if (!bearer.ip[0] || !bearer.gateway[0] || !bearer.dns1[0] || bearer.prefix == 0) {
        char mdev[256] = {0}, mip4[256] = {0};
        if (find_nm_device(bus, NM_DEV_MODEM, mdev, sizeof(mdev)) &&
            read_prop_object_path(bus, NM_SVC, mdev, NM_DEV_IF, "Ip4Config", mip4, sizeof(mip4)) &&
            mip4[0]) {
            char nip[64] = {0}, ngw[64] = {0}, ndns[64] = {0};
            uint32_t npfx = 0;
            read_ip4_details(bus, mip4, nip, sizeof(nip), &npfx, ngw, sizeof(ngw), ndns, sizeof(ndns));
            if (!bearer.ip[0] && nip[0]) snprintf(bearer.ip, sizeof(bearer.ip), "%s", nip);
            if (bearer.prefix == 0 && npfx > 0) bearer.prefix = npfx;
            if (!bearer.gateway[0] && ngw[0]) snprintf(bearer.gateway, sizeof(bearer.gateway), "%s", ngw);
            if (!bearer.dns1[0] && ndns[0]) snprintf(bearer.dns1, sizeof(bearer.dns1), "%s", ndns);
        }
    }
    sd_bus_get_property_trivial(bus, NM_SVC, NM_PATH, NM_IFACE, "WwanEnabled", &err, 'b', &wwan_enabled);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);

    bridge_get_modem_imeis(ctx, imei, imei1, sizeof(imei1), imei2, sizeof(imei2),
                           imei_sv, sizeof(imei_sv));

    char mcc[8] = {0}, mnc[8] = {0};
    if (op_code && strlen(op_code) >= 5) {
        memcpy(mcc, op_code, 3);
        mcc[3] = '\0';
        snprintf(mnc, sizeof(mnc), "%.4s", op_code + 3);
    }

    char sim_mcc[8] = {0}, sim_mnc[8] = {0};
    if (sim_op_code && strlen(sim_op_code) >= 5) {
        memcpy(sim_mcc, sim_op_code, 3);
        sim_mcc[3] = '\0';
        snprintf(sim_mnc, sizeof(sim_mnc), "%.4s", sim_op_code + 3);
    }

    bool sim_ready = sim_present && (state != 2);
    const char *sim_state = sim_present ? (state == 2 ? "locked" : "ready") : "absent";
    bool slot1_is_dds = (data_st.preferred_data_slot == 0);
    bool slot1_data_connected = slot1_is_dds && (bearer.connected || (state == 11));

    /* Enrich Slot 1 with QMI NAS CellID/TAC/RSRP and UIM EID/eUICC metadata */
    dsds_nas_info_t nas1;
    bool have_nas1 = bridge_dsds_query_nas_sub(0u, &nas1) && nas1.valid;

    dsds_slot_info_t slot1, slot2;
    init_empty_dsds_slot(&slot1, 0, imei1[0] ? imei1 : (imei ? imei : ""), imei_sv);
    slot1.available = true;
    slot1.present = true;
    snprintf(slot1.state, sizeof(slot1.state), "%s",
             (!slot1_data_connected && state == 11) ? "registered" : mm_modem_state_str(state));
    slot1.sim_present = sim_present;
    slot1.sim_ready = sim_ready;
    snprintf(slot1.sim_state, sizeof(slot1.sim_state), "%s", sim_state);
    if (iccid && iccid[0]) snprintf(slot1.sim_iccid, sizeof(slot1.sim_iccid), "%s", iccid);
    if (imsi && imsi[0]) snprintf(slot1.sim_imsi, sizeof(slot1.sim_imsi), "%s", imsi);
    if (sim_op_name && sim_op_name[0]) snprintf(slot1.sim_operator_name, sizeof(slot1.sim_operator_name), "%s", sim_op_name);
    if (sim_op_code && sim_op_code[0]) snprintf(slot1.sim_operator_code, sizeof(slot1.sim_operator_code), "%s", sim_op_code);
    snprintf(slot1.sim_mcc, sizeof(slot1.sim_mcc), "%s", sim_mcc);
    snprintf(slot1.sim_mnc, sizeof(slot1.sim_mnc), "%s", sim_mnc);
    snprintf(slot1.sim_gid1, sizeof(slot1.sim_gid1), "%s", sim_gid1);
    snprintf(slot1.sim_gid2, sizeof(slot1.sim_gid2), "%s", sim_gid2);
    snprintf(slot1.phone_number, sizeof(slot1.phone_number), "%s", phone);
    if (have_uim) {
        slot1.is_euicc = uim_meta[0].is_euicc;
        if (uim_meta[0].eid[0]) snprintf(slot1.sim_eid, sizeof(slot1.sim_eid), "%s", uim_meta[0].eid);
        if (!slot1.sim_iccid[0] && uim_meta[0].iccid[0]) {
            snprintf(slot1.sim_iccid, sizeof(slot1.sim_iccid), "%s", uim_meta[0].iccid);
        }
    }

    slot1.roaming = is_roaming;
    snprintf(slot1.reg_state, sizeof(slot1.reg_state), "%s", mm_reg_state_str(reg_state));
    if (op_name && op_name[0]) snprintf(slot1.operator_name, sizeof(slot1.operator_name), "%s", op_name);
    if (op_code && op_code[0]) snprintf(slot1.operator_code, sizeof(slot1.operator_code), "%s", op_code);
    snprintf(slot1.mcc, sizeof(slot1.mcc), "%s", mcc);
    snprintf(slot1.mnc, sizeof(slot1.mnc), "%s", mnc);
    snprintf(slot1.access_tech, sizeof(slot1.access_tech), "%s", mm_access_tech_str(access_tech));
    snprintf(slot1.access_tech_code, sizeof(slot1.access_tech_code), "%s", mm_access_tech_code(access_tech));
    slot1.signal_quality = sig_quality;
    slot1.signal_dbm = signal_pct_to_dbm(sig_quality);
    slot1.signal_level = signal_pct_to_level(sig_quality);
    if (have_nas1) {
        slot1.cell_id = nas1.cell_id;
        slot1.tac = nas1.tac;
        if (nas1.signal_dbm > -120 && nas1.signal_dbm <= -44) {
            slot1.signal_dbm = nas1.signal_dbm;
            if (slot1.signal_quality == 0u) {
                slot1.signal_quality = nas1.signal_quality;
                slot1.signal_level = nas1.signal_level;
            }
        }
        if (strcmp(slot1.access_tech_code, "unknown") == 0 &&
            strcmp(nas1.access_tech_code, "unknown") != 0) {
            snprintf(slot1.access_tech, sizeof(slot1.access_tech), "%s", nas1.access_tech);
            snprintf(slot1.access_tech_code, sizeof(slot1.access_tech_code), "%s", nas1.access_tech_code);
        }
        if (!slot1.operator_code[0] && nas1.operator_code[0]) {
            snprintf(slot1.operator_code, sizeof(slot1.operator_code), "%s", nas1.operator_code);
            snprintf(slot1.mcc, sizeof(slot1.mcc), "%s", nas1.mcc);
            snprintf(slot1.mnc, sizeof(slot1.mnc), "%s", nas1.mnc);
        }
    }

    slot1.data_enabled = (wwan_enabled != 0) && slot1_is_dds;
    slot1.data_connected = slot1_data_connected;
    snprintf(slot1.apn, sizeof(slot1.apn), "%s", bearer.apn);
    if (slot1_data_connected) {
        snprintf(slot1.ipv4, sizeof(slot1.ipv4), "%s", bearer.ip);
        slot1.prefix = bearer.prefix;
        snprintf(slot1.gateway, sizeof(slot1.gateway), "%s", bearer.gateway);
        snprintf(slot1.dns1, sizeof(slot1.dns1), "%s", bearer.dns1);
        snprintf(slot1.dns2, sizeof(slot1.dns2), "%s", bearer.dns2);
        slot1.mtu = bearer.mtu ? bearer.mtu : 1500u;
        snprintf(slot1.iface, sizeof(slot1.iface), "%s", bearer.iface);
    }

    /* Query Slot 2 independently via direct AF_QIPCRTR QMI UIM + NAS + DSDS data state */
    bridge_dsds_query_slot2(ctx, imei2, imei_sv, &data_st, &slot2);

    const dsds_slot_info_t *dds = (data_st.preferred_data_slot == 1) ? &slot2 : &slot1;
    bool top_data_enabled = (wwan_enabled != 0) || (data_st.preferred_data_slot == 1 && slot2.data_connected);

    sbuf_t sb;
    sbuf_init(&sb, 2560);
    sbuf_printf(&sb, "\"available\":true,\"present\":true,\"state\":");
    sbuf_append_json_str(&sb, slot1.state);
    sbuf_printf(&sb, ",\"simPresent\":%s,\"simReady\":%s,\"simState\":\"%s\",\"simIccid\":",
                sim_present ? "true" : "false", sim_ready ? "true" : "false", sim_state);
    sbuf_append_json_str(&sb, slot1.sim_iccid);
    sbuf_append(&sb, ",\"simImsi\":");
    sbuf_append_json_str(&sb, slot1.sim_imsi);
    sbuf_append(&sb, ",\"simOperatorName\":");
    sbuf_append_json_str(&sb, slot1.sim_operator_name);
    sbuf_append(&sb, ",\"simOperatorCode\":");
    sbuf_append_json_str(&sb, slot1.sim_operator_code);
    sbuf_append(&sb, ",\"simMcc\":");
    sbuf_append_json_str(&sb, slot1.sim_mcc);
    sbuf_append(&sb, ",\"simMnc\":");
    sbuf_append_json_str(&sb, slot1.sim_mnc);
    sbuf_append(&sb, ",\"simGid1\":");
    sbuf_append_json_str(&sb, slot1.sim_gid1);
    sbuf_append(&sb, ",\"simGid2\":");
    sbuf_append_json_str(&sb, slot1.sim_gid2);
    sbuf_append(&sb, ",\"operator\":");
    sbuf_append_json_str(&sb, slot1.operator_name);
    sbuf_append(&sb, ",\"operatorCode\":");
    sbuf_append_json_str(&sb, slot1.operator_code);
    sbuf_append(&sb, ",\"mcc\":");
    sbuf_append_json_str(&sb, slot1.mcc);
    sbuf_append(&sb, ",\"mnc\":");
    sbuf_append_json_str(&sb, slot1.mnc);
    sbuf_printf(&sb, ",\"registrationState\":\"%s\",\"roaming\":%s,"
                     "\"accessTech\":\"%s\",\"accessTechCode\":\"%s\","
                     "\"signalQuality\":%u,\"signalDbm\":%d,\"signalLevel\":%d,"
                     "\"dataEnabled\":%s,\"dataConnected\":%s,\"apn\":",
                slot1.reg_state,
                slot1.roaming ? "true" : "false",
                slot1.access_tech, slot1.access_tech_code,
                slot1.signal_quality, slot1.signal_dbm, slot1.signal_level,
                top_data_enabled ? "true" : "false",
                dds->data_connected ? "true" : "false");
    sbuf_append_json_str(&sb, dds->apn);
    sbuf_append(&sb, ",\"ipv4\":");
    sbuf_append_json_str(&sb, dds->ipv4);
    sbuf_printf(&sb, ",\"prefix\":%u,\"gateway\":", dds->prefix);
    sbuf_append_json_str(&sb, dds->gateway);
    sbuf_append(&sb, ",\"dns\":");
    sbuf_append_json_str(&sb, dds->dns1);
    sbuf_append(&sb, ",\"dns2\":");
    sbuf_append_json_str(&sb, dds->dns2);
    sbuf_printf(&sb, ",\"mtu\":%u,\"interface\":", dds->mtu ? dds->mtu : 1500u);
    sbuf_append_json_str(&sb, dds->iface);
    sbuf_append(&sb, ",\"phoneNumber\":");
    sbuf_append_json_str(&sb, slot1.phone_number);
    sbuf_append(&sb, ",\"imei\":");
    sbuf_append_json_str(&sb, slot1.imei);
    sbuf_append(&sb, ",\"imei2\":");
    sbuf_append_json_str(&sb, imei2);
    sbuf_append(&sb, ",\"imeiSv\":");
    sbuf_append_json_str(&sb, imei_sv);
    sbuf_printf(&sb, ",\"preferredDataSlot\":%d,\"slots\":[", data_st.preferred_data_slot);
    bridge_dsds_append_slot_json(&sb, &slot1);
    sbuf_append_char(&sb, ',');
    bridge_dsds_append_slot_json(&sb, &slot2);
    sbuf_append_char(&sb, ']');

    free(op_name);
    free(op_code);
    free(sim_op_name);
    free(sim_op_code);
    free(imei);
    free(iccid);
    free(imsi);
    return sbuf_detach(&sb);
}

/* =========================================================================
 * 4. NetworkManager (Wi-Fi / Mobile Data / Airplane Mode)
 * ========================================================================= */
static bool read_prop_object_path(sd_bus *bus, const char *svc, const char *path,
                                  const char *iface, const char *prop,
                                  char *out, size_t out_sz) {
    out[0] = '\0';
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = false;
    if (sd_bus_get_property(bus, svc, path, iface, prop, &err, &reply, "o") >= 0 && reply) {
        const char *o = NULL;
        if (sd_bus_message_read(reply, "o", &o) >= 0 && o) {
            snprintf(out, out_sz, "%s", o);
            ok = true;
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return ok;
}

static bool find_nm_device(sd_bus *bus, uint32_t want_type, char *out_path, size_t out_sz) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool found = false;
    if (sd_bus_call_method(bus, NM_SVC, NM_PATH, NM_IFACE, "GetDevices", &err, &reply, "") < 0) goto out;
    if (sd_bus_message_enter_container(reply, 'a', "o") < 0) goto out;
    const char *path = NULL;
    while (sd_bus_message_read_basic(reply, 'o', &path) > 0) {
        uint32_t dtype = 0;
        sd_bus_error perr = SD_BUS_ERROR_NULL;
        if (sd_bus_get_property_trivial(bus, NM_SVC, path, NM_DEV_IF, "DeviceType", &perr, 'u', &dtype) >= 0 &&
            dtype == want_type) {
            snprintf(out_path, out_sz, "%s", path);
            found = true;
            sd_bus_error_free(&perr);
            break;
        }
        sd_bus_error_free(&perr);
    }
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

static bool read_ap_ssid(sd_bus *bus, const char *ap_path, char *out_ssid, size_t out_sz) {
    out_ssid[0] = '\0';
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_get_property(bus, NM_SVC, ap_path, NM_AP_IF, "Ssid", &err, &reply, "ay") >= 0 && reply) {
        const void *ptr = NULL;
        size_t len = 0;
        if (sd_bus_message_read_array(reply, 'y', &ptr, &len) >= 0 && ptr && len > 0) {
            size_t copy = len < out_sz - 1 ? len : out_sz - 1;
            memcpy(out_ssid, ptr, copy);
            out_ssid[copy] = '\0';
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return out_ssid[0] != '\0';
}

static void read_ip4_details(sd_bus *bus, const char *ip4_path,
                             char *ip_out, size_t ip_sz, uint32_t *prefix_out,
                             char *gw_out, size_t gw_sz, char *dns_out, size_t dns_sz) {
    if (ip_out && ip_sz > 0) ip_out[0] = '\0';
    if (prefix_out) *prefix_out = 0;
    if (gw_out && gw_sz > 0) gw_out[0] = '\0';
    if (dns_out && dns_sz > 0) dns_out[0] = '\0';
    if (!ip4_path || !ip4_path[0] || strcmp(ip4_path, "/") == 0) return;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_get_property(bus, NM_SVC, ip4_path, NM_IP4_IF, "AddressData", &err, &reply, "aa{sv}") >= 0) {
        if (sd_bus_message_enter_container(reply, 'a', "a{sv}") >= 0) {
            if (sd_bus_message_enter_container(reply, 'a', "{sv}") > 0) {
                while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                    const char *key = NULL;
                    if (sd_bus_message_read_basic(reply, 's', &key) >= 0 && key) {
                        if (strcmp(key, "address") == 0) {
                            const char *val = NULL;
                            if (sd_bus_message_read(reply, "v", "s", &val) >= 0 && val && ip_out && ip_sz > 0)
                                snprintf(ip_out, ip_sz, "%s", val);
                        } else if (strcmp(key, "prefix") == 0) {
                            uint32_t pfx = 0;
                            if (sd_bus_message_read(reply, "v", "u", &pfx) >= 0 && prefix_out)
                                *prefix_out = pfx;
                        } else {
                            sd_bus_message_skip(reply, "v");
                        }
                    }
                    sd_bus_message_exit_container(reply);
                }
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_exit_container(reply);
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);

    if (gw_out && gw_sz > 0) {
        char *gw = NULL;
        if (sd_bus_get_property_string(bus, NM_SVC, ip4_path, NM_IP4_IF, "Gateway", &err, &gw) >= 0 && gw) {
            snprintf(gw_out, gw_sz, "%s", gw);
            free(gw);
        }
        sd_bus_error_free(&err);
    }

    if (dns_out && dns_sz > 0) {
        sd_bus_message *drep = NULL;
        if (sd_bus_get_property(bus, NM_SVC, ip4_path, NM_IP4_IF, "NameserverData", &err, &drep, "aa{sv}") >= 0 && drep) {
            if (sd_bus_message_enter_container(drep, 'a', "a{sv}") >= 0) {
                if (sd_bus_message_enter_container(drep, 'a', "{sv}") > 0) {
                    while (sd_bus_message_enter_container(drep, 'e', "sv") > 0) {
                        const char *k = NULL;
                        sd_bus_message_read_basic(drep, 's', &k);
                        if (k && strcmp(k, "address") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(drep, "v", "s", &v) >= 0 && v) {
                                snprintf(dns_out, dns_sz, "%s", v);
                            }
                        } else {
                            sd_bus_message_skip(drep, "v");
                        }
                        sd_bus_message_exit_container(drep);
                    }
                    sd_bus_message_exit_container(drep);
                }
                sd_bus_message_exit_container(drep);
            }
        }
        sd_bus_message_unref(drep);
        sd_bus_error_free(&err);
    }
}

static void read_ip4_address(sd_bus *bus, const char *ip4_path, char *ip_out, size_t ip_sz, uint32_t *prefix_out) {
    read_ip4_details(bus, ip4_path, ip_out, ip_sz, prefix_out, NULL, 0, NULL, 0);
}

static bool find_saved_wifi_conn(sd_bus *bus, const char *target_ssid, char *conn_out, size_t conn_sz) {
    if (!target_ssid || !target_ssid[0]) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool found = false;
    if (sd_bus_call_method(bus, NM_SVC, NM_SET_PATH, NM_SET_IF, "ListConnections", &err, &reply, "") < 0) goto out;
    if (sd_bus_message_enter_container(reply, 'a', "o") < 0) goto out;
    const char *cpath = NULL;
    while (sd_bus_message_read_basic(reply, 'o', &cpath) > 0 && !found) {
        sd_bus_error cerr = SD_BUS_ERROR_NULL;
        sd_bus_message *creply = NULL;
        if (sd_bus_call_method(bus, NM_SVC, cpath, NM_CONN_IF, "GetSettings", &cerr, &creply, "") >= 0 &&
            sd_bus_message_enter_container(creply, 'a', "{sa{sv}}") >= 0) {
            while (sd_bus_message_enter_container(creply, 'e', "sa{sv}") > 0) {
                const char *sec = NULL;
                sd_bus_message_read_basic(creply, 's', &sec);
                if (sec && strcmp(sec, "802-11-wireless") == 0) {
                    if (sd_bus_message_enter_container(creply, 'a', "{sv}") >= 0) {
                        while (sd_bus_message_enter_container(creply, 'e', "sv") > 0) {
                            const char *k = NULL;
                            sd_bus_message_read_basic(creply, 's', &k);
                            if (k && strcmp(k, "ssid") == 0) {
                                if (sd_bus_message_enter_container(creply, 'v', "ay") >= 0) {
                                    const void *ptr = NULL;
                                    size_t len = 0;
                                    if (sd_bus_message_read_array(creply, 'y', &ptr, &len) >= 0 && ptr &&
                                        len == strlen(target_ssid) && memcmp(ptr, target_ssid, len) == 0) {
                                        if (conn_out) snprintf(conn_out, conn_sz, "%s", cpath);
                                        found = true;
                                    }
                                    sd_bus_message_exit_container(creply);
                                }
                            } else {
                                sd_bus_message_skip(creply, "v");
                            }
                            sd_bus_message_exit_container(creply);
                        }
                        sd_bus_message_exit_container(creply);
                    }
                } else {
                    sd_bus_message_skip(creply, "a{sv}");
                }
                sd_bus_message_exit_container(creply);
            }
            sd_bus_message_exit_container(creply);
        }
        sd_bus_message_unref(creply);
        sd_bus_error_free(&cerr);
    }
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

static bool nm_get_bool_prop(bridge_ctx_t *ctx, const char *prop) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    int v = 0;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_get_property_trivial(bus, NM_SVC, NM_PATH, NM_IFACE, prop, &err, 'b', &v);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return (r >= 0 && v != 0);
}

static bool nm_set_bool_prop(bridge_ctx_t *ctx, const char *prop, bool enabled) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_set_property(bus, NM_SVC, NM_PATH, NM_IFACE, prop, &err, "b", enabled ? 1 : 0);
    sd_bus_error_free(&err);
    bridge_release_sys_bus(ctx);
    return r >= 0;
}

static void classify_ap_sec(uint32_t flags, uint32_t wpa, uint32_t rsn, char *out, size_t sz) {
    if (rsn & 0x400) snprintf(out, sz, (rsn & 0x100) ? "WPA2/WPA3" : "WPA3");
    else if ((rsn & 0x200) || (wpa & 0x200)) snprintf(out, sz, "EAP");
    else if (rsn & 0x800) snprintf(out, sz, "OWE");
    else if (rsn != 0) snprintf(out, sz, "WPA2");
    else if (wpa != 0) snprintf(out, sz, "WPA");
    else if (flags & 0x1) snprintf(out, sz, "WEP");
    else snprintf(out, sz, "Open");
}

static int wifi_strength_to_rssi(uint8_t strength, bool valid) {
    if (!valid) return -127;
    if (strength > 100) strength = 100;
    return -100 + (int)(strength / 2u);
}

typedef struct nm_wifi_conn_cfg {
    char id[128];
    char uuid[64];
    char mode[32];
    char ssid[256];
    char band[16];
    char key_mgmt[32];
    char cloned_mac[64];
    uint32_t channel;
    bool hidden;
} nm_wifi_conn_cfg_t;

static bool read_nm_wifi_conn_cfg(sd_bus *bus, const char *conn_path, nm_wifi_conn_cfg_t *out) {
    memset(out, 0, sizeof(*out));
    if (!bus || !conn_path || !conn_path[0] || strcmp(conn_path, "/") == 0) return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool ok = false;
    if (sd_bus_call_method(bus, NM_SVC, conn_path, NM_CONN_IF, "GetSettings",
                           &err, &reply, "") >= 0 && reply &&
        sd_bus_message_enter_container(reply, 'a', "{sa{sv}}") >= 0) {
        ok = true;
        while (sd_bus_message_enter_container(reply, 'e', "sa{sv}") > 0) {
            const char *sec = NULL;
            sd_bus_message_read_basic(reply, 's', &sec);
            if (sec && strcmp(sec, "connection") == 0) {
                if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                        const char *k = NULL;
                        sd_bus_message_read_basic(reply, 's', &k);
                        if (k && strcmp(k, "id") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v) {
                                snprintf(out->id, sizeof(out->id), "%s", v);
                            }
                        } else if (k && strcmp(k, "uuid") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v) {
                                snprintf(out->uuid, sizeof(out->uuid), "%s", v);
                            }
                        } else {
                            sd_bus_message_skip(reply, "v");
                        }
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_exit_container(reply);
                }
            } else if (sec && strcmp(sec, "802-11-wireless") == 0) {
                if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                        const char *k = NULL;
                        sd_bus_message_read_basic(reply, 's', &k);
                        if (k && strcmp(k, "mode") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v) {
                                snprintf(out->mode, sizeof(out->mode), "%s", v);
                            }
                        } else if (k && strcmp(k, "band") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v) {
                                snprintf(out->band, sizeof(out->band), "%s", v);
                            }
                        } else if (k && strcmp(k, "assigned-mac-address") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v && v[0]) {
                                snprintf(out->cloned_mac, sizeof(out->cloned_mac), "%s", v);
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                        } else if (k && strcmp(k, "cloned-mac-address") == 0) {
                            const char *vtype = NULL;
                            if (sd_bus_message_peek_type(reply, NULL, &vtype) >= 0 && vtype &&
                                strcmp(vtype, "ay") == 0) {
                                if (sd_bus_message_enter_container(reply, 'v', "ay") >= 0) {
                                    const void *ptr = NULL;
                                    size_t len = 0;
                                    if (!out->cloned_mac[0] &&
                                        sd_bus_message_read_array(reply, 'y', &ptr, &len) >= 0 &&
                                        ptr && len == 6u) {
                                        const uint8_t *b = (const uint8_t *)ptr;
                                        snprintf(out->cloned_mac, sizeof(out->cloned_mac),
                                                 "%02x:%02x:%02x:%02x:%02x:%02x",
                                                 b[0], b[1], b[2], b[3], b[4], b[5]);
                                    }
                                    sd_bus_message_exit_container(reply);
                                }
                            } else if (vtype && strcmp(vtype, "s") == 0) {
                                const char *v = NULL;
                                if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v && v[0] &&
                                    !out->cloned_mac[0]) {
                                    snprintf(out->cloned_mac, sizeof(out->cloned_mac), "%s", v);
                                }
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                        } else if (k && strcmp(k, "channel") == 0) {
                            uint32_t ch = 0;
                            if (sd_bus_message_read(reply, "v", "u", &ch) >= 0) {
                                out->channel = ch;
                            }
                        } else if (k && strcmp(k, "hidden") == 0) {
                            int b = 0;
                            if (sd_bus_message_read(reply, "v", "b", &b) >= 0) {
                                out->hidden = (b != 0);
                            }
                        } else if (k && strcmp(k, "ssid") == 0) {
                            if (sd_bus_message_enter_container(reply, 'v', "ay") >= 0) {
                                const void *ptr = NULL;
                                size_t len = 0;
                                if (sd_bus_message_read_array(reply, 'y', &ptr, &len) >= 0 && ptr && len > 0) {
                                    size_t copy = len < sizeof(out->ssid) - 1 ? len : sizeof(out->ssid) - 1;
                                    memcpy(out->ssid, ptr, copy);
                                    out->ssid[copy] = '\0';
                                }
                                sd_bus_message_exit_container(reply);
                            }
                        } else {
                            sd_bus_message_skip(reply, "v");
                        }
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_exit_container(reply);
                }
            } else if (sec && strcmp(sec, "802-11-wireless-security") == 0) {
                if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                        const char *k = NULL;
                        sd_bus_message_read_basic(reply, 's', &k);
                        if (k && strcmp(k, "key-mgmt") == 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v) {
                                snprintf(out->key_mgmt, sizeof(out->key_mgmt), "%s", v);
                            }
                        } else {
                            sd_bus_message_skip(reply, "v");
                        }
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_exit_container(reply);
                }
            } else {
                sd_bus_message_skip(reply, "a{sv}");
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return ok;
}

static bool normalize_mac_str(const char *in, char *out, size_t out_sz) {
    if (!in || !out || out_sz < 18) return false;
    while (*in && isspace((unsigned char)*in)) in++;
    if (strlen(in) < 17) return false;
    char tmp[18];
    for (int i = 0; i < 17; i++) {
        char c = in[i];
        if ((i % 3) == 2) {
            if (c != ':') return false;
            tmp[i] = ':';
        } else {
            if (!isxdigit((unsigned char)c)) return false;
            tmp[i] = (char)tolower((unsigned char)c);
        }
    }
    tmp[17] = '\0';
    if (in[17] != '\0' && !isspace((unsigned char)in[17]) && in[17] != ',') {
        return false;
    }
    if (strcmp(tmp, "00:00:00:00:00:00") == 0 ||
        strcmp(tmp, "02:00:00:00:00:00") == 0 ||
        strcmp(tmp, "ff:ff:ff:ff:ff:ff") == 0) {
        return false;
    }
    memcpy(out, tmp, 18);
    return true;
}

static bool is_locally_administered_unicast_mac(const char *mac) {
    char norm[18];
    if (!normalize_mac_str(mac, norm, sizeof(norm))) return false;
    unsigned int b0 = 0;
    if (sscanf(norm, "%2x", &b0) != 1) return false;
    /* Bit 0 = multicast (must be 0), Bit 1 = locally administered (must be 1) */
    return ((b0 & 0x03u) == 0x02u);
}

static bool is_valid_uuid_str(const char *s) {
    if (!s || !s[0]) return false;
    size_t n = strlen(s);
    if (n < 8 || n > 63) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isxdigit(c) && c != '-') return false;
    }
    return true;
}

static bool read_cmdline_wifi_mac(char *out, size_t out_sz) {
    if (!out || out_sz < 18) return false;
    out[0] = '\0';
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return false;
    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    const char *p = strstr(buf, "wifimacaddr=");
    if (!p) return false;
    p += strlen("wifimacaddr=");
    return normalize_mac_str(p, out, out_sz);
}

static void read_factory_wifi_mac(sd_bus *bus, const char *dev_path, const char *iface,
                                  char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (bus && dev_path && dev_path[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        char *perm = NULL;
        if (sd_bus_get_property_string(bus, NM_SVC, dev_path, NM_WIFI_IF,
                                       "PermHwAddress", &err, &perm) >= 0 && perm) {
            (void)normalize_mac_str(perm, out, out_sz);
            free(perm);
        }
        sd_bus_error_free(&err);
    }
    if (!out[0]) {
        (void)read_cmdline_wifi_mac(out, out_sz);
    }
    if (!out[0] && iface && iface[0]) {
        char sp[128], raw[64] = {0};
        snprintf(sp, sizeof(sp), "/sys/class/net/%.32s/address", iface);
        if (bridge_read_file_str(sp, raw, sizeof(raw))) {
            (void)normalize_mac_str(raw, out, out_sz);
        }
    }
}

static void read_active_wifi_mac(sd_bus *bus, const char *dev_path, const char *iface,
                                 char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (iface && iface[0]) {
        char sp[128], raw[64] = {0};
        snprintf(sp, sizeof(sp), "/sys/class/net/%.32s/address", iface);
        if (bridge_read_file_str(sp, raw, sizeof(raw))) {
            (void)normalize_mac_str(raw, out, out_sz);
        }
    }
    if (!out[0] && bus && dev_path && dev_path[0]) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        char *hw = NULL;
        if (sd_bus_get_property_string(bus, NM_SVC, dev_path, NM_WIFI_IF,
                                       "HwAddress", &err, &hw) >= 0 && hw) {
            (void)normalize_mac_str(hw, out, out_sz);
            free(hw);
        }
        sd_bus_error_free(&err);
    }
}

static const char *classify_mac_randomization(const char *cloned_mac,
                                              const char *factory_mac,
                                              const char *active_mac,
                                              bool connected,
                                              char *explicit_mac_out,
                                              size_t explicit_mac_sz) {
    if (explicit_mac_out && explicit_mac_sz > 0) explicit_mac_out[0] = '\0';
    if (cloned_mac && cloned_mac[0]) {
        char norm[18];
        if (normalize_mac_str(cloned_mac, norm, sizeof(norm))) {
            if (factory_mac && factory_mac[0] && strcasecmp(norm, factory_mac) == 0) {
                return "device";
            }
            if (explicit_mac_out && explicit_mac_sz > 0) {
                snprintf(explicit_mac_out, explicit_mac_sz, "%s", norm);
            }
            return "randomized";
        }
        if (strcasecmp(cloned_mac, "permanent") == 0 ||
            strcasecmp(cloned_mac, "preserve") == 0) {
            return "device";
        }
        if (strcasecmp(cloned_mac, "random") == 0) {
            return "non_persistent";
        }
        if (strcasecmp(cloned_mac, "stable") == 0 ||
            strcasecmp(cloned_mac, "stable-ssid") == 0) {
            return "randomized";
        }
    }
    if (connected && factory_mac && factory_mac[0] && active_mac && active_mac[0] &&
        strcasecmp(active_mac, factory_mac) != 0) {
        if (explicit_mac_out && explicit_mac_sz > 0) {
            snprintf(explicit_mac_out, explicit_mac_sz, "%s", active_mac);
        }
        return "randomized";
    }
    return "device";
}

static bool nm_resolve_cloned_mac_arg(const char *mode, const char *rand_mac,
                                      char *out, size_t out_sz) {
    if (!mode || !mode[0] || !out || out_sz < 18) return false;
    if (strcasecmp(mode, "device") == 0 ||
        strcasecmp(mode, "none") == 0 ||
        strcasecmp(mode, "permanent") == 0) {
        snprintf(out, out_sz, "permanent");
        return true;
    }
    if (strcasecmp(mode, "non_persistent") == 0 ||
        strcasecmp(mode, "random") == 0) {
        snprintf(out, out_sz, "random");
        return true;
    }
    if (strcasecmp(mode, "randomized") == 0 ||
        strcasecmp(mode, "persistent") == 0 ||
        strcasecmp(mode, "auto") == 0 ||
        strcasecmp(mode, "stable") == 0) {
        char norm[18];
        if (rand_mac && rand_mac[0] &&
            is_locally_administered_unicast_mac(rand_mac) &&
            normalize_mac_str(rand_mac, norm, sizeof(norm))) {
            snprintf(out, out_sz, "%s", norm);
        } else {
            snprintf(out, out_sz, "stable");
        }
        return true;
    }
    return false;
}

static bool nm_apply_cloned_mac_by_uuid(const char *uuid, const char *nm_mac_val) {
    if (!is_valid_uuid_str(uuid) || !nm_mac_val || !nm_mac_val[0]) return false;
    char *argv[] = {
        "nmcli", "connection", "modify", "uuid", (char *)uuid,
        "802-11-wireless.cloned-mac-address", (char *)nm_mac_val, NULL
    };
    return bridge_exec_quiet(argv);
}

static bool find_nm_wifi_device_prefer_wlp1s0(sd_bus *bus, char *out_path, size_t out_sz,
                                              char *out_iface, size_t iface_sz) {
    if (out_path && out_sz > 0) out_path[0] = '\0';
    if (out_iface && iface_sz > 0) out_iface[0] = '\0';
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    char first_path[256] = {0}, first_iface[64] = {0};
    bool found = false;

    if (sd_bus_call_method(bus, NM_SVC, NM_PATH, NM_IFACE, "GetDevices", &err, &reply, "") < 0) goto out;
    if (sd_bus_message_enter_container(reply, 'a', "o") < 0) goto out;
    const char *path = NULL;
    while (sd_bus_message_read_basic(reply, 'o', &path) > 0) {
        uint32_t dtype = 0;
        sd_bus_error perr = SD_BUS_ERROR_NULL;
        if (sd_bus_get_property_trivial(bus, NM_SVC, path, NM_DEV_IF, "DeviceType", &perr, 'u', &dtype) >= 0 &&
            dtype == NM_DEV_WIFI) {
            sd_bus_error_free(&perr);
            char *ifstr = NULL;
            sd_bus_get_property_string(bus, NM_SVC, path, NM_DEV_IF, "Interface", &perr, &ifstr);
            sd_bus_error_free(&perr);
            if (!first_path[0]) {
                snprintf(first_path, sizeof(first_path), "%s", path);
                if (ifstr) snprintf(first_iface, sizeof(first_iface), "%s", ifstr);
            }
            if (ifstr && strcmp(ifstr, "wlp1s0") == 0) {
                if (out_path && out_sz > 0) snprintf(out_path, out_sz, "%s", path);
                if (out_iface && iface_sz > 0) snprintf(out_iface, iface_sz, "%s", ifstr);
                free(ifstr);
                found = true;
                break;
            }
            free(ifstr);
        } else {
            sd_bus_error_free(&perr);
        }
    }
    sd_bus_message_exit_container(reply);
    if (!found && first_path[0]) {
        if (out_path && out_sz > 0) snprintf(out_path, out_sz, "%s", first_path);
        if (out_iface && iface_sz > 0) snprintf(out_iface, iface_sz, "%s", first_iface);
        found = true;
    }
out:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

static bool is_nm_dev_in_ap_mode(sd_bus *bus, const char *dev_path) {
    char act_path[256] = {0}, conn_path[256] = {0};
    if (!read_prop_object_path(bus, NM_SVC, dev_path, NM_DEV_IF, "ActiveConnection",
                               act_path, sizeof(act_path)) ||
        !act_path[0] || strcmp(act_path, "/") == 0) {
        return false;
    }
    if (!read_prop_object_path(bus, NM_SVC, act_path, NM_ACT_CONN_IF, "Connection",
                               conn_path, sizeof(conn_path)) ||
        !conn_path[0] || strcmp(conn_path, "/") == 0) {
        return false;
    }
    nm_wifi_conn_cfg_t cfg;
    return read_nm_wifi_conn_cfg(bus, conn_path, &cfg) && strcmp(cfg.mode, "ap") == 0;
}

static uint32_t freq_mhz_to_channel(uint32_t freq) {
    if (freq >= 2412 && freq <= 2472) return (freq - 2407) / 5;
    if (freq == 2484) return 14;
    if (freq >= 5180 && freq <= 5885) return (freq - 5000) / 5;
    if (freq >= 5955 && freq <= 7115) return (freq - 5950) / 5;
    return 0;
}

static int count_ap_clients(const char *iface) {
    if (!iface || !iface[0]) return 0;
    char *argv[] = { "iw", "dev", (char *)iface, "station", "dump", NULL };
    char out[8192] = {0};
    if (bridge_exec_capture(argv, out, sizeof(out))) {
        int cnt = 0;
        const char *p = out;
        while (*p) {
            if (strncmp(p, "Station ", 8) == 0) cnt++;
            const char *nl = strchr(p, '\n');
            if (!nl) break;
            p = nl + 1;
        }
        return cnt;
    }
    /* Fallback: count reachable ARP entries on iface */
    FILE *f = fopen("/proc/net/arp", "r");
    if (!f) return 0;
    char line[256];
    int cnt = 0;
    if (fgets(line, sizeof(line), f)) {
        while (fgets(line, sizeof(line), f)) {
            char ip[64], hwtype[16], flags[16], mac[32], mask[32], dev[64];
            if (sscanf(line, "%63s %15s %15s %31s %31s %63s",
                       ip, hwtype, flags, mac, mask, dev) == 6) {
                unsigned long fl = strtoul(flags, NULL, 0);
                if (strcmp(dev, iface) == 0 && (fl & 0x2u) != 0) cnt++;
            }
        }
    }
    fclose(f);
    return cnt;
}

char *bridge_hal_wifi_ap_fields_json(bridge_ctx_t *ctx) {
    bool active = false;
    const char *state_s = "inactive";
    char ssid[256] = {0};
    char security[32] = "Open";
    char band[16] = {0};
    char iface[64] = {0};
    char ipv4[64] = {0};
    uint32_t freq = 0, channel = 0, prefix = 0;
    bool hidden = false;
    int client_count = 0;

    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (bus) {
        char dev[256] = {0};
        if (find_nm_wifi_device_prefer_wlp1s0(bus, dev, sizeof(dev), iface, sizeof(iface))) {
            char act_path[256] = {0};
            if (read_prop_object_path(bus, NM_SVC, dev, NM_DEV_IF, "ActiveConnection",
                                      act_path, sizeof(act_path)) &&
                act_path[0] && strcmp(act_path, "/") != 0) {
                char conn_path[256] = {0};
                if (read_prop_object_path(bus, NM_SVC, act_path, NM_ACT_CONN_IF, "Connection",
                                          conn_path, sizeof(conn_path)) &&
                    conn_path[0] && strcmp(conn_path, "/") != 0) {
                    nm_wifi_conn_cfg_t cfg;
                    if (read_nm_wifi_conn_cfg(bus, conn_path, &cfg) &&
                        strcmp(cfg.mode, "ap") == 0) {
                        sd_bus_error err = SD_BUS_ERROR_NULL;
                        uint32_t ac_state = 0;
                        sd_bus_get_property_trivial(bus, NM_SVC, act_path, NM_ACT_CONN_IF,
                                                    "State", &err, 'u', &ac_state);
                        sd_bus_error_free(&err);

                        if (ac_state == 1) {
                            state_s = "starting";
                        } else if (ac_state == 2) {
                            state_s = "active";
                            active = true;
                        } else if (ac_state == 3) {
                            state_s = "stopping";
                        } else {
                            state_s = "inactive";
                        }

                        if (strcmp(state_s, "inactive") != 0) {
                            snprintf(ssid, sizeof(ssid), "%s", cfg.ssid);
                            hidden = cfg.hidden;
                            channel = cfg.channel;
                            if (strcasecmp(cfg.key_mgmt, "sae") == 0) {
                                snprintf(security, sizeof(security), "WPA3");
                            } else if (strcasecmp(cfg.key_mgmt, "wpa-psk") == 0) {
                                snprintf(security, sizeof(security), "WPA2");
                            } else {
                                snprintf(security, sizeof(security), "Open");
                            }
                            if (strcmp(cfg.band, "a") == 0) {
                                snprintf(band, sizeof(band), "5GHz");
                            } else {
                                snprintf(band, sizeof(band), "2.4GHz");
                            }

                            char ap[256] = {0};
                            if (read_prop_object_path(bus, NM_SVC, dev, NM_WIFI_IF,
                                                      "ActiveAccessPoint", ap, sizeof(ap)) &&
                                ap[0] && strcmp(ap, "/") != 0) {
                                if (!ssid[0]) read_ap_ssid(bus, ap, ssid, sizeof(ssid));
                                sd_bus_get_property_trivial(bus, NM_SVC, ap, NM_AP_IF,
                                                            "Frequency", &err, 'u', &freq);
                                sd_bus_error_free(&err);
                                if (freq >= 5000) snprintf(band, sizeof(band), "5GHz");
                                else if (freq >= 2400) snprintf(band, sizeof(band), "2.4GHz");
                                if (channel == 0 && freq > 0) channel = freq_mhz_to_channel(freq);
                            }

                            char ip4[256] = {0};
                            if (read_prop_object_path(bus, NM_SVC, dev, NM_DEV_IF,
                                                      "Ip4Config", ip4, sizeof(ip4)) && ip4[0]) {
                                read_ip4_address(bus, ip4, ipv4, sizeof(ipv4), &prefix);
                            }
                        }
                    }
                }
            }
        }
        bridge_release_sys_bus(ctx);
    }

    if (active && iface[0]) {
        client_count = count_ap_clients(iface);
    }

    sbuf_t sb;
    sbuf_init(&sb, 384);
    sbuf_printf(&sb, "\"active\":%s,\"state\":\"%s\",\"ssid\":",
                active ? "true" : "false", state_s);
    sbuf_append_json_str(&sb, ssid);
    sbuf_append(&sb, ",\"security\":");
    sbuf_append_json_str(&sb, security);
    sbuf_append(&sb, ",\"band\":");
    sbuf_append_json_str(&sb, band);
    sbuf_printf(&sb, ",\"frequencyMhz\":%u,\"channel\":%u,\"hidden\":%s,\"interface\":",
                freq, channel, hidden ? "true" : "false");
    sbuf_append_json_str(&sb, iface[0] ? iface : "wlp1s0");
    sbuf_append(&sb, ",\"ipv4\":");
    sbuf_append_json_str(&sb, ipv4);
    sbuf_printf(&sb, ",\"prefix\":%u,\"clientCount\":%d", prefix, client_count);
    return sbuf_detach(&sb);
}

static void delete_nm_connections_by_id(sd_bus *bus, const char *target_id) {
    if (!bus || !target_id || !target_id[0]) return;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_call_method(bus, NM_SVC, NM_SET_PATH, NM_SET_IF, "ListConnections",
                           &err, &reply, "") < 0 || !reply) {
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        return;
    }
    if (sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
        const char *cpath = NULL;
        while (sd_bus_message_read_basic(reply, 'o', &cpath) > 0 && cpath) {
            nm_wifi_conn_cfg_t cfg;
            if (read_nm_wifi_conn_cfg(bus, cpath, &cfg) &&
                strcmp(cfg.id, target_id) == 0) {
                sd_bus_error derr = SD_BUS_ERROR_NULL;
                sd_bus_message *drep = NULL;
                sd_bus_call_method(bus, NM_SVC, cpath, NM_CONN_IF, "Delete", &derr, &drep, "");
                sd_bus_message_unref(drep);
                sd_bus_error_free(&derr);
            }
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

static bool nm_add_activate_ap(sd_bus *bus, const char *dev_path, const char *iface,
                               const char *ssid, const char *pw, const char *key_mgmt,
                               const char *nm_band, uint32_t channel, bool hidden,
                               char *act_path_out, size_t act_sz) {
    if (act_path_out && act_sz > 0) act_path_out[0] = '\0';
    sd_bus_message *m = NULL, *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    bool ok = false;

    if (sd_bus_message_new_method_call(bus, &m, NM_SVC, NM_PATH, NM_IFACE,
                                       "AddAndActivateConnection") < 0) {
        return false;
    }

    sd_bus_message_open_container(m, 'a', "{sa{sv}}");

    /* [connection] */
    sd_bus_message_open_container(m, 'e', "sa{sv}");
    sd_bus_message_append(m, "s", "connection");
    sd_bus_message_open_container(m, 'a', "{sv}");
    sd_bus_message_append(m, "{sv}", "id", "s", LINUX_AP_CONN_ID);
    sd_bus_message_append(m, "{sv}", "type", "s", "802-11-wireless");
    if (iface && iface[0]) {
        sd_bus_message_append(m, "{sv}", "interface-name", "s", iface);
    }
    sd_bus_message_append(m, "{sv}", "autoconnect", "b", 0);
    sd_bus_message_close_container(m);
    sd_bus_message_close_container(m);

    /* [802-11-wireless] */
    sd_bus_message_open_container(m, 'e', "sa{sv}");
    sd_bus_message_append(m, "s", "802-11-wireless");
    sd_bus_message_open_container(m, 'a', "{sv}");
    sd_bus_message_open_container(m, 'e', "sv");
    sd_bus_message_append(m, "s", "ssid");
    sd_bus_message_open_container(m, 'v', "ay");
    sd_bus_message_append_array(m, 'y', ssid, strlen(ssid));
    sd_bus_message_close_container(m);
    sd_bus_message_close_container(m);
    sd_bus_message_append(m, "{sv}", "mode", "s", "ap");
    if (nm_band && nm_band[0]) {
        sd_bus_message_append(m, "{sv}", "band", "s", nm_band);
    }
    if (channel > 0) {
        sd_bus_message_append(m, "{sv}", "channel", "u", channel);
    }
    if (hidden) {
        sd_bus_message_append(m, "{sv}", "hidden", "b", 1);
    }
    sd_bus_message_close_container(m);
    sd_bus_message_close_container(m);

    /* [802-11-wireless-security] */
    if (key_mgmt && key_mgmt[0] && pw && pw[0]) {
        sd_bus_message_open_container(m, 'e', "sa{sv}");
        sd_bus_message_append(m, "s", "802-11-wireless-security");
        sd_bus_message_open_container(m, 'a', "{sv}");
        sd_bus_message_append(m, "{sv}", "key-mgmt", "s", key_mgmt);
        sd_bus_message_append(m, "{sv}", "psk", "s", pw);
        if (strcmp(key_mgmt, "wpa-psk") == 0) {
            sd_bus_message_open_container(m, 'e', "sv");
            sd_bus_message_append(m, "s", "proto");
            sd_bus_message_open_container(m, 'v', "as");
            sd_bus_message_open_container(m, 'a', "s");
            sd_bus_message_append(m, "s", "rsn");
            sd_bus_message_close_container(m);
            sd_bus_message_close_container(m);
            sd_bus_message_close_container(m);

            sd_bus_message_open_container(m, 'e', "sv");
            sd_bus_message_append(m, "s", "pairwise");
            sd_bus_message_open_container(m, 'v', "as");
            sd_bus_message_open_container(m, 'a', "s");
            sd_bus_message_append(m, "s", "ccmp");
            sd_bus_message_close_container(m);
            sd_bus_message_close_container(m);
            sd_bus_message_close_container(m);

            sd_bus_message_open_container(m, 'e', "sv");
            sd_bus_message_append(m, "s", "group");
            sd_bus_message_open_container(m, 'v', "as");
            sd_bus_message_open_container(m, 'a', "s");
            sd_bus_message_append(m, "s", "ccmp");
            sd_bus_message_close_container(m);
            sd_bus_message_close_container(m);
            sd_bus_message_close_container(m);
        }
        sd_bus_message_close_container(m);
        sd_bus_message_close_container(m);
    }

    /* [ipv4] method=shared */
    sd_bus_message_open_container(m, 'e', "sa{sv}");
    sd_bus_message_append(m, "s", "ipv4");
    sd_bus_message_open_container(m, 'a', "{sv}");
    sd_bus_message_append(m, "{sv}", "method", "s", "shared");
    sd_bus_message_close_container(m);
    sd_bus_message_close_container(m);

    /* [ipv6] method=disabled */
    sd_bus_message_open_container(m, 'e', "sa{sv}");
    sd_bus_message_append(m, "s", "ipv6");
    sd_bus_message_open_container(m, 'a', "{sv}");
    sd_bus_message_append(m, "{sv}", "method", "s", "disabled");
    sd_bus_message_close_container(m);
    sd_bus_message_close_container(m);

    sd_bus_message_close_container(m);
    sd_bus_message_append(m, "oo", dev_path, "/");

    if (sd_bus_call(bus, m, 0, &err, &reply) >= 0 && reply) {
        const char *cpath = NULL, *apath = NULL;
        if (sd_bus_message_read(reply, "oo", &cpath, &apath) >= 0 && apath && act_path_out && act_sz > 0) {
            snprintf(act_path_out, act_sz, "%s", apath);
        }
        ok = true;
    }

    sd_bus_message_unref(m);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return ok;
}

static void broadcast_wifi_ap_changed(bridge_ctx_t *ctx) {
    char *apf = bridge_hal_wifi_ap_fields_json(ctx);
    if (apf) {
        sbuf_t sb;
        sbuf_init(&sb, strlen(apf) + 48);
        sbuf_printf(&sb, "{\"event\":\"wifi_ap_changed\",%s}", apf);
        bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_NETWORK, sb.data);
        sbuf_free(&sb);
        free(apf);
    }
}

char *bridge_hal_wifi_fields_json(bridge_ctx_t *ctx) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    int enabled = 0;
    bool connected = false;
    char ssid[256] = {0}, bssid[64] = {0}, ip[64] = {0}, gw[64] = {0}, dns[64] = {0};
    char iface[64] = {0}, sec[32] = "Open";
    char factory_mac[32] = {0}, active_mac[32] = {0}, cloned_mac[64] = {0}, explicit_mac[32] = {0};
    const char *mac_rand = "device";
    uint32_t prefix = 0, bitrate = 0, freq = 0;
    uint8_t strength = 0;
    bool has_ap = false;

    if (bus) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_get_property_trivial(bus, NM_SVC, NM_PATH, NM_IFACE, "WirelessEnabled", &err, 'b', &enabled);
        sd_bus_error_free(&err);
        char dev[256] = {0};
        if (find_nm_wifi_device_prefer_wlp1s0(bus, dev, sizeof(dev), iface, sizeof(iface))) {
            read_factory_wifi_mac(bus, dev, iface, factory_mac, sizeof(factory_mac));
            read_active_wifi_mac(bus, dev, iface, active_mac, sizeof(active_mac));
            bool ap_mode = is_nm_dev_in_ap_mode(bus, dev);
            uint32_t state = 0;
            sd_bus_get_property_trivial(bus, NM_SVC, dev, NM_DEV_IF, "State", &err, 'u', &state);
            sd_bus_error_free(&err);
            connected = (!ap_mode && state == 100);
            if (!ap_mode) {
                sd_bus_get_property_trivial(bus, NM_SVC, dev, NM_WIFI_IF, "Bitrate", &err, 'u', &bitrate);
                sd_bus_error_free(&err);

                char act_path[256] = {0}, conn_path[256] = {0};
                if (read_prop_object_path(bus, NM_SVC, dev, NM_DEV_IF, "ActiveConnection",
                                          act_path, sizeof(act_path)) &&
                    act_path[0] && strcmp(act_path, "/") != 0 &&
                    read_prop_object_path(bus, NM_SVC, act_path, NM_ACT_CONN_IF, "Connection",
                                          conn_path, sizeof(conn_path)) &&
                    conn_path[0] && strcmp(conn_path, "/") != 0) {
                    nm_wifi_conn_cfg_t cfg;
                    if (read_nm_wifi_conn_cfg(bus, conn_path, &cfg)) {
                        snprintf(cloned_mac, sizeof(cloned_mac), "%s", cfg.cloned_mac);
                    }
                }

                char ap[256] = {0};
                if (read_prop_object_path(bus, NM_SVC, dev, NM_WIFI_IF, "ActiveAccessPoint", ap, sizeof(ap)) &&
                    ap[0] && strcmp(ap, "/") != 0) {
                    has_ap = true;
                    read_ap_ssid(bus, ap, ssid, sizeof(ssid));
                    char *hw = NULL;
                    if (sd_bus_get_property_string(bus, NM_SVC, ap, NM_AP_IF, "HwAddress", &err, &hw) >= 0 && hw) {
                        snprintf(bssid, sizeof(bssid), "%s", hw);
                        free(hw);
                    }
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap, NM_AP_IF, "Strength", &err, 'y', &strength);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap, NM_AP_IF, "Frequency", &err, 'u', &freq);
                    sd_bus_error_free(&err);
                    uint32_t fl = 0, wpa = 0, rsn = 0;
                    sd_bus_get_property_trivial(bus, NM_SVC, ap, NM_AP_IF, "Flags", &err, 'u', &fl);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap, NM_AP_IF, "WpaFlags", &err, 'u', &wpa);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap, NM_AP_IF, "RsnFlags", &err, 'u', &rsn);
                    sd_bus_error_free(&err);
                    classify_ap_sec(fl, wpa, rsn, sec, sizeof(sec));
                }
                char ip4[256] = {0};
                if (read_prop_object_path(bus, NM_SVC, dev, NM_DEV_IF, "Ip4Config", ip4, sizeof(ip4)) && ip4[0]) {
                    read_ip4_details(bus, ip4, ip, sizeof(ip), &prefix, gw, sizeof(gw), dns, sizeof(dns));
                }
            }
        }
        bridge_release_sys_bus(ctx);
    }

    if (!factory_mac[0]) {
        (void)read_cmdline_wifi_mac(factory_mac, sizeof(factory_mac));
    }
    if (!active_mac[0] && factory_mac[0]) {
        snprintf(active_mac, sizeof(active_mac), "%s", factory_mac);
    }
    mac_rand = classify_mac_randomization(cloned_mac, factory_mac, active_mac, connected,
                                          explicit_mac, sizeof(explicit_mac));

    int rssi = wifi_strength_to_rssi(strength, connected || has_ap);
    uint32_t speed_mbps = bitrate / 1000u;

    sbuf_t sb;
    sbuf_init(&sb, 640);
    sbuf_printf(&sb, "\"enabled\":%s,\"connected\":%s,\"ssid\":",
                enabled ? "true" : "false", connected ? "true" : "false");
    sbuf_append_json_str(&sb, ssid);
    sbuf_append(&sb, ",\"bssid\":");
    sbuf_append_json_str(&sb, bssid);
    sbuf_printf(&sb, ",\"frequencyMhz\":%u,\"signal\":%u,\"rssiDbm\":%d,"
                     "\"bitrateKbps\":%u,\"linkSpeedMbps\":%u,\"security\":",
                freq, (unsigned)strength, rssi, bitrate, speed_mbps);
    sbuf_append_json_str(&sb, sec);
    sbuf_append(&sb, ",\"ip\":");
    sbuf_append_json_str(&sb, ip);
    sbuf_append(&sb, ",\"ipv4\":");
    sbuf_append_json_str(&sb, ip);
    sbuf_printf(&sb, ",\"prefix\":%u,\"gateway\":", prefix);
    sbuf_append_json_str(&sb, gw);
    sbuf_append(&sb, ",\"dns\":");
    sbuf_append_json_str(&sb, dns);
    sbuf_append(&sb, ",\"interface\":");
    sbuf_append_json_str(&sb, iface);
    sbuf_append(&sb, ",\"factoryMac\":");
    sbuf_append_json_str(&sb, factory_mac);
    sbuf_append(&sb, ",\"macAddress\":");
    sbuf_append_json_str(&sb, active_mac);
    sbuf_append(&sb, ",\"macRandomization\":");
    sbuf_append_json_str(&sb, mac_rand);
    sbuf_append(&sb, ",\"clonedMacAddress\":");
    sbuf_append_json_str(&sb, explicit_mac[0] ? explicit_mac : cloned_mac);
    return sbuf_detach(&sb);
}

static char *wifi_list_aps_fields_json(bridge_ctx_t *ctx) {
    typedef struct {
        char ssid[256], sec[32], mac_rand[24], cloned_mac[32];
    } saved_net_t;
    typedef struct {
        char ssid[256], bssid[64], sec[32], mac_rand[24], cloned_mac[32];
        uint8_t strength;
        uint32_t freq;
        bool connected, saved;
    } ap_t;
    saved_net_t *saved_nets = NULL;
    size_t saved_count = 0, saved_cap = 0;
    ap_t *aps = NULL;
    size_t count = 0, cap = 0;

    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (bus) {
        char dev[256] = {0}, iface[64] = {0}, factory_mac[32] = {0};
        if (find_nm_wifi_device_prefer_wlp1s0(bus, dev, sizeof(dev), iface, sizeof(iface))) {
            read_factory_wifi_mac(bus, dev, iface, factory_mac, sizeof(factory_mac));
        }

        /* Collect all saved infrastructure Wi-Fi connections once */
        {
            sd_bus_error serr = SD_BUS_ERROR_NULL;
            sd_bus_message *srep = NULL;
            if (sd_bus_call_method(bus, NM_SVC, NM_SET_PATH, NM_SET_IF, "ListConnections",
                                   &serr, &srep, "") >= 0 && srep &&
                sd_bus_message_enter_container(srep, 'a', "o") >= 0) {
                const char *cpath = NULL;
                while (sd_bus_message_read_basic(srep, 'o', &cpath) > 0 && cpath) {
                    nm_wifi_conn_cfg_t cfg;
                    if (!read_nm_wifi_conn_cfg(bus, cpath, &cfg)) continue;
                    if (!cfg.ssid[0]) continue;
                    if (strcmp(cfg.mode, "ap") == 0 || strcmp(cfg.id, LINUX_AP_CONN_ID) == 0 ||
                        strcmp(cfg.id, LEGACY_AP_CONN_ID) == 0) {
                        continue;
                    }
                    bool dup_s = false;
                    for (size_t i = 0; i < saved_count; i++) {
                        if (strcmp(saved_nets[i].ssid, cfg.ssid) == 0) {
                            dup_s = true;
                            break;
                        }
                    }
                    if (dup_s) continue;
                    if (saved_count == saved_cap) {
                        size_t ncap = saved_cap ? saved_cap * 2 : 16;
                        saved_net_t *ns = realloc(saved_nets, ncap * sizeof(*ns));
                        if (!ns) break;
                        saved_nets = ns;
                        saved_cap = ncap;
                    }
                    saved_net_t *sn = &saved_nets[saved_count++];
                    memset(sn, 0, sizeof(*sn));
                    snprintf(sn->ssid, sizeof(sn->ssid), "%s", cfg.ssid);
                    if (strcasecmp(cfg.key_mgmt, "sae") == 0) snprintf(sn->sec, sizeof(sn->sec), "WPA3");
                    else if (strcasecmp(cfg.key_mgmt, "wpa-eap") == 0) snprintf(sn->sec, sizeof(sn->sec), "EAP");
                    else if (strcasecmp(cfg.key_mgmt, "wpa-psk") == 0) snprintf(sn->sec, sizeof(sn->sec), "WPA2");
                    else if (strcasecmp(cfg.key_mgmt, "owe") == 0) snprintf(sn->sec, sizeof(sn->sec), "OWE");
                    else snprintf(sn->sec, sizeof(sn->sec), "Open");
                    char exp_mac[32] = {0};
                    const char *mr = classify_mac_randomization(cfg.cloned_mac, factory_mac, NULL,
                                                                false, exp_mac, sizeof(exp_mac));
                    snprintf(sn->mac_rand, sizeof(sn->mac_rand), "%s", mr);
                    if (exp_mac[0]) {
                        snprintf(sn->cloned_mac, sizeof(sn->cloned_mac), "%s", exp_mac);
                    }
                }
                sd_bus_message_exit_container(srep);
            }
            sd_bus_message_unref(srep);
            sd_bus_error_free(&serr);
        }

        if (dev[0]) {
            char active_ap[256] = {0};
            read_prop_object_path(bus, NM_SVC, dev, NM_WIFI_IF, "ActiveAccessPoint", active_ap, sizeof(active_ap));
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            if (sd_bus_call_method(bus, NM_SVC, dev, NM_WIFI_IF, "GetAllAccessPoints", &err, &reply, "") >= 0 &&
                sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
                const char *ap_path = NULL;
                while (sd_bus_message_read_basic(reply, 'o', &ap_path) > 0) {
                    char ssid[256];
                    if (!read_ap_ssid(bus, ap_path, ssid, sizeof(ssid))) continue;
                    uint8_t str = 0;
                    uint32_t freq = 0, fl = 0, wpa = 0, rsn = 0;
                    char *hw = NULL;
                    sd_bus_get_property_trivial(bus, NM_SVC, ap_path, NM_AP_IF, "Strength", &err, 'y', &str);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap_path, NM_AP_IF, "Frequency", &err, 'u', &freq);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap_path, NM_AP_IF, "Flags", &err, 'u', &fl);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap_path, NM_AP_IF, "WpaFlags", &err, 'u', &wpa);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, NM_SVC, ap_path, NM_AP_IF, "RsnFlags", &err, 'u', &rsn);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_string(bus, NM_SVC, ap_path, NM_AP_IF, "HwAddress", &err, &hw);
                    sd_bus_error_free(&err);

                    bool conn = (active_ap[0] && strcmp(active_ap, ap_path) == 0);
                    int dup = -1;
                    for (size_t i = 0; i < count; i++) {
                        if (strcmp(aps[i].ssid, ssid) == 0) { dup = (int)i; break; }
                    }
                    if (dup >= 0) {
                        if (conn || (!aps[dup].connected && str > aps[dup].strength)) {
                            aps[dup].strength = str;
                            aps[dup].freq = freq;
                            if (hw) snprintf(aps[dup].bssid, sizeof(aps[dup].bssid), "%s", hw);
                            classify_ap_sec(fl, wpa, rsn, aps[dup].sec, sizeof(aps[dup].sec));
                        }
                        if (conn) aps[dup].connected = true;
                    } else {
                        if (count == cap) {
                            size_t ncap = cap ? cap * 2 : 32;
                            ap_t *na = realloc(aps, ncap * sizeof(*na));
                            if (!na) { free(hw); break; }
                            aps = na;
                            cap = ncap;
                        }
                        ap_t *e = &aps[count++];
                        memset(e, 0, sizeof(*e));
                        snprintf(e->ssid, sizeof(e->ssid), "%s", ssid);
                        if (hw) snprintf(e->bssid, sizeof(e->bssid), "%s", hw);
                        e->strength = str;
                        e->freq = freq;
                        classify_ap_sec(fl, wpa, rsn, e->sec, sizeof(e->sec));
                        e->connected = conn;
                        for (size_t si = 0; si < saved_count; si++) {
                            if (strcmp(saved_nets[si].ssid, ssid) == 0) {
                                e->saved = true;
                                snprintf(e->mac_rand, sizeof(e->mac_rand), "%s", saved_nets[si].mac_rand);
                                snprintf(e->cloned_mac, sizeof(e->cloned_mac), "%s", saved_nets[si].cloned_mac);
                                break;
                            }
                        }
                    }
                    free(hw);
                }
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_unref(reply);
            sd_bus_error_free(&err);
        }
        bridge_release_sys_bus(ctx);
    }

    for (size_t i = 0; i < count; i++) {
        for (size_t j = i + 1; j < count; j++) {
            if ((aps[j].connected && !aps[i].connected) ||
                (aps[i].connected == aps[j].connected && aps[j].strength > aps[i].strength)) {
                ap_t t = aps[i]; aps[i] = aps[j]; aps[j] = t;
            }
        }
    }

    sbuf_t sb;
    sbuf_init(&sb, 1536);
    sbuf_append(&sb, "\"aps\":[");
    for (size_t i = 0; i < count; i++) {
        if (i > 0) sbuf_append_char(&sb, ',');
        sbuf_append(&sb, "{\"ssid\":");
        sbuf_append_json_str(&sb, aps[i].ssid);
        sbuf_append(&sb, ",\"bssid\":");
        sbuf_append_json_str(&sb, aps[i].bssid);
        sbuf_printf(&sb, ",\"strength\":%u,\"rssiDbm\":%d,\"security\":",
                    (unsigned)aps[i].strength, wifi_strength_to_rssi(aps[i].strength, true));
        sbuf_append_json_str(&sb, aps[i].sec);
        sbuf_printf(&sb, ",\"frequencyMhz\":%u,\"connected\":%s,\"saved\":%s",
                    aps[i].freq, aps[i].connected ? "true" : "false", aps[i].saved ? "true" : "false");
        if (aps[i].saved) {
            sbuf_append(&sb, ",\"macRandomization\":");
            sbuf_append_json_str(&sb, aps[i].mac_rand[0] ? aps[i].mac_rand : "device");
            sbuf_append(&sb, ",\"clonedMacAddress\":");
            sbuf_append_json_str(&sb, aps[i].cloned_mac);
        }
        sbuf_append_char(&sb, '}');
    }
    sbuf_append(&sb, "],\"savedNetworks\":[");
    for (size_t i = 0; i < saved_count; i++) {
        if (i > 0) sbuf_append_char(&sb, ',');
        sbuf_append(&sb, "{\"ssid\":");
        sbuf_append_json_str(&sb, saved_nets[i].ssid);
        sbuf_append(&sb, ",\"security\":");
        sbuf_append_json_str(&sb, saved_nets[i].sec);
        sbuf_append(&sb, ",\"macRandomization\":");
        sbuf_append_json_str(&sb, saved_nets[i].mac_rand[0] ? saved_nets[i].mac_rand : "device");
        sbuf_append(&sb, ",\"clonedMacAddress\":");
        sbuf_append_json_str(&sb, saved_nets[i].cloned_mac);
        sbuf_append_char(&sb, '}');
    }
    sbuf_append_char(&sb, ']');
    free(aps);
    free(saved_nets);
    return sbuf_detach(&sb);
}

/* =========================================================================
 * 5. BlueZ
 * ========================================================================= */
static bool find_bt_adapter(sd_bus *bus, char *out_path, size_t out_sz) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool found = false;
    if (sd_bus_call_method(bus, BLUEZ_SVC, "/", DBUS_OBJMGR_IF, "GetManagedObjects", &err, &reply, "") < 0) goto out;
    if (sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}") < 0) goto out;
    while (sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0 && !found) {
        const char *path = NULL;
        sd_bus_message_read_basic(reply, 'o', &path);
        if (sd_bus_message_enter_container(reply, 'a', "{sa{sv}}") >= 0) {
            while (sd_bus_message_enter_container(reply, 'e', "sa{sv}") > 0) {
                const char *iface = NULL;
                sd_bus_message_read_basic(reply, 's', &iface);
                if (iface && strcmp(iface, BLUEZ_ADAPTER_IF) == 0 && path) {
                    snprintf(out_path, out_sz, "%s", path);
                    found = true;
                }
                sd_bus_message_skip(reply, "a{sv}");
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

static bool find_bt_device(sd_bus *bus, const char *address, char *out_path, size_t out_sz) {
    if (!address || !address[0]) return false;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool found = false;
    if (sd_bus_call_method(bus, BLUEZ_SVC, "/", DBUS_OBJMGR_IF, "GetManagedObjects", &err, &reply, "") < 0) goto out;
    if (sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}") < 0) goto out;
    while (sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0 && !found) {
        const char *path = NULL;
        sd_bus_message_read_basic(reply, 'o', &path);
        if (sd_bus_message_enter_container(reply, 'a', "{sa{sv}}") >= 0) {
            while (sd_bus_message_enter_container(reply, 'e', "sa{sv}") > 0) {
                const char *iface = NULL;
                sd_bus_message_read_basic(reply, 's', &iface);
                if (iface && strcmp(iface, BLUEZ_DEVICE_IF) == 0 && path) {
                    if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                        while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                            const char *prop = NULL;
                            sd_bus_message_read_basic(reply, 's', &prop);
                            if (prop && strcmp(prop, "Address") == 0) {
                                const char *addr = NULL;
                                if (sd_bus_message_read(reply, "v", "s", &addr) >= 0 && addr &&
                                    strcasecmp(addr, address) == 0) {
                                    snprintf(out_path, out_sz, "%s", path);
                                    found = true;
                                }
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                            sd_bus_message_exit_container(reply);
                        }
                        sd_bus_message_exit_container(reply);
                    }
                } else {
                    sd_bus_message_skip(reply, "a{sv}");
                }
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_exit_container(reply);
out:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

static bool bt_get_powered(bridge_ctx_t *ctx) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    char adapter[128] = {0};
    int powered = 0;
    if (find_bt_adapter(bus, adapter, sizeof(adapter))) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        sd_bus_get_property_trivial(bus, BLUEZ_SVC, adapter, BLUEZ_ADAPTER_IF, "Powered", &err, 'b', &powered);
        sd_bus_error_free(&err);
    }
    bridge_release_sys_bus(ctx);
    return powered != 0;
}

static bool bt_set_powered(bridge_ctx_t *ctx, bool powered) {
    sd_bus *bus = bridge_acquire_sys_bus(ctx);
    if (!bus) return false;
    char adapter[128] = {0};
    bool ok = false;
    if (find_bt_adapter(bus, adapter, sizeof(adapter))) {
        sd_bus_error err = SD_BUS_ERROR_NULL;
        ok = (sd_bus_set_property(bus, BLUEZ_SVC, adapter, BLUEZ_ADAPTER_IF, "Powered",
                                  &err, "b", powered ? 1 : 0) >= 0);
        sd_bus_error_free(&err);
    }
    bridge_release_sys_bus(ctx);
    return ok;
}

/* =========================================================================
 * 6. PipeWire / WirePlumber Audio (safe fork+execvp wpctl)
 * ========================================================================= */
static const char *wpctl_target_for_stream(int stream_type) {
    return (stream_type == BRIDGE_AUDIO_MIC) ? "@DEFAULT_AUDIO_SOURCE@" : "@DEFAULT_AUDIO_SINK@";
}

static bool wpctl_read_target(const char *target, int *vol_pct_out, bool *muted_out) {
    char *argv[] = { "wpctl", "get-volume", (char *)target, NULL };
    char buf[256] = {0};
    if (!bridge_exec_capture(argv, buf, sizeof(buf))) return false;
    const char *p = strstr(buf, "Volume:");
    if (!p) return false;
    p += 7;
    while (*p && isspace((unsigned char)*p)) p++;
    double val = strtod(p, NULL);
    if (vol_pct_out) {
        int pct = (int)lround(val * 100.0);
        if (pct < 0) pct = 0;
        if (pct > 150) pct = 150;
        *vol_pct_out = pct;
    }
    if (muted_out) *muted_out = (strstr(buf, "[MUTED]") != NULL);
    return true;
}

static void parse_wpctl_section_nodes(const char *status_text, const char *section_header, sbuf_t *sb) {
    const char *sec = strstr(status_text, section_header);
    if (!sec) return;
    sec = strchr(sec, '\n');
    if (!sec) return;
    sec++;

    bool first = true;
    while (*sec) {
        const char *eol = strchr(sec, '\n');
        size_t l = eol ? (size_t)(eol - sec) : strlen(sec);
        char line[512];
        if (l >= sizeof(line)) l = sizeof(line) - 1;
        memcpy(line, sec, l);
        line[l] = '\0';

        if (strstr(line, "├─") || strstr(line, "└─") ||
            strncmp(line, "Video", 5) == 0 || strncmp(line, "Settings", 8) == 0) {
            break;
        }
        const char *p = line;
        bool is_def = false;
        while (*p && !isdigit((unsigned char)*p)) {
            if (*p == '*') is_def = true;
            p++;
        }
        if (isdigit((unsigned char)*p)) {
            char *end = NULL;
            long id = strtol(p, &end, 10);
            if (end && *end == '.') {
                const char *desc = end + 1;
                while (*desc && isspace((unsigned char)*desc)) desc++;
                char name[256];
                snprintf(name, sizeof(name), "%s", desc);
                int vol = 100;
                bool muted = false;
                char *bracket = strstr(name, "[vol:");
                if (bracket) {
                    vol = (int)lround(strtod(bracket + 5, NULL) * 100.0);
                    muted = (strstr(bracket, "MUTED") != NULL);
                    *bracket = '\0';
                }
                size_t nl = strlen(name);
                while (nl > 0 && isspace((unsigned char)name[nl - 1])) name[--nl] = '\0';

                if (!first) sbuf_append_char(sb, ',');
                first = false;
                sbuf_printf(sb, "{\"id\":%ld,\"name\":", id);
                sbuf_append_json_str(sb, name);
                sbuf_append(sb, ",\"description\":");
                sbuf_append_json_str(sb, name);
                sbuf_printf(sb, ",\"volume\":%d,\"muted\":%s,\"isDefault\":%s}",
                            vol, muted ? "true" : "false", is_def ? "true" : "false");
            }
        }
        if (!eol) break;
        sec = eol + 1;
    }
}

/* =========================================================================
 * 7. Mainline EV_FF Force-Feedback Haptics + Lifecycle Hooks
 * ========================================================================= */
static inline bool ff_test_bit(int bit, const uint8_t *arr) {
    return (arr[bit / 8] & (1u << (bit % 8))) != 0;
}

static void haptics_close_ff_locked(bridge_ctx_t *ctx) {
    if (ctx->haptics_ff_fd >= 0) {
        close(ctx->haptics_ff_fd);
        ctx->haptics_ff_fd = -1;
    }
    ctx->haptics_ff_effect_id = -1;
    ctx->haptics_ff_path[0] = '\0';
}

static bool haptics_open_ff_locked(bridge_ctx_t *ctx) {
    if (ctx->haptics_ff_fd >= 0) return true;

    DIR *d = opendir("/dev/input");
    if (!d) return false;

    int best_fd = -1;
    int best_score = 0;
    char best_path[128] = {0};

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0 || !isdigit((unsigned char)de->d_name[5])) {
            continue;
        }
        char path[128];
        snprintf(path, sizeof(path), "/dev/input/%.64s", de->d_name);
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        uint8_t ev_bits[(EV_MAX + 7) / 8 + 1];
        uint8_t ff_bits[(FF_MAX + 7) / 8 + 1];
        memset(ev_bits, 0, sizeof(ev_bits));
        memset(ff_bits, 0, sizeof(ff_bits));

        if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 ||
            !ff_test_bit(EV_FF, ev_bits) ||
            ioctl(fd, EVIOCGBIT(EV_FF, sizeof(ff_bits)), ff_bits) < 0 ||
            !ff_test_bit(FF_RUMBLE, ff_bits)) {
            close(fd);
            continue;
        }

        int num_effects = 0;
        if (ioctl(fd, EVIOCGEFFECTS, &num_effects) >= 0 && num_effects < 1) {
            close(fd);
            continue;
        }

        char name[128] = {0};
        struct input_id id;
        memset(&id, 0, sizeof(id));
        (void)ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        (void)ioctl(fd, EVIOCGID, &id);

        bool name_haptics = (strcasestr(name, "haptics") != NULL ||
                             strcasestr(name, "vibrator") != NULL ||
                             strcasestr(name, "vibra") != NULL);
        bool external_bus = (id.bustype == BUS_USB || id.bustype == BUS_BLUETOOTH);

        int score = 0;
        if (name_haptics) {
            score = external_bus ? 80 : 100;
        } else if (!external_bus) {
            score = 50;
        } else {
            /* Ignore external USB/Bluetooth controllers without haptics/vibrator name */
            close(fd);
            continue;
        }

        if (score > best_score) {
            if (best_fd >= 0) close(best_fd);
            best_fd = fd;
            best_score = score;
            snprintf(best_path, sizeof(best_path), "%s", path);
            if (best_score >= 100) break;
        } else {
            close(fd);
        }
    }
    closedir(d);

    if (best_fd >= 0) {
        ctx->haptics_ff_fd = best_fd;
        ctx->haptics_ff_effect_id = -1;
        snprintf(ctx->haptics_ff_path, sizeof(ctx->haptics_ff_path), "%s", best_path);
        return true;
    }
    return false;
}

static bool haptics_ff_stop_locked(bridge_ctx_t *ctx) {
    if (ctx->haptics_ff_fd < 0) return false;
    if (ctx->haptics_ff_effect_id >= 0) {
        struct input_event stop_ev;
        memset(&stop_ev, 0, sizeof(stop_ev));
        stop_ev.type = EV_FF;
        stop_ev.code = (uint16_t)ctx->haptics_ff_effect_id;
        stop_ev.value = 0;
        ssize_t w = write(ctx->haptics_ff_fd, &stop_ev, sizeof(stop_ev));
        if (w < 0 && (errno == ENODEV || errno == EIO || errno == EBADF)) {
            haptics_close_ff_locked(ctx);
            return false;
        }
    }
    return true;
}

static bool haptics_ff_play_once_locked(bridge_ctx_t *ctx, int dur_ms, double amplitude) {
    if (!haptics_open_ff_locked(ctx)) return false;

    double amp = amplitude;
    if (!isfinite(amp) || amp < 0.0) amp = 0.0;
    if (amp > 1.0) amp = 1.0;
    uint16_t mag = (uint16_t)lround(amp * 65535.0);
    if (amp > 0.0 && mag == 0) mag = 1;

    struct ff_effect eff;
    memset(&eff, 0, sizeof(eff));
    eff.type = FF_RUMBLE;
    eff.id = (int16_t)ctx->haptics_ff_effect_id;
    eff.replay.length = (uint16_t)dur_ms;
    eff.replay.delay = 0;
    eff.u.rumble.strong_magnitude = mag;
    eff.u.rumble.weak_magnitude = mag;

    if (ioctl(ctx->haptics_ff_fd, EVIOCSFF, &eff) < 0) {
        int saved_errno = errno;
        if (ctx->haptics_ff_effect_id >= 0 && saved_errno != ENODEV && saved_errno != EIO) {
            eff.id = -1;
            if (ioctl(ctx->haptics_ff_fd, EVIOCSFF, &eff) < 0) {
                if (errno == ENODEV || errno == EIO || errno == EBADF) {
                    haptics_close_ff_locked(ctx);
                }
                return false;
            }
        } else {
            if (saved_errno == ENODEV || saved_errno == EIO || saved_errno == EBADF) {
                haptics_close_ff_locked(ctx);
            }
            return false;
        }
    }
    ctx->haptics_ff_effect_id = eff.id;

    struct input_event play;
    memset(&play, 0, sizeof(play));
    play.type = EV_FF;
    play.code = (uint16_t)eff.id;
    play.value = 1;
    ssize_t w = write(ctx->haptics_ff_fd, &play, sizeof(play));
    if (w != (ssize_t)sizeof(play)) {
        if (w < 0 && (errno == ENODEV || errno == EIO || errno == EBADF)) {
            haptics_close_ff_locked(ctx);
        }
        return false;
    }
    return true;
}

static bool haptics_vibrate_ff(bridge_ctx_t *ctx, int dur_ms, double amplitude) {
    pthread_mutex_lock(&ctx->haptics_lock);
    bool ok = haptics_ff_play_once_locked(ctx, dur_ms, amplitude);
    if (!ok && ctx->haptics_ff_fd < 0) {
        /* Device may have been re-probed after ENODEV; rescan once */
        ok = haptics_ff_play_once_locked(ctx, dur_ms, amplitude);
    }
    pthread_mutex_unlock(&ctx->haptics_lock);
    return ok;
}

static void haptics_stop_all(bridge_ctx_t *ctx) {
    pthread_mutex_lock(&ctx->haptics_lock);
    (void)haptics_ff_stop_locked(ctx);
    pthread_mutex_unlock(&ctx->haptics_lock);
    (void)bridge_write_sysfs_str("/sys/class/leds/vibrator/activate", "0\n");
    (void)bridge_write_sysfs_str("/sys/class/timed_output/vibrator/enable", "0\n");
}

void bridge_hal_on_client_disconnect(bridge_ctx_t *ctx, bridge_client_t *c) {
    if (!ctx || !c) return;

    bool was_gnss_active = false;
    bool other_gnss_active = false;
    pthread_mutex_lock(&ctx->clients_lock);
    was_gnss_active = c->gnss_active;
    c->sensor_mask = 0;
    c->topics = 0;
    c->gnss_active = false;
    if (was_gnss_active) {
        for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
            bridge_client_t *cl = ctx->clients[i];
            if (cl && cl != c && cl->active && !cl->closed &&
                cl->kind == BRIDGE_SOCK_HAL && cl->gnss_active) {
                other_gnss_active = true;
                break;
            }
        }
    }
    pthread_mutex_unlock(&ctx->clients_lock);

    bridge_hal_notify_sensor_change(ctx);
    sync_ssc_active_sensors(ctx);

    if (was_gnss_active && !other_gnss_active) {
        gnss_stop_backend(ctx);
    }
}

void bridge_hal_shutdown(bridge_ctx_t *ctx) {
    if (!ctx) return;

    gnss_stop_backend(ctx);

    pthread_mutex_lock(&ctx->haptics_lock);
    (void)haptics_ff_stop_locked(ctx);
    haptics_close_ff_locked(ctx);
    pthread_mutex_unlock(&ctx->haptics_lock);
}

static void call_audio_apply_hw_volume_locked(int vol_pct) {
    if (vol_pct < 0) vol_pct = 75;
    if (vol_pct > 100) vol_pct = 100;
    /* TFA9865 Playback Volume range: 0..31 (higher = louder).
     * Map 0..100% -> 8..30 so all Android in-call steps are clear and non-clipping. */
    int tfa_vol = 8 + (vol_pct * 22) / 100;
    char val_s[16];
    snprintf(val_s, sizeof(val_s), "%d", tfa_vol);
    char *ep_v[] = { "amixer", "-q", "-c", "0", "cset", "name=Earpiece Playback Volume", val_s, NULL };
    char *sp_v[] = { "amixer", "-q", "-c", "0", "cset", "name=Speaker Playback Volume", val_s, NULL };
    (void)bridge_exec_quiet(ep_v);
    (void)bridge_exec_quiet(sp_v);
}

static void call_audio_apply_route_hw(bool speaker, int vol_pct) {
    char *sp_sw[] = { "amixer", "-q", "-c", "0", "cset", "name=Speaker Amp Switch",
                      speaker ? "on" : "off", NULL };
    char *ep_sw[] = { "amixer", "-q", "-c", "0", "cset", "name=Earpiece Amp Switch",
                      "on", NULL };
    (void)bridge_exec_quiet(sp_sw);
    (void)bridge_exec_quiet(ep_sw);
    call_audio_apply_hw_volume_locked(vol_pct);
}

static void call_audio_apply_mic_mute_hw(bool muted) {
    const char *v = muted ? "0" : "100";
    char *d0[] = { "amixer", "-q", "-c", "0", "cset", "name=VA_DEC0 Volume", (char *)v, NULL };
    char *d1[] = { "amixer", "-q", "-c", "0", "cset", "name=VA_DEC1 Volume", (char *)v, NULL };
    (void)bridge_exec_quiet(d0);
    (void)bridge_exec_quiet(d1);
}

static bool call_audio_set_pipewire_profile(bool voice_mode, bool speaker) {
    const char *primary = voice_mode
        ? (speaker ? "Voice Call (Mic1, Speaker)" : "Voice Call (Earpiece, Mic1)")
        : "HiFi (Mic1, Speaker)";
    const char *fallback = voice_mode ? "Voice Call" : "HiFi";
    char *p1[] = { "pactl", "set-card-profile", "alsa_card.platform-sound", (char *)primary, NULL };
    if (bridge_exec_quiet(p1)) return true;
    char *p2[] = { "pactl", "set-card-profile", "alsa_card.platform-sound", (char *)fallback, NULL };
    return bridge_exec_quiet(p2);
}

/* =========================================================================
 * hal.sock Command Dispatcher
 * ========================================================================= */
void bridge_hal_handle(bridge_ctx_t *ctx, bridge_client_t *c, int64_t id,
                       const char *cmd, const char *req_json) {
    if (strcmp(cmd, "ping") == 0) {
        bridge_client_send_ok(c, id, "\"pong\":true,\"version\":\"" BRIDGE_VERSION "\"");
        return;
    }

    if (strcmp(cmd, "subscribe") == 0) {
        int period_ms = 50;
        json_get_int(req_json, "sensorPeriodMs", &period_ms);
        if (period_ms < 5) period_ms = 5;
        if (period_ms > 2000) period_ms = 2000;

        const char *topics = json_obj_find_val(req_json, "topics");
        pthread_mutex_lock(&ctx->clients_lock);
        c->sensor_period_ms = period_ms;
        if (topics && *topics == '[') {
            uint32_t mask = 0;
            if (json_array_contains(topics, "calls"))   mask |= TOPIC_CALLS;
            if (json_array_contains(topics, "sms"))     mask |= TOPIC_SMS;
            if (json_array_contains(topics, "sensors")) mask |= TOPIC_SENSORS;
            if (json_array_contains(topics, "health"))  mask |= TOPIC_HEALTH;
            if (json_array_contains(topics, "fold"))    mask |= TOPIC_FOLD;
            if (json_array_contains(topics, "network") ||
                json_array_contains(topics, "wifi") ||
                json_array_contains(topics, "modem"))   mask |= TOPIC_NETWORK;
            if (json_array_contains(topics, "gnss"))    mask |= TOPIC_GNSS;
            c->topics = mask;
        } else {
            c->topics |= (TOPIC_CALLS | TOPIC_SMS | TOPIC_SENSORS |
                          TOPIC_HEALTH | TOPIC_FOLD | TOPIC_NETWORK | TOPIC_GNSS);
        }
        if ((c->topics & TOPIC_SENSORS) && c->sensor_mask == 0) {
            c->sensor_mask = SENSOR_BIT_HINGE;
        }
        uint32_t cur_topics = c->topics;
        pthread_mutex_unlock(&ctx->clients_lock);

        bridge_client_send_ok(c, id, NULL);
        bridge_hal_notify_sensor_change(ctx);
        sync_ssc_active_sensors(ctx);
        if (cur_topics & TOPIC_NETWORK) {
            char *wf = bridge_hal_wifi_fields_json(ctx);
            if (wf) {
                sbuf_t sb;
                sbuf_init(&sb, strlen(wf) + 48);
                sbuf_printf(&sb, "{\"event\":\"wifi_changed\",%s}", wf);
                bridge_client_send_line(c, sb.data);
                sbuf_free(&sb);
                free(wf);
            }
            char *apf = bridge_hal_wifi_ap_fields_json(ctx);
            if (apf) {
                sbuf_t sb;
                sbuf_init(&sb, strlen(apf) + 48);
                sbuf_printf(&sb, "{\"event\":\"wifi_ap_changed\",%s}", apf);
                bridge_client_send_line(c, sb.data);
                sbuf_free(&sb);
                free(apf);
            }
            char *mf = bridge_hal_modem_fields_json(ctx);
            if (mf) {
                sbuf_t sb;
                sbuf_init(&sb, strlen(mf) + 48);
                sbuf_printf(&sb, "{\"event\":\"modem_changed\",%s}", mf);
                bridge_client_send_line(c, sb.data);
                sbuf_free(&sb);
                free(mf);
            }
        }
        return;
    }

    if (strcmp(cmd, "health_get") == 0) {
        char *f = read_health_fields_json(ctx);
        bridge_client_send_ok(c, id, f);
        free(f);
        return;
    }

    /* --- Sensors (Qualcomm SSC ADSP primary + IIO & Hall fallback) --- */
    if (strcmp(cmd, "sensors_list") == 0) {
        if (ctx->ssc) {
            (void)bridge_ssc_refresh(ctx->ssc, false);
        }

        bridge_iio_paths_t iio;
        pthread_mutex_lock(&ctx->sensor_lock);
        if (!ctx->iio.scanned) scan_iio_devices(&ctx->iio);
        iio = ctx->iio;
        pthread_mutex_unlock(&ctx->sensor_lock);

        sbuf_t sb;
        sbuf_init(&sb, 1024);
        sbuf_append(&sb, "\"sensors\":[");
        bool first = true;
        bridge_ssc_info_t info;

        if (ctx->ssc && bridge_ssc_get_info(ctx->ssc, BRIDGE_SSC_ACCEL, &info)) {
            sbuf_append(&sb, "{\"type\":\"accelerometer\",\"handle\":1,\"name\":");
            sbuf_append_json_str(&sb, info.name);
            sbuf_append(&sb, ",\"vendor\":");
            sbuf_append_json_str(&sb, info.vendor);
            sbuf_printf(&sb, ",\"maxRange\":%.4f,\"resolution\":%.6f}",
                        (double)info.max_range, (double)info.resolution);
            first = false;
        } else if (iio.accel_dir[0]) {
            sbuf_append(&sb, "{\"type\":\"accelerometer\",\"handle\":1,\"name\":");
            sbuf_append_json_str(&sb, iio.accel_name);
            sbuf_append(&sb, ",\"vendor\":\"Linux IIO\",\"maxRange\":78.4,\"resolution\":0.01}");
            first = false;
        }

        if (ctx->ssc && bridge_ssc_get_info(ctx->ssc, BRIDGE_SSC_GYRO, &info)) {
            if (!first) sbuf_append_char(&sb, ',');
            sbuf_append(&sb, "{\"type\":\"gyroscope\",\"handle\":2,\"name\":");
            sbuf_append_json_str(&sb, info.name);
            sbuf_append(&sb, ",\"vendor\":");
            sbuf_append_json_str(&sb, info.vendor);
            sbuf_printf(&sb, ",\"maxRange\":%.4f,\"resolution\":%.6f}",
                        (double)info.max_range, (double)info.resolution);
            first = false;
        } else if (iio.gyro_dir[0]) {
            if (!first) sbuf_append_char(&sb, ',');
            sbuf_append(&sb, "{\"type\":\"gyroscope\",\"handle\":2,\"name\":");
            sbuf_append_json_str(&sb, iio.gyro_name);
            sbuf_append(&sb, ",\"vendor\":\"Linux IIO\",\"maxRange\":34.9,\"resolution\":0.001}");
            first = false;
        }

        if (ctx->ssc && bridge_ssc_get_info(ctx->ssc, BRIDGE_SSC_LIGHT, &info)) {
            if (!first) sbuf_append_char(&sb, ',');
            sbuf_append(&sb, "{\"type\":\"light\",\"handle\":3,\"name\":");
            sbuf_append_json_str(&sb, info.name);
            sbuf_append(&sb, ",\"vendor\":");
            sbuf_append_json_str(&sb, info.vendor);
            sbuf_printf(&sb, ",\"maxRange\":%.2f,\"resolution\":%.4f}",
                        (double)info.max_range, (double)info.resolution);
            first = false;
        } else if (iio.light_dir[0]) {
            if (!first) sbuf_append_char(&sb, ',');
            sbuf_append(&sb, "{\"type\":\"light\",\"handle\":3,\"name\":");
            sbuf_append_json_str(&sb, iio.light_name);
            sbuf_append(&sb, ",\"vendor\":\"Linux IIO\",\"maxRange\":40000.0,\"resolution\":1.0}");
            first = false;
        }

        if (ctx->ssc && bridge_ssc_get_info(ctx->ssc, BRIDGE_SSC_PROX, &info)) {
            if (!first) sbuf_append_char(&sb, ',');
            sbuf_append(&sb, "{\"type\":\"proximity\",\"handle\":4,\"name\":");
            sbuf_append_json_str(&sb, info.name);
            sbuf_append(&sb, ",\"vendor\":");
            sbuf_append_json_str(&sb, info.vendor);
            sbuf_printf(&sb, ",\"maxRange\":%.2f,\"resolution\":%.4f}",
                        (double)info.max_range, (double)info.resolution);
            first = false;
        } else if (iio.prox_dir[0]) {
            if (!first) sbuf_append_char(&sb, ',');
            sbuf_append(&sb, "{\"type\":\"proximity\",\"handle\":4,\"name\":");
            sbuf_append_json_str(&sb, iio.prox_name);
            sbuf_append(&sb, ",\"vendor\":\"Linux IIO\",\"maxRange\":5.0,\"resolution\":1.0}");
            first = false;
        }

        if (!first) sbuf_append_char(&sb, ',');
        /* Keep canonical name "blanc Hall Hinge" so Android DeviceStateManager
         * device_state_configuration.xml always binds to this sensor even when
         * Qualcomm SSC hinge_angle is active. */
        if (ctx->ssc && bridge_ssc_get_info(ctx->ssc, BRIDGE_SSC_HINGE, &info)) {
            sbuf_append(&sb, "{\"type\":\"hinge_angle\",\"handle\":5,\"name\":\"blanc Hall Hinge\",\"vendor\":");
            sbuf_append_json_str(&sb, info.vendor);
            sbuf_printf(&sb, ",\"maxRange\":%.2f,\"resolution\":%.4f}",
                        (double)info.max_range, (double)info.resolution);
        } else {
            sbuf_append(&sb, "{\"type\":\"hinge_angle\",\"handle\":5,\"name\":\"blanc Hall Hinge\","
                             "\"vendor\":\"Motorola\",\"maxRange\":180.0,\"resolution\":1.0}");
        }
        first = false;

        if (ctx->ssc && bridge_ssc_get_info(ctx->ssc, BRIDGE_SSC_MAG, &info)) {
            sbuf_append(&sb, ",{\"type\":\"magnetic_field\",\"handle\":6,\"name\":");
            sbuf_append_json_str(&sb, info.name);
            sbuf_append(&sb, ",\"vendor\":");
            sbuf_append_json_str(&sb, info.vendor);
            sbuf_printf(&sb, ",\"maxRange\":%.2f,\"resolution\":%.4f}",
                        (double)info.max_range, (double)info.resolution);
        }

        if (ctx->ssc && bridge_ssc_get_info(ctx->ssc, BRIDGE_SSC_GRAVITY, &info)) {
            sbuf_append(&sb, ",{\"type\":\"gravity\",\"handle\":7,\"name\":");
            sbuf_append_json_str(&sb, info.name);
            sbuf_append(&sb, ",\"vendor\":");
            sbuf_append_json_str(&sb, info.vendor);
            sbuf_printf(&sb, ",\"maxRange\":%.4f,\"resolution\":%.6f}",
                        (double)info.max_range, (double)info.resolution);
        } else if ((ctx->ssc && bridge_ssc_has_sensor(ctx->ssc, BRIDGE_SSC_ACCEL)) ||
                   iio.accel_dir[0]) {
            sbuf_append(&sb, ",{\"type\":\"gravity\",\"handle\":7,\"name\":\"blanc Gravity\","
                             "\"vendor\":\"Qualcomm SSC\",\"maxRange\":19.6133,\"resolution\":0.002400}");
        }

        sbuf_append_char(&sb, ']');
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "sensors_get") == 0) {
        sensor_sample_t s;
        sample_sensors(ctx, &s);
        sbuf_t sb;
        sbuf_init(&sb, 512);
        append_sensor_fields(&sb, &s);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "sensors_set_active") == 0) {
        char sensor[32] = "all";
        bool enabled = true;
        int period_ms = 0;
        json_get_string(req_json, "sensor", sensor, sizeof(sensor));
        json_get_bool(req_json, "enabled", &enabled);
        bool has_period = json_get_int(req_json, "periodMs", &period_ms) && period_ms > 0;
        if (has_period) {
            if (period_ms < 5) period_ms = 5;
            if (period_ms > 2000) period_ms = 2000;
        }
        uint32_t bit = 0;
        if (strcmp(sensor, "accelerometer") == 0) bit = SENSOR_BIT_ACCEL;
        else if (strcmp(sensor, "gyroscope") == 0) bit = SENSOR_BIT_GYRO;
        else if (strcmp(sensor, "magnetic_field") == 0 ||
                 strcmp(sensor, "magnetometer") == 0) bit = SENSOR_BIT_MAG;
        else if (strcmp(sensor, "gravity") == 0) bit = SENSOR_BIT_GRAVITY;
        else if (strcmp(sensor, "light") == 0) bit = SENSOR_BIT_LIGHT;
        else if (strcmp(sensor, "proximity") == 0) bit = SENSOR_BIT_PROX;
        else if (strcmp(sensor, "hinge_angle") == 0) bit = SENSOR_BIT_HINGE;
        else bit = SENSOR_BIT_ACCEL | SENSOR_BIT_GYRO | SENSOR_BIT_MAG |
                   SENSOR_BIT_GRAVITY | SENSOR_BIT_LIGHT | SENSOR_BIT_PROX | SENSOR_BIT_HINGE;

        pthread_mutex_lock(&ctx->clients_lock);
        if (has_period) {
            for (int k = 0; k < SENSOR_BIT_COUNT; k++) {
                if (bit & (1u << k)) {
                    c->sensor_periods_ms[k] = period_ms;
                }
            }
        }
        if (enabled) {
            c->sensor_mask |= bit;
            c->topics |= TOPIC_SENSORS;
        } else {
            c->sensor_mask &= ~bit;
        }
        int min_p = 0;
        for (int k = 0; k < SENSOR_BIT_COUNT; k++) {
            if ((c->sensor_mask & (1u << k)) && c->sensor_periods_ms[k] > 0) {
                if (min_p == 0 || c->sensor_periods_ms[k] < min_p) {
                    min_p = c->sensor_periods_ms[k];
                }
            }
        }
        if (min_p > 0) {
            c->sensor_period_ms = min_p;
        } else if (has_period) {
            c->sensor_period_ms = period_ms;
        }
        pthread_mutex_unlock(&ctx->clients_lock);

        bridge_client_send_ok(c, id, NULL);
        bridge_hal_notify_sensor_change(ctx);
        sync_ssc_active_sensors(ctx);
        return;
    }

    /* --- Modem / Telephony / CallAudio / SMS --- */
    if (strcmp(cmd, "modem_status") == 0 || strcmp(cmd, "modem_state") == 0) {
        char *f = bridge_hal_modem_fields_json(ctx);
        bridge_client_send_ok(c, id, f);
        free(f);
        return;
    }

    if (strcmp(cmd, "modem_set_data_slot") == 0) {
        int slot = 0;
        if (!json_get_int(req_json, "slot", &slot) || (slot != 0 && slot != 1)) {
            bridge_client_send_err(c, id, "invalid slot (must be 0 or 1)");
            return;
        }
        if (bridge_dsds_set_preferred_data_slot(ctx, slot)) {
            bridge_dbus_trigger_modem_refresh(ctx);
            char extra[48];
            snprintf(extra, sizeof(extra), "\"preferredDataSlot\":%d", slot);
            bridge_client_send_ok(c, id, extra);
        } else {
            bridge_client_send_err(c, id, "SetPreferredDataSlot failed");
        }
        return;
    }

    if (strcmp(cmd, "network_snapshot") == 0) {
        char *wf = bridge_hal_wifi_fields_json(ctx);
        char *mf = bridge_hal_modem_fields_json(ctx);
        bool air = (!nm_get_bool_prop(ctx, "WirelessEnabled") &&
                    !nm_get_bool_prop(ctx, "WwanEnabled") &&
                    !bt_get_powered(ctx));
        sbuf_t sb;
        sbuf_init(&sb, (wf ? strlen(wf) : 0) + (mf ? strlen(mf) : 0) + 96);
        sbuf_printf(&sb, "\"wifi\":{%s},\"modem\":{%s},\"airplane\":%s",
                    wf ? wf : "", mf ? mf : "", air ? "true" : "false");
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        free(wf);
        free(mf);
        return;
    }

    if (strcmp(cmd, "call_list") == 0) {
        int want_slot = -1;
        json_get_int(req_json, "slot", &want_slot);
        sbuf_t sb;
        sbuf_init(&sb, 512);
        sbuf_append(&sb, "\"calls\":[");
        bool first = true;
        if (want_slot != 1) {
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (bus) {
                char modem[256] = {0};
                if (find_primary_modem(bus, modem, sizeof(modem))) {
                    sd_bus_error err = SD_BUS_ERROR_NULL;
                    sd_bus_message *reply = NULL;
                    if (sd_bus_call_method(bus, MM_SVC, modem, MM_VOICE_IF, "ListCalls", &err, &reply, "") >= 0 &&
                        sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
                        const char *cpath = NULL;
                        while (sd_bus_message_read_basic(reply, 'o', &cpath) > 0) {
                            if (!first) sbuf_append_char(&sb, ',');
                            first = false;
                            char *cj = read_call_json_on_bus(bus, cpath);
                            sbuf_append(&sb, cj);
                            free(cj);
                        }
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_unref(reply);
                    sd_bus_error_free(&err);
                }
                bridge_release_sys_bus(ctx);
            }
        }
        if (want_slot != 0) {
            bridge_dsds_voice_list_json(&sb, &first);
        }
        sbuf_append_char(&sb, ']');
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "call_dial") == 0) {
        char number[64] = {0};
        if (!json_get_string(req_json, "number", number, sizeof(number)) || !number[0]) {
            bridge_client_send_err(c, id, "missing number");
            return;
        }
        int slot = 0;
        json_get_int(req_json, "slot", &slot);
        char call_path[256] = {0};
        bool ok = false;
        if (slot == 1) {
            ok = bridge_dsds_voice_dial(number, call_path, sizeof(call_path));
        } else {
            slot = 0;
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (!bus) { bridge_client_send_err(c, id, "no system bus"); return; }
            char modem[256] = {0};
            if (find_primary_modem(bus, modem, sizeof(modem))) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                if (sd_bus_call_method(bus, MM_SVC, modem, MM_VOICE_IF, "CreateCall",
                                       &err, &reply, "a{sv}", 1, "number", "s", number) >= 0 && reply) {
                    const char *cp = NULL;
                    if (sd_bus_message_read(reply, "o", &cp) >= 0 && cp) {
                        snprintf(call_path, sizeof(call_path), "%s", cp);
                        sd_bus_error serr = SD_BUS_ERROR_NULL;
                        sd_bus_message *srep = NULL;
                        sd_bus_call_method(bus, MM_SVC, cp, MM_CALL_IF, "Start", &serr, &srep, "");
                        sd_bus_message_unref(srep);
                        sd_bus_error_free(&serr);
                        ok = true;
                    }
                }
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        if (ok) {
            sbuf_t sb;
            sbuf_init(&sb, 192);
            sbuf_printf(&sb, "\"slot\":%d,\"path\":", slot);
            sbuf_append_json_str(&sb, call_path);
            bridge_client_send_ok(c, id, sb.data);
            sbuf_free(&sb);
        } else {
            bridge_client_send_err(c, id, "dial failed");
        }
        return;
    }

    if (strcmp(cmd, "call_answer") == 0 || strcmp(cmd, "call_hangup") == 0) {
        char path[256] = {0};
        if (!json_get_string(req_json, "path", path, sizeof(path)) || !path[0]) {
            bridge_client_send_err(c, id, "missing path");
            return;
        }
        bool ok = false;
        if (bridge_dsds_is_slot2_call_path(path)) {
            ok = (strcmp(cmd, "call_answer") == 0)
                     ? bridge_dsds_voice_answer(path)
                     : bridge_dsds_voice_hangup(path);
        } else {
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (!bus) { bridge_client_send_err(c, id, "no system bus"); return; }
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            const char *m = (strcmp(cmd, "call_answer") == 0) ? "Accept" : "Hangup";
            ok = (sd_bus_call_method(bus, MM_SVC, path, MM_CALL_IF, m, &err, &reply, "") >= 0);
            sd_bus_message_unref(reply);
            sd_bus_error_free(&err);
            bridge_release_sys_bus(ctx);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "call control failed");
        return;
    }

    if (strcmp(cmd, "call_dtmf") == 0) {
        char path[256] = {0}, tones[64] = {0};
        if (!json_get_string(req_json, "path", path, sizeof(path)) ||
            !json_get_string(req_json, "tones", tones, sizeof(tones))) {
            bridge_client_send_err(c, id, "missing path or tones");
            return;
        }
        bool ok = false;
        if (bridge_dsds_is_slot2_call_path(path)) {
            ok = bridge_dsds_voice_dtmf(path, tones);
        } else {
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (!bus) { bridge_client_send_err(c, id, "no system bus"); return; }
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            ok = (sd_bus_call_method(bus, MM_SVC, path, MM_CALL_IF, "SendDtmf",
                                     &err, &reply, "s", tones) >= 0);
            sd_bus_message_unref(reply);
            sd_bus_error_free(&err);
            bridge_release_sys_bus(ctx);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "SendDtmf failed");
        return;
    }

    if (strcmp(cmd, "call_audio_mode") == 0) {
        int mode = 0;
        json_get_int(req_json, "mode", &mode);
        bool voice_on = (mode != 0);
        bool speaker = false, muted = false;
        int vol_pct = 75;

        pthread_mutex_lock(&ctx->audio_lock);
        ctx->call_audio_active = voice_on;
        if (!voice_on) {
            ctx->call_audio_speaker = false;
            ctx->call_audio_muted = false;
        }
        speaker = ctx->call_audio_speaker;
        muted = ctx->call_audio_muted;
        vol_pct = (ctx->call_audio_volume_pct > 0) ? ctx->call_audio_volume_pct : 75;
        pthread_mutex_unlock(&ctx->audio_lock);

        bool ok = call_audio_set_pipewire_profile(voice_on, speaker);
        if (voice_on) {
            call_audio_apply_route_hw(speaker, vol_pct);
            call_audio_apply_mic_mute_hw(muted);
        } else {
            call_audio_apply_mic_mute_hw(false);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "voice profile switch failed");
        return;
    }

    if (strcmp(cmd, "call_audio_speaker") == 0) {
        bool speaker = false;
        json_get_bool(req_json, "enabled", &speaker);
        bool in_call = false;
        int vol_pct = 75;

        pthread_mutex_lock(&ctx->audio_lock);
        ctx->call_audio_speaker = speaker;
        in_call = ctx->call_audio_active;
        vol_pct = (ctx->call_audio_volume_pct > 0) ? ctx->call_audio_volume_pct : 75;
        pthread_mutex_unlock(&ctx->audio_lock);

        if (in_call) {
            /* Switch TFA9865 amp route directly in hardware so the DSP voice
             * call graph stays uninterrupted across earpiece <-> speakerphone. */
            call_audio_apply_route_hw(speaker, vol_pct);
        }
        bridge_client_send_ok(c, id, NULL);
        return;
    }

    if (strcmp(cmd, "call_audio_mute") == 0) {
        bool muted = false;
        json_get_bool(req_json, "muted", &muted);
        bool in_call = false;

        pthread_mutex_lock(&ctx->audio_lock);
        ctx->call_audio_muted = muted;
        in_call = ctx->call_audio_active;
        pthread_mutex_unlock(&ctx->audio_lock);

        if (in_call) {
            call_audio_apply_mic_mute_hw(muted);
        }
        bridge_client_send_ok(c, id, NULL);
        return;
    }

    if (strcmp(cmd, "sms_list") == 0) {
        int want_slot = -1;
        json_get_int(req_json, "slot", &want_slot);
        sbuf_t sb;
        sbuf_init(&sb, 1024);
        sbuf_append(&sb, "\"messages\":[");
        bool first = true;
        if (want_slot != 1) {
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (bus) {
                char modem[256] = {0};
                if (find_primary_modem(bus, modem, sizeof(modem))) {
                    sd_bus_error err = SD_BUS_ERROR_NULL;
                    sd_bus_message *reply = NULL;
                    if (sd_bus_call_method(bus, MM_SVC, modem, MM_MSG_IF, "List", &err, &reply, "") >= 0 &&
                        sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
                        const char *sp = NULL;
                        while (sd_bus_message_read_basic(reply, 'o', &sp) > 0) {
                            if (!first) sbuf_append_char(&sb, ',');
                            first = false;
                            char *sj = read_sms_json_on_bus(bus, sp);
                            sbuf_append(&sb, sj);
                            free(sj);
                        }
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_unref(reply);
                    sd_bus_error_free(&err);
                }
                bridge_release_sys_bus(ctx);
            }
        }
        if (want_slot != 0) {
            bridge_dsds_sms_list_json(&sb, &first);
        }
        sbuf_append_char(&sb, ']');
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "sms_send") == 0) {
        int slot = 0;
        json_get_int(req_json, "slot", &slot);
        char number[64] = {0}, text[1024] = {0}, pdu_hex[768] = {0};
        json_get_string(req_json, "number", number, sizeof(number));
        json_get_string(req_json, "text", text, sizeof(text));
        json_get_string(req_json, "pduHex", pdu_hex, sizeof(pdu_hex));

        bool ok = false;
        if (slot == 1) {
            if (!pdu_hex[0] && (!number[0] || !text[0])) {
                bridge_client_send_err(c, id, "missing pduHex or number/text");
                return;
            }
            ok = bridge_dsds_sms_send(number, text, pdu_hex);
        } else {
            if (!number[0] || !text[0]) {
                bridge_client_send_err(c, id, "missing number or text");
                return;
            }
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (!bus) { bridge_client_send_err(c, id, "no system bus"); return; }
            char modem[256] = {0};
            if (find_primary_modem(bus, modem, sizeof(modem))) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                if (sd_bus_call_method(bus, MM_SVC, modem, MM_MSG_IF, "Create",
                                       &err, &reply, "a{sv}", 2, "number", "s", number, "text", "s", text) >= 0 && reply) {
                    const char *sp = NULL;
                    if (sd_bus_message_read(reply, "o", &sp) >= 0 && sp) {
                        sd_bus_error serr = SD_BUS_ERROR_NULL;
                        sd_bus_message *srep = NULL;
                        ok = (sd_bus_call_method(bus, MM_SVC, sp, MM_SMS_IF, "Send", &serr, &srep, "") >= 0);
                        sd_bus_message_unref(srep);
                        sd_bus_error_free(&serr);
                    }
                }
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "sms send failed");
        return;
    }

    if (strcmp(cmd, "sms_delete") == 0) {
        char path[256] = {0};
        if (!json_get_string(req_json, "path", path, sizeof(path)) || !path[0]) {
            bridge_client_send_err(c, id, "missing path");
            return;
        }
        bool ok = false;
        if (bridge_dsds_is_slot2_sms_path(path)) {
            ok = bridge_dsds_sms_delete(path);
        } else {
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (!bus) { bridge_client_send_err(c, id, "no system bus"); return; }
            char modem[256] = {0};
            if (find_primary_modem(bus, modem, sizeof(modem))) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                ok = (sd_bus_call_method(bus, MM_SVC, modem, MM_MSG_IF, "Delete", &err, &reply, "o", path) >= 0);
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "sms delete failed");
        return;
    }

    /* --- NetworkManager (Wi-Fi / Mobile Data / Airplane Mode) --- */
    if (strcmp(cmd, "wifi_status") == 0 || strcmp(cmd, "wifi_state") == 0) {
        char *f = bridge_hal_wifi_fields_json(ctx);
        bridge_client_send_ok(c, id, f);
        free(f);
        return;
    }

    if (strcmp(cmd, "wifi_set_enabled") == 0) {
        bool en = false;
        json_get_bool(req_json, "enabled", &en);
        if (nm_set_bool_prop(ctx, "WirelessEnabled", en)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "NM WirelessEnabled failed");
        return;
    }

    if (strcmp(cmd, "wifi_scan") == 0) {
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            char dev[256] = {0};
            if (find_nm_device(bus, NM_DEV_WIFI, dev, sizeof(dev))) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                sd_bus_call_method(bus, NM_SVC, dev, NM_WIFI_IF, "RequestScan", &err, &reply, "a{sv}", 0);
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        char *aps = wifi_list_aps_fields_json(ctx);
        bridge_client_send_ok(c, id, aps);
        free(aps);
        return;
    }

    if (strcmp(cmd, "wifi_list") == 0) {
        char *aps = wifi_list_aps_fields_json(ctx);
        bridge_client_send_ok(c, id, aps);
        free(aps);
        return;
    }

    if (strcmp(cmd, "wifi_set_mac_randomization") == 0) {
        char ssid[256] = {0}, mode[32] = {0}, rand_mac[32] = {0}, nm_mac_val[32] = {0};
        if (!json_get_string(req_json, "ssid", ssid, sizeof(ssid)) || !ssid[0]) {
            bridge_client_send_err(c, id, "missing ssid");
            return;
        }
        if (!json_get_string(req_json, "macRandomization", mode, sizeof(mode)) || !mode[0]) {
            bridge_client_send_err(c, id, "missing macRandomization");
            return;
        }
        json_get_string(req_json, "randomizedMac", rand_mac, sizeof(rand_mac));
        if (!nm_resolve_cloned_mac_arg(mode, rand_mac, nm_mac_val, sizeof(nm_mac_val))) {
            bridge_client_send_err(c, id, "invalid macRandomization");
            return;
        }

        char uuid[64] = {0};
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            char saved[256] = {0};
            if (find_saved_wifi_conn(bus, ssid, saved, sizeof(saved))) {
                nm_wifi_conn_cfg_t cfg;
                if (read_nm_wifi_conn_cfg(bus, saved, &cfg)) {
                    snprintf(uuid, sizeof(uuid), "%s", cfg.uuid);
                }
            }
            bridge_release_sys_bus(ctx);
        }

        if (!uuid[0]) {
            bridge_client_send_err(c, id, "saved wifi connection not found");
            return;
        }

        bool ok = nm_apply_cloned_mac_by_uuid(uuid, nm_mac_val);
        if (ok) {
            sbuf_t sb;
            sbuf_init(&sb, 160);
            sbuf_append(&sb, "\"macRandomization\":");
            sbuf_append_json_str(&sb, mode);
            sbuf_append(&sb, ",\"clonedMacAddress\":");
            sbuf_append_json_str(&sb, nm_mac_val);
            bridge_client_send_ok(c, id, sb.data);
            sbuf_free(&sb);
        } else {
            bridge_client_send_err(c, id, "failed to update cloned-mac-address");
        }
        return;
    }

    if (strcmp(cmd, "wifi_connect") == 0) {
        char ssid[256] = {0}, pw[256] = {0}, sec_hint[32] = {0};
        char mac_rand_in[32] = {0}, rand_mac_in[32] = {0}, nm_mac_val[32] = {0};
        if (!json_get_string(req_json, "ssid", ssid, sizeof(ssid)) || !ssid[0]) {
            bridge_client_send_err(c, id, "missing ssid");
            return;
        }
        json_get_string(req_json, "password", pw, sizeof(pw));
        json_get_string(req_json, "security", sec_hint, sizeof(sec_hint));
        json_get_string(req_json, "macRandomization", mac_rand_in, sizeof(mac_rand_in));
        json_get_string(req_json, "randomizedMac", rand_mac_in, sizeof(rand_mac_in));
        bool have_mac_val = nm_resolve_cloned_mac_arg(mac_rand_in, rand_mac_in,
                                                      nm_mac_val, sizeof(nm_mac_val));

        /* Never overwrite a saved NetworkManager PSK with Android's masked placeholder! */
        bool use_saved = (!pw[0] || strcmp(pw, "********") == 0);

        /* If reconnecting to a saved profile and caller requested a MAC randomization update,
         * apply cloned-mac-address via nmcli BEFORE acquiring sys_bus_lock for ActivateConnection. */
        if (use_saved && have_mac_val) {
            char uuid[64] = {0};
            sd_bus *pbus = bridge_acquire_sys_bus(ctx);
            if (pbus) {
                char saved_pre[256] = {0};
                if (find_saved_wifi_conn(pbus, ssid, saved_pre, sizeof(saved_pre))) {
                    nm_wifi_conn_cfg_t cfg;
                    if (read_nm_wifi_conn_cfg(pbus, saved_pre, &cfg)) {
                        snprintf(uuid, sizeof(uuid), "%s", cfg.uuid);
                    }
                }
                bridge_release_sys_bus(ctx);
            }
            if (uuid[0]) {
                (void)nm_apply_cloned_mac_by_uuid(uuid, nm_mac_val);
            }
        }

        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        bool ok = false;
        if (bus) {
            char dev[256] = {0}, iface[64] = {0};
            if (find_nm_wifi_device_prefer_wlp1s0(bus, dev, sizeof(dev), iface, sizeof(iface))) {
                char saved[256] = {0};
                if (use_saved && find_saved_wifi_conn(bus, ssid, saved, sizeof(saved))) {
                    sd_bus_error err = SD_BUS_ERROR_NULL;
                    sd_bus_message *reply = NULL;
                    ok = (sd_bus_call_method(bus, NM_SVC, NM_PATH, NM_IFACE, "ActivateConnection",
                                             &err, &reply, "ooo", saved, dev, "/") >= 0);
                    sd_bus_message_unref(reply);
                    sd_bus_error_free(&err);
                } else if (!use_saved || !find_saved_wifi_conn(bus, ssid, saved, sizeof(saved))) {
                    if (find_saved_wifi_conn(bus, ssid, saved, sizeof(saved))) {
                        sd_bus_error derr = SD_BUS_ERROR_NULL;
                        sd_bus_message *drep = NULL;
                        sd_bus_call_method(bus, NM_SVC, saved, NM_CONN_IF, "Delete", &derr, &drep, "");
                        sd_bus_message_unref(drep);
                        sd_bus_error_free(&derr);
                    }
                    const char *km_try[2] = { NULL, NULL };
                    if (pw[0] && !use_saved) {
                        if (strcmp(sec_hint, "WPA3") == 0 || strcasecmp(sec_hint, "sae") == 0) {
                            km_try[0] = "sae";
                            km_try[1] = "wpa-psk";
                        } else {
                            km_try[0] = "wpa-psk";
                            km_try[1] = "sae";
                        }
                    }
                    int attempts = (pw[0] && !use_saved) ? 2 : 1;
                    for (int a = 0; a < attempts && !ok; a++) {
                        sd_bus_message *m = NULL, *reply = NULL;
                        sd_bus_error err = SD_BUS_ERROR_NULL;
                        if (sd_bus_message_new_method_call(bus, &m, NM_SVC, NM_PATH, NM_IFACE,
                                                           "AddAndActivateConnection") >= 0) {
                            sd_bus_message_open_container(m, 'a', "{sa{sv}}");
                            sd_bus_message_open_container(m, 'e', "sa{sv}");
                            sd_bus_message_append(m, "s", "connection");
                            sd_bus_message_open_container(m, 'a', "{sv}");
                            sd_bus_message_append(m, "{sv}", "id", "s", ssid);
                            sd_bus_message_append(m, "{sv}", "type", "s", "802-11-wireless");
                            sd_bus_message_close_container(m);
                            sd_bus_message_close_container(m);

                            sd_bus_message_open_container(m, 'e', "sa{sv}");
                            sd_bus_message_append(m, "s", "802-11-wireless");
                            sd_bus_message_open_container(m, 'a', "{sv}");
                            sd_bus_message_open_container(m, 'e', "sv");
                            sd_bus_message_append(m, "s", "ssid");
                            sd_bus_message_open_container(m, 'v', "ay");
                            sd_bus_message_append_array(m, 'y', ssid, strlen(ssid));
                            sd_bus_message_close_container(m);
                            sd_bus_message_close_container(m);
                            sd_bus_message_append(m, "{sv}", "mode", "s", "infrastructure");
                            if (have_mac_val) {
                                sd_bus_message_append(m, "{sv}", "assigned-mac-address", "s", nm_mac_val);
                            }
                            sd_bus_message_close_container(m);
                            sd_bus_message_close_container(m);

                            if (km_try[a]) {
                                sd_bus_message_open_container(m, 'e', "sa{sv}");
                                sd_bus_message_append(m, "s", "802-11-wireless-security");
                                sd_bus_message_open_container(m, 'a', "{sv}");
                                sd_bus_message_append(m, "{sv}", "key-mgmt", "s", km_try[a]);
                                sd_bus_message_append(m, "{sv}", "psk", "s", pw);
                                sd_bus_message_close_container(m);
                                sd_bus_message_close_container(m);
                            }
                            sd_bus_message_close_container(m);
                            sd_bus_message_append(m, "oo", dev, "/");
                            ok = (sd_bus_call(bus, m, 0, &err, &reply) >= 0);
                        }
                        sd_bus_message_unref(m);
                        sd_bus_message_unref(reply);
                        sd_bus_error_free(&err);
                    }
                }
            }
            bridge_release_sys_bus(ctx);
        }
        explicit_bzero(pw, sizeof(pw));
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "wifi connect failed");
        return;
    }

    if (strcmp(cmd, "wifi_disconnect") == 0) {
        char dev[256] = {0}, iface[64] = {0};
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        bool ok = false;
        if (bus) {
            if (find_nm_wifi_device_prefer_wlp1s0(bus, dev, sizeof(dev), iface, sizeof(iface))) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                ok = (sd_bus_call_method(bus, NM_SVC, dev, NM_DEV_IF, "Disconnect", &err, &reply, "") >= 0);
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        /* Wait briefly (outside sys_bus_lock) for NM device state to settle to DISCONNECTED
         * so an immediate reconnect (e.g., MAC randomization toggle) reliably applies the new MAC. */
        if (ok && dev[0]) {
            for (int step = 0; step < 12; step++) {
                uint32_t st = 0;
                sd_bus *pbus = bridge_acquire_sys_bus(ctx);
                if (pbus) {
                    sd_bus_error perr = SD_BUS_ERROR_NULL;
                    sd_bus_get_property_trivial(pbus, NM_SVC, dev, NM_DEV_IF, "State", &perr, 'u', &st);
                    sd_bus_error_free(&perr);
                    bridge_release_sys_bus(ctx);
                }
                if (st <= 30u) break;
                usleep(100000);
            }
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "wifi disconnect failed");
        return;
    }

    if (strcmp(cmd, "wifi_forget") == 0) {
        char ssid[256] = {0};
        if (!json_get_string(req_json, "ssid", ssid, sizeof(ssid)) || !ssid[0]) {
            bridge_client_send_err(c, id, "missing ssid");
            return;
        }
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        bool ok = false;
        if (bus) {
            char saved[256] = {0};
            if (find_saved_wifi_conn(bus, ssid, saved, sizeof(saved))) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                ok = (sd_bus_call_method(bus, NM_SVC, saved, NM_CONN_IF, "Delete", &err, &reply, "") >= 0);
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "wifi forget failed");
        return;
    }

    /* --- Wi-Fi Hotspot / SoftAP (NetworkManager ipv4.method=shared) --- */
    if (strcmp(cmd, "wifi_ap_state") == 0 || strcmp(cmd, "wifi_ap_status") == 0) {
        char *f = bridge_hal_wifi_ap_fields_json(ctx);
        bridge_client_send_ok(c, id, f);
        free(f);
        return;
    }

    if (strcmp(cmd, "wifi_ap_start") == 0) {
        char ssid[64] = "Razr Fold";
        char pw[128] = {0};
        char sec_in[32] = {0};
        char band_in[32] = "2.4GHz";
        int channel = 0;
        bool hidden = false;

        if (json_get_string(req_json, "ssid", ssid, sizeof(ssid)) && !ssid[0]) {
            snprintf(ssid, sizeof(ssid), "Razr Fold");
        }
        json_get_string(req_json, "password", pw, sizeof(pw));
        json_get_string(req_json, "security", sec_in, sizeof(sec_in));
        json_get_string(req_json, "band", band_in, sizeof(band_in));
        json_get_int(req_json, "channel", &channel);
        json_get_bool(req_json, "hidden", &hidden);

        size_t ssid_len = strlen(ssid);
        if (ssid_len == 0 || ssid_len > 32) {
            explicit_bzero(pw, sizeof(pw));
            bridge_client_send_err(c, id, "invalid ssid length (1..32 bytes)");
            return;
        }
        if (channel < 0 || channel > 196) channel = 0;

        bool is_open = false;
        bool prefer_sae = false;
        if (!sec_in[0]) {
            is_open = (pw[0] == '\0');
        } else if (strcasecmp(sec_in, "open") == 0 || strcasecmp(sec_in, "none") == 0) {
            is_open = true;
        } else if (strcasecmp(sec_in, "wpa3") == 0 || strcasecmp(sec_in, "sae") == 0) {
            prefer_sae = true;
        } else if (strcasecmp(sec_in, "wpa2") == 0 || strcasecmp(sec_in, "wpa-psk") == 0 ||
                   strcasecmp(sec_in, "psk") == 0 || strcasecmp(sec_in, "wpa2/wpa3") == 0 ||
                   strcasecmp(sec_in, "wpa2-wpa3") == 0) {
            prefer_sae = false;
        } else {
            explicit_bzero(pw, sizeof(pw));
            bridge_client_send_err(c, id, "unsupported security (use Open|WPA2|WPA3|WPA2/WPA3)");
            return;
        }

        if (!is_open) {
            size_t pw_len = strlen(pw);
            if (pw_len < 8 || pw_len > 63) {
                explicit_bzero(pw, sizeof(pw));
                bridge_client_send_err(c, id, "password must be 8..63 characters");
                return;
            }
        }

        bool want_5g = (strcasecmp(band_in, "5ghz") == 0 || strcasecmp(band_in, "5g") == 0 ||
                        strcmp(band_in, "5") == 0 || strcasecmp(band_in, "a") == 0);
        const char *nm_band = want_5g ? "a" : "bg";

        char act_path[256] = {0};
        char iface[64] = "wlp1s0";
        bool ok = false;

        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            int w_en = 0;
            if (sd_bus_get_property_trivial(bus, NM_SVC, NM_PATH, NM_IFACE,
                                            "WirelessEnabled", &err, 'b', &w_en) >= 0 && !w_en) {
                sd_bus_error_free(&err);
                sd_bus_set_property(bus, NM_SVC, NM_PATH, NM_IFACE, "WirelessEnabled", &err, "b", 1);
            }
            sd_bus_error_free(&err);

            char dev[256] = {0};
            if (find_nm_wifi_device_prefer_wlp1s0(bus, dev, sizeof(dev), iface, sizeof(iface))) {
                if (!iface[0]) snprintf(iface, sizeof(iface), "wlp1s0");
                delete_nm_connections_by_id(bus, LINUX_AP_CONN_ID);
                delete_nm_connections_by_id(bus, LEGACY_AP_CONN_ID);

                const char *km = is_open ? NULL : (prefer_sae ? "sae" : "wpa-psk");
                ok = nm_add_activate_ap(bus, dev, iface, ssid, is_open ? NULL : pw,
                                        km, nm_band, (uint32_t)channel, hidden,
                                        act_path, sizeof(act_path));
                if (!ok && prefer_sae) {
                    /* Fallback to WPA2-PSK if driver/supplicant rejects SAE in AP mode */
                    delete_nm_connections_by_id(bus, LINUX_AP_CONN_ID);
                    ok = nm_add_activate_ap(bus, dev, iface, ssid, pw,
                                            "wpa-psk", nm_band, (uint32_t)channel, hidden,
                                            act_path, sizeof(act_path));
                }
                if (!ok && want_5g) {
                    /* Fallback to 2.4GHz if 5GHz AP channel is NO-IR/blocked by regdom */
                    delete_nm_connections_by_id(bus, LINUX_AP_CONN_ID);
                    ok = nm_add_activate_ap(bus, dev, iface, ssid, is_open ? NULL : pw,
                                            is_open ? NULL : "wpa-psk", "bg", 0u, hidden,
                                            act_path, sizeof(act_path));
                }
            }
            bridge_release_sys_bus(ctx);
        }

        if (!ok) {
            /* Safe fork+execvp nmcli fallback */
            char *del_argv[] = { "nmcli", "connection", "delete", LINUX_AP_CONN_ID, NULL };
            bridge_exec_quiet(del_argv);
            char *del_legacy_argv[] = { "nmcli", "connection", "delete", LEGACY_AP_CONN_ID, NULL };
            bridge_exec_quiet(del_legacy_argv);
            char *add_argv[24];
            int ai = 0;
            add_argv[ai++] = "nmcli";
            add_argv[ai++] = "connection";
            add_argv[ai++] = "add";
            add_argv[ai++] = "type";
            add_argv[ai++] = "wifi";
            add_argv[ai++] = "ifname";
            add_argv[ai++] = iface;
            add_argv[ai++] = "con-name";
            add_argv[ai++] = LINUX_AP_CONN_ID;
            add_argv[ai++] = "autoconnect";
            add_argv[ai++] = "no";
            add_argv[ai++] = "ssid";
            add_argv[ai++] = ssid;
            add_argv[ai++] = "802-11-wireless.mode";
            add_argv[ai++] = "ap";
            add_argv[ai++] = "802-11-wireless.band";
            add_argv[ai++] = (char *)nm_band;
            add_argv[ai++] = "ipv4.method";
            add_argv[ai++] = "shared";
            add_argv[ai++] = "ipv6.method";
            add_argv[ai++] = "disabled";
            add_argv[ai] = NULL;
            if (bridge_exec_quiet(add_argv)) {
                if (!is_open) {
                    char *sec_argv[] = {
                        "nmcli", "connection", "modify", LINUX_AP_CONN_ID,
                        "wifi-sec.key-mgmt", prefer_sae ? "sae" : "wpa-psk",
                        "wifi-sec.psk", pw, NULL
                    };
                    (void)bridge_exec_quiet(sec_argv);
                }
                char *up_argv[] = { "nmcli", "connection", "up", LINUX_AP_CONN_ID, NULL };
                ok = bridge_exec_quiet(up_argv);
            }
        }
        explicit_bzero(pw, sizeof(pw));

        if (!ok) {
            bridge_client_send_err(c, id, "wifi hotspot start failed");
            return;
        }

        /* Briefly wait (without holding sys_bus_lock across sleeps) for NM ACTIVATING -> ACTIVATED */
        if (act_path[0]) {
            for (int step = 0; step < 12; step++) {
                uint32_t st = 0;
                sd_bus *pbus = bridge_acquire_sys_bus(ctx);
                if (pbus) {
                    sd_bus_error perr = SD_BUS_ERROR_NULL;
                    if (sd_bus_get_property_trivial(pbus, NM_SVC, act_path, NM_ACT_CONN_IF,
                                                    "State", &perr, 'u', &st) < 0) {
                        st = 4;
                    }
                    sd_bus_error_free(&perr);
                    bridge_release_sys_bus(ctx);
                }
                if (st == 2 || st >= 3) break;
                usleep(100000);
            }
        }

        char *apf = bridge_hal_wifi_ap_fields_json(ctx);
        bridge_client_send_ok(c, id, apf);
        if (apf) {
            sbuf_t sb;
            sbuf_init(&sb, strlen(apf) + 48);
            sbuf_printf(&sb, "{\"event\":\"wifi_ap_changed\",%s}", apf);
            bridge_broadcast(ctx, BRIDGE_SOCK_HAL, TOPIC_NETWORK, sb.data);
            sbuf_free(&sb);
            free(apf);
        }
        return;
    }

    if (strcmp(cmd, "wifi_ap_stop") == 0) {
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            char dev[256] = {0}, iface[64] = {0};
            if (find_nm_wifi_device_prefer_wlp1s0(bus, dev, sizeof(dev), iface, sizeof(iface))) {
                char act_path[256] = {0};
                if (read_prop_object_path(bus, NM_SVC, dev, NM_DEV_IF, "ActiveConnection",
                                          act_path, sizeof(act_path)) &&
                    act_path[0] && strcmp(act_path, "/") != 0) {
                    char conn_path[256] = {0};
                    if (read_prop_object_path(bus, NM_SVC, act_path, NM_ACT_CONN_IF, "Connection",
                                              conn_path, sizeof(conn_path)) &&
                        conn_path[0] && strcmp(conn_path, "/") != 0) {
                        nm_wifi_conn_cfg_t cfg;
                        if (read_nm_wifi_conn_cfg(bus, conn_path, &cfg) &&
                            (strcmp(cfg.mode, "ap") == 0 || strcmp(cfg.id, LINUX_AP_CONN_ID) == 0 ||
                             strcmp(cfg.id, LEGACY_AP_CONN_ID) == 0)) {
                            sd_bus_error err = SD_BUS_ERROR_NULL;
                            sd_bus_message *reply = NULL;
                            sd_bus_call_method(bus, NM_SVC, NM_PATH, NM_IFACE,
                                               "DeactivateConnection", &err, &reply, "o", act_path);
                            sd_bus_message_unref(reply);
                            sd_bus_error_free(&err);
                        }
                    }
                }
            }
            delete_nm_connections_by_id(bus, LINUX_AP_CONN_ID);
            delete_nm_connections_by_id(bus, LEGACY_AP_CONN_ID);
            bridge_release_sys_bus(ctx);
        }
        bridge_client_send_ok(c, id, "\"active\":false,\"state\":\"inactive\"");
        broadcast_wifi_ap_changed(ctx);
        return;
    }

    /* --- GNSS / GPS (ModemManager1.Modem.Location + direct AF_QIPCRTR QMI_LOC fallback) --- */
    if (strcmp(cmd, "gnss_start") == 0) {
        int interval_ms = 1000;
        bool want_raw = true, want_nmea = true;
        json_get_int(req_json, "intervalMs", &interval_ms);
        json_get_bool(req_json, "raw", &want_raw);
        json_get_bool(req_json, "nmea", &want_nmea);
        if (interval_ms < 0) interval_ms = 0;
        if (interval_ms > 60000) interval_ms = 60000;

        uint32_t caps = 0, enabled_sources = 0;
        char modem[256] = {0};
        const char *err_msg = NULL;
        gnss_fix_t initial_fix;
        memset(&initial_fix, 0, sizeof(initial_fix));
        bool have_initial_fix = false;

        pthread_mutex_lock(&ctx->gnss_ctrl_lock);

        /* Fast path: already running via direct AF_QIPCRTR QMI_LOC */
        bool already_qrtr = false;
        pthread_mutex_lock(&ctx->gnss_lock);
        if (ctx->gnss_started && ctx->gnss_qrtr_active) {
            already_qrtr = true;
            ctx->gnss_interval_ms = interval_ms;
            caps = ctx->gnss_capabilities ? ctx->gnss_capabilities : MM_LOC_SRC_GPS_RAW;
            enabled_sources = ctx->gnss_enabled_sources ? ctx->gnss_enabled_sources : MM_LOC_SRC_GPS_RAW;
            pthread_cond_broadcast(&ctx->gnss_cv);
        }
        pthread_mutex_unlock(&ctx->gnss_lock);

        if (already_qrtr) {
            pthread_mutex_lock(&ctx->gnss_qrtr_io_lock);
            if (qrtr_loc_open_and_start_locked(ctx, interval_ms)) {
                struct sockaddr_qrtr dst = {
                    .sq_family = AF_QIPCRTR,
                    .sq_node = ctx->gnss_qrtr_node,
                    .sq_port = ctx->gnss_qrtr_port,
                };
                have_initial_fix = qrtr_loc_query_bap_fd(ctx->gnss_qrtr_fd, &dst,
                                                         &ctx->gnss_qrtr_tx_id,
                                                         &ctx->gnss_qrtr_bap_txn,
                                                         1000, &initial_fix, NULL) &&
                                   initial_fix.has_fix;
            } else {
                err_msg = "QRTR QMI_LOC restart failed";
            }
            pthread_mutex_unlock(&ctx->gnss_qrtr_io_lock);
        } else {
            /* Primary path: ModemManager1.Modem.Location over system D-Bus */
            pthread_mutex_lock(&ctx->gnss_lock);
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (!bus) {
                err_msg = "no system bus";
            } else if (!find_primary_modem(bus, modem, sizeof(modem))) {
                err_msg = "no modem available";
                bridge_release_sys_bus(ctx);
            } else {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                uint32_t cur_enabled = 0;
                int cur_signals = 0;
                int r_caps = sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_LOCATION_IF,
                                                         "Capabilities", &err, 'u', &caps);
                sd_bus_error_free(&err);
                if (r_caps < 0) {
                    err_msg = "modem location interface unavailable";
                } else {
                    sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_LOCATION_IF,
                                                "Enabled", &err, 'u', &cur_enabled);
                    sd_bus_error_free(&err);
                    sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_LOCATION_IF,
                                                "SignalsLocation", &err, 'b', &cur_signals);
                    sd_bus_error_free(&err);

                    uint32_t want_gps = 0;
                    if (want_raw) want_gps |= MM_LOC_SRC_GPS_RAW;
                    if (want_nmea) want_gps |= MM_LOC_SRC_GPS_NMEA;
                    if (want_gps == 0) want_gps = MM_LOC_SRC_GPS_RAW | MM_LOC_SRC_GPS_NMEA;

                    uint32_t avail_gps = caps & want_gps;
                    if (avail_gps == 0) {
                        avail_gps = caps & (MM_LOC_SRC_GPS_RAW | MM_LOC_SRC_GPS_NMEA);
                    }
                    if (avail_gps == 0) {
                        err_msg = "modem has no GNSS capability";
                    } else {
                        uint32_t orig_non_gps = cur_enabled & ~MM_LOC_GPS_MASK;
                        bool orig_signals = (cur_signals != 0);

                        uint32_t refresh_sec = (interval_ms == 0) ? 0u : (uint32_t)((interval_ms + 999) / 1000);
                        sd_bus_message *rrep = NULL;
                        sd_bus_call_method(bus, MM_SVC, modem, MM_LOCATION_IF, "SetGpsRefreshRate",
                                           &err, &rrep, "u", refresh_sec);
                        sd_bus_message_unref(rrep);
                        sd_bus_error_free(&err);

                        uint32_t tries[3] = {
                            orig_non_gps | avail_gps,
                            (avail_gps & MM_LOC_SRC_GPS_RAW) ? (orig_non_gps | MM_LOC_SRC_GPS_RAW) : 0u,
                            (avail_gps & MM_LOC_SRC_GPS_NMEA) ? (orig_non_gps | MM_LOC_SRC_GPS_NMEA) : 0u,
                        };
                        bool setup_ok = false;
                        for (int t = 0; t < 3 && !setup_ok; t++) {
                            if (tries[t] == 0u || (t > 0 && tries[t] == tries[0])) continue;
                            sd_bus_message *srep = NULL;
                            if (sd_bus_call_method(bus, MM_SVC, modem, MM_LOCATION_IF, "Setup",
                                                   &err, &srep, "ub", tries[t], 1) >= 0) {
                                setup_ok = true;
                                enabled_sources = tries[t];
                            }
                            sd_bus_message_unref(srep);
                            sd_bus_error_free(&err);
                        }

                        if (!setup_ok) {
                            err_msg = "ModemManager Location.Setup failed";
                        } else {
                            if (!ctx->gnss_have_saved_state) {
                                ctx->gnss_saved_sources = orig_non_gps;
                                ctx->gnss_saved_signals = orig_signals;
                                ctx->gnss_have_saved_state = true;
                            }
                            sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_LOCATION_IF,
                                                        "Enabled", &err, 'u', &enabled_sources);
                            sd_bus_error_free(&err);
                            ctx->gnss_started = true;
                            ctx->gnss_qrtr_active = false;
                            ctx->gnss_interval_ms = interval_ms;
                            ctx->gnss_capabilities = caps;
                            ctx->gnss_enabled_sources = enabled_sources;
                            snprintf(ctx->gnss_modem_path, sizeof(ctx->gnss_modem_path), "%s", modem);
                            ctx->last_gnss_key[0] = '\0';
                            have_initial_fix = query_mm_location_on_bus(bus, modem, &initial_fix) &&
                                               initial_fix.has_fix;
                        }
                    }
                }
                bridge_release_sys_bus(ctx);
            }
            pthread_mutex_unlock(&ctx->gnss_lock);

            /* Fallback path: direct non-root AF_QIPCRTR QMI_LOC (SM8845 MPSS.DE.9.0) */
            if (err_msg) {
                bool qrtr_ok = false;
                pthread_mutex_lock(&ctx->gnss_qrtr_io_lock);
                if (qrtr_loc_open_and_start_locked(ctx, interval_ms)) {
                    qrtr_ok = true;
                    struct sockaddr_qrtr dst = {
                        .sq_family = AF_QIPCRTR,
                        .sq_node = ctx->gnss_qrtr_node,
                        .sq_port = ctx->gnss_qrtr_port,
                    };
                    have_initial_fix = qrtr_loc_query_bap_fd(ctx->gnss_qrtr_fd, &dst,
                                                             &ctx->gnss_qrtr_tx_id,
                                                             &ctx->gnss_qrtr_bap_txn,
                                                             1000, &initial_fix, NULL) &&
                                       initial_fix.has_fix;
                }
                pthread_mutex_unlock(&ctx->gnss_qrtr_io_lock);

                if (qrtr_ok) {
                    if (caps == 0u) caps = MM_LOC_SRC_GPS_RAW;
                    enabled_sources = MM_LOC_SRC_GPS_RAW;

                    pthread_mutex_lock(&ctx->gnss_lock);
                    ctx->gnss_started = true;
                    ctx->gnss_qrtr_active = true;
                    ctx->gnss_qrtr_poll_stop = false;
                    ctx->gnss_interval_ms = interval_ms;
                    ctx->gnss_capabilities = caps;
                    ctx->gnss_enabled_sources = enabled_sources;
                    ctx->last_gnss_key[0] = '\0';
                    if (!ctx->gnss_qrtr_poll_running) {
                        if (pthread_create(&ctx->gnss_qrtr_poll_thread, NULL,
                                           gnss_qrtr_poll_thread_main, ctx) == 0) {
                            ctx->gnss_qrtr_poll_running = true;
                        }
                    }
                    pthread_cond_broadcast(&ctx->gnss_cv);
                    pthread_mutex_unlock(&ctx->gnss_lock);
                    err_msg = NULL;
                }
            }
        }

        pthread_mutex_unlock(&ctx->gnss_ctrl_lock);

        if (err_msg) {
            bridge_client_send_err(c, id, err_msg);
            return;
        }

        pthread_mutex_lock(&ctx->clients_lock);
        c->gnss_active = true;
        c->topics |= TOPIC_GNSS;
        pthread_mutex_unlock(&ctx->clients_lock);

        char extra[192];
        snprintf(extra, sizeof(extra),
                 "\"active\":true,\"available\":true,\"capabilities\":%u,"
                 "\"enabledSources\":%u,\"intervalMs\":%d",
                 caps, enabled_sources, interval_ms);
        bridge_client_send_ok(c, id, extra);

        if (have_initial_fix) {
            char *fields = gnss_fix_fields_json(&initial_fix, true, true);
            if (fields) {
                sbuf_t sb;
                sbuf_init(&sb, strlen(fields) + 48);
                sbuf_printf(&sb, "{\"event\":\"gnss_location\",%s}", fields);
                bridge_client_send_line(c, sb.data);
                sbuf_free(&sb);
                free(fields);
            }
        }
        return;
    }

    if (strcmp(cmd, "gnss_stop") == 0) {
        bool other_active = false;
        pthread_mutex_lock(&ctx->clients_lock);
        c->gnss_active = false;
        for (int i = 0; i < BRIDGE_MAX_CLIENTS; i++) {
            bridge_client_t *cl = ctx->clients[i];
            if (cl && cl != c && cl->active && !cl->closed &&
                cl->kind == BRIDGE_SOCK_HAL && cl->gnss_active) {
                other_active = true;
                break;
            }
        }
        pthread_mutex_unlock(&ctx->clients_lock);

        bool still_active = false;
        if (!other_active) {
            gnss_stop_backend(ctx);
            still_active = false;
        } else {
            pthread_mutex_lock(&ctx->gnss_lock);
            still_active = ctx->gnss_started;
            pthread_mutex_unlock(&ctx->gnss_lock);
        }

        bridge_client_send_ok(c, id, still_active ? "\"active\":true" : "\"active\":false");
        return;
    }

    if (strcmp(cmd, "gnss_get") == 0) {
        gnss_fix_t fix;
        memset(&fix, 0, sizeof(fix));
        fix.elapsed_realtime_ns = boottime_ns();
        bool available = false;
        bool active = false;
        bool qrtr_active = false;

        pthread_mutex_lock(&ctx->gnss_lock);
        active = ctx->gnss_started;
        qrtr_active = ctx->gnss_qrtr_active;
        pthread_mutex_unlock(&ctx->gnss_lock);

        if (qrtr_active) {
            available = true;
            pthread_mutex_lock(&ctx->gnss_qrtr_io_lock);
            if (ctx->gnss_qrtr_fd >= 0) {
                struct sockaddr_qrtr dst = {
                    .sq_family = AF_QIPCRTR,
                    .sq_node = ctx->gnss_qrtr_node,
                    .sq_port = ctx->gnss_qrtr_port,
                };
                (void)qrtr_loc_query_bap_fd(ctx->gnss_qrtr_fd, &dst,
                                            &ctx->gnss_qrtr_tx_id, &ctx->gnss_qrtr_bap_txn,
                                            1500, &fix, NULL);
            }
            pthread_mutex_unlock(&ctx->gnss_qrtr_io_lock);
        } else {
            sd_bus *bus = bridge_acquire_sys_bus(ctx);
            if (bus) {
                char modem[256] = {0};
                if (find_primary_modem(bus, modem, sizeof(modem))) {
                    sd_bus_error err = SD_BUS_ERROR_NULL;
                    uint32_t caps = 0, enabled = 0;
                    if (sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_LOCATION_IF,
                                                    "Capabilities", &err, 'u', &caps) >= 0) {
                        available = ((caps & (MM_LOC_SRC_GPS_RAW | MM_LOC_SRC_GPS_NMEA)) != 0);
                    }
                    sd_bus_error_free(&err);
                    if (sd_bus_get_property_trivial(bus, MM_SVC, modem, MM_LOCATION_IF,
                                                    "Enabled", &err, 'u', &enabled) >= 0) {
                        if (enabled & (MM_LOC_SRC_GPS_RAW | MM_LOC_SRC_GPS_NMEA)) active = true;
                    }
                    sd_bus_error_free(&err);
                    if (available) {
                        query_mm_location_on_bus(bus, modem, &fix);
                    }
                }
                bridge_release_sys_bus(ctx);
            }
            if (!fix.has_fix) {
                bool qrtr_avail = false;
                gnss_fix_t qfix;
                memset(&qfix, 0, sizeof(qfix));
                if (qrtr_loc_query_bap_oneshot(&qfix, 1000, &qrtr_avail)) {
                    if (qfix.has_fix) fix = qfix;
                }
                if (qrtr_avail) available = true;
            }
        }

        char *fields = gnss_fix_fields_json(&fix, available, active);
        bridge_client_send_ok(c, id, fields);
        free(fields);
        return;
    }

    if (strcmp(cmd, "mobile_data_status") == 0) {
        dsds_data_state_t data_st;
        bridge_dsds_read_data_state(&data_st);

        int enabled = 0;
        bool connected = false;
        char iface[64] = {0}, ip[64] = {0}, apn[128] = {0};
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        if (bus) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_get_property_trivial(bus, NM_SVC, NM_PATH, NM_IFACE, "WwanEnabled", &err, 'b', &enabled);
            sd_bus_error_free(&err);
            if (data_st.preferred_data_slot == 0) {
                char dev[256] = {0};
                if (find_nm_device(bus, NM_DEV_MODEM, dev, sizeof(dev))) {
                    uint32_t st = 0;
                    sd_bus_get_property_trivial(bus, NM_SVC, dev, NM_DEV_IF, "State", &err, 'u', &st);
                    sd_bus_error_free(&err);
                    connected = (st == 100);
                    char *ifstr = NULL;
                    if (sd_bus_get_property_string(bus, NM_SVC, dev, NM_DEV_IF, "IpInterface", &err, &ifstr) >= 0 && ifstr) {
                        snprintf(iface, sizeof(iface), "%s", ifstr);
                        free(ifstr);
                    }
                    sd_bus_error_free(&err);
                    char ip4[256] = {0};
                    if (read_prop_object_path(bus, NM_SVC, dev, NM_DEV_IF, "Ip4Config", ip4, sizeof(ip4)) && ip4[0]) {
                        read_ip4_address(bus, ip4, ip, sizeof(ip), NULL);
                    }
                }
                char modem[256] = {0};
                if (find_primary_modem(bus, modem, sizeof(modem))) {
                    bool bconn = false;
                    char bif[64] = {0}, bip[64] = {0};
                    read_mm_bearer_info(bus, modem, &bconn, bif, sizeof(bif), apn, sizeof(apn), bip, sizeof(bip));
                    if (bconn) connected = true;
                    if (!iface[0] && bif[0]) snprintf(iface, sizeof(iface), "%s", bif);
                    if (!ip[0] && bip[0]) snprintf(ip, sizeof(ip), "%s", bip);
                }
            }
            bridge_release_sys_bus(ctx);
        }
        if (data_st.preferred_data_slot == 1) {
            connected = data_st.slot2_connected;
            snprintf(iface, sizeof(iface), "%s", data_st.slot2_iface);
            snprintf(ip, sizeof(ip), "%s", data_st.slot2_ipv4);
            snprintf(apn, sizeof(apn), "%s", data_st.slot2_apn);
        }
        sbuf_t sb;
        sbuf_init(&sb, 320);
        sbuf_printf(&sb, "\"enabled\":%s,\"connected\":%s,\"preferredDataSlot\":%d,\"interface\":",
                    enabled ? "true" : "false", connected ? "true" : "false",
                    data_st.preferred_data_slot);
        sbuf_append_json_str(&sb, iface);
        sbuf_append(&sb, ",\"ip\":");
        sbuf_append_json_str(&sb, ip);
        sbuf_append(&sb, ",\"apn\":");
        sbuf_append_json_str(&sb, apn);
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "wwan_set_enabled") == 0 ||
        strcmp(cmd, "mobile_data_set_enabled") == 0 ||
        strcmp(cmd, "modem_set_data_enabled") == 0) {
        bool en = false;
        json_get_bool(req_json, "enabled", &en);
        dsds_data_state_t data_st;
        bridge_dsds_read_data_state(&data_st);

        bool ok = bridge_dsds_set_data_enabled(ctx, en);
        if (!ok) {
            ok = nm_set_bool_prop(ctx, "WwanEnabled", en);
        }
        if (ok) {
            if (en && data_st.preferred_data_slot == 0) {
                /* Best-effort immediate NM activation only when Slot 1 is the preferred data SIM */
                sd_bus *bus = bridge_acquire_sys_bus(ctx);
                if (bus) {
                    sd_bus_error err = SD_BUS_ERROR_NULL;
                    sd_bus_message *rep = NULL;
                    const char *cpath = NULL;
                    if (sd_bus_call_method(bus, NM_SVC, NM_SET_PATH, NM_SET_IF,
                                           "GetConnectionByUuid", &err, &rep, "s",
                                           "7f0cda20-61f1-4e91-b40d-7ad02740dc6c") >= 0 &&
                        rep && sd_bus_message_read(rep, "o", &cpath) >= 0 && cpath && cpath[0]) {
                        char conn_copy[256];
                        snprintf(conn_copy, sizeof(conn_copy), "%s", cpath);
                        sd_bus_message_unref(rep);
                        rep = NULL;
                        sd_bus_error_free(&err);
                        char mdev[256] = {0};
                        const char *dev_arg = find_nm_device(bus, NM_DEV_MODEM, mdev, sizeof(mdev))
                                                  ? mdev : "/";
                        sd_bus_call_method(bus, NM_SVC, NM_PATH, NM_IFACE,
                                           "ActivateConnection", &err, &rep, "ooo",
                                           conn_copy, dev_arg, "/");
                    }
                    sd_bus_message_unref(rep);
                    sd_bus_error_free(&err);
                    bridge_release_sys_bus(ctx);
                }
            }
            bridge_dbus_trigger_modem_refresh(ctx);
            bridge_client_send_ok(c, id, NULL);
        } else {
            bridge_client_send_err(c, id, "WWAN data enable toggle failed");
        }
        return;
    }

    if (strcmp(cmd, "airplane_get") == 0) {
        bool air = (!nm_get_bool_prop(ctx, "WirelessEnabled") &&
                    !nm_get_bool_prop(ctx, "WwanEnabled") &&
                    !bt_get_powered(ctx));
        bridge_client_send_ok(c, id, air ? "\"enabled\":true" : "\"enabled\":false");
        return;
    }

    if (strcmp(cmd, "airplane_set") == 0) {
        bool air = false;
        json_get_bool(req_json, "enabled", &air);
        bool ok1 = nm_set_bool_prop(ctx, "WirelessEnabled", !air);
        bool ok2 = nm_set_bool_prop(ctx, "WwanEnabled", !air);
        if (air) bt_set_powered(ctx, false);
        if (ok1 || ok2) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "airplane mode toggle failed");
        return;
    }

    /* --- BlueZ --- */
    if (strcmp(cmd, "bt_status") == 0) {
        bool pwr = bt_get_powered(ctx);
        bridge_client_send_ok(c, id, pwr ? "\"powered\":true" : "\"powered\":false");
        return;
    }

    if (strcmp(cmd, "bt_set_powered") == 0) {
        bool pwr = false;
        json_get_bool(req_json, "powered", &pwr);
        if (bt_set_powered(ctx, pwr)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "bluez set powered failed");
        return;
    }

    if (strcmp(cmd, "bt_discovery_start") == 0 || strcmp(cmd, "bt_discovery_stop") == 0) {
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        bool ok = false;
        if (bus) {
            char adapter[128] = {0};
            if (find_bt_adapter(bus, adapter, sizeof(adapter))) {
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                const char *m = (strcmp(cmd, "bt_discovery_start") == 0) ? "StartDiscovery" : "StopDiscovery";
                ok = (sd_bus_call_method(bus, BLUEZ_SVC, adapter, BLUEZ_ADAPTER_IF, m, &err, &reply, "") >= 0);
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "bluez discovery failed");
        return;
    }

    if (strcmp(cmd, "bt_list_devices") == 0) {
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        sbuf_t sb;
        sbuf_init(&sb, 512);
        sbuf_append(&sb, "\"devices\":[");
        if (bus) {
            sd_bus_error err = SD_BUS_ERROR_NULL;
            sd_bus_message *reply = NULL;
            bool first = true;
            if (sd_bus_call_method(bus, BLUEZ_SVC, "/", DBUS_OBJMGR_IF, "GetManagedObjects", &err, &reply, "") >= 0 &&
                sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}") >= 0) {
                while (sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0) {
                    const char *path = NULL;
                    sd_bus_message_read_basic(reply, 'o', &path);
                    bool has_dev = false, paired = false, connected = false, trusted = false;
                    char address[64] = {0}, name[256] = {0}, alias[256] = {0}, icon[64] = {0};
                    int16_t rssi = 0;
                    int battery = -1;

                    if (sd_bus_message_enter_container(reply, 'a', "{sa{sv}}") >= 0) {
                        while (sd_bus_message_enter_container(reply, 'e', "sa{sv}") > 0) {
                            const char *iface = NULL;
                            sd_bus_message_read_basic(reply, 's', &iface);
                            if (iface && strcmp(iface, BLUEZ_DEVICE_IF) == 0) {
                                has_dev = true;
                                if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                                    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                                        const char *k = NULL;
                                        sd_bus_message_read_basic(reply, 's', &k);
                                        if (!k) { sd_bus_message_skip(reply, "v"); }
                                        else if (strcmp(k, "Address") == 0) {
                                            const char *v = NULL;
                                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v)
                                                snprintf(address, sizeof(address), "%s", v);
                                        } else if (strcmp(k, "Name") == 0) {
                                            const char *v = NULL;
                                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v)
                                                snprintf(name, sizeof(name), "%s", v);
                                        } else if (strcmp(k, "Alias") == 0) {
                                            const char *v = NULL;
                                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v)
                                                snprintf(alias, sizeof(alias), "%s", v);
                                        } else if (strcmp(k, "Icon") == 0) {
                                            const char *v = NULL;
                                            if (sd_bus_message_read(reply, "v", "s", &v) >= 0 && v)
                                                snprintf(icon, sizeof(icon), "%s", v);
                                        } else if (strcmp(k, "Paired") == 0) {
                                            int b = 0; if (sd_bus_message_read(reply, "v", "b", &b) >= 0) paired = b != 0;
                                        } else if (strcmp(k, "Connected") == 0) {
                                            int b = 0; if (sd_bus_message_read(reply, "v", "b", &b) >= 0) connected = b != 0;
                                        } else if (strcmp(k, "Trusted") == 0) {
                                            int b = 0; if (sd_bus_message_read(reply, "v", "b", &b) >= 0) trusted = b != 0;
                                        } else if (strcmp(k, "RSSI") == 0) {
                                            sd_bus_message_read(reply, "v", "n", &rssi);
                                        } else {
                                            sd_bus_message_skip(reply, "v");
                                        }
                                        sd_bus_message_exit_container(reply);
                                    }
                                    sd_bus_message_exit_container(reply);
                                }
                            } else if (iface && strcmp(iface, BLUEZ_BATTERY_IF) == 0) {
                                if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                                    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                                        const char *k = NULL;
                                        sd_bus_message_read_basic(reply, 's', &k);
                                        if (k && strcmp(k, "Percentage") == 0) {
                                            uint8_t pct = 0;
                                            if (sd_bus_message_read(reply, "v", "y", &pct) >= 0) battery = (int)pct;
                                        } else {
                                            sd_bus_message_skip(reply, "v");
                                        }
                                        sd_bus_message_exit_container(reply);
                                    }
                                    sd_bus_message_exit_container(reply);
                                }
                            } else {
                                sd_bus_message_skip(reply, "a{sv}");
                            }
                            sd_bus_message_exit_container(reply);
                        }
                        sd_bus_message_exit_container(reply);
                    }
                    if (has_dev && address[0]) {
                        if (!first) sbuf_append_char(&sb, ',');
                        first = false;
                        const char *disp = name[0] ? name : (alias[0] ? alias : address);
                        sbuf_append(&sb, "{\"address\":");
                        sbuf_append_json_str(&sb, address);
                        sbuf_append(&sb, ",\"name\":");
                        sbuf_append_json_str(&sb, disp);
                        sbuf_append(&sb, ",\"icon\":");
                        sbuf_append_json_str(&sb, icon);
                        sbuf_printf(&sb, ",\"paired\":%s,\"connected\":%s,\"trusted\":%s,\"rssi\":%d,\"battery\":%d}",
                                    paired ? "true" : "false", connected ? "true" : "false",
                                    trusted ? "true" : "false", (int)rssi, battery);
                    }
                    sd_bus_message_exit_container(reply);
                }
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_unref(reply);
            sd_bus_error_free(&err);
            bridge_release_sys_bus(ctx);
        }
        sbuf_append_char(&sb, ']');
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "bt_pair") == 0 || strcmp(cmd, "bt_connect") == 0 ||
        strcmp(cmd, "bt_disconnect") == 0 || strcmp(cmd, "bt_remove") == 0) {
        char addr[64] = {0};
        if (!json_get_string(req_json, "address", addr, sizeof(addr)) || !addr[0]) {
            bridge_client_send_err(c, id, "missing address");
            return;
        }
        sd_bus *bus = bridge_acquire_sys_bus(ctx);
        bool ok = false;
        if (bus) {
            char dev[256] = {0};
            if (strcmp(cmd, "bt_remove") == 0) {
                char adapter[128] = {0};
                if (find_bt_adapter(bus, adapter, sizeof(adapter)) && find_bt_device(bus, addr, dev, sizeof(dev))) {
                    sd_bus_error err = SD_BUS_ERROR_NULL;
                    sd_bus_message *reply = NULL;
                    ok = (sd_bus_call_method(bus, BLUEZ_SVC, adapter, BLUEZ_ADAPTER_IF,
                                             "RemoveDevice", &err, &reply, "o", dev) >= 0);
                    sd_bus_message_unref(reply);
                    sd_bus_error_free(&err);
                }
            } else if (find_bt_device(bus, addr, dev, sizeof(dev))) {
                const char *m = (strcmp(cmd, "bt_pair") == 0) ? "Pair"
                              : (strcmp(cmd, "bt_connect") == 0 ? "Connect" : "Disconnect");
                sd_bus_error err = SD_BUS_ERROR_NULL;
                sd_bus_message *reply = NULL;
                ok = (sd_bus_call_method(bus, BLUEZ_SVC, dev, BLUEZ_DEVICE_IF, m, &err, &reply, "") >= 0);
                sd_bus_message_unref(reply);
                sd_bus_error_free(&err);
            }
            bridge_release_sys_bus(ctx);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "bluez device action failed");
        return;
    }

    /* --- PipeWire / WirePlumber Audio --- */
    if (strcmp(cmd, "audio_get_volume") == 0) {
        int st = BRIDGE_AUDIO_MASTER;
        json_get_int(req_json, "stream", &st);
        if (st < 0 || st >= BRIDGE_AUDIO_COUNT) st = BRIDGE_AUDIO_MASTER;
        int pct = 50;
        bool muted = false;
        if (wpctl_read_target(wpctl_target_for_stream(st), &pct, &muted)) {
            pthread_mutex_lock(&ctx->audio_lock);
            if (st != BRIDGE_AUDIO_MASTER && st != BRIDGE_AUDIO_MEDIA && st != BRIDGE_AUDIO_MIC &&
                ctx->stream_volumes[st] >= 0) {
                pct = ctx->stream_volumes[st];
            } else {
                ctx->stream_volumes[st] = pct;
            }
            ctx->stream_muted[st] = muted;
            pthread_mutex_unlock(&ctx->audio_lock);
        } else {
            pthread_mutex_lock(&ctx->audio_lock);
            if (ctx->stream_volumes[st] >= 0) pct = ctx->stream_volumes[st];
            muted = ctx->stream_muted[st];
            pthread_mutex_unlock(&ctx->audio_lock);
        }
        char extra[64];
        snprintf(extra, sizeof(extra), "\"volume\":%d,\"muted\":%s", pct, muted ? "true" : "false");
        bridge_client_send_ok(c, id, extra);
        return;
    }

    if (strcmp(cmd, "audio_set_volume") == 0) {
        int st = BRIDGE_AUDIO_MASTER, pct = 50;
        json_get_int(req_json, "stream", &st);
        if (!json_get_int(req_json, "volume", &pct)) {
            bridge_client_send_err(c, id, "missing volume");
            return;
        }
        if (st < 0 || st >= BRIDGE_AUDIO_COUNT) st = BRIDGE_AUDIO_MASTER;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        bool apply_call_hw = false;
        pthread_mutex_lock(&ctx->audio_lock);
        ctx->stream_volumes[st] = pct;
        if (st == BRIDGE_AUDIO_CALL) {
            ctx->call_audio_volume_pct = pct;
            apply_call_hw = ctx->call_audio_active;
        }
        pthread_mutex_unlock(&ctx->audio_lock);

        if (apply_call_hw) {
            call_audio_apply_hw_volume_locked(pct);
        }

        char vol_s[16];
        snprintf(vol_s, sizeof(vol_s), "%.2f", (double)pct / 100.0);
        char *argv[] = { "wpctl", "set-volume", (char *)wpctl_target_for_stream(st), vol_s, "--limit", "1.0", NULL };
        if (bridge_exec_quiet(argv)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "wpctl set-volume failed");
        return;
    }

    if (strcmp(cmd, "audio_set_muted") == 0) {
        int st = BRIDGE_AUDIO_MASTER;
        bool muted = false;
        json_get_int(req_json, "stream", &st);
        json_get_bool(req_json, "muted", &muted);
        if (st < 0 || st >= BRIDGE_AUDIO_COUNT) st = BRIDGE_AUDIO_MASTER;
        pthread_mutex_lock(&ctx->audio_lock);
        ctx->stream_muted[st] = muted;
        pthread_mutex_unlock(&ctx->audio_lock);

        char *argv[] = { "wpctl", "set-mute", (char *)wpctl_target_for_stream(st), muted ? "1" : "0", NULL };
        if (bridge_exec_quiet(argv)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "wpctl set-mute failed");
        return;
    }

    if (strcmp(cmd, "audio_list_nodes") == 0) {
        char *argv[] = { "wpctl", "status", NULL };
        char buf[16384] = {0};
        sbuf_t sb;
        sbuf_init(&sb, 1024);
        if (!bridge_exec_capture(argv, buf, sizeof(buf))) {
            sbuf_append(&sb, "\"sinks\":[],\"sources\":[]");
        } else {
            const char *audio_sec = strstr(buf, "Audio");
            sbuf_append(&sb, "\"sinks\":[");
            if (audio_sec) parse_wpctl_section_nodes(audio_sec, "Sinks:", &sb);
            sbuf_append(&sb, "],\"sources\":[");
            if (audio_sec) parse_wpctl_section_nodes(audio_sec, "Sources:", &sb);
            sbuf_append_char(&sb, ']');
        }
        bridge_client_send_ok(c, id, sb.data);
        sbuf_free(&sb);
        return;
    }

    if (strcmp(cmd, "audio_set_default_node") == 0) {
        int nid = 0;
        if (!json_get_int(req_json, "nodeId", &nid) || nid <= 0) {
            bridge_client_send_err(c, id, "invalid nodeId");
            return;
        }
        char nid_s[32];
        snprintf(nid_s, sizeof(nid_s), "%d", nid);
        char *argv[] = { "wpctl", "set-default", nid_s, NULL };
        if (bridge_exec_quiet(argv)) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "wpctl set-default failed");
        return;
    }

    /* --- Haptics / Vibrator (EV_FF FF_RUMBLE + LED / timed_output sysfs) --- */
    if (strcmp(cmd, "haptics_stop") == 0) {
        haptics_stop_all(ctx);
        bridge_client_send_ok(c, id, NULL);
        return;
    }

    if (strcmp(cmd, "haptics_vibrate") == 0) {
        int dur = 25;
        bool has_dur = json_get_int(req_json, "durationMs", &dur);
        double amp = 0.7;
        json_get_double(req_json, "amplitude", &amp);
        if (!isfinite(amp)) amp = 0.7;

        if ((has_dur && dur == 0) || amp <= 0.0) {
            haptics_stop_all(ctx);
            bridge_client_send_ok(c, id, NULL);
            return;
        }
        if (dur < 0) dur = 25;
        if (dur > 5000) dur = 5000;
        if (amp > 1.0) amp = 1.0;

        bool ok = haptics_vibrate_ff(ctx, dur, amp);
        if (!ok) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%d\n", dur);
            ok = (bridge_write_sysfs_str("/sys/class/leds/vibrator/duration", buf) &&
                  bridge_write_sysfs_str("/sys/class/leds/vibrator/activate", "1\n")) ||
                 bridge_write_sysfs_str("/sys/class/timed_output/vibrator/enable", buf);
        }
        if (ok) bridge_client_send_ok(c, id, NULL);
        else bridge_client_send_err(c, id, "vibrator unavailable");
        return;
    }

    bridge_client_send_err(c, id, "unknown hal command");
}
