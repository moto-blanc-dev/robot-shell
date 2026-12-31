/*
 * linux_wm_proto.h — Shared wire protocol definitions for robot-linux-compositor
 * and Android LinuxHost over /run/robot-bridge/linux-wm.sock.
 *
 * Compatible with C11 and C++17.
 */
#ifndef LINUX_WM_PROTO_H
#define LINUX_WM_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Protocol version */
#define LINUX_WM_PROTO_VERSION          1

/* Default runtime paths & names */
#define LINUX_WM_DEFAULT_SOCKET_PATH    "/run/robot-bridge/linux-wm.sock"
#define LINUX_WM_DEFAULT_WAYLAND_NAME   "wayland-linux"
#define LINUX_WM_ENV_FILE_BASENAME      "robot-linux-compositor.env"
#define LINUX_WM_DEFAULT_RENDER_NODE    "/dev/dri/renderD128"

/* Framing & resource limits */
#define LINUX_WM_FRAME_HEADER_SIZE      4u      /* 4-byte LE uint32 payload length */
#define LINUX_WM_MAX_PAYLOAD            65536u  /* Maximum JSON payload bytes */
#define LINUX_WM_MAX_FDS                8u      /* Max SCM_RIGHTS FDs per message */
#define LINUX_WM_MAX_SWAPCHAIN_SLOTS    4u      /* Triple-buffering + headroom */
#define LINUX_WM_MAX_DMABUF_PLANES      4u
#define LINUX_WM_CLIPBOARD_MAX_BYTES    49152u  /* Fits safely inside 64 KiB JSON */
#define LINUX_WM_DEFAULT_SCALE          2.0

/* Authorized peer UIDs for SO_PEERCRED */
#define LINUX_WM_ALLOWED_UID_ROOT       0u
#define LINUX_WM_ALLOWED_UID_SYSTEM     1000u   /* Host hcg == Android android.uid.system */

/* --- Message Type Strings ("type" field) --- */

/* Host -> Android */
#define LINUX_WM_MSG_HELLO                  "hello"
#define LINUX_WM_MSG_WINDOW_CREATED         "window_created"
#define LINUX_WM_MSG_WINDOW_UPDATED         "window_updated"
#define LINUX_WM_MSG_WINDOW_DESTROYED       "window_destroyed"
#define LINUX_WM_MSG_WINDOW_ACTIVATE_REQ    "window_activate_request"
#define LINUX_WM_MSG_FRAME_READY            "frame_ready"
#define LINUX_WM_MSG_POPUP_CREATED          "popup_created"
#define LINUX_WM_MSG_POPUP_REPOSITIONED     "popup_repositioned"
#define LINUX_WM_MSG_POPUP_DESTROYED        "popup_destroyed"
#define LINUX_WM_MSG_IME_STATE              "ime_state"
#define LINUX_WM_MSG_CLIPBOARD_CHANGED      "clipboard_changed"

/* Android -> Host */
#define LINUX_WM_MSG_CONFIGURE              "configure"
#define LINUX_WM_MSG_REGISTER_SWAPCHAIN     "register_swapchain"
#define LINUX_WM_MSG_BUFFER_RELEASE         "buffer_release"
#define LINUX_WM_MSG_FOCUS_WINDOW           "focus_window"
#define LINUX_WM_MSG_CLOSE_WINDOW           "close_window"
#define LINUX_WM_MSG_DISMISS_POPUP          "dismiss_popup"
#define LINUX_WM_MSG_TOUCH_EVENT            "touch_event"
#define LINUX_WM_MSG_POINTER_EVENT          "pointer_event"
#define LINUX_WM_MSG_KEY_EVENT              "key_event"
#define LINUX_WM_MSG_IME_COMMIT             "ime_commit"
#define LINUX_WM_MSG_IME_PREEDIT            "ime_preedit"
#define LINUX_WM_MSG_IME_DELETE_SURROUNDING "ime_delete_surrounding"
#define LINUX_WM_MSG_CLIPBOARD_SET          "clipboard_set"

/* --- Swapchain Buffer Types ("buffer_type" field) --- */
#define LINUX_WM_BUF_TYPE_DMABUF            "dmabuf"
#define LINUX_WM_BUF_TYPE_SHM               "shm"

/* --- Touch Actions ("action" field in touch_event) --- */
#define LINUX_WM_TOUCH_DOWN                 "down"
#define LINUX_WM_TOUCH_MOTION               "motion"
#define LINUX_WM_TOUCH_UP                   "up"
#define LINUX_WM_TOUCH_CANCEL               "cancel"
#define LINUX_WM_TOUCH_FRAME                "frame"

