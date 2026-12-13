/**
 * LibreHaptics (Loom Engine) Spatial Telemetry & Synthesis Bridge for JKXR
 * File: VrLibreHaptics.cpp (ABI v1.1 + LHFX v1.1)
 *
 * Conforms strictly to LibreHaptics ABI v1.1 spatial & modality contract:
 *   - Transport: Non-blocking POSIX UDP 127.0.0.1:19800 (64B single or N*64B batch, max 8)
 *   - Pure normalized unit torso cylinder (ux, y, uz) without Z flattening or flank duplication
 *   - Calibrated TCS anchors: Head Y=+1.35, Feet Y=-1.25, Arms (+/-1.40, 0.35, 0.25),
 *     Hands (+/-1.80, 0.20, 0.50), Heart (-0.30, 0.65, 0.95), Shoulder (+/-0.68, 0.60, +0.92)
 *   - Explicit EMS modality bits (LH_FLAG_PREFER_EMS vs LH_FLAG_SUPPRESS_EMS) on every packet
 *   - Deterministic FNV-1a 32-bit effect_hash at byte offset 0x3C (shared across batch packets,
 *     unique per distinct sensation for clean .lhfx overrides and muting)
 *   - Zero background threads, zero heap allocations on hot path
 *   - Full 100% parity across Jedi Outcast (-DJK2_MODE) and Jedi Academy (JKA)
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#define LH_UDP_IMPLEMENTATION
#include "VrLibreHaptics.h"

#include <math.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <time.h>

#if defined(__ANDROID__) && !defined(LH_STANDALONE_TEST)
#include <android/log.h>
#endif

/* ============================================================================
 * Calibrated TCS Anchor Points (LibreHaptics ABI v1.1)
 * ============================================================================ */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const float LH_TCS_ARM_X            =  1.40f;
static const float LH_TCS_ARM_Y            =  0.35f;
static const float LH_TCS_ARM_Z            =  0.25f;
static const float LH_TCS_HAND_X           =  1.80f;
static const float LH_TCS_HAND_Y           =  0.20f;
static const float LH_TCS_HAND_Z           =  0.50f;
static const float LH_TCS_SHOULDER_X       =  0.68f;
static const float LH_TCS_SHOULDER_Y       =  0.60f;
static const float LH_TCS_SHOULDER_FRONT_Z =  0.92f;
static const float LH_TCS_SHOULDER_BACK_Z  = -0.92f;
static const float LH_TCS_HEAD_Y           =  1.35f;
static const float LH_TCS_FEET_Y           = -1.25f;
static const float LH_TCS_HEART_X          = -0.30f;
static const float LH_TCS_HEART_Y          =  0.65f;
static const float LH_TCS_HEART_Z          =  0.95f;

/* Unit horizontal cylinder diagonal for Ghoul2 chest/back left/right bones */
static const float LH_CYL_DIAG_X           =  0.62f;
static const float LH_CYL_DIAG_Z           =  0.7846f; /* sqrt(1 - 0.62^2) */

/* OpenJK DAMAGE_RADIUS flag (identical in JKA & JKO g_local.h) */
static const int   LH_OPENJK_DAMAGE_RADIUS = 0x00000001;

/* ============================================================================
 * Runtime State (main thread only, zero background threads, rate-limited)
 * ============================================================================ */

typedef struct {
    bool             initialized;
    LH_JKXR_PrintfFn printf_cb;

    /* Synced cvar flags */
    bool     heartbeat_enabled;
    bool     force_fx_enabled;
    bool     saber_fx_enabled;
    bool     footsteps_enabled;
    bool     debug_logging;
    char     synced_host[64];
    int      synced_port;

    /* Frame-tracked player state */
    int      last_health;
    int      last_shield;
    int      last_force_power;
    bool     was_dead;
    bool     was_stabilised;
    bool     saber_state_valid;
    bool     last_saber0_active;
    bool     last_saber1_active;
    bool     last_saber_in_flight;

    /* Deduplication & per-subsystem monotonic rate-limiters */
    uint64_t last_gdamage_ms;
    uint64_t last_explosion_dmg_ms;
    uint64_t last_fall_dmg_ms;

    uint64_t last_saber_swing_ms;
    uint64_t last_saber_clash_ms;
    uint64_t last_saber_lock_ms;
    uint64_t last_saber_deflect_ms;
    uint64_t last_saber_hit_ms;
    uint64_t last_saber_scrape_ms;
    uint64_t last_saber_ignite_ms;

    uint64_t last_weapon_charge_ms;

    uint64_t last_force_lightning_ms;
    uint64_t last_force_grip_ms;
    uint64_t last_force_drain_ms;
    uint64_t last_force_heal_ms;
    uint64_t last_force_absorb_hit_ms;
    uint64_t last_force_protect_hit_ms;

    uint64_t last_explosion_ms;
    uint64_t last_shake_ms;
    uint64_t last_landing_ms;
    uint64_t last_water_ms;
    uint64_t last_step_ms;

    /* Independent pickup debounce timers (never suppress one category due to another) */
    uint64_t last_pickup_health_ms;
    uint64_t last_pickup_shield_ms;
    uint64_t last_pickup_ammo_ms;
    uint64_t last_pickup_weapon_ms;
    uint64_t last_pickup_item_ms;

    uint64_t last_switch_ms;
    uint64_t last_use_ms;
    uint64_t last_selector_ms;
    uint64_t last_scope_ms;
    uint64_t last_station_ms;

    /* Lub-dub heartbeat state */
    uint64_t last_heartbeat_ms;
    uint64_t next_heartbeat_dub_ms;
    float    pending_dub_energy;

    /* Anti-Tetanus EMS pacing & Wave 6 sustained loop mask */
    uint64_t last_saber_clash_ems_ms;
    uint64_t last_saber_lock_ems_ms;
    uint64_t last_force_lightning_ems_ms;
    uint64_t last_force_grip_ems_ms;
    uint32_t active_sustained_mask;
    uint64_t sustained_last_tick_ms[4];
} LH_JKXR_RuntimeState;

enum {
    LH_JKXR_SUST_SABER_CLASH     = 1u << 0,
    LH_JKXR_SUST_SABER_LOCK      = 1u << 1,
    LH_JKXR_SUST_FORCE_LIGHTNING = 1u << 2,
    LH_JKXR_SUST_FORCE_GRIP      = 1u << 3
};

static const uint64_t LH_JKXR_EMS_PULSE_MIN_INTERVAL_MS = 285ULL;

static LH_JKXR_RuntimeState g_lh;

#ifdef LH_STANDALONE_TEST
static uint64_t g_lh_test_now_ms = 0ULL;
void LH_JKXR_SetTestNowMs(uint64_t now_ms) {
    g_lh_test_now_ms = now_ms;
}
#endif

/* ============================================================================
 * Utility Helpers
 * ============================================================================ */

