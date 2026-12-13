/**
 * LibreHaptics (Loom Engine) Non-Blocking POSIX UDP Client Library
 * File: lh_udp_client.h (ABI v1.1 + Wave 6, C99 / C11 / C++17 / C++20)
 * License: MIT
 *
 * Streams strict 64-byte little-endian LH_EventPacket datagrams (single or batched N*64B)
 * directly to LibreHaptics Player Lite (UdpEventReceiver, default 127.0.0.1:19800).
 *
 * Defensive modding guarantees:
 *  - Zero background threads
 *  - Zero heap allocations on hot path
 *  - Non-blocking UDP socket (MSG_DONTWAIT / O_NONBLOCK) so VR frame pacing is never stalled
 *  - Silent error isolation when Player Lite is closed or restarting
 *  - Safe no-op stubs on Windows / Emscripten builds
 */

#ifndef LH_UDP_CLIENT_H
#define LH_UDP_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define LH_UDP_API __attribute__((visibility("default")))
#else
#define LH_UDP_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define LH_UDP_DEFAULT_HOST      "127.0.0.1"
#define LH_UDP_DEFAULT_PORT      19800
#define LH_UDP_MAX_BATCH_PACKETS 8
#define LH_PACKET_SIZE_BYTES     64
#define LH_MAX_GAME_ID_BYTES     24

#define LH_FNV1A_OFFSET_BASIS    2166136261u
#define LH_FNV1A_PRIME           16777619u

typedef enum {
    LH_BUS_CRITICAL_IMPACT = 0,
    LH_BUS_WEAPON_RECOIL   = 1,
    LH_BUS_ENVIRONMENT     = 2,
    LH_BUS_PLAYER_VITALS   = 3,
    LH_BUS_UI_FEEDBACK     = 4
} LH_BusID;

typedef enum {
    LH_PAYLOAD_PARAMETRIC  = 0, /* Track A: Parametric wave synthesis */
    LH_PAYLOAD_PCM_STREAM  = 1, /* Track B: Direct PCM stream */
    LH_PAYLOAD_LEGACY      = 2, /* Discrete legacy trigger */
    LH_PAYLOAD_CONTROL     = 3  /* Control frame: SetActiveGame / StopByHash */
} LH_PayloadType;

typedef enum {
    LH_CONTROL_NONE            = 0,
    LH_CONTROL_NOP             = 0,
    LH_CONTROL_SET_ACTIVE_GAME = 1,
    LH_CONTROL_STOP_BY_HASH    = 2
} LH_ControlOp;

typedef enum {
    LH_ZONE_TORSO      = 0,
    LH_ZONE_HEAD       = 1,
    LH_ZONE_ARM_LEFT   = 2,
    LH_ZONE_ARM_RIGHT  = 3,
    LH_ZONE_HAND_LEFT  = 4,
    LH_ZONE_HAND_RIGHT = 5,
    LH_ZONE_FEET       = 6
} LH_ZoneHint;

typedef enum {
    LH_WAVE_SINE     = 0,
    LH_WAVE_TRIANGLE = 1,
    LH_WAVE_SQUARE   = 2,
    LH_WAVE_NOISE    = 3,
    LH_WAVE_IMPULSE  = 4
} LH_WaveShape;