/* --- Pointer Actions ("action" field in pointer_event) --- */
#define LINUX_WM_PTR_ENTER                  "enter"
#define LINUX_WM_PTR_LEAVE                  "leave"
#define LINUX_WM_PTR_MOTION                 "motion"
#define LINUX_WM_PTR_BUTTON                 "button"
#define LINUX_WM_PTR_AXIS                   "axis"
#define LINUX_WM_PTR_FRAME                  "frame"

/* --- Pointer Axis Orientation ("axis" field in pointer_event) --- */
#define LINUX_WM_AXIS_VERTICAL              "vertical"
#define LINUX_WM_AXIS_HORIZONTAL            "horizontal"

/* --- Standard Linux Input Button Codes (matches <linux/input-event-codes.h>) --- */
#define LINUX_WM_BTN_LEFT                   0x110u  /* 272 */
#define LINUX_WM_BTN_RIGHT                  0x111u  /* 273 */
#define LINUX_WM_BTN_MIDDLE                 0x112u  /* 274 */
#define LINUX_WM_BTN_SIDE                   0x113u  /* 275 */
#define LINUX_WM_BTN_EXTRA                  0x114u  /* 276 */

/* --- XKB Modifier Bitmasks (matches wlroots WLR_MODIFIER_*) --- */
enum linux_wm_modifier {
	LINUX_WM_MOD_SHIFT = 1u << 0,
	LINUX_WM_MOD_CAPS  = 1u << 1,
	LINUX_WM_MOD_CTRL  = 1u << 2,
	LINUX_WM_MOD_ALT   = 1u << 3,
	LINUX_WM_MOD_MOD2  = 1u << 4, /* NumLock */
	LINUX_WM_MOD_MOD3  = 1u << 5,
	LINUX_WM_MOD_LOGO  = 1u << 6, /* Meta / Super */
	LINUX_WM_MOD_MOD5  = 1u << 7, /* AltGr */
};

/* --- zwp_text_input_v3 content_hint bitmask --- */
enum linux_wm_ime_hint {
	LINUX_WM_IME_HINT_NONE                = 0x0u,
	LINUX_WM_IME_HINT_COMPLETION          = 0x1u,
	LINUX_WM_IME_HINT_SPELLCHECK          = 0x2u,
	LINUX_WM_IME_HINT_AUTO_CAPITALIZATION = 0x4u,
	LINUX_WM_IME_HINT_LOWERCASE           = 0x8u,
	LINUX_WM_IME_HINT_UPPERCASE           = 0x10u,
	LINUX_WM_IME_HINT_TITLECASE           = 0x20u,
	LINUX_WM_IME_HINT_HIDDEN_TEXT         = 0x40u,
	LINUX_WM_IME_HINT_SENSITIVE_DATA      = 0x80u,
	LINUX_WM_IME_HINT_LATIN               = 0x100u,
	LINUX_WM_IME_HINT_MULTILINE           = 0x200u,
};

/* --- zwp_text_input_v3 content_purpose enum --- */
enum linux_wm_ime_purpose {
	LINUX_WM_IME_PURPOSE_NORMAL   = 0,
	LINUX_WM_IME_PURPOSE_ALPHA    = 1,
	LINUX_WM_IME_PURPOSE_DIGITS   = 2,
	LINUX_WM_IME_PURPOSE_NUMBER   = 3,
	LINUX_WM_IME_PURPOSE_PHONE    = 4,
	LINUX_WM_IME_PURPOSE_URL      = 5,
	LINUX_WM_IME_PURPOSE_EMAIL    = 6,
	LINUX_WM_IME_PURPOSE_NAME     = 7,
	LINUX_WM_IME_PURPOSE_PASSWORD = 8,
	LINUX_WM_IME_PURPOSE_PIN      = 9,
	LINUX_WM_IME_PURPOSE_DATE     = 10,
	LINUX_WM_IME_PURPOSE_TIME     = 11,
	LINUX_WM_IME_PURPOSE_DATETIME = 12,
	LINUX_WM_IME_PURPOSE_TERMINAL = 13,
};

/* --- Little-endian 32-bit frame length helpers --- */
static inline void linux_wm_put_le32(uint8_t dst[4], uint32_t v) {
	dst[0] = (uint8_t)(v & 0xffu);
	dst[1] = (uint8_t)((v >> 8) & 0xffu);
	dst[2] = (uint8_t)((v >> 16) & 0xffu);
	dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline uint32_t linux_wm_get_le32(const uint8_t src[4]) {
	return ((uint32_t)src[0]) |
		((uint32_t)src[1] << 8) |
		((uint32_t)src[2] << 16) |
		((uint32_t)src[3] << 24);
}

#ifdef __cplusplus
}
#endif

#endif /* LINUX_WM_PROTO_H */