static inline float lh_clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline bool lh_vec3_finite(const float v[3]) {
    return (v != NULL) && isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

static inline bool lh_vec3_nonzero(const float v[3]) {
    if (!lh_vec3_finite(v)) return false;
    return (v[0] * v[0] + v[1] * v[1] + v[2] * v[2]) > 0.0001f;
}

static uint64_t lh_now_ms(void) {
#ifdef LH_STANDALONE_TEST
    if (g_lh_test_now_ms != 0ULL) {
        return g_lh_test_now_ms;
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int lh_strcasecmp(const char *a, const char *b) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static void lh_printf(const char *fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (g_lh.printf_cb) {
        g_lh.printf_cb(buf);
    }
#if defined(__ANDROID__) && !defined(LH_STANDALONE_TEST)
    else {
        __android_log_print(ANDROID_LOG_INFO, "JKXR_LH", "%s", buf);
    }
#endif
}

static LH_EventPacket lh_make_packet(
    uint8_t bus_id,
    uint8_t zone_hint,
    uint16_t flags,
    float x, float y, float z,
    float spread,
    float energy,
    float sharpness,
    float base_freq_hz,
    float freq_glide_hz,
    float decay_ms,
    uint8_t wave_shape
) {
    LH_EventPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.target_display_time_ns = 0;
    pkt.sequence_id            = 0;
    pkt.bus_id                 = bus_id;
    pkt.payload_type           = (uint8_t)LH_PAYLOAD_PARAMETRIC;
    pkt.zone_hint              = zone_hint;
    pkt.flags                  = flags;
    pkt.entry_pos[0]           = lh_clampf(x, -2.0f, 2.0f);
    pkt.entry_pos[1]           = lh_clampf(y, -2.0f, 2.0f);
    pkt.entry_pos[2]           = lh_clampf(z, -2.0f, 2.0f);
    pkt.spread_radius          = lh_clampf(spread, 0.01f, 2.50f);

    pkt.payload.synth.energy           = lh_clampf(energy, 0.0f, 2.0f);
    pkt.payload.synth.attack_sharpness = lh_clampf(sharpness, 0.0f, 1.0f);
    pkt.payload.synth.base_freq_hz     = lh_clampf(base_freq_hz, 5.0f, 500.0f);
    pkt.payload.synth.freq_glide_hz    = lh_clampf(freq_glide_hz, -450.0f, 450.0f);
    pkt.payload.synth.decay_ms         = lh_clampf(decay_ms, 10.0f, 2000.0f);
    pkt.payload.synth.wave_shape       = wave_shape;
    pkt.payload.synth.effect_hash      = 0u;
    return pkt;
}

static void lh_log_debug(const char *tag, const LH_EventPacket *pkt) {
    if (!g_lh.debug_logging || !pkt) return;
    lh_printf(
        "[LH] %s hash=0x%08X bus=%u zone=%u flags=0x%04X pos=(%.2f,%.2f,%.2f) spread=%.2f E=%.2f sharp=%.2f f=%.0fHz d=%.0fms\n",
        tag ? tag : "(null)",
        (unsigned)pkt->payload.synth.effect_hash,
        (unsigned)pkt->bus_id,
        (unsigned)pkt->zone_hint,
        (unsigned)pkt->flags,
        pkt->entry_pos[0], pkt->entry_pos[1], pkt->entry_pos[2],
        pkt->spread_radius,
        pkt->payload.synth.energy,
        pkt->payload.synth.attack_sharpness,
        pkt->payload.synth.base_freq_hz,
        pkt->payload.synth.decay_ms
    );
}

static bool lh_emit_one(const char *tag, const LH_EventPacket *pkt) {
    if (!pkt) return false;
    LH_EventPacket stamped = *pkt;
    if (stamped.payload_type == (uint8_t)LH_PAYLOAD_PARAMETRIC &&
        (stamped.flags & (uint16_t)LH_FLAG_PENETRATION) == 0u &&
        stamped.payload.synth.effect_hash == 0u &&
        tag && tag[0]) {
        stamped.payload.synth.effect_hash = lh_fnv1a_hash(tag);
    }
    lh_log_debug(tag, &stamped);
    return lh_udp_send(&stamped);
}

static bool lh_emit_batch(const char *tag, const LH_EventPacket *pkts, size_t count) {
    if (!pkts || count == 0) return false;
    uint32_t tag_hash = (tag && tag[0]) ? lh_fnv1a_hash(tag) : 0u;
    if (tag_hash == 0u) {
        lh_log_debug(tag, &pkts[0]);
        return lh_udp_send_batch(pkts, count);
    }

    bool all_ok = true;
    size_t offset = 0;
    while (offset < count) {
        size_t chunk = count - offset;
        if (chunk > LH_UDP_MAX_BATCH_PACKETS) {
            chunk = LH_UDP_MAX_BATCH_PACKETS;
        }
        LH_EventPacket stamped[LH_UDP_MAX_BATCH_PACKETS];
        for (size_t i = 0; i < chunk; ++i) {
            stamped[i] = pkts[offset + i];
            if (stamped[i].payload_type == (uint8_t)LH_PAYLOAD_PARAMETRIC &&
                (stamped[i].flags & (uint16_t)LH_FLAG_PENETRATION) == 0u &&
                stamped[i].payload.synth.effect_hash == 0u) {
                stamped[i].payload.synth.effect_hash = tag_hash;
            }
        }
        if (offset == 0) {
            lh_log_debug(tag, &stamped[0]);
        }
        if (!lh_udp_send_batch(stamped, chunk)) {
            all_ok = false;
        }
        offset += chunk;
    }
    return all_ok;
}

static const char *const k_jkxr_sustained_tags[4] = {
    "SaberClash",
    "SaberLock",
    "ForceLightning",
    "ForceGrip"
};

static void lh_mark_sustained_active(uint32_t bit, uint64_t now_ms) {
    g_lh.active_sustained_mask |= bit;
    for (int i = 0; i < 4; ++i) {
        if ((bit & (1u << i)) != 0u) {
            g_lh.sustained_last_tick_ms[i] = now_ms;
        }
    }
}

static bool lh_stop_sustained_mask(uint32_t stop_mask) {
    uint32_t to_stop = g_lh.active_sustained_mask & stop_mask;
    if (to_stop == 0u) {
        return false;
    }

    LH_EventPacket stops[4];
    size_t count = 0;
    for (int i = 0; i < 4; ++i) {
        uint32_t bit = (1u << i);
        if ((to_stop & bit) != 0u) {
            stops[count++] = lh_make_stop_by_hash(lh_fnv1a_hash(k_jkxr_sustained_tags[i]), true);
            g_lh.sustained_last_tick_ms[i] = 0ULL;
        }
    }
    g_lh.active_sustained_mask &= ~to_stop;
    return (count > 0) ? lh_udp_send_batch(stops, count) : false;
}

bool LH_JKXR_StopAllSustained(void) {
    return lh_stop_sustained_mask(0x0Fu);
}

uint32_t LH_JKXR_GetActiveSustainedMask(void) {
    return g_lh.active_sustained_mask;
}

float LH_JKXR_ComputeFallbackRelativeYaw(float raw_front, float raw_left) {
    if (!isfinite(raw_front) || !isfinite(raw_left)) {
        return 0.0f;
    }
    if ((raw_front * raw_front + raw_left * raw_left) <= 1e-6f) {
        return 0.0f;
    }
    return atan2f(raw_left, raw_front) * (float)(180.0 / M_PI);
}

static bool lh_hand_is_right(LH_JKXR_HandSel hand, bool right_handed) {
    if (hand == LH_JKXR_HAND_OFFHAND) {
        return !right_handed;
    }
    return right_handed;
}

/* ============================================================================
 * Lifecycle, Config & Status
 * ============================================================================ */

void LH_JKXR_ResetState(void) {
    (void)LH_JKXR_StopAllSustained();

    bool was_init        = g_lh.initialized;
    LH_JKXR_PrintfFn cb  = g_lh.printf_cb;
    bool hb              = g_lh.heartbeat_enabled;
    bool force_fx        = g_lh.force_fx_enabled;
    bool saber_fx        = g_lh.saber_fx_enabled;
    bool steps           = g_lh.footsteps_enabled;
    bool dbg             = g_lh.debug_logging;
    char host_copy[64];
    snprintf(host_copy, sizeof(host_copy), "%s", g_lh.synced_host);
    int  port_copy       = g_lh.synced_port;

    memset(&g_lh, 0, sizeof(g_lh));
    g_lh.initialized       = was_init;
    g_lh.printf_cb         = cb;
    g_lh.heartbeat_enabled = was_init ? hb : true;
    g_lh.force_fx_enabled  = was_init ? force_fx : true;
    g_lh.saber_fx_enabled  = was_init ? saber_fx : true;
    g_lh.footsteps_enabled = was_init ? steps : false;
    g_lh.debug_logging     = was_init ? dbg : false;
    snprintf(g_lh.synced_host, sizeof(g_lh.synced_host), "%s", host_copy);
    g_lh.synced_port       = port_copy;
    g_lh.last_health       = 100;
    g_lh.last_shield       = 0;
    g_lh.last_force_power  = 100;
}

void LH_JKXR_Init(void) {
    if (g_lh.initialized) return;

    memset(&g_lh, 0, sizeof(g_lh));
    g_lh.initialized       = true;
    g_lh.heartbeat_enabled = true;
    g_lh.force_fx_enabled  = true;
    g_lh.saber_fx_enabled  = true;
    g_lh.footsteps_enabled = false;
    g_lh.debug_logging     = false;
    g_lh.last_health       = 100;
    g_lh.last_force_power  = 100;

    if (lh_udp_init(LH_UDP_DEFAULT_HOST, LH_UDP_DEFAULT_PORT)) {
        snprintf(g_lh.synced_host, sizeof(g_lh.synced_host), "%s", LH_UDP_DEFAULT_HOST);
        g_lh.synced_port = LH_UDP_DEFAULT_PORT;
        (void)lh_udp_send_set_active_game("standalone-JKXR");
    }

#ifdef JK2_MODE
    lh_printf("[LibreHaptics] Initialized JKXR (Jedi Outcast / JK2) UDP bridge -> %s:%d\n",
              g_lh.synced_host[0] ? g_lh.synced_host : LH_UDP_DEFAULT_HOST,
              g_lh.synced_port > 0 ? g_lh.synced_port : LH_UDP_DEFAULT_PORT);
#else
    lh_printf("[LibreHaptics] Initialized JKXR (Jedi Academy / JKA) UDP bridge -> %s:%d\n",
              g_lh.synced_host[0] ? g_lh.synced_host : LH_UDP_DEFAULT_HOST,
              g_lh.synced_port > 0 ? g_lh.synced_port : LH_UDP_DEFAULT_PORT);
#endif
}

void LH_JKXR_Shutdown(void) {
    if (!g_lh.initialized) return;
    (void)LH_JKXR_StopAllSustained();
    g_lh.initialized = false;
    lh_udp_shutdown();
}

void LH_JKXR_SetPrintfCallback(LH_JKXR_PrintfFn fn) {
    g_lh.printf_cb = fn;
}

void LH_JKXR_SyncConfig(const LH_JKXR_Config *cfg) {
    if (!cfg) return;
    if (!g_lh.initialized) {
        LH_JKXR_Init();
    }

    lh_udp_set_enabled(cfg->enable);
    lh_udp_set_intensity(cfg->intensity);
    g_lh.heartbeat_enabled = cfg->heartbeat;
    g_lh.force_fx_enabled  = cfg->force_fx;
    g_lh.saber_fx_enabled  = cfg->saber_fx;
    g_lh.footsteps_enabled = cfg->footsteps;
    g_lh.debug_logging     = cfg->debug;

    const char *want_host = (cfg->host && cfg->host[0] != '\0') ? cfg->host : LH_UDP_DEFAULT_HOST;
    int want_port = (cfg->port > 0 && cfg->port <= 65535) ? cfg->port : LH_UDP_DEFAULT_PORT;

    if (want_port != g_lh.synced_port || strcmp(want_host, g_lh.synced_host) != 0) {
        if (lh_udp_configure(want_host, (uint16_t)want_port)) {
            snprintf(g_lh.synced_host, sizeof(g_lh.synced_host), "%s", want_host);
            g_lh.synced_port = want_port;
            if (cfg->enable) {
                (void)lh_udp_send_set_active_game("standalone-JKXR");
            }
        }
    }
}

void LH_JKXR_PrintStatus(
    bool right_handed,
    bool dual_sabers,
    bool weapon_stabilised,
    int health,
    int shield,
    int force_power
) {
    LH_UdpStats st;
    memset(&st, 0, sizeof(st));
    lh_udp_get_stats(&st);

#ifdef JK2_MODE
    const char *game_label = "Jedi Outcast (JK2)";
#else
    const char *game_label = "Jedi Academy (JKA)";
#endif

    lh_printf(
        "=== LibreHaptics JKXR Status (%s, ABI v1.1 / LHFX v1.1) ===\n"
        "  Enabled: %s | Socket: %s | Endpoint: %s:%u\n"
        "  Intensity: %.2f | Heartbeat: %s | ForceFX: %s | SaberFX: %s | Footsteps: %s\n"
        "  TX Packets: %llu | Send Errors: %llu\n"
        "  VR Hand: %s | DualSabers: %s | 2H Stabilised: %s | HP=%d Shield=%d Force=%d\n",
        game_label,
        st.enabled ? "ON" : "OFF",
        st.socket_ready ? "READY" : "UNINITIALIZED",
        st.host, (unsigned)st.port,
        st.intensity_scale,
        g_lh.heartbeat_enabled ? "ON" : "OFF",
        g_lh.force_fx_enabled ? "ON" : "OFF",
        g_lh.saber_fx_enabled ? "ON" : "OFF",
        g_lh.footsteps_enabled ? "ON" : "OFF",
        (unsigned long long)st.packets_sent,
        (unsigned long long)st.send_errors,
        right_handed ? "Right" : "Left",
        dual_sabers ? "YES" : "NO",
        weapon_stabilised ? "YES" : "NO",
        health, shield, force_power
    );
}

/* ============================================================================
 * Spatial Projection: OpenJK idTech 3 (+Z Up, +X Fwd, +Y Left) -> Pure TCS
 * ============================================================================ */

LH_JKXR_TcsHitPoint LH_JKXR_ProjectWorldDelta(
    float dx,
    float dy,
    float dz,
    float torso_yaw_deg,
    bool has_exact_height
) {
    LH_JKXR_TcsHitPoint out;
    memset(&out, 0, sizeof(out));

    if (!isfinite(dx) || !isfinite(dy) || !isfinite(dz) || !isfinite(torso_yaw_deg)) {
        out.x = 0.0f;
        out.y = 0.15f;
        out.z = 1.0f;
        out.zone_hint = (uint8_t)LH_ZONE_TORSO;
        out.is_headshot = false;
        return out;
    }

    float yaw_rad = torso_yaw_deg * (float)(M_PI / 180.0);
    float cos_y   = cosf(yaw_rad);
    float sin_y   = sinf(yaw_rad);

    /* OpenJK right-handed basis (+Z up, yaw=0 -> forward=+X, left=+Y, right=-Y):
     *   forward = ( cosYaw,  sinYaw, 0)
     *   right   = ( sinYaw, -cosYaw, 0)
     */
    float local_forward = dx * cos_y + dy * sin_y;
    float local_right   = dx * sin_y - dy * cos_y;
    float horiz_len     = sqrtf(local_right * local_right + local_forward * local_forward);

    float ux = 0.0f;
    float uz = 1.0f;
    if (horiz_len > 0.01f) {
        ux = local_right / horiz_len;
        uz = local_forward / horiz_len;
    }

    float tcs_y   = 0.15f;
    uint8_t zone  = (uint8_t)LH_ZONE_TORSO;
    bool headshot = false;

    /* OpenJK standing player: feet at origin.z-24, chest ~origin.z+10, eye ~origin.z+24 */
    if (has_exact_height && horiz_len < 120.0f) {
        if (dz > 13.0f) {
            tcs_y    = LH_TCS_HEAD_Y;
            zone     = (uint8_t)LH_ZONE_HEAD;
            headshot = true;
        } else if (dz < -20.0f) {
            tcs_y = LH_TCS_FEET_Y;
            zone  = (uint8_t)LH_ZONE_FEET;
        } else {
            tcs_y = lh_clampf(dz / 16.0f, -0.82f, 0.82f);
        }
    } else {
        float total_dist = sqrtf(horiz_len * horiz_len + dz * dz);
        if (total_dist > 0.01f) {
            float sin_elev = dz / total_dist;
            if (sin_elev > 0.72f) {
                tcs_y    = LH_TCS_HEAD_Y;
                zone     = (uint8_t)LH_ZONE_HEAD;
                headshot = true;
            } else if (sin_elev < -0.72f) {
                tcs_y = LH_TCS_FEET_Y;
                zone  = (uint8_t)LH_ZONE_FEET;
            } else {
                tcs_y = lh_clampf(sin_elev * 1.15f, -0.80f, 0.80f);
            }
        }
    }

    /* Pure normalized unit torso cylinder (ux, y, uz) — no Z flattening, no side duplication */
    float tcs_x = lh_clampf(ux, -1.0f, 1.0f);
    float tcs_z = lh_clampf(uz, -1.0f, 1.0f);

    if (zone == (uint8_t)LH_ZONE_HEAD) {
        tcs_x = lh_clampf(ux * 0.35f, -0.40f, 0.40f);
        tcs_z = lh_clampf(uz * 0.80f, -0.80f, 0.80f);
    } else if (zone == (uint8_t)LH_ZONE_FEET) {
        tcs_x = lh_clampf(ux * 0.30f, -0.35f, 0.35f);
        tcs_z = lh_clampf(uz * 0.40f, -0.45f, 0.45f);
    }

    out.x           = tcs_x;
    out.y           = tcs_y;
    out.z           = tcs_z;
    out.zone_hint   = zone;
    out.is_headshot = headshot;
    return out;
}

/* ============================================================================
 * Enum Classification Mappers (JKA vs JK2_MODE Parity)
 * ============================================================================ */

LH_JKXR_DamageKind LH_JKXR_ClassifyMod(int openjk_mod, int dflags) {
    bool is_radius = ((dflags & LH_OPENJK_DAMAGE_RADIUS) != 0);

    switch (openjk_mod) {
        case LH_MOD_SABER:
            return LH_JKXR_DMG_SABER;

        case LH_MOD_DISRUPTOR:
        case LH_MOD_SNIPER:
            return LH_JKXR_DMG_DISRUPTOR;

        case LH_MOD_BRYAR:
        case LH_MOD_BRYAR_ALT:
        case LH_MOD_BLASTER:
        case LH_MOD_BLASTER_ALT:
        case LH_MOD_BOWCASTER:
        case LH_MOD_BOWCASTER_ALT:
        case LH_MOD_REPEATER:
        case LH_MOD_FLECHETTE:
        case LH_MOD_SEEKER:
        case LH_MOD_EMPLACED:
        case LH_MOD_ENERGY:
            return LH_JKXR_DMG_BLASTER;

        case LH_MOD_DEMP2:
        case LH_MOD_DEMP2_ALT:
        case LH_MOD_ELECTROCUTE:
#ifndef JK2_MODE
        case LH_MOD_FORCE_LIGHTNING:
#endif
            return LH_JKXR_DMG_SHOCK;

        case LH_MOD_FORCE_GRIP:
            return LH_JKXR_DMG_FORCE_GRIP;

#ifndef JK2_MODE
        case LH_MOD_FORCE_DRAIN:
            return LH_JKXR_DMG_FORCE_DRAIN;
#endif

        case LH_MOD_ROCKET:
        case LH_MOD_ROCKET_ALT:
        case LH_MOD_THERMAL:
        case LH_MOD_THERMAL_ALT:
        case LH_MOD_DETPACK:
        case LH_MOD_LASERTRIP:
        case LH_MOD_LASERTRIP_ALT:
        case LH_MOD_REPEATER_ALT:
        case LH_MOD_FLECHETTE_ALT:
        case LH_MOD_EXPLOSIVE:
        case LH_MOD_EXPLOSIVE_SPLASH:
        case LH_MOD_ENERGY_SPLASH:
#ifndef JK2_MODE
        case LH_MOD_CONC:
        case LH_MOD_CONC_ALT:
#endif
            return LH_JKXR_DMG_EXPLOSION;

        case LH_MOD_MELEE:
        case LH_MOD_KNOCKOUT:
        case LH_MOD_IMPACT:
            return LH_JKXR_DMG_MELEE;

        case LH_MOD_FALLING:
            return LH_JKXR_DMG_FALL;

        case LH_MOD_WATER:
            return LH_JKXR_DMG_DROWN;

#ifndef JK2_MODE
        case LH_MOD_GAS:
            return LH_JKXR_DMG_GAS;
#endif

        case LH_MOD_LAVA:
        case LH_MOD_SLIME:
        case LH_MOD_TRIGGER_HURT:
            return LH_JKXR_DMG_BURN;

        case LH_MOD_CRUSH:
            return LH_JKXR_DMG_CRUSH;

        default:
            return is_radius ? LH_JKXR_DMG_EXPLOSION : LH_JKXR_DMG_BLASTER;
    }
}

LH_JKXR_WeaponId LH_JKXR_MapOpenJkWeapon(int openjk_weapon) {
#ifdef JK2_MODE
    /* Matches OpenJK/codeJK2/game/weapons.h */
    switch (openjk_weapon) {
        case 1:  return LH_JKXR_WEAP_SABER;           /* WP_SABER */
        case 2:  return LH_JKXR_WEAP_BRYAR_PISTOL;    /* WP_BRYAR_PISTOL */
        case 3:  return LH_JKXR_WEAP_E11_BLASTER;     /* WP_BLASTER */
        case 4:  return LH_JKXR_WEAP_DISRUPTOR;       /* WP_DISRUPTOR */
        case 5:  return LH_JKXR_WEAP_BOWCASTER;       /* WP_BOWCASTER */
        case 6:  return LH_JKXR_WEAP_HEAVY_REPEATER;  /* WP_REPEATER */
        case 7:  return LH_JKXR_WEAP_DEMP2;           /* WP_DEMP2 */
        case 8:  return LH_JKXR_WEAP_FLECHETTE;       /* WP_FLECHETTE */
        case 9:  return LH_JKXR_WEAP_ROCKET_LAUNCHER; /* WP_ROCKET_LAUNCHER */
        case 10: return LH_JKXR_WEAP_THERMAL;         /* WP_THERMAL */
        case 11: return LH_JKXR_WEAP_TRIP_MINE;       /* WP_TRIP_MINE */
        case 12: return LH_JKXR_WEAP_DET_PACK;        /* WP_DET_PACK */
        case 13: return LH_JKXR_WEAP_STUN_BATON;      /* WP_STUN_BATON */
        case 14: return LH_JKXR_WEAP_MELEE;           /* WP_MELEE */
        case 15: return LH_JKXR_WEAP_EMPLACED_GUN;    /* WP_EMPLACED_GUN */
        case 18: /* WP_ATST_MAIN */
        case 19: /* WP_ATST_SIDE */
        case 20: /* WP_TIE_FIGHTER */
        case 21: /* WP_RAPID_FIRE_CONC */
            return LH_JKXR_WEAP_VEHICLE;
        case 22: return LH_JKXR_WEAP_BRYAR_PISTOL;    /* WP_BLASTER_PISTOL */
        default: return LH_JKXR_WEAP_NONE;
    }
#else
    /* Matches OpenJK/code/game/weapons.h */
    switch (openjk_weapon) {
        case 1:  return LH_JKXR_WEAP_SABER;           /* WP_SABER */
        case 2:  return LH_JKXR_WEAP_BRYAR_PISTOL;    /* WP_BLASTER_PISTOL */
        case 3:  return LH_JKXR_WEAP_E11_BLASTER;     /* WP_BLASTER */
        case 4:  return LH_JKXR_WEAP_DISRUPTOR;       /* WP_DISRUPTOR */
        case 5:  return LH_JKXR_WEAP_BOWCASTER;       /* WP_BOWCASTER */
        case 6:  return LH_JKXR_WEAP_HEAVY_REPEATER;  /* WP_REPEATER */
        case 7:  return LH_JKXR_WEAP_DEMP2;           /* WP_DEMP2 */
        case 8:  return LH_JKXR_WEAP_FLECHETTE;       /* WP_FLECHETTE */
        case 9:  return LH_JKXR_WEAP_ROCKET_LAUNCHER; /* WP_ROCKET_LAUNCHER */
        case 10: return LH_JKXR_WEAP_THERMAL;         /* WP_THERMAL */
        case 11: return LH_JKXR_WEAP_TRIP_MINE;       /* WP_TRIP_MINE */
        case 12: return LH_JKXR_WEAP_DET_PACK;        /* WP_DET_PACK */
        case 13: return LH_JKXR_WEAP_CONCUSSION;      /* WP_CONCUSSION */
        case 14: return LH_JKXR_WEAP_MELEE;           /* WP_MELEE */
        case 15: /* WP_ATST_MAIN */
        case 16: /* WP_ATST_SIDE */
            return LH_JKXR_WEAP_VEHICLE;
        case 17: return LH_JKXR_WEAP_STUN_BATON;      /* WP_STUN_BATON */
        case 18: return LH_JKXR_WEAP_BRYAR_PISTOL;    /* WP_BRYAR_PISTOL */
        case 19: return LH_JKXR_WEAP_EMPLACED_GUN;    /* WP_EMPLACED_GUN */
        case 22: /* WP_TIE_FIGHTER */
        case 23: /* WP_RAPID_FIRE_CONC */
            return LH_JKXR_WEAP_VEHICLE;
        case 27: return LH_JKXR_WEAP_E11_BLASTER;     /* WP_TUSKEN_RIFLE */
        default: return LH_JKXR_WEAP_NONE;
    }
#endif
}

LH_JKXR_ForcePowerId LH_JKXR_MapOpenJkForcePower(int openjk_force_power) {
    /* Matches OpenJK/code/qcommon/q_shared.h forcePowers_t */
    switch (openjk_force_power) {
        case 0:  return LH_JKXR_FORCE_HEAL;       /* FP_HEAL */
        case 1:  return LH_JKXR_FORCE_JUMP;       /* FP_LEVITATION */
        case 2:  return LH_JKXR_FORCE_SPEED;      /* FP_SPEED */
        case 3:  return LH_JKXR_FORCE_PUSH;       /* FP_PUSH */
        case 4:  return LH_JKXR_FORCE_PULL;       /* FP_PULL */
        case 5:  return LH_JKXR_FORCE_MIND_TRICK; /* FP_TELEPATHY */
        case 6:  return LH_JKXR_FORCE_GRIP;       /* FP_GRIP */
        case 7:  return LH_JKXR_FORCE_LIGHTNING;  /* FP_LIGHTNING */
#ifndef JK2_MODE
        case 11: return LH_JKXR_FORCE_RAGE;       /* FP_RAGE */
        case 12: return LH_JKXR_FORCE_PROTECT;    /* FP_PROTECT */
        case 13: return LH_JKXR_FORCE_ABSORB;     /* FP_ABSORB */
        case 14: return LH_JKXR_FORCE_DRAIN;      /* FP_DRAIN */
        case 15: return LH_JKXR_FORCE_SENSE;      /* FP_SEE */
#endif
        default: return LH_JKXR_FORCE_NONE;
    }
}

/* ============================================================================
 * 1. Directional 3D Damage + Ghoul2 Anatomy + ShieldBreak (LH_BUS_CRITICAL_IMPACT)
 * ============================================================================ */

bool LH_JKXR_ProcessDamage(
    const float player_origin[3],
    float player_yaw_deg,
    int view_height,
    const float dir[3],
    const float point[3],
    const float attacker_origin[3],
    int health_dmg,
    int armor_save,
    int armor_remaining,
    int dflags,
    int openjk_mod,
    int hit_loc
) {
    if (health_dmg < 0) health_dmg = 0;
    if (armor_save < 0) armor_save = 0;
    int total_dmg = health_dmg + armor_save;
    if (total_dmg <= 0) {
        return false;
    }

    uint64_t now = lh_now_ms();
    g_lh.last_gdamage_ms = now;

    LH_JKXR_DamageKind kind = LH_JKXR_ClassifyMod(openjk_mod, dflags);

    float chest_pos[3] = { 0.0f, 0.0f, 0.0f };
    bool have_chest = false;
    if (lh_vec3_finite(player_origin)) {
        chest_pos[0] = player_origin[0];
        chest_pos[1] = player_origin[1];
        chest_pos[2] = player_origin[2] + ((view_height > 0) ? ((float)view_height * 0.38f) : 10.0f);
        have_chest = true;
    }

    LH_JKXR_TcsHitPoint hit;
    hit.x = 0.0f;
    hit.y = 0.20f;
    hit.z = 1.0f;
    hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
    hit.is_headshot = false;

    bool have_dir = lh_vec3_nonzero(dir);
    bool have_pt  = lh_vec3_nonzero(point) && have_chest;
    bool have_atk = lh_vec3_nonzero(attacker_origin) && have_chest;

    /* Prefer incoming flight vector (-dir) for crisp azimuth + Ghoul2 point for height,
     * falling back to point - chest or attacker_origin - chest when dir is absent. */
    if (have_dir) {
        /* OpenJK 'dir' travels from attacker toward player -> negate to point toward source */
        float dz = have_pt ? (point[2] - chest_pos[2]) : (-dir[2] * 40.0f);
        hit = LH_JKXR_ProjectWorldDelta(-dir[0] * 60.0f, -dir[1] * 60.0f, dz, player_yaw_deg, have_pt);
    } else if (have_pt) {
        float dx = point[0] - chest_pos[0];
        float dy = point[1] - chest_pos[1];
        float dz = point[2] - chest_pos[2];
        if (dx * dx + dy * dy + dz * dz > 0.01f) {
            hit = LH_JKXR_ProjectWorldDelta(dx, dy, dz, player_yaw_deg, true);
        }
    } else if (have_atk) {
        float dx = attacker_origin[0] - chest_pos[0];
        float dy = attacker_origin[1] - chest_pos[1];
        float dz = attacker_origin[2] - chest_pos[2];
        if (dx * dx + dy * dy + dz * dz > 0.01f) {
            hit = LH_JKXR_ProjectWorldDelta(dx, dy, dz, player_yaw_deg, false);
        }
    }

    /* Ghoul2 bone hitLoc anatomical refinement (skipped for non-localized damage types) */
    bool localized_kind = (
        kind != LH_JKXR_DMG_FALL &&
        kind != LH_JKXR_DMG_DROWN &&
        kind != LH_JKXR_DMG_GAS &&
        kind != LH_JKXR_DMG_EXPLOSION &&
        kind != LH_JKXR_DMG_FORCE_GRIP &&
        kind != LH_JKXR_DMG_FORCE_DRAIN
    );
    if (localized_kind) {
        switch (hit_loc) {
            case LH_HL_HEAD:
                hit.zone_hint   = (uint8_t)LH_ZONE_HEAD;
                hit.is_headshot = true;
                hit.y           = LH_TCS_HEAD_Y;
                hit.x           = lh_clampf(hit.x * 0.35f, -0.40f, 0.40f);
                hit.z           = lh_clampf(hit.z * 0.80f, -0.80f, 0.80f);
                break;
            case LH_HL_CHEST:
                hit.zone_hint   = (uint8_t)LH_ZONE_TORSO;
                hit.is_headshot = false;
                hit.x           = 0.0f;
                hit.y           = 0.42f;
                hit.z           = 1.0f;
                break;
            case LH_HL_CHEST_RT:
                hit.zone_hint   = (uint8_t)LH_ZONE_TORSO;
                hit.is_headshot = false;
                hit.x           = LH_CYL_DIAG_X;
                hit.y           = 0.42f;
                hit.z           = LH_CYL_DIAG_Z;
                break;
            case LH_HL_CHEST_LT:
                hit.zone_hint   = (uint8_t)LH_ZONE_TORSO;
                hit.is_headshot = false;
                hit.x           = -LH_CYL_DIAG_X;
                hit.y           = 0.42f;
                hit.z           = LH_CYL_DIAG_Z;
                break;
            case LH_HL_BACK:
                hit.zone_hint   = (uint8_t)LH_ZONE_TORSO;
                hit.is_headshot = false;
                hit.x           = 0.0f;
                hit.y           = 0.42f;
                hit.z           = -1.0f;
                break;
            case LH_HL_BACK_RT:
                hit.zone_hint   = (uint8_t)LH_ZONE_TORSO;
                hit.is_headshot = false;
                hit.x           = LH_CYL_DIAG_X;
                hit.y           = 0.42f;
                hit.z           = -LH_CYL_DIAG_Z;
                break;
            case LH_HL_BACK_LT:
                hit.zone_hint   = (uint8_t)LH_ZONE_TORSO;
                hit.is_headshot = false;
                hit.x           = -LH_CYL_DIAG_X;
                hit.y           = 0.42f;
                hit.z           = -LH_CYL_DIAG_Z;
                break;
            case LH_HL_WAIST:
                hit.zone_hint   = (uint8_t)LH_ZONE_TORSO;
                hit.is_headshot = false;
                hit.y           = -0.65f;
                break;
            case LH_HL_ARM_RT:
                hit.zone_hint   = (uint8_t)LH_ZONE_ARM_RIGHT;
                hit.is_headshot = false;
                hit.x           = LH_TCS_ARM_X;
                hit.y           = LH_TCS_ARM_Y;
                hit.z           = LH_TCS_ARM_Z;
                break;
            case LH_HL_ARM_LT:
                hit.zone_hint   = (uint8_t)LH_ZONE_ARM_LEFT;
                hit.is_headshot = false;
                hit.x           = -LH_TCS_ARM_X;
                hit.y           = LH_TCS_ARM_Y;
                hit.z           = LH_TCS_ARM_Z;
                break;
            case LH_HL_HAND_RT:
                hit.zone_hint   = (uint8_t)LH_ZONE_HAND_RIGHT;
                hit.is_headshot = false;
                hit.x           = LH_TCS_HAND_X;
                hit.y           = LH_TCS_HAND_Y;
                hit.z           = LH_TCS_HAND_Z;
                break;
            case LH_HL_HAND_LT:
                hit.zone_hint   = (uint8_t)LH_ZONE_HAND_LEFT;
                hit.is_headshot = false;
                hit.x           = -LH_TCS_HAND_X;
                hit.y           = LH_TCS_HAND_Y;
                hit.z           = LH_TCS_HAND_Z;
                break;
            case LH_HL_LEG_RT:
            case LH_HL_FOOT_RT:
                hit.zone_hint   = (uint8_t)LH_ZONE_FEET;
                hit.is_headshot = false;
                hit.x           = 0.30f;
                hit.y           = LH_TCS_FEET_Y;
                hit.z           = lh_clampf(hit.z * 0.40f, -0.45f, 0.45f);
                break;
            case LH_HL_LEG_LT:
            case LH_HL_FOOT_LT:
                hit.zone_hint   = (uint8_t)LH_ZONE_FEET;
                hit.is_headshot = false;
                hit.x           = -0.30f;
                hit.y           = LH_TCS_FEET_Y;
                hit.z           = lh_clampf(hit.z * 0.40f, -0.45f, 0.45f);
                break;
            default:
                break;
        }
    }

    const char *tag        = "DamageBlaster";
    float energy           = lh_clampf((float)total_dmg / 32.0f, 0.38f, 1.42f);
    float sharpness        = 0.90f;
    float base_freq        = 180.0f;
    float glide            = -105.0f;
    float decay_ms         = 55.0f;
    float spread           = 0.12f;
    uint8_t wave           = (uint8_t)LH_WAVE_SINE;
    uint16_t flags         = (uint16_t)LH_FLAG_ACTIVE_BRAKING;
    bool prefer_ems        = true;
    bool emit_dual_shock   = false;
    bool emit_fall_waist   = false;
    bool shield_modulatable = false;

    if (hit.is_headshot) {
        flags |= (uint16_t)LH_FLAG_HEADSHOT;
    }

    switch (kind) {
        case LH_JKXR_DMG_SABER:
            tag = "DamageSaber";
            energy    = lh_clampf((float)total_dmg / 30.0f, 0.42f, 1.32f);
            sharpness = 0.98f;
            base_freq = 250.0f;
            glide     = -115.0f;
            decay_ms  = 98.0f;
            spread    = 0.28f;
            wave      = (uint8_t)LH_WAVE_IMPULSE;
            if (total_dmg >= 45) flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            prefer_ems = true;
            shield_modulatable = true;
            break;

        case LH_JKXR_DMG_DISRUPTOR:
            tag = "DamageDisruptor";
            energy    = lh_clampf((float)total_dmg / 28.0f, 0.54f, 1.35f);
            sharpness = 1.0f;
            base_freq = 245.0f;
            glide     = -165.0f;
            decay_ms  = 105.0f;
            spread    = 0.20f;
            wave      = (uint8_t)LH_WAVE_IMPULSE;
            if (total_dmg >= 45 || hit.is_headshot) flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            prefer_ems = true;
            shield_modulatable = true;
            break;

        case LH_JKXR_DMG_SHOCK:
            tag = "DamageShock";
            energy    = lh_clampf((float)total_dmg / 26.0f, 0.48f, 1.30f);
            sharpness = 0.98f;
            base_freq = 275.0f;
            glide     = 40.0f;
            decay_ms  = 118.0f;
            spread    = 0.62f;
            wave      = (uint8_t)LH_WAVE_SQUARE;
            prefer_ems = false;
            emit_dual_shock = true;
            shield_modulatable = true;
            break;

        case LH_JKXR_DMG_FORCE_GRIP:
            tag = "DamageForceGrip";
            hit.x = 0.0f;
            hit.y = 0.85f;
            hit.z = 0.96f;
            hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
            hit.is_headshot = false;
            flags = (uint16_t)LH_FLAG_NONE;
            energy    = lh_clampf((float)total_dmg / 20.0f, 0.38f, 1.02f);
            sharpness = 0.20f;
            base_freq = 44.0f;
            glide     = -10.0f;
            decay_ms  = 240.0f;
            spread    = 0.44f;
            wave      = (uint8_t)LH_WAVE_SINE;
            prefer_ems = false;
            break;

        case LH_JKXR_DMG_FORCE_DRAIN:
            tag = "DamageForceDrain";
            hit.x = 0.0f;
            hit.y = 0.28f;
            hit.z = 0.92f;
            hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
            hit.is_headshot = false;
            flags = (uint16_t)LH_FLAG_NONE;
            energy    = lh_clampf((float)total_dmg / 20.0f, 0.36f, 0.96f);
            sharpness = 0.24f;
            base_freq = 68.0f;
            glide     = -28.0f;
            decay_ms  = 210.0f;
            spread    = 0.78f;
            wave      = (uint8_t)LH_WAVE_TRIANGLE;
            prefer_ems = false;
            break;

        case LH_JKXR_DMG_EXPLOSION:
            g_lh.last_explosion_dmg_ms = now;
            tag = "DamageExplosion";
            energy    = lh_clampf((float)total_dmg / 28.0f, 0.54f, 1.35f);
            sharpness = 0.42f;
            base_freq = 32.0f;
            glide     = -12.0f;
            decay_ms  = 390.0f;
            spread    = 1.15f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            flags    |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            prefer_ems = false;
            break;

        case LH_JKXR_DMG_MELEE:
            tag = "DamageMelee";
            energy    = lh_clampf((float)total_dmg / 28.0f, 0.36f, 1.15f);
            sharpness = 0.88f;
            base_freq = 128.0f;
            glide     = -58.0f;
            decay_ms  = 94.0f;
            spread    = 0.34f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            prefer_ems = true;
            shield_modulatable = true;
            break;

        case LH_JKXR_DMG_FALL:
            g_lh.last_fall_dmg_ms = now;
            tag = "DamageFall";
            hit.x = 0.0f;
            hit.y = LH_TCS_FEET_Y;
            hit.z = 0.0f;
            hit.zone_hint = (uint8_t)LH_ZONE_FEET;
            hit.is_headshot = false;
            flags &= (uint16_t)(~LH_FLAG_HEADSHOT);
            energy    = lh_clampf((float)total_dmg / 26.0f, 0.40f, 1.25f);
            sharpness = 0.54f;
            base_freq = 44.0f;
            glide     = -14.0f;
            decay_ms  = 185.0f;
            spread    = 0.65f;
            wave      = (uint8_t)LH_WAVE_SINE;
            if (total_dmg >= 40) flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            prefer_ems = false;
            emit_fall_waist = true;
            break;

        case LH_JKXR_DMG_DROWN:
            tag = "DamageDrown";
            hit.x = 0.0f;
            hit.y = 0.30f;
            hit.z = 0.88f;
            hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
            hit.is_headshot = false;
            flags = (uint16_t)LH_FLAG_NONE;
            energy    = lh_clampf(0.36f + (float)total_dmg * 0.02f, 0.36f, 0.85f);
            sharpness = 0.18f;
            base_freq = 36.0f;
            glide     = -10.0f;
            decay_ms  = 255.0f;
            spread    = 0.85f;
            wave      = (uint8_t)LH_WAVE_SINE;
            prefer_ems = false;
            break;

        case LH_JKXR_DMG_GAS:
            tag = "DamageGas";
            hit.x = 0.0f;
            hit.y = 0.35f;
            hit.z = 0.88f;
            hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
            hit.is_headshot = false;
            flags = (uint16_t)LH_FLAG_NONE;
            energy    = lh_clampf(0.34f + (float)total_dmg * 0.02f, 0.34f, 0.85f);
            sharpness = 0.22f;
            base_freq = 78.0f;
            glide     = 14.0f;
            decay_ms  = 225.0f;
            spread    = 0.82f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            prefer_ems = false;
            break;

        case LH_JKXR_DMG_BURN:
            tag = "DamageBurn";
            energy    = lh_clampf((float)total_dmg / 24.0f, 0.32f, 0.92f);
            sharpness = 0.24f;
            base_freq = 110.0f;
            glide     = 22.0f;
            decay_ms  = 195.0f;
            spread    = 0.72f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            prefer_ems = false;
            break;

        case LH_JKXR_DMG_CRUSH:
            tag = "DamageCrush";
            energy    = lh_clampf((float)total_dmg / 26.0f, 0.52f, 1.32f);
            sharpness = 0.58f;
            base_freq = 46.0f;
            glide     = -14.0f;
            decay_ms  = 210.0f;
            spread    = 0.80f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            if (total_dmg >= 40) flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            prefer_ems = false;
            break;

        case LH_JKXR_DMG_BLASTER:
        default:
            tag = "DamageBlaster";
            energy    = lh_clampf((float)total_dmg / 32.0f, 0.35f, 1.18f);
            sharpness = 0.94f;
            base_freq = 185.0f;
            glide     = -105.0f;
            decay_ms  = 98.0f;
            spread    = (openjk_mod == LH_MOD_FLECHETTE) ? 0.44f : 0.24f;
            wave      = (uint8_t)LH_WAVE_IMPULSE;
            if (total_dmg >= 45) flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            prefer_ems = true;
            shield_modulatable = true;
            break;
    }

    /* Personal energy shield absorption modulation */
    bool shield_majority = (armor_save > 0 && armor_save >= health_dmg);
    bool shield_full     = (armor_save > 0 && health_dmg == 0);
    bool shield_shatter  = (armor_save > 0 && armor_remaining == 0);

    if (shield_modulatable && shield_majority) {
        tag       = "DamageShield";
        base_freq = lh_clampf(base_freq * 1.28f, 110.0f, 340.0f);
        spread    = lh_clampf(spread * 1.60f, 0.38f, 0.85f);
        wave      = (uint8_t)LH_WAVE_SINE;
        if (shield_full) {
            sharpness  = lh_clampf(sharpness * 0.74f, 0.32f, 0.78f);
            prefer_ems = false;
        }
    }

    /* NEVER set PREFER_EMS on Torso, Head, or Feet zones — arms/hands only */
    bool zone_allows_ems = (
        hit.zone_hint == (uint8_t)LH_ZONE_ARM_LEFT ||
        hit.zone_hint == (uint8_t)LH_ZONE_ARM_RIGHT ||
        hit.zone_hint == (uint8_t)LH_ZONE_HAND_LEFT ||
        hit.zone_hint == (uint8_t)LH_ZONE_HAND_RIGHT
    );
    bool final_prefer_ems = prefer_ems && zone_allows_ems;
    flags |= (uint16_t)(final_prefer_ems ? LH_FLAG_PREFER_EMS : LH_FLAG_SUPPRESS_EMS);

    LH_EventPacket batch[3];
    size_t count = 0;

    /* Heavy piercing Disruptor hit on torso uses ABI v1.1 C.2 Trajectory (entry + exit cavitation) */
    bool emit_c2_penetration = (
        kind == LH_JKXR_DMG_DISRUPTOR &&
        !shield_majority &&
        !hit.is_headshot &&
        hit.zone_hint == (uint8_t)LH_ZONE_TORSO &&
        have_dir &&
        total_dmg >= 45
    );

    if (emit_c2_penetration) {
        float safe_yaw = isfinite(player_yaw_deg) ? player_yaw_deg : 0.0f;
        float yaw_rad  = safe_yaw * (float)(M_PI / 180.0);
        float cos_y    = cosf(yaw_rad);
        float sin_y    = sinf(yaw_rad);
        /* OpenJK dir travels attacker -> player; project +dir into local TCS (X=right, Y=up, Z=front) */
        float exit_fwd   = dir[0] * cos_y + dir[1] * sin_y;
        float exit_right = dir[0] * sin_y - dir[1] * cos_y;
        float exit_up    = dir[2];
        float depth      = lh_clampf(0.50f + (float)(total_dmg - 45) / 70.0f, 0.55f, 0.98f);
        float exit_e     = lh_clampf(energy * 0.85f, 0.52f, 1.35f);

        batch[count++] = lh_make_penetration_packet(
            hit.x, hit.y, hit.z,
            exit_right, exit_up, exit_fwd,
            depth,
            exit_e,
            0.16f,
            LH_BUS_CRITICAL_IMPACT,
            LH_ZONE_TORSO,
            (uint16_t)(flags & ~(uint16_t)LH_FLAG_HEADSHOT)
        );
    } else {
        /* Clean single directional packet on pure TCS unit cylinder */
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            hit.zone_hint,
            flags,
            hit.x, hit.y, hit.z,
            spread,
            energy,
            sharpness,
            base_freq,
            glide,
            decay_ms,
            wave
        );
    }

    if (hit.is_headshot && count < 3) {
        /* Upper-chest / collarbone torso accent ensures headshots feel grounded on full vests */
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            lh_clampf(hit.x * 0.65f, -0.55f, 0.55f),
            LH_TCS_SHOULDER_Y,
            (hit.z >= 0.0f) ? LH_TCS_SHOULDER_FRONT_Z : LH_TCS_SHOULDER_BACK_Z,
            0.48f,
            lh_clampf(energy * 0.58f, 0.35f, 0.85f),
            0.78f,
            115.0f,
            -45.0f,
            105.0f,
            (uint8_t)LH_WAVE_TRIANGLE
        );
    }

    if (emit_fall_waist && count < 3) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            0.0f, -0.75f, 0.0f,
            0.70f,
            energy * 0.72f,
            0.45f,
            52.0f,
            -15.0f,
            145.0f,
            (uint8_t)LH_WAVE_SINE
        );
    }

    if (emit_dual_shock && count + 2 <= 3) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_ARM_LEFT,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
            -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.25f,
            lh_clampf(energy * 0.74f, 0.38f, 1.05f),
            0.96f,
            260.0f,
            32.0f,
            85.0f,
            (uint8_t)LH_WAVE_SQUARE
        );
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_ARM_RIGHT,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
            LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.25f,
            lh_clampf(energy * 0.74f, 0.38f, 1.05f),
            0.96f,
            260.0f,
            32.0f,
            85.0f,
            (uint8_t)LH_WAVE_SQUARE
        );
    }

    bool ok = lh_emit_batch(tag, batch, count);

    /* Distinct ShieldBreak shatter cue when personal shield hits 0 */
    if (shield_shatter) {
        LH_EventPacket shatter = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            0.0f, 0.25f, 1.0f,
            0.85f,
            0.86f,
            0.88f,
            300.0f,
            -180.0f,
            145.0f,
            (uint8_t)LH_WAVE_TRIANGLE
        );
        (void)lh_emit_one("ShieldBreak", &shatter);
    }

    return ok;
}