typedef enum {
    LH_FLAG_NONE            = 0,
    LH_FLAG_ACTIVE_BRAKING  = 1 << 0, /* 0x0001 - 180-deg phase-inversion braking (VCM/LRA) */
    LH_FLAG_BYPASS_LIMITER  = 1 << 1, /* 0x0002 - Bypass mixer ducking (critical impact) */
    LH_FLAG_PENETRATION     = 1 << 2, /* 0x0004 - C.2 Penetration / ballistic exit trajectory */
    LH_FLAG_HEADSHOT        = 1 << 3, /* 0x0008 - Redirect to head zone */
    LH_FLAG_PREFER_EMS      = 1 << 4, /* 0x0010 - Explicit EMS preference on hybrid/EMS hardware */
    LH_FLAG_SUPPRESS_EMS    = 1 << 5, /* 0x0020 - Explicit EMS suppression (vibro/kinetic only) */
    LH_FLAG_REPLACE_BY_HASH = 1 << 6, /* 0x0040 - Replace active voice with matching hash + zone */
    LH_FLAG_STOP_BY_HASH    = 1 << 7, /* 0x0080 - Stop active and pending voices matching effect_hash */
    LH_FLAG_SUSTAINED       = 1 << 8, /* 0x0100 - Arm 100 ms SafetyWatchdog for sustained parametric voice */
    LH_FLAG_SUPPRESS_VIBRO  = 1 << 9  /* 0x0200 - Zero vibro channels on hybrid Vibro+EMS hardware */
} LH_Flags;

#pragma pack(push, 8)
/* Strict 64-byte binary ABI matching LibreHaptics.Common.ABI.LH_EventPacket */
typedef struct {
    uint64_t target_display_time_ns; /* [0x00] OpenXR display time (0 = immediate) */
    uint32_t sequence_id;            /* [0x08] Monotonic sequence counter */
    uint8_t  bus_id;                 /* [0x0C] LH_BusID */
    uint8_t  payload_type;           /* [0x0D] LH_PayloadType */
    uint8_t  zone_hint;              /* [0x0E] LH_ZoneHint */
    uint8_t  reserved_byte;          /* [0x0F] */
    uint16_t flags;                  /* [0x10] LH_Flags bitmask */
    uint16_t reserved_flags;         /* [0x12] */
    float    entry_pos[3];           /* [0x14] TCS (X: -L/+R, Y: -Waist/+Head, Z: -Back/+Front) */
    float    spread_radius;          /* [0x20] Spread radius in meters [0.01 .. 2.50] */

    union {
        /* C.1 Parametric (payload_type = 0, !(flags & LH_FLAG_PENETRATION)) */
        struct {
            float    energy;           /* [0x24] Normalized energy [0.0 .. 2.0] */
            float    attack_sharpness; /* [0x28] Transient sharpness [0.0 .. 1.0] */
            float    base_freq_hz;     /* [0x2C] Base frequency [5.0 .. 500.0 Hz] */
            float    freq_glide_hz;    /* [0x30] Frequency chirp delta [-450.0 .. +450.0 Hz] */
            float    decay_ms;         /* [0x34] Decay duration [1.0 .. 10000.0 ms] */
            uint8_t  wave_shape;       /* [0x38] LH_WaveShape */
            uint8_t  reserved[3];      /* [0x39..0x3B] */
            uint32_t effect_hash;      /* [0x3C] FNV-1a 32-bit lowercase ASCII hash for .lhfx override */
        } synth;

        /* C.2 Trajectory (payload_type = 0, flags & LH_FLAG_PENETRATION) */
        struct {
            float   exit_dir[3];       /* [0x24] Normalized exit direction vector */
            float   penetration_depth; /* [0x30] Normalized depth [0.0 .. 1.0] */
            float   exit_energy;       /* [0x34] Exit wound energy [0.0 .. 2.0] */
            uint8_t reserved[8];       /* [0x38..0x3F] Must be strictly 0 */
        } trajectory;

        /* C.3 PcmStream (payload_type = 1) */
        struct {
            uint32_t pcm_offset;       /* [0x24] */
            uint32_t sample_count;     /* [0x28] */
            uint16_t sample_rate;      /* [0x2C] */
            uint8_t  bit_depth;        /* [0x2E] */
            uint8_t  channels;         /* [0x2F] */
            uint8_t  reserved[16];     /* [0x30] */
        } pcm_stream;

        /* C.4 Control (payload_type = 3, ABI v1.1+ Wave 6) */
        struct {
            uint8_t control_op;        /* [0x24] LH_ControlOp */
            uint8_t reserved[3];       /* [0x25..0x27] */
            union {
                char game_id[LH_MAX_GAME_ID_BYTES]; /* [0x28..0x3F] SetActiveGame UTF-8 ID */
                struct {
                    uint8_t  pad[20];               /* [0x28..0x3B] */
                    uint32_t effect_hash;           /* [0x3C..0x3F] StopByHash target hash */
                } stop;
            } data;
        } control;
    } payload;
} LH_EventPacket;
#pragma pack(pop)

