#ifndef ROBOT_BRIDGE_SSC_H
#define ROBOT_BRIDGE_SSC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Supported logical sensor channels mapped to Qualcomm SSC SUIDs */
typedef enum bridge_ssc_type {
    BRIDGE_SSC_ACCEL   = 0,
    BRIDGE_SSC_GYRO    = 1,
    BRIDGE_SSC_MAG     = 2,
    BRIDGE_SSC_LIGHT   = 3,
    BRIDGE_SSC_PROX    = 4,
    BRIDGE_SSC_HINGE   = 5,
    BRIDGE_SSC_GRAVITY = 6,
    BRIDGE_SSC_COUNT   = 7,
} bridge_ssc_type_t;

/* Bitmask helpers matching bridge_ssc_type_t */
#define BRIDGE_SSC_BIT(t) (1u << (unsigned)(t))

/* Discovered sensor metadata from SSC SNS_STD_ATTR_EVENT */
typedef struct bridge_ssc_info {
    bool available;
    uint64_t suid_lo;
    uint64_t suid_hi;
    char name[64];
    char vendor[64];
    char data_type[32];
    int stream_type;   /* 0 = streaming, 1 = on-change, 2 = single-output */
    bool physical;
    float max_range;
    float resolution;
    float min_rate_hz;
    float max_rate_hz;
} bridge_ssc_info_t;

/* Snapshot of the latest samples delivered by Qualcomm SSC */
typedef struct bridge_ssc_sample {
    int64_t ts_ns;          /* CLOCK_BOOTTIME nanoseconds */
    bool has_accel;
    double accel[3];        /* m/s^2 */
    int accel_accuracy;     /* 0..3 */
    bool has_gyro;
    double gyro[3];         /* rad/s */
    int gyro_accuracy;      /* 0..3 */
    bool has_mag;
    double mag[3];          /* microTesla (uT) */
    int mag_accuracy;       /* 0..3 */
    bool has_light;
    double light_lux;       /* lux */
    bool has_prox;
    bool prox_near;         /* true = near, false = far */
    double prox_distance_cm;
    bool has_hinge;
    double hinge_angle;     /* degrees [0.0, 180.0] */
    bool has_gravity;
    double gravity[3];      /* m/s^2 */
    int gravity_accuracy;   /* 0..3 */
} bridge_ssc_sample_t;

/* Callback invoked on the SSC reader thread when a new sensor event arrives.
 * updated_mask contains BRIDGE_SSC_BIT(type) bits for sensors updated by this event. */
typedef void (*bridge_ssc_sample_cb_t)(uint32_t updated_mask,
                                       const bridge_ssc_sample_t *sample,
                                       void *userdata);

typedef struct bridge_ssc bridge_ssc_t;

/* Create SSC client, probe QRTR service 400 (SNS_CLIENT_API), and discover
 * available physical sensors. Always returns a valid handle unless OOM or
 * synchronization/eventfd initialization fails (0 discovered sensors is non-fatal
 * so later hot-discovery via bridge_ssc_refresh() works once ADSP loads registry). */
bridge_ssc_t *bridge_ssc_init(bridge_ssc_sample_cb_t cb, void *userdata);

/* Stop all active streams (sending SNS_CLIENT_DISABLE_REQ and closing QRTR fds),
 * join the reader thread, and free all resources. Safe to pass NULL. */
void bridge_ssc_destroy(bridge_ssc_t *ssc);

/* Re-query QRTR service 400 and SUIDs if no sensors are currently discovered (or
 * unconditionally when force is true). Non-force calls are internally rate-limited
 * to at most once every 2000 ms. Returns count of available SSC sensors. */
int bridge_ssc_refresh(bridge_ssc_t *ssc, bool force);

/* Returns true if a usable SSC sensor of the requested type was discovered. */
bool bridge_ssc_has_sensor(bridge_ssc_t *ssc, bridge_ssc_type_t type);

/* Returns bitmask of BRIDGE_SSC_BIT(type) for all discovered sensors. */
uint32_t bridge_ssc_available_mask(bridge_ssc_t *ssc);

/* Copy discovered sensor metadata into *out. Returns true if available. */
bool bridge_ssc_get_info(bridge_ssc_t *ssc, bridge_ssc_type_t type,
                         bridge_ssc_info_t *out);

/* Enable or disable streaming for `type`.
 * Opens a dedicated AF_QIPCRTR socket only while enabled (zero idle ADSP wakeups).
 * `period_ms` sets requested sampling interval (ignored for on-change sensors).
 * Disabling sends SNS_CLIENT_DISABLE_REQ (msg_id 10) and closes the QRTR socket.
 * Returns true if the sensor exists and the state update was queued. */
bool bridge_ssc_set_active(bridge_ssc_t *ssc, bridge_ssc_type_t type,
                           bool enabled, int period_ms);

/* Thread-safe copy of the latest cached SSC sample snapshot.
 * Returns true if at least one SSC sensor has reported a sample. */
bool bridge_ssc_get_latest(bridge_ssc_t *ssc, bridge_ssc_sample_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ROBOT_BRIDGE_SSC_H */