bool LH_JKXR_ProcessFallbackDamage(float yaw_deg, int damage) {
    if (damage <= 0 || !isfinite(yaw_deg)) {
        return false;
    }

    uint64_t now = lh_now_ms();
    /* Deduplication window: suppress CG_DamageFeedback fallback when G_Damage already fired */
    if (g_lh.last_gdamage_ms != 0 && (now - g_lh.last_gdamage_ms) < 120ULL) {
        return false;
    }

    float rad = yaw_deg * (float)(M_PI / 180.0);
    float ux  = -sinf(rad);
    float uz  = cosf(rad);
    bool heavy = (damage > 30);

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS |
                   (heavy ? (uint16_t)LH_FLAG_BYPASS_LIMITER : (uint16_t)0u)),
        ux, 0.20f, uz,
        heavy ? 0.44f : 0.28f,
        lh_clampf((float)damage / 34.0f, 0.36f, 1.25f),
        0.92f,
        heavy ? 110.0f : 180.0f,
        -85.0f,
        heavy ? 115.0f : 96.0f,
        (uint8_t)LH_WAVE_IMPULSE
    );
    return lh_emit_one("DamageBlaster", &pkt);
}

bool LH_JKXR_ProcessDeath(void) {
    if (g_lh.was_dead) {
        return false;
    }
    g_lh.was_dead = true;
    g_lh.next_heartbeat_dub_ms = 0;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)(LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
        0.0f, 0.0f, 0.0f,
        1.35f,
        1.28f,
        0.45f,
        30.0f,
        -12.0f,
        540.0f,
        (uint8_t)LH_WAVE_NOISE
    );
    bool ok = lh_emit_one("PlayerDeath", &pkt);
    (void)LH_JKXR_StopAllSustained();
    return ok;
}