#if defined(__cplusplus) && __cplusplus >= 201103L
#define LH_STATIC_ASSERT(cond, name, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define LH_STATIC_ASSERT(cond, name, msg) _Static_assert(cond, msg)
#else
#define LH_STATIC_ASSERT(cond, name, msg) typedef char lh_static_assert_##name[(cond) ? 1 : -1]
#endif

LH_STATIC_ASSERT(sizeof(LH_EventPacket) == LH_PACKET_SIZE_BYTES, pkt_size, "LH_EventPacket must be exactly 64 bytes");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, sequence_id) == 0x08, off_seq, "sequence_id offset must be 0x08");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, bus_id) == 0x0C, off_bus, "bus_id offset must be 0x0C");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload_type) == 0x0D, off_ptype, "payload_type offset must be 0x0D");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, zone_hint) == 0x0E, off_zone, "zone_hint offset must be 0x0E");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, flags) == 0x10, off_flags, "flags offset must be 0x10");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, entry_pos) == 0x14, off_pos, "entry_pos offset must be 0x14");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, spread_radius) == 0x20, off_spread, "spread_radius offset must be 0x20");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.synth.energy) == 0x24, off_energy, "energy offset must be 0x24");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.synth.effect_hash) == 0x3C, off_hash, "effect_hash offset must be 0x3C");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.trajectory.exit_dir) == 0x24, off_exit_dir, "exit_dir offset must be 0x24");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.trajectory.penetration_depth) == 0x30, off_depth, "penetration_depth offset must be 0x30");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.trajectory.exit_energy) == 0x34, off_exit_e, "exit_energy offset must be 0x34");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.trajectory.reserved) == 0x38, off_traj_res, "trajectory.reserved offset must be 0x38");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.control.control_op) == 0x24, off_ctrl_op, "control_op offset must be 0x24");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.control.data.game_id) == 0x28, off_game_id, "game_id offset must be 0x28");
LH_STATIC_ASSERT(offsetof(LH_EventPacket, payload.control.data.stop.effect_hash) == 0x3C, off_stop_hash, "control stop effect_hash offset must be 0x3C");

/**
 * Computes a deterministic 32-bit FNV-1a hash (ASCII lowercase) matching
 * LibreHaptics.Loom.Lite.LhfxAssetRegistry.ComputeFnv1aHash().
 * Parity vectors: "Flashlight" -> 0xE7060113u, "Shotgun2x" -> 0x850757E7u, "" -> 0u.
 */
static inline uint32_t lh_fnv1a_hash(const char *name) {
    if (!name || !name[0]) return 0u;
    uint32_t hash = LH_FNV1A_OFFSET_BASIS;
    const unsigned char *p;
    for (p = (const unsigned char *)name; *p; ++p) {
        unsigned char c = *p;
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c + ('a' - 'A'));
        }
        hash ^= (uint32_t)c;
        hash *= LH_FNV1A_PRIME;
    }
    return hash;
}

typedef struct {
    char     host[64];
    uint16_t port;
    bool     enabled;
    bool     socket_ready;
    float    intensity_scale;
    uint64_t packets_sent;
    uint64_t send_errors;
} LH_UdpStats;

LH_UDP_API bool lh_udp_init(const char *host, uint16_t port);
LH_UDP_API bool lh_udp_configure(const char *host, uint16_t port);
LH_UDP_API void lh_udp_shutdown(void);

LH_UDP_API void lh_udp_set_enabled(bool enabled);
LH_UDP_API void lh_udp_set_intensity(float scale);