/* ============================================================================
 * 2. Lightsaber Haptics (Single, Dual-Saber, Staff, Throw/Catch)
 * ============================================================================ */

bool LH_JKXR_ProcessSaberEvent(
    LH_JKXR_SaberEvent event_type,
    LH_JKXR_HandSel hand,
    bool right_handed,
    float intensity_norm
) {
    if (!g_lh.saber_fx_enabled) {
        return false;
    }

    uint64_t now = lh_now_ms();
    float k = isfinite(intensity_norm) ? lh_clampf(intensity_norm, 0.25f, 1.5f) : 1.0f;

    bool is_both  = (hand == LH_JKXR_HAND_BOTH);
    bool is_right = lh_hand_is_right(hand, right_handed);
    float arm_x   = is_right ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float sh_x    = is_right ? LH_TCS_SHOULDER_X : -LH_TCS_SHOULDER_X;
    uint8_t arm_z = is_right ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;

    switch (event_type) {
        case LH_JKXR_SABER_IGNITE: {
            if (now - g_lh.last_saber_ignite_ms < 120ULL) return false;
            g_lh.last_saber_ignite_ms = now;
            LH_EventPacket batch[3];
            size_t count = 0;
            if (is_both) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                    0.62f * k, 0.72f, 88.0f, 145.0f, 155.0f, (uint8_t)LH_WAVE_TRIANGLE
                );
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                    0.62f * k, 0.72f, 88.0f, 145.0f, 155.0f, (uint8_t)LH_WAVE_TRIANGLE
                );
            } else {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                    0.65f * k, 0.74f, 90.0f, 150.0f, 155.0f, (uint8_t)LH_WAVE_TRIANGLE
                );
            }
            /* Subtle shoulder resonance on ignition */
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                is_both ? 0.0f : sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 0.34f,
                0.32f * k, 0.42f, 72.0f, 85.0f, 130.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("SaberIgnite", batch, count);
        }

        case LH_JKXR_SABER_EXTINGUISH: {
            if (now - g_lh.last_saber_ignite_ms < 120ULL) return false;
            g_lh.last_saber_ignite_ms = now;
            LH_EventPacket batch[2];
            size_t count = 0;
            if (is_both) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                    0.46f * k, 0.48f, 195.0f, -135.0f, 145.0f, (uint8_t)LH_WAVE_SINE
                );
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                    0.46f * k, 0.48f, 195.0f, -135.0f, 145.0f, (uint8_t)LH_WAVE_SINE
                );
            } else {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                    0.48f * k, 0.50f, 195.0f, -135.0f, 145.0f, (uint8_t)LH_WAVE_SINE
                );
            }
            return lh_emit_batch("SaberExtinguish", batch, count);
        }

        case LH_JKXR_SABER_SWING: {
            if (now - g_lh.last_saber_swing_ms < 100ULL) return false;
            g_lh.last_saber_swing_ms = now;
            LH_EventPacket batch[2];
            size_t count = 0;
            if (is_both) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                    0.34f * k, 0.36f, 108.0f, -24.0f, 68.0f, (uint8_t)LH_WAVE_SINE
                );
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                    0.34f * k, 0.36f, 108.0f, -24.0f, 68.0f, (uint8_t)LH_WAVE_SINE
                );
            } else {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                    0.36f * k, 0.38f, 112.0f, -26.0f, 68.0f, (uint8_t)LH_WAVE_SINE
                );
            }
            return lh_emit_batch("SaberSwing", batch, count);
        }

        case LH_JKXR_SABER_CLASH: {
            if (now - g_lh.last_saber_clash_ms < 80ULL) return false;
            g_lh.last_saber_clash_ms = now;
            LH_EventPacket batch[5];
            size_t count = 0;
            bool emit_ems = (g_lh.last_saber_clash_ems_ms == 0ULL) ||
                            (now - g_lh.last_saber_clash_ems_ms >= LH_JKXR_EMS_PULSE_MIN_INTERVAL_MS);
            if (emit_ems) {
                g_lh.last_saber_clash_ems_ms = now;
            }
            const uint16_t vibro_sust_flags = (uint16_t)(
                LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED
            );
            if (is_both) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                    vibro_sust_flags,
                    -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                    0.90f * k, 0.96f, 235.0f, -85.0f, 110.0f, (uint8_t)LH_WAVE_SQUARE
                );
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                    vibro_sust_flags,
                    LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                    0.90f * k, 0.96f, 235.0f, -85.0f, 110.0f, (uint8_t)LH_WAVE_SQUARE
                );
            } else {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                    vibro_sust_flags,
                    arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                    0.94f * k, 0.96f, 240.0f, -85.0f, 110.0f, (uint8_t)LH_WAVE_SQUARE
                );
            }
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                vibro_sust_flags,
                is_both ? 0.0f : sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 0.44f,
                0.68f * k, 0.85f, 165.0f, -65.0f, 115.0f, (uint8_t)LH_WAVE_NOISE
            );
            if (emit_ems) {
                const uint16_t ems_pulse_flags = (uint16_t)(
                    LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS | LH_FLAG_SUPPRESS_VIBRO
                );
                if (is_both) {
                    batch[count++] = lh_make_packet(
                        (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                        ems_pulse_flags,
                        -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                        0.84f * k, 1.0f, 240.0f, -95.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                    );
                    batch[count++] = lh_make_packet(
                        (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                        ems_pulse_flags,
                        LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                        0.84f * k, 1.0f, 240.0f, -95.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                    );
                } else {
                    batch[count++] = lh_make_packet(
                        (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                        ems_pulse_flags,
                        arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                        0.88f * k, 1.0f, 245.0f, -95.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                    );
                }
            }
            lh_mark_sustained_active(LH_JKXR_SUST_SABER_CLASH, now);
            return lh_emit_batch("SaberClash", batch, count);
        }

        case LH_JKXR_SABER_LOCK: {
            if (now - g_lh.last_saber_lock_ms < 75ULL) return false;
            g_lh.last_saber_lock_ms = now;
            LH_EventPacket batch[5];
            size_t count = 0;
            bool emit_ems = (g_lh.last_saber_lock_ems_ms == 0ULL) ||
                            (now - g_lh.last_saber_lock_ems_ms >= LH_JKXR_EMS_PULSE_MIN_INTERVAL_MS);
            if (emit_ems) {
                g_lh.last_saber_lock_ems_ms = now;
            }
            const uint16_t vibro_sust_flags = (uint16_t)(
                LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                vibro_sust_flags,
                -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                0.84f * k, 0.90f, 205.0f, 25.0f, 100.0f, (uint8_t)LH_WAVE_SQUARE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                vibro_sust_flags,
                LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                0.84f * k, 0.90f, 205.0f, 25.0f, 100.0f, (uint8_t)LH_WAVE_SQUARE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED),
                0.0f, 0.42f, 0.95f, 0.62f,
                0.68f * k, 0.68f, 125.0f, 18.0f, 105.0f, (uint8_t)LH_WAVE_NOISE
            );
            if (emit_ems) {
                const uint16_t ems_pulse_flags = (uint16_t)(
                    LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS | LH_FLAG_SUPPRESS_VIBRO
                );
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                    ems_pulse_flags,
                    -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                    0.82f * k, 0.92f, 210.0f, 28.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                );
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                    ems_pulse_flags,
                    LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                    0.82f * k, 0.92f, 210.0f, 28.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                );
            }
            lh_mark_sustained_active(LH_JKXR_SUST_SABER_LOCK, now);
            return lh_emit_batch("SaberLock", batch, count);
        }

        case LH_JKXR_SABER_DEFLECT: {
            if (now - g_lh.last_saber_deflect_ms < 55ULL) return false;
            g_lh.last_saber_deflect_ms = now;
            /* Crisp bolt deflection flick on deflecting hand + upper-chest/shoulder accent */
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL,
                is_right ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                is_right ? LH_TCS_HAND_X : -LH_TCS_HAND_X, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.16f,
                0.82f * k, 1.0f, 275.0f, -135.0f, 44.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL,
                (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 0.36f,
                0.48f * k, 0.85f, 155.0f, -65.0f, 75.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_batch("SaberDeflect", batch, 2);
        }

        case LH_JKXR_SABER_HIT_FLESH: {
            if (now - g_lh.last_saber_hit_ms < 60ULL) return false;
            g_lh.last_saber_hit_ms = now;
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.88f * k, 0.92f, 165.0f, -65.0f, 74.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 0.34f,
                0.48f * k, 0.65f, 118.0f, -40.0f, 78.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("SaberHitFlesh", batch, 2);
        }

        case LH_JKXR_SABER_HIT_DROID: {
            if (now - g_lh.last_saber_hit_ms < 60ULL) return false;
            g_lh.last_saber_hit_ms = now;
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.94f * k, 0.98f, 255.0f, -90.0f, 72.0f, (uint8_t)LH_WAVE_SQUARE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 0.36f,
                0.56f * k, 0.78f, 180.0f, -55.0f, 76.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_batch("SaberHitDroid", batch, 2);
        }

        case LH_JKXR_SABER_SCRAPE_WALL: {
            if (now - g_lh.last_saber_scrape_ms < 85ULL) return false;
            g_lh.last_saber_scrape_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                0.38f * k, 0.72f, 215.0f, 35.0f, 68.0f, (uint8_t)LH_WAVE_NOISE
            );
            return lh_emit_one("SaberScrapeWall", &pkt);
        }

        case LH_JKXR_SABER_THROW: {
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, arm_z,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.76f * k, 0.78f, 130.0f, 65.0f, 110.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 0.42f,
                0.48f * k, 0.52f, 82.0f, 35.0f, 125.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("SaberThrow", batch, 2);
        }

        case LH_JKXR_SABER_CATCH: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL,
                is_right ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                is_right ? LH_TCS_HAND_X : -LH_TCS_HAND_X, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.18f,
                0.78f * k, 0.96f, 195.0f, -80.0f, 56.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("SaberCatch", &pkt);
        }

        default:
            return false;
    }
}

/* ============================================================================
 * 3. Star Wars Arsenal Recoil (Calibrated Doom3Quest v1.4.8.2 Multi-Zone Model)
 * ============================================================================ */

static bool lh_emit_weapon_recoil(
    const char *tag,
    bool right_handed,
    bool is_stabilised,
    float energy,
    float sharpness,
    float freq_hz,
    float glide_hz,
    float decay_ms,
    uint8_t wave_shape,
    float shoulder_ratio,
    float torso_spread,
    float offhand_ratio,
    bool prefer_ems
) {
    float dom_arm_x = right_handed ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float off_arm_x = right_handed ? -LH_TCS_ARM_X : LH_TCS_ARM_X;
    float sh_x      = right_handed ? LH_TCS_SHOULDER_X : -LH_TCS_SHOULDER_X;

    uint8_t dom_zone = right_handed ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    uint8_t off_zone = right_handed ? (uint8_t)LH_ZONE_ARM_LEFT  : (uint8_t)LH_ZONE_ARM_RIGHT;
    uint16_t arm_flags = (uint16_t)(LH_FLAG_ACTIVE_BRAKING | (prefer_ems ? LH_FLAG_PREFER_EMS : LH_FLAG_SUPPRESS_EMS));
    uint16_t shoulder_flags = (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS);

    LH_EventPacket batch[3];
    size_t count = 0;

    /* 1. Firing arm kick */
    batch[count++] = lh_make_packet(
        (uint8_t)LH_BUS_WEAPON_RECOIL,
        dom_zone,
        arm_flags,
        dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
        0.18f,
        energy,
        sharpness,
        freq_hz,
        glide_hz,
        decay_ms,
        wave_shape
    );

    /* 2. Shoulder stock kick on upper chest (vibro vest, torso_decay >= 85 ms, SUPPRESS_EMS) */
    float eff_shoulder = shoulder_ratio;
    if (is_stabilised && shoulder_ratio > 0.05f) {
        eff_shoulder = lh_clampf(eff_shoulder + 0.14f, 0.58f, 1.18f);
    }
    if (eff_shoulder > 0.05f) {
        float torso_decay_ms = decay_ms * 1.35f;
        if (torso_decay_ms < 85.0f) {
            torso_decay_ms = 85.0f;
        }
        float spread = lh_clampf((torso_spread > 0.05f) ? torso_spread : 0.42f, 0.25f, 1.35f);
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL,
            (uint8_t)LH_ZONE_TORSO,
            shoulder_flags,
            sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z,
            spread,
            energy * eff_shoulder,
            lh_clampf(sharpness * 0.85f, 0.30f, 0.90f),
            lh_clampf(freq_hz * 0.82f, 25.0f, 220.0f),
            glide_hz * 0.60f,
            torso_decay_ms,
            wave_shape
        );
    }

    /* 3. Off-hand grip kick when 2H weapon_stabilised is active */
    if (is_stabilised && offhand_ratio > 0.05f) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL,
            off_zone,
            arm_flags,
            off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.18f,
            energy * offhand_ratio,
            lh_clampf(sharpness * 0.90f, 0.40f, 0.92f),
            freq_hz * 1.05f,
            glide_hz * 0.80f,
            decay_ms * 0.85f,
            wave_shape
        );
    }

    return lh_emit_batch(tag, batch, count);
}

bool LH_JKXR_ProcessWeaponFire(
    LH_JKXR_WeaponId weapon,
    bool alt_fire,
    float charge_norm,
    bool right_handed,
    bool weapon_stabilised
) {
    float c = isfinite(charge_norm) ? lh_clampf(charge_norm, 0.0f, 1.0f) : 0.0f;
    float dom_arm_x = right_handed ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float off_arm_x = right_handed ? -LH_TCS_ARM_X : LH_TCS_ARM_X;
    float sh_x      = right_handed ? LH_TCS_SHOULDER_X : -LH_TCS_SHOULDER_X;
    uint8_t dom_zone = right_handed ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    uint8_t off_zone = right_handed ? (uint8_t)LH_ZONE_ARM_LEFT  : (uint8_t)LH_ZONE_ARM_RIGHT;

    switch (weapon) {
        case LH_JKXR_WEAP_STUN_BATON:
            return lh_emit_weapon_recoil(
                "StunBaton", right_handed, false,
                0.78f, 0.96f, 265.0f, 35.0f, 68.0f,
                (uint8_t)LH_WAVE_SQUARE, 0.25f, 0.30f, 0.0f, true
            );

        case LH_JKXR_WEAP_BRYAR_PISTOL:
            if (alt_fire) {
                return lh_emit_weapon_recoil(
                    "BryarPistolCharged", right_handed, weapon_stabilised,
                    0.68f + 0.48f * c, 0.94f, 175.0f - 35.0f * c, -65.0f, 56.0f + 38.0f * c,
                    (uint8_t)LH_WAVE_TRIANGLE, 0.56f + 0.24f * c, 0.44f, 0.48f, true
                );
            }
            return lh_emit_weapon_recoil(
                "BryarPistol", right_handed, weapon_stabilised,
                0.58f, 0.90f, 165.0f, -58.0f, 44.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.46f, 0.34f, 0.40f, true
            );

        case LH_JKXR_WEAP_E11_BLASTER:
            if (alt_fire) {
                return lh_emit_weapon_recoil(
                    "E11BlasterAlt", right_handed, weapon_stabilised,
                    0.66f, 0.90f, 152.0f, -50.0f, 42.0f,
                    (uint8_t)LH_WAVE_TRIANGLE, 0.66f, 0.46f, 0.54f, true
                );
            }
            return lh_emit_weapon_recoil(
                "E11Blaster", right_handed, weapon_stabilised,
                0.72f, 0.92f, 145.0f, -52.0f, 48.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.70f, 0.48f, 0.56f, true
            );

        case LH_JKXR_WEAP_DISRUPTOR:
            if (alt_fire) {
                return lh_emit_weapon_recoil(
                    "DisruptorSniper", right_handed, weapon_stabilised,
                    0.96f + 0.36f * c, 0.98f, 225.0f - 30.0f * c, -135.0f, 88.0f + 42.0f * c,
                    (uint8_t)LH_WAVE_SQUARE, 0.92f + 0.16f * c, 0.95f, 0.72f, true
                );
            }
            return lh_emit_weapon_recoil(
                "Disruptor", right_handed, weapon_stabilised,
                0.76f, 0.95f, 210.0f, -95.0f, 54.0f,
                (uint8_t)LH_WAVE_SQUARE, 0.64f, 0.52f, 0.50f, true
            );

        case LH_JKXR_WEAP_BOWCASTER:
            if (!alt_fire && c >= 0.25f) {
                return lh_emit_weapon_recoil(
                    "BowcasterCharged", right_handed, weapon_stabilised,
                    0.92f + 0.34f * c, 0.94f, 92.0f - 18.0f * c, -45.0f, 86.0f + 36.0f * c,
                    (uint8_t)LH_WAVE_TRIANGLE, 0.88f + 0.14f * c, 0.78f, 0.70f, true
                );
            }
            return lh_emit_weapon_recoil(
                "Bowcaster", right_handed, weapon_stabilised,
                0.86f, 0.92f, 102.0f, -48.0f, 72.0f,
                (uint8_t)LH_WAVE_TRIANGLE, 0.82f, 0.68f, 0.64f, true
            );

        case LH_JKXR_WEAP_HEAVY_REPEATER:
            if (alt_fire) {
                return lh_emit_weapon_recoil(
                    "RepeaterConcussion", right_handed, weapon_stabilised,
                    1.08f, 0.90f, 58.0f, -24.0f, 128.0f,
                    (uint8_t)LH_WAVE_NOISE, 0.98f, 1.02f, 0.78f, true
                );
            }
            return lh_emit_weapon_recoil(
                "HeavyRepeater", right_handed, weapon_stabilised,
                0.68f, 0.88f, 128.0f, -42.0f, 38.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.72f, 0.58f, 0.56f, true
            );

        case LH_JKXR_WEAP_DEMP2:
            if (alt_fire) {
                return lh_emit_weapon_recoil(
                    "DEMP2Overload", right_handed, weapon_stabilised,
                    0.98f + 0.34f * c, 0.98f, 245.0f, 45.0f, 120.0f + 50.0f * c,
                    (uint8_t)LH_WAVE_SQUARE, 0.96f, 0.92f, 0.76f, true
                );
            }
            return lh_emit_weapon_recoil(
                "DEMP2", right_handed, weapon_stabilised,
                0.80f, 0.96f, 255.0f, 30.0f, 64.0f,
                (uint8_t)LH_WAVE_SQUARE, 0.68f, 0.64f, 0.56f, true
            );

        case LH_JKXR_WEAP_FLECHETTE:
            if (alt_fire) {
                return lh_emit_weapon_recoil(
                    "FlechetteMine", right_handed, weapon_stabilised,
                    0.88f, 0.88f, 78.0f, -28.0f, 94.0f,
                    (uint8_t)LH_WAVE_TRIANGLE, 0.82f, 0.75f, 0.64f, true
                );
            }
            return lh_emit_weapon_recoil(
                "Flechette", right_handed, weapon_stabilised,
                1.08f, 0.94f, 62.0f, -30.0f, 96.0f,
                (uint8_t)LH_WAVE_NOISE, 1.02f, 0.85f, 0.78f, true
            );

        case LH_JKXR_WEAP_ROCKET_LAUNCHER: {
            LH_EventPacket batch[4];
            size_t count = 0;
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.25f,
                1.14f, 0.86f, 42.0f, -15.0f, 152.0f, (uint8_t)LH_WAVE_NOISE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 0.62f,
                1.20f, 0.54f, 32.0f, -12.0f, 220.0f, (uint8_t)LH_WAVE_SINE
            );
            /* Back-blast wave across upper back */
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_ENVIRONMENT, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                sh_x * 0.85f, 0.45f, LH_TCS_SHOULDER_BACK_Z, 0.72f,
                0.76f, 0.36f, 28.0f, -10.0f, 245.0f, (uint8_t)LH_WAVE_NOISE
            );
            if (weapon_stabilised) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, off_zone,
                    (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                    off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                    0.84f, 0.82f, 46.0f, -12.0f, 132.0f, (uint8_t)LH_WAVE_NOISE
                );
            }
            return lh_emit_batch("RocketLauncher", batch, count);
        }

        case LH_JKXR_WEAP_CONCUSSION: {
            if (alt_fire) {
                return lh_emit_weapon_recoil(
                    "ConcussionBeam", right_handed, weapon_stabilised,
                    1.06f, 0.98f, 205.0f, -110.0f, 118.0f,
                    (uint8_t)LH_WAVE_SQUARE, 0.94f, 0.98f, 0.76f, true
                );
            }
            /* Stouker Concussion Rifle primary: massive dual-arm + chest shockwave */
            LH_EventPacket batch[3];
            size_t count = 0;
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_BYPASS_LIMITER | LH_FLAG_PREFER_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.28f,
                1.26f, 0.94f, 48.0f, -22.0f, 185.0f, (uint8_t)LH_WAVE_NOISE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
                sh_x * 0.55f, 0.35f, LH_TCS_SHOULDER_FRONT_Z, 1.15f,
                1.28f, 0.52f, 30.0f, -12.0f, 260.0f, (uint8_t)LH_WAVE_SINE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, off_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.25f,
                weapon_stabilised ? 1.02f : 0.74f, 0.90f, 54.0f, -20.0f, 165.0f, (uint8_t)LH_WAVE_NOISE
            );
            return lh_emit_batch("ConcussionRifle", batch, count);
        }

        case LH_JKXR_WEAP_THERMAL:
            return lh_emit_weapon_recoil(
                "ThermalDetonator", right_handed, false,
                0.50f, 0.62f, 108.0f, -26.0f, 54.0f,
                (uint8_t)LH_WAVE_SINE, 0.16f, 0.42f, 0.0f, false
            );

        case LH_JKXR_WEAP_TRIP_MINE:
            return lh_emit_weapon_recoil(
                "TripMinePlace", right_handed, false,
                0.38f, 0.80f, 185.0f, -40.0f, 36.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.0f, 0.0f, 0.0f, false
            );

        case LH_JKXR_WEAP_DET_PACK:
            if (alt_fire) {
                LH_EventPacket pkt = lh_make_packet(
                    (uint8_t)LH_BUS_UI_FEEDBACK,
                    right_handed ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT,
                    (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                    right_handed ? LH_TCS_HAND_X : -LH_TCS_HAND_X, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.16f,
                    0.46f, 0.88f, 210.0f, -45.0f, 40.0f, (uint8_t)LH_WAVE_IMPULSE
                );
                return lh_emit_one("DetPackDetonate", &pkt);
            }
            return lh_emit_weapon_recoil(
                "DetPackPlace", right_handed, false,
                0.44f, 0.72f, 140.0f, -30.0f, 48.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.14f, 0.42f, 0.0f, false
            );

        case LH_JKXR_WEAP_EMPLACED_GUN: {
            LH_EventPacket batch[3];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.82f, 0.90f, 96.0f, -34.0f, 64.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.82f, 0.90f, 96.0f, -34.0f, 64.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[2] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.35f, 0.95f, 0.76f,
                0.78f, 0.62f, 56.0f, -20.0f, 92.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("EmplacedGun", batch, 3);
        }

        case LH_JKXR_WEAP_VEHICLE: {
            LH_EventPacket batch[3];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                0.78f, 0.86f, 76.0f, -28.0f, 88.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                0.78f, 0.86f, 76.0f, -28.0f, 88.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[2] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.10f, 0.0f, 1.10f,
                0.92f, 0.54f, 38.0f, -14.0f, 140.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("VehicleFire", batch, 3);
        }

        default:
            return false;
    }
}