LH_UDP_API bool lh_udp_send(const LH_EventPacket *packet);
LH_UDP_API bool lh_udp_send_batch(const LH_EventPacket *packets, size_t count);
LH_UDP_API bool lh_udp_send_set_active_game(const char *game_id);
LH_UDP_API bool lh_udp_send_stop_by_hash(uint32_t effect_hash);

LH_UDP_API void lh_udp_get_stats(LH_UdpStats *out_stats);
LH_UDP_API void lh_udp_reset_stats(void);

#ifdef __cplusplus
}
#endif

/* ============================================================================
 * INLINE PACKET BUILDERS (available to all includers, C99 and C++ compatible)
 * ============================================================================ */
#ifdef __cplusplus
#include <cmath>
#include <cstring>
#define LH_ISFINITE(x) std::isfinite(x)
#define LH_SQRTF(x)    std::sqrt(x)
#else
#include <math.h>
#include <string.h>
#define LH_ISFINITE(x) isfinite(x)
#define LH_SQRTF(x)    sqrtf(x)
#endif

static inline float lh_sanitize_clamp(float v, float lo, float hi, float fallback) {
    if (!LH_ISFINITE(v)) return fallback;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline LH_EventPacket lh_make_parametric(
    uint8_t  bus_id,
    uint8_t  zone_hint,
    uint16_t flags,
    float    x,
    float    y,
    float    z,
    float    spread_radius,
    float    energy,
    float    attack_sharpness,
    float    base_freq_hz,
    float    freq_glide_hz,
    float    decay_ms,
    uint8_t  wave_shape,
    uint32_t effect_hash)
{
    LH_EventPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.bus_id = bus_id;
    pkt.payload_type = (uint8_t)LH_PAYLOAD_PARAMETRIC;
    pkt.zone_hint = zone_hint;
    pkt.flags = (uint16_t)(flags & ~(uint16_t)LH_FLAG_PENETRATION);
    pkt.entry_pos[0] = LH_ISFINITE(x) ? x : 0.0f;
    pkt.entry_pos[1] = LH_ISFINITE(y) ? y : 0.0f;
    pkt.entry_pos[2] = LH_ISFINITE(z) ? z : 1.0f;
    pkt.spread_radius = lh_sanitize_clamp(spread_radius, 0.01f, 2.50f, 0.25f);
    pkt.payload.synth.energy = lh_sanitize_clamp(energy, 0.0f, 2.0f, 0.0f);
    pkt.payload.synth.attack_sharpness = lh_sanitize_clamp(attack_sharpness, 0.0f, 1.0f, 0.5f);
    pkt.payload.synth.base_freq_hz = lh_sanitize_clamp(base_freq_hz, 5.0f, 500.0f, 120.0f);
    pkt.payload.synth.freq_glide_hz = lh_sanitize_clamp(freq_glide_hz, -450.0f, 450.0f, 0.0f);
    pkt.payload.synth.decay_ms = lh_sanitize_clamp(decay_ms, 1.0f, 10000.0f, 95.0f);
    pkt.payload.synth.wave_shape = wave_shape;
    pkt.payload.synth.effect_hash = effect_hash;
    return pkt;
}

/**
 * Builds a strict ABI v1.1 C.2 ballistic Penetration trajectory packet.
 * Normalizes exit_dir (falling back to opposite Z if zero/non-finite), clamps
 * depth to [0.05..1.0] and exit_energy to [0.10..2.0], and strictly zeroes bytes 0x38..0x3F.
 */
static inline LH_EventPacket lh_make_penetration_packet(
    float       entry_x,
    float       entry_y,
    float       entry_z,
    float       exit_dir_x,
    float       exit_dir_y,
    float       exit_dir_z,
    float       depth,
    float       exit_energy,
    float       spread_radius,
    LH_BusID    bus,
    LH_ZoneHint zone,
    uint16_t    flags)
{
    LH_EventPacket pkt;
    float sx, sy, sz;
    float dx, dy, dz, len2, inv_len;

    memset(&pkt, 0, sizeof(pkt));
    sx = LH_ISFINITE(entry_x) ? entry_x : 0.0f;
    sy = LH_ISFINITE(entry_y) ? entry_y : 0.0f;
    sz = LH_ISFINITE(entry_z) ? entry_z : 1.0f;

    if (LH_ISFINITE(exit_dir_x) && LH_ISFINITE(exit_dir_y) && LH_ISFINITE(exit_dir_z)) {
        dx = exit_dir_x;
        dy = exit_dir_y;
        dz = exit_dir_z;
        len2 = dx * dx + dy * dy + dz * dz;
    } else {
        dx = 0.0f;
        dy = 0.0f;
        dz = 0.0f;
        len2 = 0.0f;
    }

    if (len2 > 1e-6f) {
        inv_len = 1.0f / LH_SQRTF(len2);
        dx *= inv_len;
        dy *= inv_len;
        dz *= inv_len;
    } else {
        dx = 0.0f;
        dy = 0.0f;
        dz = (sz < 0.0f) ? 1.0f : -1.0f;
    }

    pkt.bus_id = (uint8_t)bus;
    pkt.payload_type = (uint8_t)LH_PAYLOAD_PARAMETRIC;
    pkt.zone_hint = (uint8_t)zone;
    pkt.flags = (uint16_t)((flags & ~(uint16_t)LH_FLAG_STOP_BY_HASH) | (uint16_t)LH_FLAG_PENETRATION);
    pkt.entry_pos[0] = sx;
    pkt.entry_pos[1] = sy;
    pkt.entry_pos[2] = sz;
    pkt.spread_radius = lh_sanitize_clamp(spread_radius, 0.01f, 2.50f, 0.16f);
    pkt.payload.trajectory.exit_dir[0] = dx;
    pkt.payload.trajectory.exit_dir[1] = dy;
    pkt.payload.trajectory.exit_dir[2] = dz;
    pkt.payload.trajectory.penetration_depth = lh_sanitize_clamp(depth, 0.05f, 1.0f, 0.75f);
    pkt.payload.trajectory.exit_energy = lh_sanitize_clamp(exit_energy, 0.10f, 2.0f, 0.75f);
    /* payload.trajectory.reserved[0..7] (bytes 0x38..0x3F) remain strictly 0 */
    return pkt;
}

static inline LH_EventPacket lh_make_set_active_game(const char *game_id) {
    LH_EventPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.payload_type = (uint8_t)LH_PAYLOAD_CONTROL;
    pkt.payload.control.control_op = (uint8_t)LH_CONTROL_SET_ACTIVE_GAME;
    if (game_id && game_id[0]) {
        size_t len = strlen(game_id);
        if (len > LH_MAX_GAME_ID_BYTES) len = LH_MAX_GAME_ID_BYTES;
        memcpy(pkt.payload.control.data.game_id, game_id, len);
    }
    return pkt;
}

static inline LH_EventPacket lh_make_stop_by_hash(uint32_t effect_hash, bool as_control) {
    LH_EventPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    if (as_control) {
        pkt.payload_type = (uint8_t)LH_PAYLOAD_CONTROL;
        pkt.payload.control.control_op = (uint8_t)LH_CONTROL_STOP_BY_HASH;
        pkt.payload.control.data.stop.effect_hash = effect_hash;
    } else {
        pkt.payload_type = (uint8_t)LH_PAYLOAD_PARAMETRIC;
        pkt.flags = (uint16_t)LH_FLAG_STOP_BY_HASH;
        pkt.payload.synth.effect_hash = effect_hash;
    }
    return pkt;
}

#endif /* LH_UDP_CLIENT_H */

/* ============================================================================
 * IMPLEMENTATION (#define LH_UDP_IMPLEMENTATION in one translation unit)
 * ============================================================================ */
#ifdef LH_UDP_IMPLEMENTATION

#include <stdio.h>

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

static int                g_lh_udp_fd         = -1;
static struct sockaddr_in g_lh_udp_addr;
static bool               g_lh_udp_addr_valid = false;
static char               g_lh_udp_host[64]   = LH_UDP_DEFAULT_HOST;
static uint16_t           g_lh_udp_port       = LH_UDP_DEFAULT_PORT;
static bool               g_lh_udp_enabled    = true;
static float              g_lh_udp_intensity  = 1.0f;
static uint32_t           g_lh_udp_seq        = 0;
static uint64_t           g_lh_udp_sent       = 0;
static uint64_t           g_lh_udp_errors     = 0;

static bool lh_udp_open_socket_if_needed(void) {
    int fd;
    int flags;
    int expected;

    if (__atomic_load_n(&g_lh_udp_fd, __ATOMIC_ACQUIRE) >= 0) {
        return true;
    }

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return false;
    }

    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    expected = -1;
    if (!__atomic_compare_exchange_n(&g_lh_udp_fd, &expected, fd, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        close(fd);
    }
    return true;
}

bool lh_udp_configure(const char *host, uint16_t port) {
    const char *safe_host = (host && host[0] != '\0') ? host : LH_UDP_DEFAULT_HOST;
    uint16_t safe_port = (port > 0) ? port : LH_UDP_DEFAULT_PORT;
    struct sockaddr_in addr;

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(safe_port);

    if (inet_pton(AF_INET, safe_host, &addr.sin_addr) != 1) {
        safe_host = LH_UDP_DEFAULT_HOST;
        (void)inet_pton(AF_INET, safe_host, &addr.sin_addr);
    }

    snprintf(g_lh_udp_host, sizeof(g_lh_udp_host), "%s", safe_host);
    g_lh_udp_port = safe_port;
    g_lh_udp_addr = addr;
    __atomic_store_n(&g_lh_udp_addr_valid, true, __ATOMIC_RELEASE);

    return lh_udp_open_socket_if_needed();
}

bool lh_udp_init(const char *host, uint16_t port) {
    return lh_udp_configure(host, port);
}

void lh_udp_shutdown(void) {
    int fd;
    __atomic_store_n(&g_lh_udp_addr_valid, false, __ATOMIC_RELEASE);
    fd = __atomic_exchange_n(&g_lh_udp_fd, -1, __ATOMIC_ACQ_REL);
    if (fd >= 0) {
        close(fd);
    }
}

void lh_udp_set_enabled(bool enabled) {
    __atomic_store_n(&g_lh_udp_enabled, enabled, __ATOMIC_RELEASE);
}

void lh_udp_set_intensity(float scale) {
    if (!LH_ISFINITE(scale)) scale = 1.0f;
    if (scale < 0.0f) scale = 0.0f;
    if (scale > 2.0f) scale = 2.0f;
    g_lh_udp_intensity = scale;
}

static bool lh_packet_is_stop(const LH_EventPacket *pkt) {
    if (pkt->payload_type == (uint8_t)LH_PAYLOAD_CONTROL &&
        pkt->payload.control.control_op == (uint8_t)LH_CONTROL_STOP_BY_HASH) {
        return true;
    }
    return (pkt->flags & (uint16_t)LH_FLAG_STOP_BY_HASH) != 0u;
}

bool lh_udp_send_batch(const LH_EventPacket *packets, size_t count) {
    bool enabled;
    float intensity;
    bool any_stop = false;
    bool any_control = false;
    size_t i;
    int fd;
    bool all_ok = true;
    bool sent_any = false;
    size_t offset = 0;

    if (!packets || count == 0) {
        return false;
    }

    enabled = __atomic_load_n(&g_lh_udp_enabled, __ATOMIC_ACQUIRE);
    intensity = g_lh_udp_intensity;

    for (i = 0; i < count; ++i) {
        if (packets[i].payload_type == (uint8_t)LH_PAYLOAD_CONTROL) any_control = true;
        if (lh_packet_is_stop(&packets[i])) any_stop = true;
    }

    if (!enabled && !any_stop) {
        return false;
    }
    if (enabled && intensity <= 0.001f && !any_control && !any_stop) {
        return false;
    }

    if (!__atomic_load_n(&g_lh_udp_addr_valid, __ATOMIC_ACQUIRE)) {
        if (!enabled) {
            return false;
        }
        if (!lh_udp_configure(g_lh_udp_host, g_lh_udp_port)) {
            __atomic_add_fetch(&g_lh_udp_errors, 1u, __ATOMIC_RELAXED);
            return false;
        }
    }

    fd = __atomic_load_n(&g_lh_udp_fd, __ATOMIC_ACQUIRE);
    if (fd < 0) {
        if (!enabled) {
            return false;
        }
        if (!lh_udp_open_socket_if_needed()) {
            __atomic_add_fetch(&g_lh_udp_errors, 1u, __ATOMIC_RELAXED);
            return false;
        }
        fd = __atomic_load_n(&g_lh_udp_fd, __ATOMIC_ACQUIRE);
        if (fd < 0) {
            __atomic_add_fetch(&g_lh_udp_errors, 1u, __ATOMIC_RELAXED);
            return false;
        }
    }

    while (offset < count) {
        LH_EventPacket wire[LH_UDP_MAX_BATCH_PACKETS];
        size_t chunk_len = 0;

        while (offset < count && chunk_len < LH_UDP_MAX_BATCH_PACKETS) {
            const LH_EventPacket *src = &packets[offset++];
            bool is_stop = lh_packet_is_stop(src);
            bool is_ctrl = (src->payload_type == (uint8_t)LH_PAYLOAD_CONTROL);
            LH_EventPacket dst;

            if (!enabled && !is_stop) {
                continue;
            }
            if (intensity <= 0.001f && !is_ctrl && !is_stop) {
                continue;
            }

            dst = *src;
            if (!is_ctrl && dst.sequence_id == 0u) {
                dst.sequence_id = __atomic_add_fetch(&g_lh_udp_seq, 1u, __ATOMIC_RELAXED);
            }
            if (dst.payload_type == (uint8_t)LH_PAYLOAD_PARAMETRIC && !is_stop) {
                if ((dst.flags & (uint16_t)LH_FLAG_PENETRATION) != 0u) {
                    /* C.2 Trajectory: scale exit_energy (0x34), never exit_dir[0] (0x24) */
                    float scaled = dst.payload.trajectory.exit_energy * intensity;
                    if (!LH_ISFINITE(scaled) || scaled < 0.0f) scaled = 0.0f;
                    if (scaled > 2.0f) scaled = 2.0f;
                    dst.payload.trajectory.exit_energy = scaled;
                } else {
                    float scaled = dst.payload.synth.energy * intensity;
                    if (!LH_ISFINITE(scaled) || scaled < 0.0f) scaled = 0.0f;
                    if (scaled > 2.0f) scaled = 2.0f;
                    dst.payload.synth.energy = scaled;
                }
            }
            wire[chunk_len++] = dst;
        }

        if (chunk_len == 0) {
            continue;
        }

        {
            const size_t nbytes = chunk_len * LH_PACKET_SIZE_BYTES;
            int send_flags = 0;
            ssize_t sent;
#ifdef MSG_DONTWAIT
            send_flags |= MSG_DONTWAIT;
#endif
            sent = sendto(
                fd,
                wire,
                nbytes,
                send_flags,
                (const struct sockaddr *)&g_lh_udp_addr,
                (socklen_t)sizeof(g_lh_udp_addr)
            );

            if (sent == (ssize_t)nbytes) {
                __atomic_add_fetch(&g_lh_udp_sent, (uint64_t)chunk_len, __ATOMIC_RELAXED);
                sent_any = true;
            } else {
                __atomic_add_fetch(&g_lh_udp_errors, 1u, __ATOMIC_RELAXED);
                all_ok = false;
            }
        }
    }

    return sent_any && all_ok;
}

bool lh_udp_send(const LH_EventPacket *packet) {
    if (!packet) return false;
    return lh_udp_send_batch(packet, 1u);
}

bool lh_udp_send_set_active_game(const char *game_id) {
    LH_EventPacket pkt = lh_make_set_active_game(game_id);
    return lh_udp_send_batch(&pkt, 1u);
}

bool lh_udp_send_stop_by_hash(uint32_t effect_hash) {
    LH_EventPacket pkt;
    if (effect_hash == 0u) return false;
    pkt = lh_make_stop_by_hash(effect_hash, true);
    return lh_udp_send_batch(&pkt, 1u);
}

void lh_udp_get_stats(LH_UdpStats *out_stats) {
    if (!out_stats) return;
    snprintf(out_stats->host, sizeof(out_stats->host), "%s", g_lh_udp_host);
    out_stats->port = g_lh_udp_port;
    out_stats->enabled = __atomic_load_n(&g_lh_udp_enabled, __ATOMIC_ACQUIRE);
    out_stats->socket_ready = (__atomic_load_n(&g_lh_udp_fd, __ATOMIC_ACQUIRE) >= 0 &&
                               __atomic_load_n(&g_lh_udp_addr_valid, __ATOMIC_ACQUIRE));
    out_stats->intensity_scale = g_lh_udp_intensity;
    out_stats->packets_sent = __atomic_load_n(&g_lh_udp_sent, __ATOMIC_RELAXED);
    out_stats->send_errors = __atomic_load_n(&g_lh_udp_errors, __ATOMIC_RELAXED);
}

void lh_udp_reset_stats(void) {
    __atomic_store_n(&g_lh_udp_sent, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lh_udp_errors, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_lh_udp_seq, 0u, __ATOMIC_RELAXED);
}

#else /* _WIN32 || __EMSCRIPTEN__ safe no-op stubs */

static char     g_lh_stub_host[64] = LH_UDP_DEFAULT_HOST;
static uint16_t g_lh_stub_port     = LH_UDP_DEFAULT_PORT;
static bool     g_lh_stub_enabled  = false;
static float    g_lh_stub_scale    = 1.0f;

bool lh_udp_configure(const char *host, uint16_t port) {
    snprintf(g_lh_stub_host, sizeof(g_lh_stub_host), "%s", (host && host[0]) ? host : LH_UDP_DEFAULT_HOST);
    g_lh_stub_port = (port > 0) ? port : LH_UDP_DEFAULT_PORT;
    return false;
}

bool lh_udp_init(const char *host, uint16_t port) {
    return lh_udp_configure(host, port);
}

void lh_udp_shutdown(void) {}

void lh_udp_set_enabled(bool enabled) {
    g_lh_stub_enabled = enabled;
}

void lh_udp_set_intensity(float scale) {
    if (!LH_ISFINITE(scale)) scale = 1.0f;
    if (scale < 0.0f) scale = 0.0f;
    if (scale > 2.0f) scale = 2.0f;
    g_lh_stub_scale = scale;
}

bool lh_udp_send(const LH_EventPacket *packet) {
    (void)packet;
    return false;
}

bool lh_udp_send_batch(const LH_EventPacket *packets, size_t count) {
    (void)packets;
    (void)count;
    return false;
}

bool lh_udp_send_set_active_game(const char *game_id) {
    (void)game_id;
    return false;
}

bool lh_udp_send_stop_by_hash(uint32_t effect_hash) {
    (void)effect_hash;
    return false;
}

void lh_udp_get_stats(LH_UdpStats *out_stats) {
    if (!out_stats) return;
    snprintf(out_stats->host, sizeof(out_stats->host), "%s", g_lh_stub_host);
    out_stats->port = g_lh_stub_port;
    out_stats->enabled = g_lh_stub_enabled;
    out_stats->socket_ready = false;
    out_stats->intensity_scale = g_lh_stub_scale;
    out_stats->packets_sent = 0u;
    out_stats->send_errors = 0u;
}

void lh_udp_reset_stats(void) {}

#endif /* !_WIN32 && !__EMSCRIPTEN__ */

#endif /* LH_UDP_IMPLEMENTATION */