bool LH_JKXR_ProcessMelee(LH_JKXR_HandSel hand, bool right_handed, bool did_hit) {
    bool is_right = lh_hand_is_right(hand, right_handed);
    if (did_hit) {
        return lh_emit_weapon_recoil(
            "MeleeHit", is_right, false,
            0.86f, 0.92f, 108.0f, -44.0f, 74.0f,
            (uint8_t)LH_WAVE_TRIANGLE, 0.52f, 0.40f, 0.0f, true
        );
    }
    return lh_emit_weapon_recoil(
        "MeleeSwing", is_right, false,
        0.28f, 0.34f, 74.0f, -18.0f, 44.0f,
        (uint8_t)LH_WAVE_SINE, 0.0f, 0.0f, 0.0f, false
    );
}

bool LH_JKXR_ProcessWeaponCharge(bool right_handed, float charge_norm) {
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_weapon_charge_ms < 85ULL) {
        return false;
    }
    g_lh.last_weapon_charge_ms = now;

    float c = isfinite(charge_norm) ? lh_clampf(charge_norm, 0.05f, 1.0f) : 0.35f;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_WEAPON_RECOIL,
        right_handed ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        right_handed ? LH_TCS_ARM_X : -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
        0.22f + 0.54f * c,
        0.34f + 0.36f * c,
        75.0f + 165.0f * c,
        24.0f,
        72.0f,
        (uint8_t)LH_WAVE_TRIANGLE
    );
    return lh_emit_one("WeaponCharge", &pkt);
}

/* ============================================================================
 * 4. Jedi & Sith Force Powers (routed to Force hand = off-hand in VR)
 * ============================================================================ */

bool LH_JKXR_ProcessForcePower(
    LH_JKXR_ForcePowerId power,
    bool right_handed,
    bool two_handed,
    float intensity_norm
) {
    if (!g_lh.force_fx_enabled || power == LH_JKXR_FORCE_NONE) {
        return false;
    }

    uint64_t now = lh_now_ms();
    float k = isfinite(intensity_norm) ? lh_clampf(intensity_norm, 0.25f, 1.5f) : 1.0f;

    /* In VR, Force powers are cast from the off-hand (left for right-handed players) */
    bool force_right = !right_handed;
    float f_arm_x    = force_right ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    uint8_t f_zone   = force_right ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;

    switch (power) {
        case LH_JKXR_FORCE_PUSH: {
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.28f,
                0.90f * k, 0.88f, 95.0f, -35.0f, 120.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.35f, 0.96f, 0.92f,
                0.86f * k, 0.42f, 52.0f, -18.0f, 175.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("ForcePush", batch, 2);
        }

        case LH_JKXR_FORCE_PULL: {
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                0.76f * k, 0.56f, 70.0f, 58.0f, 145.0f, (uint8_t)LH_WAVE_SINE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.32f, 0.95f, 0.82f,
                0.72f * k, 0.34f, 48.0f, 36.0f, 185.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("ForcePull", batch, 2);
        }

        case LH_JKXR_FORCE_LIGHTNING: {
            if (now - g_lh.last_force_lightning_ms < 70ULL) return false;
            g_lh.last_force_lightning_ms = now;
            LH_EventPacket batch[4];
            size_t count = 0;
            bool emit_ems = (g_lh.last_force_lightning_ems_ms == 0ULL) ||
                            (now - g_lh.last_force_lightning_ems_ms >= LH_JKXR_EMS_PULSE_MIN_INTERVAL_MS);
            if (emit_ems) {
                g_lh.last_force_lightning_ems_ms = now;
            }
            const uint16_t vibro_sust_flags = (uint16_t)(
                LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED
            );
            if (two_handed) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                    vibro_sust_flags,
                    -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.32f,
                    0.92f * k, 0.96f, 265.0f, 45.0f, 105.0f, (uint8_t)LH_WAVE_SQUARE
                );
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                    vibro_sust_flags,
                    LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.32f,
                    0.92f * k, 0.96f, 265.0f, 45.0f, 105.0f, (uint8_t)LH_WAVE_SQUARE
                );
                if (emit_ems) {
                    const uint16_t ems_pulse_flags = (uint16_t)(
                        LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS | LH_FLAG_SUPPRESS_VIBRO
                    );
                    batch[count++] = lh_make_packet(
                        (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_LEFT,
                        ems_pulse_flags,
                        -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.32f,
                        0.88f * k, 0.98f, 275.0f, 45.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                    );
                    batch[count++] = lh_make_packet(
                        (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_ARM_RIGHT,
                        ems_pulse_flags,
                        LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.32f,
                        0.88f * k, 0.98f, 275.0f, 45.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                    );
                }
            } else {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                    vibro_sust_flags,
                    f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.32f,
                    0.90f * k, 0.96f, 265.0f, 45.0f, 105.0f, (uint8_t)LH_WAVE_SQUARE
                );
                if (emit_ems) {
                    batch[count++] = lh_make_packet(
                        (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                        (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS | LH_FLAG_SUPPRESS_VIBRO),
                        f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.32f,
                        0.86f * k, 0.98f, 275.0f, 45.0f, 55.0f, (uint8_t)LH_WAVE_SQUARE
                    );
                }
            }
            lh_mark_sustained_active(LH_JKXR_SUST_FORCE_LIGHTNING, now);
            return lh_emit_batch("ForceLightning", batch, count);
        }

        case LH_JKXR_FORCE_GRIP: {
            if (now - g_lh.last_force_grip_ms < 75ULL) return false;
            g_lh.last_force_grip_ms = now;
            LH_EventPacket batch[2];
            size_t count = 0;
            bool emit_ems = (g_lh.last_force_grip_ems_ms == 0ULL) ||
                            (now - g_lh.last_force_grip_ems_ms >= LH_JKXR_EMS_PULSE_MIN_INTERVAL_MS);
            if (emit_ems) {
                g_lh.last_force_grip_ems_ms = now;
            }
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED),
                f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                0.76f * k, 0.68f, 72.0f, -14.0f, 100.0f, (uint8_t)LH_WAVE_NOISE
            );
            if (emit_ems) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                    (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS | LH_FLAG_SUPPRESS_VIBRO),
                    f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                    0.72f * k, 0.72f, 76.0f, -14.0f, 55.0f, (uint8_t)LH_WAVE_TRIANGLE
                );
            }
            lh_mark_sustained_active(LH_JKXR_SUST_FORCE_GRIP, now);
            return lh_emit_batch("ForceGrip", batch, count);
        }

        case LH_JKXR_FORCE_DRAIN: {
            if (now - g_lh.last_force_drain_ms < 100ULL) return false;
            g_lh.last_force_drain_ms = now;
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                0.62f * k, 0.44f, 138.0f, -52.0f, 96.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.35f, 0.94f, 0.70f,
                0.48f * k, 0.28f, 84.0f, 30.0f, 120.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("ForceDrain", batch, 2);
        }

        case LH_JKXR_FORCE_HEAL: {
            if (now - g_lh.last_force_heal_ms < 200ULL) return false;
            g_lh.last_force_heal_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.95f, 0.88f,
                0.56f * k, 0.20f, 68.0f, 44.0f, 240.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("ForceHeal", &pkt);
        }

        case LH_JKXR_FORCE_SPEED: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.20f, 0.0f, 1.15f,
                0.76f * k, 0.56f, 84.0f, 96.0f, 230.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("ForceSpeed", &pkt);
        }

        case LH_JKXR_FORCE_JUMP: {
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_FEET,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, LH_TCS_FEET_Y, 0.0f, 0.65f,
                0.88f * k, 0.64f, 48.0f, 38.0f, 145.0f, (uint8_t)LH_WAVE_SINE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, -0.60f, 0.0f, 0.72f,
                0.56f * k, 0.42f, 64.0f, 45.0f, 130.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("ForceJump", batch, 2);
        }

        case LH_JKXR_FORCE_ABSORB: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.0f, 1.15f,
                0.68f * k, 0.34f, 118.0f, 62.0f, 220.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("ForceAbsorb", &pkt);
        }

        case LH_JKXR_FORCE_ABSORB_HIT: {
            if (now - g_lh.last_force_absorb_hit_ms < 90ULL) return false;
            g_lh.last_force_absorb_hit_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.32f, 0.92f, 0.90f,
                0.74f * k, 0.48f, 155.0f, 70.0f, 150.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("ForceAbsorbHit", &pkt);
        }

        case LH_JKXR_FORCE_PROTECT: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.0f, 1.18f,
                0.72f * k, 0.40f, 96.0f, 48.0f, 230.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("ForceProtect", &pkt);
        }

        case LH_JKXR_FORCE_PROTECT_HIT: {
            if (now - g_lh.last_force_protect_hit_ms < 90ULL) return false;
            g_lh.last_force_protect_hit_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.30f, 0.95f, 0.85f,
                0.68f * k, 0.56f, 185.0f, -60.0f, 120.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("ForceProtectHit", &pkt);
        }

        case LH_JKXR_FORCE_RAGE: {
            /* Central Z=0.0 maps symmetrically across front and back vest planes */
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
                0.0f, 0.22f, 0.0f, 1.25f,
                1.15f * k, 0.54f, 38.0f, 82.0f, 350.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("ForceRage", &pkt);
        }

        case LH_JKXR_FORCE_SENSE: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_HEAD,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, LH_TCS_HEAD_Y, 0.45f, 0.55f,
                0.38f * k, 0.26f, 132.0f, 54.0f, 195.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("ForceSense", &pkt);
        }

        case LH_JKXR_FORCE_MIND_TRICK: {
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, f_zone,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                f_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
                0.42f * k, 0.34f, 148.0f, 36.0f, 135.0f, (uint8_t)LH_WAVE_SINE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_HEAD,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, LH_TCS_HEAD_Y, 0.55f, 0.48f,
                0.32f * k, 0.24f, 120.0f, 40.0f, 165.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("ForceMindTrick", batch, 2);
        }

        default:
            return false;
    }
}

/* ============================================================================
 * 5. Environment & World Physics (LH_BUS_ENVIRONMENT, SUPPRESS_EMS)
 * ============================================================================ */

bool LH_JKXR_ProcessExplosion(
    const float explosion_pos[3],
    float radius,
    float damage,
    const float player_origin[3],
    int view_height,
    float player_yaw_deg
) {
    if (!lh_vec3_finite(explosion_pos) || !lh_vec3_finite(player_origin) || !isfinite(player_yaw_deg)) {
        return false;
    }

    uint64_t now = lh_now_ms();
    /* Do not double-fire when direct DamageExplosion already hit the player */
    if (g_lh.last_explosion_dmg_ms != 0 && (now - g_lh.last_explosion_dmg_ms) < 100ULL) {
        return false;
    }
    if (now - g_lh.last_explosion_ms < 85ULL) {
        return false;
    }

    float chest_z = player_origin[2] + ((view_height > 0) ? ((float)view_height * 0.38f) : 10.0f);
    float dx = explosion_pos[0] - player_origin[0];
    float dy = explosion_pos[1] - player_origin[1];
    float dz = explosion_pos[2] - chest_z;
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);

    const float max_radius = 650.0f;
    if (dist > max_radius) {
        return false;
    }

    g_lh.last_explosion_ms = now;

    float norm_dist = dist / max_radius;
    float falloff   = (1.0f - norm_dist) * (1.0f - norm_dist);
    float rad_scale = (isfinite(radius) && radius > 10.0f) ? lh_clampf(radius / 180.0f, 0.70f, 1.35f) : 1.0f;
    float dmg_scale = (isfinite(damage) && damage > 5.0f)  ? lh_clampf(damage / 100.0f, 0.55f, 1.35f) : 1.0f;
    float energy    = lh_clampf(falloff * rad_scale * dmg_scale * 1.12f, 0.16f, 1.22f);

    float yaw_rad = player_yaw_deg * (float)(M_PI / 180.0);
    float cos_y   = cosf(yaw_rad);
    float sin_y   = sinf(yaw_rad);
    float local_forward = dx * cos_y + dy * sin_y;
    float local_right   = dx * sin_y - dy * cos_y;

    float cx = 0.0f, cy = 0.0f, cz = 0.35f;
    if (dist > 1.0f) {
        cx = lh_clampf((local_right / dist) * 0.58f, -0.68f, 0.68f);
        cy = lh_clampf((dz / dist) * 0.45f, -0.55f, 0.55f);
        cz = lh_clampf((local_forward / dist) * 0.72f, -0.78f, 0.78f);
    }

    float base_hz = lh_clampf(36.0f - 10.0f * falloff, 26.0f, 38.0f);

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        cx, cy, cz,
        1.18f,
        energy,
        0.34f,
        base_hz,
        -10.0f,
        345.0f,
        (uint8_t)LH_WAVE_NOISE
    );
    return lh_emit_one("Explosion3D", &pkt);
}

bool LH_JKXR_ProcessScreenShake(float intensity, float duration_ms) {
    if (!isfinite(intensity) || intensity <= 0.10f) {
        return false;
    }

    uint64_t now = lh_now_ms();
    if (now - g_lh.last_shake_ms < 110ULL) {
        return false;
    }
    g_lh.last_shake_ms = now;

    /* OpenJK CGCam_Shake intensity typically spans 0.3..16.0 */
    float norm   = lh_clampf(intensity / 4.0f, 0.25f, 1.45f);
    float energy = lh_clampf(norm * 0.68f, 0.20f, 0.98f);
    float decay  = isfinite(duration_ms) ? lh_clampf(duration_ms, 150.0f, 520.0f) : 260.0f;
    float hz     = lh_clampf(26.0f + norm * 12.0f, 26.0f, 44.0f);

    /* Central torso (|z| < 0.25) -> LoomLiteEngine maps symmetrically to front + back vest planes */
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, -0.10f, 0.0f,
        1.25f,
        energy,
        0.28f,
        hz,
        -8.0f,
        decay,
        (uint8_t)LH_WAVE_NOISE
    );
    return lh_emit_one("ScreenShake", &pkt);
}

bool LH_JKXR_ProcessLanding(float impact_norm) {
    if (!isfinite(impact_norm) || impact_norm <= 0.15f) {
        return false;
    }

    uint64_t now = lh_now_ms();
    if (now - g_lh.last_landing_ms < 150ULL) {
        return false;
    }
    if (g_lh.last_fall_dmg_ms != 0 && (now - g_lh.last_fall_dmg_ms) < 140ULL) {
        return false;
    }
    g_lh.last_landing_ms = now;

    float k = lh_clampf(impact_norm, 0.25f, 1.25f);
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_FEET,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, LH_TCS_FEET_Y, 0.0f,
        0.48f,
        lh_clampf(0.32f + 0.36f * k, 0.26f, 0.74f),
        0.42f,
        50.0f,
        -14.0f,
        88.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("Landing", &pkt);
}

bool LH_JKXR_ProcessWaterSplash(bool submerged) {
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_water_ms < 220ULL) {
        return false;
    }
    g_lh.last_water_ms = now;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, submerged ? 0.35f : -0.45f, 0.0f,
        1.10f,
        submerged ? 0.44f : 0.32f,
        0.22f,
        submerged ? 54.0f : 78.0f,
        -18.0f,
        submerged ? 195.0f : 125.0f,
        (uint8_t)LH_WAVE_NOISE
    );
    return lh_emit_one("WaterSplash", &pkt);
}

bool LH_JKXR_ProcessFootstep(float speed_norm) {
    if (!g_lh.footsteps_enabled) {
        return false;
    }

    uint64_t now = lh_now_ms();
    if (now - g_lh.last_step_ms < 260ULL) {
        return false;
    }
    g_lh.last_step_ms = now;

    float sp = isfinite(speed_norm) ? lh_clampf(speed_norm, 0.35f, 1.25f) : 0.75f;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_FEET,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, LH_TCS_FEET_Y, 0.0f,
        0.34f,
        lh_clampf(0.18f * sp, 0.12f, 0.24f),
        0.35f,
        64.0f,
        -14.0f,
        60.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("Footstep", &pkt);
}

/* ============================================================================
 * 6. Pickups, Vitals & VR UI Feedback (Independent Debounce, SUPPRESS_EMS)
 * ============================================================================ */

bool LH_JKXR_ProcessPickup(LH_JKXR_PickupKind kind, int amount, bool right_handed) {
    uint64_t now = lh_now_ms();

    switch (kind) {
        case LH_JKXR_PICKUP_HEALTH: {
            if (amount <= 0) amount = 25;
            if (now - g_lh.last_pickup_health_ms < 150ULL) return false;
            g_lh.last_pickup_health_ms = now;
            float e = lh_clampf(0.28f + (float)amount * 0.014f, 0.28f, 0.66f);
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.95f, 0.70f,
                e, 0.22f, 76.0f, 36.0f, 165.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PickupHealth", &pkt);
        }

        case LH_JKXR_PICKUP_SHIELD: {
            if (amount <= 0) amount = 25;
            if (now - g_lh.last_pickup_shield_ms < 140ULL) return false;
            g_lh.last_pickup_shield_ms = now;
            float e = lh_clampf(0.32f + (float)amount * 0.014f, 0.32f, 0.72f);
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.90f, 0.85f,
                e, 0.38f, 132.0f, 58.0f, 155.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PickupShield", &pkt);
        }

        case LH_JKXR_PICKUP_AMMO: {
            if (now - g_lh.last_pickup_ammo_ms < 120ULL) return false;
            g_lh.last_pickup_ammo_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                right_handed ? 0.50f : -0.50f, -0.40f, 0.90f, 0.32f,
                0.34f, 0.68f, 140.0f, 22.0f, 65.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("PickupAmmo", &pkt);
        }

        case LH_JKXR_PICKUP_WEAPON: {
            if (now - g_lh.last_pickup_weapon_ms < 120ULL) return false;
            g_lh.last_pickup_weapon_ms = now;
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK,
                right_handed ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                right_handed ? LH_TCS_ARM_X : -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                0.42f, 0.72f, 152.0f, 25.0f, 55.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                right_handed ? 0.52f : -0.52f, -0.35f, 0.88f, 0.26f,
                0.34f, 0.58f, 120.0f, 20.0f, 55.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("PickupWeapon", batch, 2);
        }

        case LH_JKXR_PICKUP_ITEM: {
            if (now - g_lh.last_pickup_item_ms < 120ULL) return false;
            g_lh.last_pickup_item_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                right_handed ? -0.45f : 0.45f, -0.35f, 0.90f, 0.24f,
                0.30f, 0.58f, 160.0f, 28.0f, 44.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PickupItem", &pkt);
        }

        default:
            return false;
    }
}

bool LH_JKXR_ProcessUiEvent(
    LH_JKXR_UiEvent event_type,
    LH_JKXR_HandSel hand,
    bool right_handed
) {
    uint64_t now = lh_now_ms();
    bool is_right = lh_hand_is_right(hand, right_handed);
    float arm_x   = is_right ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float hand_x  = is_right ? LH_TCS_HAND_X : -LH_TCS_HAND_X;
    uint8_t arm_z = is_right ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    uint8_t hnd_z = is_right ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT;

    switch (event_type) {
        case LH_JKXR_UI_WEAPON_SWITCH: {
            if (now - g_lh.last_switch_ms < 100ULL) return false;
            g_lh.last_switch_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                right_handed ? 0.55f : -0.55f, -0.45f, 0.85f, 0.28f,
                0.28f, 0.86f, 142.0f, -22.0f, 38.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("WeaponSwitch", &pkt);
        }

        case LH_JKXR_UI_USE_BUTTON: {
            if (now - g_lh.last_use_ms < 150ULL) return false;
            g_lh.last_use_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, hnd_z,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                hand_x, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.15f,
                0.28f, 0.90f, 185.0f, -35.0f, 36.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("UseButton", &pkt);
        }

        case LH_JKXR_UI_SELECTOR_TICK: {
            if (now - g_lh.last_selector_ms < 55ULL) return false;
            g_lh.last_selector_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, hnd_z,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                hand_x, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.12f,
                0.22f, 0.90f, 200.0f, -28.0f, 35.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("SelectorTick", &pkt);
        }

        case LH_JKXR_UI_SCOPE_ZOOM: {
            if (now - g_lh.last_scope_ms < 100ULL) return false;
            g_lh.last_scope_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_HEAD,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                0.0f, LH_TCS_HEAD_Y, 0.65f, 0.25f,
                0.24f, 0.85f, 165.0f, 35.0f, 40.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("ScopeZoom", &pkt);
        }

        case LH_JKXR_UI_FLASHLIGHT: {
            /* Light-Amp Goggles / canonical "Flashlight" hash 0xE7060113 */
            if (now - g_lh.last_scope_ms < 100ULL) return false;
            g_lh.last_scope_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_HEAD,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                0.0f, LH_TCS_HEAD_Y, 0.70f, 0.22f,
                0.24f, 0.90f, 175.0f, -38.0f, 38.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("Flashlight", &pkt);
        }

        case LH_JKXR_UI_BACTA_HEAL: {
            if (now - g_lh.last_pickup_health_ms < 150ULL) return false;
            g_lh.last_pickup_health_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.95f, 0.78f,
                0.56f, 0.22f, 72.0f, 42.0f, 210.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("BactaHeal", &pkt);
        }

        case LH_JKXR_UI_SHIELD_STATION: {
            if (now - g_lh.last_station_ms < 130ULL) return false;
            g_lh.last_station_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.28f, 0.92f, 0.84f,
                0.44f, 0.34f, 136.0f, 48.0f, 145.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("ShieldStation", &pkt);
        }

        case LH_JKXR_UI_AMMO_STATION: {
            if (now - g_lh.last_station_ms < 130ULL) return false;
            g_lh.last_station_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, arm_z,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                0.32f, 0.64f, 152.0f, 26.0f, 52.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("AmmoStation", &pkt);
        }

        default:
            return false;
    }
}

/* ============================================================================
 * 7. Per-Frame Continuous Systems (Saber Ignite/Extinguish, 2H Lock, Heartbeat)
 * ============================================================================ */

void LH_JKXR_ProcessFrameState(
    uint64_t now_ms,
    bool in_game,
    bool is_dead,
    bool in_cinematic,
    int health,
    int shield,
    int force_power,
    bool right_handed,
    bool dual_sabers,
    bool weapon_stabilised,
    bool holding_saber,
    bool saber0_active,
    bool saber1_active,
    bool saber_in_flight
) {
    if (now_ms == 0) {
        now_ms = lh_now_ms();
    }
    g_lh.last_health      = health;
    g_lh.last_shield      = shield;
    g_lh.last_force_power = force_power;

    if (!in_game || is_dead || in_cinematic) {
        (void)LH_JKXR_StopAllSustained();
        g_lh.next_heartbeat_dub_ms = 0;
        g_lh.was_stabilised        = weapon_stabilised;
        g_lh.was_dead              = is_dead;
        g_lh.saber_state_valid     = false;
        g_lh.last_saber0_active    = saber0_active;
        g_lh.last_saber1_active    = saber1_active;
        g_lh.last_saber_in_flight  = saber_in_flight;
        return;
    }
    g_lh.was_dead = false;

    /* 0. Wave 6 StopByHash when any sustained saber/force loop goes idle */
    if (g_lh.active_sustained_mask != 0u) {
        static const uint64_t k_sust_timeouts_ms[4] = { 160ULL, 160ULL, 150ULL, 180ULL };
        uint32_t expired_mask = 0u;
        for (int i = 0; i < 4; ++i) {
            uint32_t bit = (1u << i);
            if ((g_lh.active_sustained_mask & bit) != 0u &&
                g_lh.sustained_last_tick_ms[i] != 0ULL &&
                now_ms >= g_lh.sustained_last_tick_ms[i] &&
                (now_ms - g_lh.sustained_last_tick_ms[i]) > k_sust_timeouts_ms[i]) {
                expired_mask |= bit;
            }
        }
        if (expired_mask != 0u) {
            (void)lh_stop_sustained_mask(expired_mask);
        }
    }

    /* 1. Two-handed weapon stabilisation lock-in click on off-hand arm */
    if (weapon_stabilised && !g_lh.was_stabilised) {
        bool off_right = !right_handed;
        LH_EventPacket pkt = lh_make_packet(
            (uint8_t)LH_BUS_UI_FEEDBACK,
            off_right ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            off_right ? LH_TCS_ARM_X : -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.16f,
            0.26f, 0.90f, 165.0f, -30.0f, 36.0f, (uint8_t)LH_WAVE_IMPULSE
        );
        (void)lh_emit_one("StabiliseLock", &pkt);
    }
    g_lh.was_stabilised = weapon_stabilised;

    /* 2. Lightsaber Ignite / Extinguish clean edge detection (suppressed during throw/catch flight) */
    if (holding_saber) {
        if (g_lh.saber_state_valid && !saber_in_flight && !g_lh.last_saber_in_flight) {
            bool s0_on  = saber0_active && !g_lh.last_saber0_active;
            bool s0_off = !saber0_active && g_lh.last_saber0_active;
            bool s1_on  = dual_sabers && saber1_active && !g_lh.last_saber1_active;
            bool s1_off = dual_sabers && !saber1_active && g_lh.last_saber1_active;

            if (s0_on && s1_on) {
                (void)LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_IGNITE, LH_JKXR_HAND_BOTH, right_handed, 1.0f);
            } else if (s0_on) {
                (void)LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_IGNITE, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
            } else if (s1_on) {
                (void)LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_IGNITE, LH_JKXR_HAND_OFFHAND, right_handed, 1.0f);
            } else if (s0_off && s1_off) {
                (void)LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_EXTINGUISH, LH_JKXR_HAND_BOTH, right_handed, 1.0f);
            } else if (s0_off) {
                (void)LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_EXTINGUISH, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
            } else if (s1_off) {
                (void)LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_EXTINGUISH, LH_JKXR_HAND_OFFHAND, right_handed, 1.0f);
            }
        }
        g_lh.saber_state_valid = true;
    } else {
        g_lh.saber_state_valid = false;
    }
    g_lh.last_saber0_active   = saber0_active;
    g_lh.last_saber1_active   = saber1_active;
    g_lh.last_saber_in_flight = saber_in_flight;

    /* 3. Dynamic Low-HP Heartbeat (lub-dub at (-0.30, 0.65, 0.95), HP 1..35, 72..132 BPM) */
    if (g_lh.heartbeat_enabled && health > 0 && health <= 35) {
        if (g_lh.next_heartbeat_dub_ms != 0 && now_ms >= g_lh.next_heartbeat_dub_ms) {
            LH_EventPacket dub = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z,
                0.24f,
                g_lh.pending_dub_energy,
                0.26f, 44.0f, -8.0f, 110.0f, (uint8_t)LH_WAVE_SINE
            );
            (void)lh_emit_one("HeartbeatDub", &dub);
            g_lh.next_heartbeat_dub_ms = 0;
        } else {
            /* 5 HP -> 454 ms (~132 BPM), 35 HP -> 830 ms (~72 BPM) */
            int clamped_hp = (health < 5) ? 5 : health;
            uint64_t interval_ms = (uint64_t)(454 + ((clamped_hp - 5) * 376) / 30);
            if (g_lh.last_heartbeat_ms == 0 || now_ms - g_lh.last_heartbeat_ms >= interval_ms) {
                g_lh.last_heartbeat_ms = now_ms;
                float urgency = lh_clampf((36.0f - (float)health) / 31.0f, 0.25f, 1.0f);
                float lub_e   = 0.28f + 0.42f * urgency;
                g_lh.pending_dub_energy    = lub_e * 0.72f;
                g_lh.next_heartbeat_dub_ms = now_ms + (uint64_t)(135 - (int)(35.0f * urgency));

                LH_EventPacket lub = lh_make_packet(
                    (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z,
                    0.26f,
                    lub_e,
                    0.30f, 54.0f, -10.0f, 130.0f, (uint8_t)LH_WAVE_SINE
                );
                (void)lh_emit_one("HeartbeatLub", &lub);
            }
        }
    } else {
        g_lh.next_heartbeat_dub_ms = 0;
    }
}

/* ============================================================================
 * 8. Interactive Console Test Effects (`lh_test <effect>`)
 * ============================================================================ */

bool LH_JKXR_TriggerTestEffect(
    const char *effect_name,
    bool right_handed,
    bool weapon_stabilised
) {
    if (!effect_name || effect_name[0] == '\0') {
        lh_printf(
            "Usage: lh_test <effect>\n"
            "  Damage:  front back left right headshot saber_dmg blaster_dmg disruptor_dmg shock grip drain shield shield_break fall burn drown gas crush death\n"
            "  Saber:   ignite extinguish swing clash lock deflect hit_flesh hit_droid scrape throw catch\n"
            "  Weapons: baton melee bryar bryar_charged blaster blaster_alt disruptor sniper bowcaster bowcaster_charged repeater repeater_alt demp2 demp2_overload flechette flechette_mine rocket concussion concussion_beam thermal tripmine detpack detpack_det emplaced vehicle charge\n"
            "  Force:   push pull lightning force_grip force_drain heal speed jump absorb absorb_hit protect protect_hit rage sense mindtrick\n"
            "  World:   explosion shake landing water footstep heartbeat bacta shield_station ammo_station pickup_health pickup_shield pickup_ammo pickup_weapon pickup_item switch use selector scope flashlight\n"
        );
        return false;
    }

    const float origin[3] = { 0.0f, 0.0f, 0.0f };
    const float dir_front[3] = { -1.0f, 0.0f, 0.0f };
    const float dir_back[3]  = {  1.0f, 0.0f, 0.0f };
    const float dir_left[3]  = {  0.0f, -1.0f, 0.0f };
    const float dir_right[3] = {  0.0f,  1.0f, 0.0f };

    /* Directional damage */
    if (lh_strcasecmp(effect_name, "front") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 24, 0, 0, 0, LH_MOD_BLASTER, LH_HL_CHEST);
    }
    if (lh_strcasecmp(effect_name, "back") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_back, NULL, NULL, 24, 0, 0, 0, LH_MOD_BLASTER, LH_HL_BACK);
    }
    if (lh_strcasecmp(effect_name, "left") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_left, NULL, NULL, 24, 0, 0, 0, LH_MOD_BLASTER, LH_HL_NONE);
    }
    if (lh_strcasecmp(effect_name, "right") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_right, NULL, NULL, 24, 0, 0, 0, LH_MOD_BLASTER, LH_HL_NONE);
    }
    if (lh_strcasecmp(effect_name, "headshot") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 35, 0, 0, 0, LH_MOD_SNIPER, LH_HL_HEAD);
    }
    if (lh_strcasecmp(effect_name, "saber_dmg") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 32, 0, 0, 0, LH_MOD_SABER, LH_HL_CHEST_RT);
    }
    if (lh_strcasecmp(effect_name, "blaster_dmg") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 22, 0, 0, 0, LH_MOD_BLASTER, LH_HL_CHEST);
    }
    if (lh_strcasecmp(effect_name, "disruptor_dmg") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 40, 0, 0, 0, LH_MOD_SNIPER, LH_HL_CHEST);
    }
    if (lh_strcasecmp(effect_name, "shock") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 26, 0, 0, 0, LH_MOD_ELECTROCUTE, LH_HL_CHEST);
    }
    if (lh_strcasecmp(effect_name, "grip") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 18, 0, 0, 0, LH_MOD_FORCE_GRIP, LH_HL_NONE);
    }
    if (lh_strcasecmp(effect_name, "drain") == 0) {
#ifndef JK2_MODE
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 18, 0, 0, 0, LH_MOD_FORCE_DRAIN, LH_HL_NONE);
#else
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 18, 0, 0, 0, LH_MOD_FORCE_GRIP, LH_HL_NONE);
#endif
    }
    if (lh_strcasecmp(effect_name, "shield") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 4, 20, 35, 0, LH_MOD_BLASTER, LH_HL_CHEST);
    }
    if (lh_strcasecmp(effect_name, "shield_break") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, NULL, NULL, 10, 15, 0, 0, LH_MOD_BLASTER, LH_HL_CHEST);
    }
    if (lh_strcasecmp(effect_name, "fall") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 25, 0, 0, 0, LH_MOD_FALLING, LH_HL_NONE);
    }
    if (lh_strcasecmp(effect_name, "burn") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 15, 0, 0, 0, LH_MOD_LAVA, LH_HL_NONE);
    }
    if (lh_strcasecmp(effect_name, "drown") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 12, 0, 0, 0, LH_MOD_WATER, LH_HL_NONE);
    }
    if (lh_strcasecmp(effect_name, "gas") == 0) {
#ifndef JK2_MODE
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 12, 0, 0, 0, LH_MOD_GAS, LH_HL_NONE);
#else
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 12, 0, 0, 0, LH_MOD_SLIME, LH_HL_NONE);
#endif
    }
    if (lh_strcasecmp(effect_name, "crush") == 0) {
        return LH_JKXR_ProcessDamage(origin, 0.0f, 24, NULL, NULL, NULL, 30, 0, 0, 0, LH_MOD_CRUSH, LH_HL_NONE);
    }
    if (lh_strcasecmp(effect_name, "death") == 0) {
        g_lh.was_dead = false;
        return LH_JKXR_ProcessDeath();
    }

    /* Saber */
    if (lh_strcasecmp(effect_name, "ignite") == 0) {
        g_lh.last_saber_ignite_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_IGNITE, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "extinguish") == 0) {
        g_lh.last_saber_ignite_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_EXTINGUISH, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "swing") == 0) {
        g_lh.last_saber_swing_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_SWING, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "clash") == 0) {
        g_lh.last_saber_clash_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_CLASH, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "lock") == 0) {
        g_lh.last_saber_lock_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_LOCK, LH_JKXR_HAND_BOTH, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "deflect") == 0) {
        g_lh.last_saber_deflect_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_DEFLECT, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "hit_flesh") == 0) {
        g_lh.last_saber_hit_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_HIT_FLESH, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "hit_droid") == 0) {
        g_lh.last_saber_hit_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_HIT_DROID, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "scrape") == 0) {
        g_lh.last_saber_scrape_ms = 0;
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_SCRAPE_WALL, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "throw") == 0) {
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_THROW, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "catch") == 0) {
        return LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_CATCH, LH_JKXR_HAND_DOMINANT, right_handed, 1.0f);
    }

    /* Weapons */
    if (lh_strcasecmp(effect_name, "baton") == 0)             return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_STUN_BATON, false, 0.0f, right_handed, false);
    if (lh_strcasecmp(effect_name, "melee") == 0)             return LH_JKXR_ProcessMelee(LH_JKXR_HAND_DOMINANT, right_handed, true);
    if (lh_strcasecmp(effect_name, "bryar") == 0)             return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_BRYAR_PISTOL, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "bryar_charged") == 0)     return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_BRYAR_PISTOL, true, 1.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "blaster") == 0)           return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_E11_BLASTER, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "blaster_alt") == 0)       return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_E11_BLASTER, true, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "disruptor") == 0)         return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DISRUPTOR, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "sniper") == 0)            return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DISRUPTOR, true, 1.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "bowcaster") == 0)         return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_BOWCASTER, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "bowcaster_charged") == 0) return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_BOWCASTER, false, 1.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "repeater") == 0)          return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_HEAVY_REPEATER, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "repeater_alt") == 0)      return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_HEAVY_REPEATER, true, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "demp2") == 0)             return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DEMP2, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "demp2_overload") == 0)    return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DEMP2, true, 1.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "flechette") == 0)         return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_FLECHETTE, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "flechette_mine") == 0)    return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_FLECHETTE, true, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "rocket") == 0)            return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_ROCKET_LAUNCHER, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "concussion") == 0)        return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_CONCUSSION, false, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "concussion_beam") == 0)   return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_CONCUSSION, true, 0.0f, right_handed, weapon_stabilised);
    if (lh_strcasecmp(effect_name, "thermal") == 0)           return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_THERMAL, false, 0.0f, right_handed, false);
    if (lh_strcasecmp(effect_name, "tripmine") == 0)          return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_TRIP_MINE, false, 0.0f, right_handed, false);
    if (lh_strcasecmp(effect_name, "detpack") == 0)           return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DET_PACK, false, 0.0f, right_handed, false);
    if (lh_strcasecmp(effect_name, "detpack_det") == 0)       return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DET_PACK, true, 0.0f, right_handed, false);
    if (lh_strcasecmp(effect_name, "emplaced") == 0)          return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_EMPLACED_GUN, false, 0.0f, right_handed, true);
    if (lh_strcasecmp(effect_name, "vehicle") == 0)           return LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_VEHICLE, false, 0.0f, right_handed, true);
    if (lh_strcasecmp(effect_name, "charge") == 0) {
        g_lh.last_weapon_charge_ms = 0;
        return LH_JKXR_ProcessWeaponCharge(right_handed, 0.8f);
    }

    /* Force powers */
    if (lh_strcasecmp(effect_name, "push") == 0)       return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_PUSH, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "pull") == 0)       return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_PULL, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "lightning") == 0) {
        g_lh.last_force_lightning_ms = 0;
        return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_LIGHTNING, right_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "force_grip") == 0) {
        g_lh.last_force_grip_ms = 0;
        return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_GRIP, right_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "force_drain") == 0) {
        g_lh.last_force_drain_ms = 0;
        return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_DRAIN, right_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "heal") == 0) {
        g_lh.last_force_heal_ms = 0;
        return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_HEAL, right_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "speed") == 0)      return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_SPEED, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "jump") == 0)       return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_JUMP, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "absorb") == 0)     return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_ABSORB, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "absorb_hit") == 0) {
        g_lh.last_force_absorb_hit_ms = 0;
        return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_ABSORB_HIT, right_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "protect") == 0)    return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_PROTECT, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "protect_hit") == 0) {
        g_lh.last_force_protect_hit_ms = 0;
        return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_PROTECT_HIT, right_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "rage") == 0)       return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_RAGE, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "sense") == 0)      return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_SENSE, right_handed, false, 1.0f);
    if (lh_strcasecmp(effect_name, "mindtrick") == 0)  return LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_MIND_TRICK, right_handed, false, 1.0f);

    /* World, vitals, pickups & UI */
    if (lh_strcasecmp(effect_name, "explosion") == 0) {
        const float exp_pos[3] = { 160.0f, 45.0f, 10.0f };
        g_lh.last_explosion_ms = 0;
        g_lh.last_explosion_dmg_ms = 0;
        return LH_JKXR_ProcessExplosion(exp_pos, 180.0f, 100.0f, origin, 24, 0.0f);
    }
    if (lh_strcasecmp(effect_name, "shake") == 0) {
        g_lh.last_shake_ms = 0;
        return LH_JKXR_ProcessScreenShake(3.2f, 300.0f);
    }
    if (lh_strcasecmp(effect_name, "landing") == 0) {
        g_lh.last_landing_ms = 0;
        g_lh.last_fall_dmg_ms = 0;
        return LH_JKXR_ProcessLanding(0.8f);
    }
    if (lh_strcasecmp(effect_name, "water") == 0) {
        g_lh.last_water_ms = 0;
        return LH_JKXR_ProcessWaterSplash(true);
    }
    if (lh_strcasecmp(effect_name, "footstep") == 0) {
        bool prev = g_lh.footsteps_enabled;
        g_lh.footsteps_enabled = true;
        g_lh.last_step_ms = 0;
        bool ok = LH_JKXR_ProcessFootstep(1.0f);
        g_lh.footsteps_enabled = prev;
        return ok;
    }
    if (lh_strcasecmp(effect_name, "heartbeat") == 0) {
        LH_EventPacket lub = lh_make_packet(
            (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z, 0.26f,
            0.65f, 0.30f, 54.0f, -10.0f, 130.0f, (uint8_t)LH_WAVE_SINE
        );
        return lh_emit_one("HeartbeatLub", &lub);
    }
    if (lh_strcasecmp(effect_name, "bacta") == 0) {
        g_lh.last_pickup_health_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_BACTA_HEAL, LH_JKXR_HAND_DOMINANT, right_handed);
    }
    if (lh_strcasecmp(effect_name, "shield_station") == 0) {
        g_lh.last_station_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_SHIELD_STATION, LH_JKXR_HAND_DOMINANT, right_handed);
    }
    if (lh_strcasecmp(effect_name, "ammo_station") == 0) {
        g_lh.last_station_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_AMMO_STATION, LH_JKXR_HAND_DOMINANT, right_handed);
    }
    if (lh_strcasecmp(effect_name, "pickup_health") == 0) {
        g_lh.last_pickup_health_ms = 0;
        return LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_HEALTH, 25, right_handed);
    }
    if (lh_strcasecmp(effect_name, "pickup_shield") == 0) {
        g_lh.last_pickup_shield_ms = 0;
        return LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_SHIELD, 25, right_handed);
    }
    if (lh_strcasecmp(effect_name, "pickup_ammo") == 0) {
        g_lh.last_pickup_ammo_ms = 0;
        return LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_AMMO, 20, right_handed);
    }
    if (lh_strcasecmp(effect_name, "pickup_weapon") == 0) {
        g_lh.last_pickup_weapon_ms = 0;
        return LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_WEAPON, 1, right_handed);
    }
    if (lh_strcasecmp(effect_name, "pickup_item") == 0) {
        g_lh.last_pickup_item_ms = 0;
        return LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_ITEM, 1, right_handed);
    }
    if (lh_strcasecmp(effect_name, "switch") == 0) {
        g_lh.last_switch_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_WEAPON_SWITCH, LH_JKXR_HAND_DOMINANT, right_handed);
    }
    if (lh_strcasecmp(effect_name, "use") == 0) {
        g_lh.last_use_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_USE_BUTTON, LH_JKXR_HAND_DOMINANT, right_handed);
    }
    if (lh_strcasecmp(effect_name, "selector") == 0) {
        g_lh.last_selector_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_SELECTOR_TICK, LH_JKXR_HAND_DOMINANT, right_handed);
    }
    if (lh_strcasecmp(effect_name, "scope") == 0) {
        g_lh.last_scope_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_SCOPE_ZOOM, LH_JKXR_HAND_DOMINANT, right_handed);
    }
    if (lh_strcasecmp(effect_name, "flashlight") == 0) {
        g_lh.last_scope_ms = 0;
        return LH_JKXR_ProcessUiEvent(LH_JKXR_UI_FLASHLIGHT, LH_JKXR_HAND_DOMINANT, right_handed);
    }

    lh_printf("[LibreHaptics] Unknown lh_test effect '%s'. Run 'lh_test' without arguments for list.\n", effect_name);
    return false;
}
