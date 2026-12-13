/**
 * Native C++17 Unit & UDP Loopback Integration Test Suite for JKXR LibreHaptics
 *
 * Compiled and executed TWICE by build_jkxr_lh.sh:
 *   1. Jedi Academy mode (default)
 *   2. Jedi Outcast mode (-DJK2_MODE)
 *
 * Verifies:
 *  1. Strict 64-byte LH_EventPacket ABI v1.1 layout, byte offsets (0x00..0x3C), and EMS flags
 *  2. FNV-1a (32-bit, lowercase ASCII) parity vectors ("Flashlight" == 0xE7060113, "Shotgun2x" == 0x850757E7)
 *  3. OpenJK 3D (+X front, +Y left, +Z up) -> pure TCS unit cylinder (ux, y, uz) projection & NaN guards
 *  4. JKA & JKO (-DJK2_MODE) MOD / Weapon / ForcePower enum mappers
 *  5. Ghoul2 hitLoc anatomy, 1-packet lateral flanks, DamageShield + ShieldBreak, G_Damage -> CG_DamageFeedback dedup, lethal order
 *  6. All 11 Lightsaber effects (hand/dual-saber/staff routing, distinct effect_hash, explicit EMS flags)
 *  7. Full Star Wars arsenal (primary/alt, charge scaling, 2H stabilisation, shoulder decay >= 58ms, RocketLauncher back-blast)
 *  8. All Jedi & Sith Force powers (off-hand Force hand, 2H Lightning, ForceJump on feet, ForceSense on head, cvar gating)
 *  9. Environment, vitals, independent pickup debounces, frame state (saber edges, flight guard, 2H lock, lub-dub heartbeat)
 * 10. All lh_test triggers over real non-blocking POSIX UDP loopback + full tag hash uniqueness check
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cmath>
#include <limits>
#include <set>
#include <string>
#include <vector>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "VrLibreHaptics.h"

static int g_tests_passed = 0;
static int g_tests_failed = 0;

#define EXPECT_TRUE(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] %s (line %d): %s\n", __func__, __LINE__, (msg)); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define EXPECT_NEAR(val, exp, tol, msg) do { \
    float _v = static_cast<float>(val), _e = static_cast<float>(exp), _t = static_cast<float>(tol); \
    if (fabsf(_v - _e) > _t) { \
        fprintf(stderr, "  [FAIL] %s (line %d): %s (got %.3f, expected %.3f +/- %.3f)\n", \
                __func__, __LINE__, (msg), _v, _e, _t); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

static int g_rx_fd = -1;
static uint16_t g_rx_port = 0;

static void drain_rx() {
    uint8_t tmp[1024];
    while (recv(g_rx_fd, tmp, sizeof(tmp), MSG_DONTWAIT) > 0) {}
}

static size_t recv_packets(LH_EventPacket *out, size_t max_pkts) {
    uint8_t buf[LH_PACKET_SIZE_BYTES * 16];
    ssize_t n = recv(g_rx_fd, buf, sizeof(buf), 0);
    if (n <= 0 || (n % LH_PACKET_SIZE_BYTES) != 0) {
        return 0;
    }
    size_t count = static_cast<size_t>(n) / LH_PACKET_SIZE_BYTES;
    if (count > max_pkts) count = max_pkts;
    memcpy(out, buf, count * LH_PACKET_SIZE_BYTES);
    return count;
}

static bool has_exclusive_ems_flag(uint16_t flags) {
    bool pref = (flags & LH_FLAG_PREFER_EMS) != 0;
    bool supp = (flags & LH_FLAG_SUPPRESS_EMS) != 0;
    return pref != supp;
}

static bool packet_sanity_ok(const LH_EventPacket &p) {
    if (p.payload_type != LH_PAYLOAD_PARAMETRIC) return false;
    if (!has_exclusive_ems_flag(p.flags)) return false;
    if (!std::isfinite(p.entry_pos[0]) || !std::isfinite(p.entry_pos[1]) || !std::isfinite(p.entry_pos[2])) return false;
    if (!std::isfinite(p.spread_radius) || p.spread_radius < 0.01f || p.spread_radius > 2.50f) return false;
    if ((p.flags & LH_FLAG_PENETRATION) != 0u) {
        const float ex = p.payload.trajectory.exit_dir[0];
        const float ey = p.payload.trajectory.exit_dir[1];
        const float ez = p.payload.trajectory.exit_dir[2];
        if (!std::isfinite(ex) || !std::isfinite(ey) || !std::isfinite(ez)) return false;
        const float elen = sqrtf(ex * ex + ey * ey + ez * ez);
        if (elen < 0.90f || elen > 1.10f) return false;
        if (!std::isfinite(p.payload.trajectory.penetration_depth) ||
            p.payload.trajectory.penetration_depth <= 0.0f ||
            p.payload.trajectory.penetration_depth > 2.0f) return false;
        if (!std::isfinite(p.payload.trajectory.exit_energy) ||
            p.payload.trajectory.exit_energy <= 0.0f ||
            p.payload.trajectory.exit_energy > 2.0f) return false;
        for (size_t i = 0; i < 8; ++i) {
            if (p.payload.trajectory.reserved[i] != 0u) return false;
        }
        return true;
    }
    if (!std::isfinite(p.payload.synth.energy) || p.payload.synth.energy < 0.0f || p.payload.synth.energy > 2.0f) return false;
    if (!std::isfinite(p.payload.synth.base_freq_hz) || p.payload.synth.base_freq_hz < 5.0f || p.payload.synth.base_freq_hz > 500.0f) return false;
    if (!std::isfinite(p.payload.synth.decay_ms) || p.payload.synth.decay_ms < 10.0f || p.payload.synth.decay_ms > 2000.0f) return false;
    if (p.payload.synth.effect_hash == 0u) return false;
    return true;
}

static void setup_loopback_rx() {
    g_rx_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_rx_fd < 0) {
        perror("socket");
        exit(1);
    }
    struct timeval tv = { 0, 250000 }; /* 250ms timeout */
    setsockopt(g_rx_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* ephemeral port */

    if (bind(g_rx_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        exit(1);
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(g_rx_fd, reinterpret_cast<struct sockaddr *>(&addr), &alen) != 0) {
        perror("getsockname");
        exit(1);
    }
    g_rx_port = ntohs(addr.sin_port);

    LH_JKXR_Init();
    LH_JKXR_Config cfg;
    cfg.enable    = true;
    cfg.host      = "127.0.0.1";
    cfg.port      = static_cast<int>(g_rx_port);
    cfg.intensity = 1.0f;
    cfg.heartbeat = true;
    cfg.force_fx  = true;
    cfg.saber_fx  = true;
    cfg.footsteps = false;
    cfg.debug     = false;
    LH_JKXR_SyncConfig(&cfg);
}

static void test_abi_layout_and_hashes() {
    EXPECT_TRUE(sizeof(LH_EventPacket) == 64, "LH_EventPacket must be exactly 64 bytes");
    EXPECT_TRUE(offsetof(LH_EventPacket, target_display_time_ns) == 0x00, "offset 0x00");
    EXPECT_TRUE(offsetof(LH_EventPacket, sequence_id) == 0x08, "offset 0x08");
    EXPECT_TRUE(offsetof(LH_EventPacket, bus_id) == 0x0C, "offset 0x0C");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload_type) == 0x0D, "offset 0x0D");
    EXPECT_TRUE(offsetof(LH_EventPacket, zone_hint) == 0x0E, "offset 0x0E");
    EXPECT_TRUE(offsetof(LH_EventPacket, reserved_byte) == 0x0F, "offset 0x0F");
    EXPECT_TRUE(offsetof(LH_EventPacket, flags) == 0x10, "offset 0x10");
    EXPECT_TRUE(offsetof(LH_EventPacket, reserved_flags) == 0x12, "offset 0x12");
    EXPECT_TRUE(offsetof(LH_EventPacket, entry_pos) == 0x14, "offset 0x14");
    EXPECT_TRUE(offsetof(LH_EventPacket, spread_radius) == 0x20, "offset 0x20");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.energy) == 0x24, "offset 0x24");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.attack_sharpness) == 0x28, "offset 0x28");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.base_freq_hz) == 0x2C, "offset 0x2C");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.freq_glide_hz) == 0x30, "offset 0x30");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.decay_ms) == 0x34, "offset 0x34");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.wave_shape) == 0x38, "offset 0x38");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.effect_hash) == 0x3C, "offset 0x3C (60)");

    EXPECT_TRUE(LH_FLAG_ACTIVE_BRAKING == 0x0001, "ACTIVE_BRAKING");
    EXPECT_TRUE(LH_FLAG_BYPASS_LIMITER == 0x0002, "BYPASS_LIMITER");
    EXPECT_TRUE(LH_FLAG_PENETRATION    == 0x0004, "PENETRATION");
    EXPECT_TRUE(LH_FLAG_HEADSHOT       == 0x0008, "HEADSHOT");
    EXPECT_TRUE(LH_FLAG_PREFER_EMS     == 0x0010, "PREFER_EMS");
    EXPECT_TRUE(LH_FLAG_SUPPRESS_EMS   == 0x0020, "SUPPRESS_EMS");

    EXPECT_TRUE(lh_fnv1a_hash(nullptr) == 0u, "NULL -> 0");
    EXPECT_TRUE(lh_fnv1a_hash("") == 0u, "empty -> 0");
    EXPECT_TRUE(lh_fnv1a_hash("Flashlight") == 0xE7060113u, "Flashlight parity vector");
    EXPECT_TRUE(lh_fnv1a_hash("flashlight") == 0xE7060113u, "Flashlight lowercase parity");
    EXPECT_TRUE(lh_fnv1a_hash("Shotgun2x")  == 0x850757E7u, "Shotgun2x parity vector");
    EXPECT_TRUE(lh_fnv1a_hash("SHOTGUN2X")  == 0x850757E7u, "Shotgun2x uppercase parity");

    g_tests_passed++;
}

static void test_tcs_projection() {
    /* OpenJK facing +X (yaw=0): front=+X, left=+Y, right=-Y, back=-X */
    LH_JKXR_TcsHitPoint front = LH_JKXR_ProjectWorldDelta(80.0f, 0.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(front.x, 0.0f, 0.01f, "front X");
    EXPECT_NEAR(front.z, 1.0f, 0.01f, "front Z");
    EXPECT_TRUE(front.zone_hint == LH_ZONE_TORSO && !front.is_headshot, "front torso");

    LH_JKXR_TcsHitPoint back = LH_JKXR_ProjectWorldDelta(-80.0f, 0.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(back.x, 0.0f, 0.01f, "back X");
    EXPECT_NEAR(back.z, -1.0f, 0.01f, "back Z");

    /* Pure unit cylinder on flanks: NO Z flattening */
    LH_JKXR_TcsHitPoint right_side = LH_JKXR_ProjectWorldDelta(0.0f, -80.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(right_side.x, 1.0f, 0.01f, "right flank X=+1.0");
    EXPECT_NEAR(right_side.z, 0.0f, 0.01f, "right flank Z=0.0");

    LH_JKXR_TcsHitPoint left_side = LH_JKXR_ProjectWorldDelta(0.0f, 80.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(left_side.x, -1.0f, 0.01f, "left flank X=-1.0");
    EXPECT_NEAR(left_side.z, 0.0f, 0.01f, "left flank Z=0.0");

    /* 45-deg front-right diagonal on pure cylinder */
    LH_JKXR_TcsHitPoint diag = LH_JKXR_ProjectWorldDelta(60.0f, -60.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(diag.x, 0.7071f, 0.01f, "45-deg front-right X");
    EXPECT_NEAR(diag.z, 0.7071f, 0.01f, "45-deg front-right Z");

    /* Facing +Y (yaw=90): front=+Y, right=+X */
    LH_JKXR_TcsHitPoint y90_f = LH_JKXR_ProjectWorldDelta(0.0f, 60.0f, 0.0f, 90.0f, true);
    EXPECT_NEAR(y90_f.z, 1.0f, 0.01f, "yaw90 front Z=+1.0");
    LH_JKXR_TcsHitPoint y90_r = LH_JKXR_ProjectWorldDelta(60.0f, 0.0f, 0.0f, 90.0f, true);
    EXPECT_NEAR(y90_r.x, 1.0f, 0.01f, "yaw90 right X=+1.0");
    EXPECT_NEAR(y90_r.z, 0.0f, 0.01f, "yaw90 right Z=0.0");

    /* Facing -X (yaw=180): right=+Y */
    LH_JKXR_TcsHitPoint y180_r = LH_JKXR_ProjectWorldDelta(0.0f, 60.0f, 0.0f, 180.0f, true);
    EXPECT_NEAR(y180_r.x, 1.0f, 0.01f, "yaw180 right X=+1.0");
    EXPECT_NEAR(y180_r.z, 0.0f, 0.01f, "yaw180 right Z=0.0");

    /* Calibrated Head & Feet anchors */
    LH_JKXR_TcsHitPoint head = LH_JKXR_ProjectWorldDelta(40.0f, 0.0f, 16.0f, 0.0f, true);
    EXPECT_TRUE(head.zone_hint == LH_ZONE_HEAD && head.is_headshot, "head zone");
    EXPECT_NEAR(head.y, 1.35f, 0.01f, "head Y=+1.35");

    LH_JKXR_TcsHitPoint feet = LH_JKXR_ProjectWorldDelta(30.0f, 0.0f, -24.0f, 0.0f, true);
    EXPECT_TRUE(feet.zone_hint == LH_ZONE_FEET, "feet zone");
    EXPECT_NEAR(feet.y, -1.25f, 0.01f, "feet Y=-1.25");

    /* NaN guard */
    float qnan = std::numeric_limits<float>::quiet_NaN();
    LH_JKXR_TcsHitPoint safe = LH_JKXR_ProjectWorldDelta(qnan, qnan, 0.0f, qnan, true);
    EXPECT_TRUE(std::isfinite(safe.x) && std::isfinite(safe.y) && std::isfinite(safe.z), "NaN safe");
    EXPECT_TRUE(safe.zone_hint == LH_ZONE_TORSO, "NaN fallback torso");

    g_tests_passed++;
}

static void test_jka_vs_jko_enum_mappers() {
    /* Common across JKA & JKO */
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_SABER, 0) == LH_JKXR_DMG_SABER, "MOD_SABER");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_BLASTER, 0) == LH_JKXR_DMG_BLASTER, "MOD_BLASTER");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_SNIPER, 0) == LH_JKXR_DMG_DISRUPTOR, "MOD_SNIPER");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_DEMP2, 0) == LH_JKXR_DMG_SHOCK, "MOD_DEMP2");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_ELECTROCUTE, 0) == LH_JKXR_DMG_SHOCK, "MOD_ELECTROCUTE");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_FORCE_GRIP, 0) == LH_JKXR_DMG_FORCE_GRIP, "MOD_FORCE_GRIP");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_ROCKET, 0) == LH_JKXR_DMG_EXPLOSION, "MOD_ROCKET");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_FALLING, 0) == LH_JKXR_DMG_FALL, "MOD_FALLING");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_WATER, 0) == LH_JKXR_DMG_DROWN, "MOD_WATER");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_LAVA, 0) == LH_JKXR_DMG_BURN, "MOD_LAVA");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_CRUSH, 0) == LH_JKXR_DMG_CRUSH, "MOD_CRUSH");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_UNKNOWN, 0x00000001) == LH_JKXR_DMG_EXPLOSION, "generic radius -> explosion");

    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(1) == LH_JKXR_WEAP_SABER, "WP_SABER");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(2) == LH_JKXR_WEAP_BRYAR_PISTOL, "WP 2 = Bryar/BlasterPistol");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(3) == LH_JKXR_WEAP_E11_BLASTER, "WP_BLASTER");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(4) == LH_JKXR_WEAP_DISRUPTOR, "WP_DISRUPTOR");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(5) == LH_JKXR_WEAP_BOWCASTER, "WP_BOWCASTER");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(6) == LH_JKXR_WEAP_HEAVY_REPEATER, "WP_REPEATER");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(7) == LH_JKXR_WEAP_DEMP2, "WP_DEMP2");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(8) == LH_JKXR_WEAP_FLECHETTE, "WP_FLECHETTE");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(9) == LH_JKXR_WEAP_ROCKET_LAUNCHER, "WP_ROCKET_LAUNCHER");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(10) == LH_JKXR_WEAP_THERMAL, "WP_THERMAL");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(11) == LH_JKXR_WEAP_TRIP_MINE, "WP_TRIP_MINE");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(12) == LH_JKXR_WEAP_DET_PACK, "WP_DET_PACK");

#ifdef JK2_MODE
    /* Jedi Outcast specific enum indices */
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(13) == LH_JKXR_WEAP_STUN_BATON, "JKO WP 13 = Stun Baton");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(15) == LH_JKXR_WEAP_EMPLACED_GUN, "JKO WP 15 = Emplaced Gun");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(18) == LH_JKXR_WEAP_VEHICLE, "JKO WP 18 = AT-ST Main");
    EXPECT_TRUE(LH_JKXR_MapOpenJkForcePower(11) == LH_JKXR_FORCE_NONE, "JKO has no FP_RAGE");
#else
    /* Jedi Academy specific enum indices */
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_CONC, 0) == LH_JKXR_DMG_EXPLOSION, "JKA MOD_CONC");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_FORCE_LIGHTNING, 0) == LH_JKXR_DMG_SHOCK, "JKA MOD_FORCE_LIGHTNING");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_FORCE_DRAIN, 0) == LH_JKXR_DMG_FORCE_DRAIN, "JKA MOD_FORCE_DRAIN");
    EXPECT_TRUE(LH_JKXR_ClassifyMod(LH_MOD_GAS, 0) == LH_JKXR_DMG_GAS, "JKA MOD_GAS");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(13) == LH_JKXR_WEAP_CONCUSSION, "JKA WP 13 = Concussion Rifle");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(15) == LH_JKXR_WEAP_VEHICLE, "JKA WP 15 = AT-ST Main");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(17) == LH_JKXR_WEAP_STUN_BATON, "JKA WP 17 = Stun Baton");
    EXPECT_TRUE(LH_JKXR_MapOpenJkWeapon(19) == LH_JKXR_WEAP_EMPLACED_GUN, "JKA WP 19 = Emplaced Gun");
    EXPECT_TRUE(LH_JKXR_MapOpenJkForcePower(11) == LH_JKXR_FORCE_RAGE, "JKA FP_RAGE");
    EXPECT_TRUE(LH_JKXR_MapOpenJkForcePower(12) == LH_JKXR_FORCE_PROTECT, "JKA FP_PROTECT");
    EXPECT_TRUE(LH_JKXR_MapOpenJkForcePower(13) == LH_JKXR_FORCE_ABSORB, "JKA FP_ABSORB");
    EXPECT_TRUE(LH_JKXR_MapOpenJkForcePower(14) == LH_JKXR_FORCE_DRAIN, "JKA FP_DRAIN");
    EXPECT_TRUE(LH_JKXR_MapOpenJkForcePower(15) == LH_JKXR_FORCE_SENSE, "JKA FP_SEE");
#endif

    g_tests_passed++;
}

static void test_damage_ghoul2_shield_dedup_and_lethal_order() {
    LH_JKXR_ResetState();
    drain_rx();

    const float origin[3]    = { 0.0f, 0.0f, 0.0f };
    const float dir_right[3] = { 0.0f, 1.0f, 0.0f };  /* travels toward +Y -> came from -Y (right flank) */
    const float dir_front[3] = { -1.0f, 0.0f, 0.0f };
    LH_EventPacket rx[8];

    /* 1. Lateral flank blaster hit -> 1 single clean packet on pure cylinder, SUPPRESS_EMS on torso */
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_right, nullptr, nullptr, 22, 0, 0, 0, LH_MOD_BLASTER, LH_HL_NONE), "flank blaster");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && packet_sanity_ok(rx[0]), "lateral hit = 1 packet");
    EXPECT_NEAR(rx[0].entry_pos[0], 1.0f, 0.02f, "right flank X=+1.0");
    EXPECT_NEAR(rx[0].entry_pos[2], 0.0f, 0.02f, "right flank Z=0.0");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[0].flags & LH_FLAG_PREFER_EMS) == 0, "blaster torso SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.decay_ms >= 95.0f, "DamageBlaster decay >= 95 ms");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageBlaster"), "DamageBlaster hash");

    /* 2. Immediate CG_DamageFeedback fallback MUST be suppressed within 120ms window */
    EXPECT_TRUE(!LH_JKXR_ProcessFallbackDamage(90.0f, 22), "CG_DamageFeedback dedup within 120ms");

    /* 3. Ghoul2 HL_HEAD headshot with Disruptor (dmg=40) -> HEAD + collarbone TORSO, NO C.1 PENETRATION, SUPPRESS_EMS */
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 40, 0, 0, 0, LH_MOD_SNIPER, LH_HL_HEAD), "headshot sniper");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && packet_sanity_ok(rx[0]) && packet_sanity_ok(rx[1]), "headshot = HEAD + collarbone TORSO");
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_HEAD, "HEAD zone");
    EXPECT_NEAR(rx[0].entry_pos[1], 1.35f, 0.01f, "HEAD Y=+1.35");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_HEADSHOT) != 0 && (rx[0].flags & LH_FLAG_PENETRATION) == 0, "HEADSHOT without C.1 PENETRATION");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "HEAD SUPPRESS_EMS");
    EXPECT_TRUE(rx[1].zone_hint == LH_ZONE_TORSO && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "collarbone TORSO SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageDisruptor") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("DamageDisruptor"), "DamageDisruptor hash");

    /* 4. Ghoul2 HL_CHEST_RT stays on unit horizontal cylinder (sqrt(x^2 + z^2) == 1.0) */
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 25, 0, 0, 0, LH_MOD_SABER, LH_HL_CHEST_RT), "chest_rt saber");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && packet_sanity_ok(rx[0]), "saber 1 pkt");
    float horiz = sqrtf(rx[0].entry_pos[0] * rx[0].entry_pos[0] + rx[0].entry_pos[2] * rx[0].entry_pos[2]);
    EXPECT_NEAR(horiz, 1.0f, 0.02f, "HL_CHEST_RT unit cylinder");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageSaber"), "DamageSaber hash");

    /* 5. Ghoul2 arm & hand anchors */
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 14, 0, 0, 0, LH_MOD_BLASTER, LH_HL_ARM_LT), "arm_lt");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_ARM_LEFT, "ARM_LEFT zone");
    EXPECT_NEAR(rx[0].entry_pos[0], -1.40f, 0.01f, "ARM_LEFT X=-1.40");

    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 10, 0, 0, 0, LH_MOD_BLASTER, LH_HL_HAND_RT), "hand_rt");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_HAND_RIGHT, "HAND_RIGHT zone");
    EXPECT_NEAR(rx[0].entry_pos[0], 1.80f, 0.01f, "HAND_RIGHT X=+1.80");

    /* 6. Full shield absorption -> DamageShield with SUPPRESS_EMS; shield break -> separate ShieldBreak datagram */
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 0, 20, 0, 0, LH_MOD_BLASTER, LH_HL_CHEST), "shield break");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageShield"), "DamageShield first");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Full shield block SUPPRESS_EMS");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && packet_sanity_ok(rx[0]), "ShieldBreak second datagram");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("ShieldBreak"), "ShieldBreak distinct hash");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "ShieldBreak SUPPRESS_EMS");

    /* 7. Shock damage -> 3-packet batch (torso SUPPRESS_EMS + L/R EMS arms) sharing DamageShock hash */
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 24, 0, 0, 0, LH_MOD_ELECTROCUTE, LH_HL_CHEST), "shock");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3, "Shock emits torso + 2 arms");
    EXPECT_TRUE(packet_sanity_ok(rx[0]) && rx[0].zone_hint == LH_ZONE_TORSO && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "shock torso SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageShock"), "shock torso DamageShock hash");
    for (size_t i = 1; i < n; ++i) {
        EXPECT_TRUE(packet_sanity_ok(rx[i]), "shock arm pkt valid");
        EXPECT_TRUE((rx[i].flags & LH_FLAG_PREFER_EMS) != 0, "shock arm PREFER_EMS");
        EXPECT_TRUE(rx[i].payload.synth.effect_hash == lh_fnv1a_hash("DamageShock"), "shared DamageShock hash");
    }

    /* 8. Lethal order: directional hit emitted first, then PlayerDeath once (second death ignored) */
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 50, 0, 0, 0, LH_MOD_SABER, LH_HL_CHEST), "lethal hit");
    EXPECT_TRUE(LH_JKXR_ProcessDeath(), "death impulse");
    EXPECT_TRUE(!LH_JKXR_ProcessDeath(), "duplicate death suppressed");

    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageSaber"), "hit arrives before death");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PlayerDeath"), "PlayerDeath arrives second");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_BYPASS_LIMITER) != 0 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "PlayerDeath flags");

    g_tests_passed++;
}

static void test_lightsabers() {
    LH_JKXR_ResetState();
    drain_rx();
    LH_EventPacket rx[8];

    /* 1. SaberIgnite (right-handed dominant -> ARM_RIGHT + shoulder, SUPPRESS_EMS) */
    EXPECT_TRUE(LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_IGNITE, LH_JKXR_HAND_DOMINANT, true, 1.0f), "ignite dom");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2, "SaberIgnite = arm + shoulder");
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_ARM_RIGHT && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "ignite ARM_RIGHT SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.freq_glide_hz > 0.0f, "ignite upward chirp");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("SaberIgnite") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("SaberIgnite"), "shared SaberIgnite hash");

    /* 2. SaberExtinguish (off-hand for JKA dual saber, right-handed -> ARM_LEFT, downward chirp) */
    LH_JKXR_ResetState();
    EXPECT_TRUE(LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_EXTINGUISH, LH_JKXR_HAND_OFFHAND, true, 1.0f), "extinguish offhand");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_ARM_LEFT, "offhand -> ARM_LEFT");
    EXPECT_TRUE(rx[0].payload.synth.freq_glide_hz < 0.0f, "extinguish downward chirp");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "extinguish SUPPRESS_EMS");

    /* 3. SaberSwing, Clash, Lock, Deflect, HitFlesh, HitDroid, ScrapeWall, Throw, Catch */
    struct SaberCase {
        LH_JKXR_SaberEvent ev;
        const char *tag;
        bool expect_ems;
        bool expect_sustained;
    };
    const SaberCase cases[] = {
        { LH_JKXR_SABER_SWING,       "SaberSwing",      false, false },
        { LH_JKXR_SABER_CLASH,       "SaberClash",      true,  true  },
        { LH_JKXR_SABER_LOCK,        "SaberLock",       true,  true  },
        { LH_JKXR_SABER_DEFLECT,     "SaberDeflect",    true,  false },
        { LH_JKXR_SABER_HIT_FLESH,   "SaberHitFlesh",   true,  false },
        { LH_JKXR_SABER_HIT_DROID,   "SaberHitDroid",   true,  false },
        { LH_JKXR_SABER_SCRAPE_WALL, "SaberScrapeWall", false, false },
        { LH_JKXR_SABER_THROW,       "SaberThrow",      false, false },
        { LH_JKXR_SABER_CATCH,       "SaberCatch",      true,  false },
    };
    for (const auto &c : cases) {
        LH_JKXR_ResetState();
        drain_rx();
        EXPECT_TRUE(LH_JKXR_ProcessSaberEvent(c.ev, LH_JKXR_HAND_DOMINANT, true, 1.0f), c.tag);
        n = recv_packets(rx, 8);
        EXPECT_TRUE(n >= 1 && packet_sanity_ok(rx[0]), "saber pkt valid");
        EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash(c.tag), c.tag);
        bool saw_ems = false;
        bool saw_sust_vibro = false;
        for (size_t i = 0; i < n; ++i) {
            EXPECT_TRUE(packet_sanity_ok(rx[i]), "saber pkt valid in batch");
            EXPECT_TRUE(rx[i].payload.synth.effect_hash == rx[0].payload.synth.effect_hash, "batch shares hash");
            if ((rx[i].flags & LH_FLAG_PREFER_EMS) != 0u) {
                saw_ems = true;
            }
            if ((rx[i].flags & LH_FLAG_SUPPRESS_EMS) != 0u &&
                (rx[i].flags & LH_FLAG_REPLACE_BY_HASH) != 0u &&
                (rx[i].flags & LH_FLAG_SUSTAINED) != 0u) {
                saw_sust_vibro = true;
            }
        }
        if (c.expect_ems) {
            EXPECT_TRUE(saw_ems, "expected PREFER_EMS in saber batch");
        } else {
            EXPECT_TRUE(!saw_ems && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "expected SUPPRESS_EMS on saber pkt");
        }
        if (c.expect_sustained) {
            EXPECT_TRUE(saw_sust_vibro, "expected sustained SUPPRESS_EMS vibro pkt");
        }
    }

    /* 4. SaberHitDroid has higher frequency than SaberHitFlesh */
    LH_JKXR_ResetState();
    LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_HIT_FLESH, LH_JKXR_HAND_DOMINANT, true, 1.0f);
    recv_packets(rx, 8);
    float flesh_hz = rx[0].payload.synth.base_freq_hz;
    LH_JKXR_ResetState();
    LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_HIT_DROID, LH_JKXR_HAND_DOMINANT, true, 1.0f);
    recv_packets(rx, 8);
    float droid_hz = rx[0].payload.synth.base_freq_hz;
    EXPECT_TRUE(droid_hz > flesh_hz + 40.0f, "SaberHitDroid distinctly sharper/higher freq than SaberHitFlesh");

    g_tests_passed++;
}

static void test_star_wars_arsenal() {
    LH_JKXR_ResetState();
    drain_rx();
    LH_EventPacket rx[8];

    /* 1. 2H stabilised E-11 Blaster (right-handed -> ARM_RIGHT EMS + Torso shoulder SUPPRESS_EMS decay>=85ms + ARM_LEFT EMS) */
    EXPECT_TRUE(LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_E11_BLASTER, false, 0.0f, true, true), "E11 2H");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3, "2H E11 emits 3-pkt batch");
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_ARM_RIGHT && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0, "dom arm EMS");
    EXPECT_TRUE(rx[1].zone_hint == LH_ZONE_TORSO && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "shoulder SUPPRESS_EMS");
    EXPECT_TRUE(rx[1].payload.synth.decay_ms >= 85.0f, "shoulder torso_decay >= 85 ms");
    EXPECT_NEAR(rx[1].spread_radius, 0.48f, 0.01f, "E11 torso spread = 0.48");
    EXPECT_TRUE(rx[2].zone_hint == LH_ZONE_ARM_LEFT && (rx[2].flags & LH_FLAG_PREFER_EMS) != 0, "offhand arm EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("E11Blaster") &&
                rx[1].payload.synth.effect_hash == rx[0].payload.synth.effect_hash &&
                rx[2].payload.synth.effect_hash == rx[0].payload.synth.effect_hash, "shared E11Blaster hash");

    /* 2. Left-handed BryarPistolCharged scales energy with charge_norm */
    EXPECT_TRUE(LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_BRYAR_PISTOL, true, 0.1f, false, false), "bryar low charge");
    recv_packets(rx, 8);
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_ARM_LEFT, "left-handed -> ARM_LEFT");
    float low_e = rx[0].payload.synth.energy;

    EXPECT_TRUE(LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_BRYAR_PISTOL, true, 1.0f, false, false), "bryar full charge");
    recv_packets(rx, 8);
    float high_e = rx[0].payload.synth.energy;
    EXPECT_TRUE(high_e > low_e + 0.30f, "charged Bryar scales strongly with charge_norm");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("BryarPistolCharged"), "BryarPistolCharged hash");

    /* 3. RocketLauncher emits back-blast on Z=-0.92 + optional 2H off-hand (4 packets) */
    EXPECT_TRUE(LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_ROCKET_LAUNCHER, false, 0.0f, true, true), "rocket 2H");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 4, "2H RocketLauncher = 4 packets");
    EXPECT_TRUE(rx[2].entry_pos[2] < -0.80f && (rx[2].flags & LH_FLAG_SUPPRESS_EMS) != 0, "back-blast on back");
    for (size_t i = 0; i < n; ++i) {
        EXPECT_TRUE(packet_sanity_ok(rx[i]) && rx[i].payload.synth.effect_hash == lh_fnv1a_hash("RocketLauncher"), "rocket batch hash");
    }

    /* 4. MeleeHit vs MeleeSwing split tags */
    EXPECT_TRUE(LH_JKXR_ProcessMelee(LH_JKXR_HAND_DOMINANT, true, true), "melee hit");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("MeleeHit") && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0, "MeleeHit");
    EXPECT_TRUE(LH_JKXR_ProcessMelee(LH_JKXR_HAND_DOMINANT, true, false), "melee swing");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("MeleeSwing") && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "MeleeSwing");

    /* 5. DetPackPlace vs DetPackDetonate split tags */
    EXPECT_TRUE(LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DET_PACK, false, 0.0f, true, false), "detpack place");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n >= 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DetPackPlace"), "DetPackPlace hash");
    EXPECT_TRUE(LH_JKXR_ProcessWeaponFire(LH_JKXR_WEAP_DET_PACK, true, 0.0f, true, false), "detpack det");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DetPackDetonate"), "DetPackDetonate hash");

    g_tests_passed++;
}

static void test_force_powers() {
    LH_JKXR_ResetState();
    drain_rx();
    LH_EventPacket rx[8];

    /* 1. ForcePush for right-handed VR player -> Force hand is LEFT arm (PREFER_EMS) + chest (SUPPRESS_EMS) */
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_PUSH, true, false, 1.0f), "ForcePush RH");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2, "ForcePush = arm + chest");
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_ARM_LEFT && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0, "ForcePush off-hand ARM_LEFT EMS");
    EXPECT_TRUE(rx[1].zone_hint == LH_ZONE_TORSO && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "ForcePush chest SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("ForcePush"), "ForcePush hash");

    /* 2. ForceLightning 1H (left-handed -> Force hand RIGHT arm: sustained vibro SQUARE + pulsed EMS) vs 2H */
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_LIGHTNING, false, false, 1.0f), "ForceLightning LH 1H");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].zone_hint == LH_ZONE_ARM_RIGHT && rx[1].zone_hint == LH_ZONE_ARM_RIGHT, "LH Force hand = ARM_RIGHT (vibro + EMS)");
    EXPECT_TRUE(rx[0].payload.synth.wave_shape == LH_WAVE_SQUARE && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[0].flags & LH_FLAG_SUSTAINED) != 0, "Lightning vibro sustained");
    EXPECT_TRUE((rx[1].flags & LH_FLAG_PREFER_EMS) != 0 && (rx[1].flags & LH_FLAG_SUPPRESS_VIBRO) != 0, "Lightning pulsed EMS");

    LH_JKXR_ResetState();
    drain_rx();
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_LIGHTNING, true, true, 1.0f), "ForceLightning 2H");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 4 && rx[0].zone_hint == LH_ZONE_ARM_LEFT && rx[1].zone_hint == LH_ZONE_ARM_RIGHT, "2H Lightning both arms + EMS pulses");
    EXPECT_TRUE((rx[2].flags & LH_FLAG_PREFER_EMS) != 0 && (rx[3].flags & LH_FLAG_PREFER_EMS) != 0, "2H Lightning L/R pulsed EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("ForceLightning") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("ForceLightning"), "shared Lightning hash");
    drain_rx();

    /* 3. ForceJump -> LH_ZONE_FEET Y=-1.25 + lower waist, SUPPRESS_EMS */
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_JUMP, true, false, 1.0f), "ForceJump");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].zone_hint == LH_ZONE_FEET, "ForceJump FEET zone");
    EXPECT_NEAR(rx[0].entry_pos[1], -1.25f, 0.01f, "ForceJump Y=-1.25");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "ForceJump SUPPRESS_EMS");

    /* 4. ForceSense -> LH_ZONE_HEAD Y=+1.35 */
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_SENSE, true, false, 1.0f), "ForceSense");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_HEAD, "ForceSense HEAD zone");
    EXPECT_NEAR(rx[0].entry_pos[1], 1.35f, 0.01f, "ForceSense Y=+1.35");

    /* 5. cvar lh_force_fx=0 cleanly disables Force power haptics */
    LH_JKXR_Config cfg = { true, "127.0.0.1", static_cast<int>(g_rx_port), 1.0f, true, false, true, false, false };
    LH_JKXR_SyncConfig(&cfg);
    EXPECT_TRUE(!LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_PUSH, true, false, 1.0f), "force_fx=0 blocks ForcePush");
    cfg.force_fx = true;
    LH_JKXR_SyncConfig(&cfg);

    g_tests_passed++;
}

static void test_environment_pickups_and_frame_state() {
    LH_JKXR_ResetState();
    drain_rx();
    LH_EventPacket rx[8];

    const float origin[3] = { 0.0f, 0.0f, 0.0f };

    /* 1. Explosion3D distance cull (>650u ignored, <650u emitted) */
    const float far_exp[3]  = { 700.0f, 0.0f, 0.0f };
    const float near_exp[3] = { 180.0f, -60.0f, 10.0f };
    EXPECT_TRUE(!LH_JKXR_ProcessExplosion(far_exp, 180.0f, 100.0f, origin, 24, 0.0f), "far explosion culled");
    EXPECT_TRUE(LH_JKXR_ProcessExplosion(near_exp, 180.0f, 100.0f, origin, 24, 0.0f), "near explosion emitted");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_ENVIRONMENT && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Explosion3D env");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("Explosion3D"), "Explosion3D hash");

    /* 2. Independent pickup debounces: Health + Shield + Ammo + Weapon + Item on same ms ALL emit! */
    EXPECT_TRUE(LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_HEALTH, 25, true), "pickup health");
    EXPECT_TRUE(LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_SHIELD, 25, true), "pickup shield immediately after health");
    EXPECT_TRUE(LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_AMMO, 20, true), "pickup ammo immediately");
    EXPECT_TRUE(LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_WEAPON, 1, true), "pickup weapon immediately");
    EXPECT_TRUE(LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_ITEM, 1, true), "pickup item immediately");
    /* Duplicate health within 150ms IS debounced */
    EXPECT_TRUE(!LH_JKXR_ProcessPickup(LH_JKXR_PICKUP_HEALTH, 25, true), "duplicate health debounced");

    n = recv_packets(rx, 8); EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupHealth"), "PickupHealth");
    n = recv_packets(rx, 8); EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupShield"), "PickupShield");
    n = recv_packets(rx, 8); EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupAmmo"), "PickupAmmo");
    n = recv_packets(rx, 8); EXPECT_TRUE(n == 2 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupWeapon"), "PickupWeapon");
    n = recv_packets(rx, 8); EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupItem"), "PickupItem");

    /* 3. Footsteps off by default */
    EXPECT_TRUE(!LH_JKXR_ProcessFootstep(1.0f), "footsteps disabled by default");

    /* 4. FrameState: initial frame with lit saber does NOT emit bogus SaberIgnite;
     *    stabilise rising edge emits StabiliseLock; saber off->on emits SaberIgnite;
     *    saber_in_flight suppresses bogus ignite/extinguish; low HP emits Lub + Dub at heart anchor. */
    LH_JKXR_ResetState();
    drain_rx();

    /* Frame 1 (spawn with saber already lit, full HP) -> 0 packets */
    LH_JKXR_ProcessFrameState(1000, true, false, false, 100, 50, 100, true, false, false, true, true, false, false);
    LH_UdpStats st0; lh_udp_get_stats(&st0);
    uint64_t before = st0.packets_sent;

    /* Frame 2 (cinematic with HP=15) -> 0 packets (cinematic guard!) */
    LH_JKXR_ProcessFrameState(1100, true, false, true, 15, 0, 100, true, false, false, true, false, false, false);
    LH_UdpStats st1; lh_udp_get_stats(&st1);
    EXPECT_TRUE(st1.packets_sent == before, "zero packets during cinematic");

    /* Frame 3 (back in game, HP=100, saber off -> valid baseline) */
    LH_JKXR_ProcessFrameState(1200, true, false, false, 100, 0, 100, true, false, false, true, false, false, false);
    /* Frame 4 (saber0 turns ON + 2H stabilised locks in!) -> StabiliseLock + SaberIgnite */
    LH_JKXR_ProcessFrameState(1350, true, false, false, 100, 0, 100, true, false, true, true, true, false, false);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("StabiliseLock"), "StabiliseLock");
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_ARM_LEFT, "StabiliseLock on off-hand");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("SaberIgnite"), "SaberIgnite edge");

    /* Frame 5 (saber thrown -> saber_in_flight=true, saber0=false -> NO bogus SaberExtinguish!) */
    lh_udp_get_stats(&st0); before = st0.packets_sent;
    LH_JKXR_ProcessFrameState(1500, true, false, false, 100, 0, 100, true, false, true, true, false, false, true);
    lh_udp_get_stats(&st1);
    EXPECT_TRUE(st1.packets_sent == before, "saber_in_flight suppresses bogus extinguish");

    /* Frame 6 (low HP = 15 -> HeartbeatLub, then +120ms -> HeartbeatDub at (-0.30, 0.65, 0.95)) */
    LH_JKXR_ProcessFrameState(2000, true, false, false, 15, 0, 100, true, false, true, false, false, false, false);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("HeartbeatLub"), "HeartbeatLub");
    EXPECT_NEAR(rx[0].entry_pos[0], -0.30f, 0.01f, "Heart X=-0.30");
    EXPECT_NEAR(rx[0].entry_pos[1],  0.65f, 0.01f, "Heart Y=+0.65");
    EXPECT_NEAR(rx[0].entry_pos[2],  0.95f, 0.01f, "Heart Z=+0.95");

    LH_JKXR_ProcessFrameState(2150, true, false, false, 15, 0, 100, true, false, true, false, false, false, false);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("HeartbeatDub"), "HeartbeatDub");

    g_tests_passed++;
}

static void test_all_lh_test_triggers_and_tag_uniqueness() {
    LH_JKXR_ResetState();
    drain_rx();

    const char *test_effects[] = {
        "front", "back", "left", "right", "headshot",
        "saber_dmg", "blaster_dmg", "disruptor_dmg", "shock", "grip", "drain",
        "shield", "shield_break", "fall", "burn", "drown", "gas", "crush", "death",
        "ignite", "extinguish", "swing", "clash", "lock", "deflect",
        "hit_flesh", "hit_droid", "scrape", "throw", "catch",
        "baton", "melee", "bryar", "bryar_charged", "blaster", "blaster_alt",
        "disruptor", "sniper", "bowcaster", "bowcaster_charged",
        "repeater", "repeater_alt", "demp2", "demp2_overload",
        "flechette", "flechette_mine", "rocket", "concussion", "concussion_beam",
        "thermal", "tripmine", "detpack", "detpack_det", "emplaced", "vehicle", "charge",
        "push", "pull", "lightning", "force_grip", "force_drain",
        "heal", "speed", "jump", "absorb", "absorb_hit",
        "protect", "protect_hit", "rage", "sense", "mindtrick",
        "explosion", "shake", "landing", "water", "footstep", "heartbeat",
        "bacta", "shield_station", "ammo_station",
        "pickup_health", "pickup_shield", "pickup_ammo", "pickup_weapon", "pickup_item",
        "switch", "use", "selector", "scope", "flashlight"
    };

    uint32_t prev_seq = 0;
    LH_EventPacket rx[8];
    for (const char *name : test_effects) {
        drain_rx();
        EXPECT_TRUE(LH_JKXR_TriggerTestEffect(name, true, true), name);
        size_t n = recv_packets(rx, 8);
        EXPECT_TRUE(n >= 1, name);
        for (size_t i = 0; i < n; ++i) {
            EXPECT_TRUE(packet_sanity_ok(rx[i]), name);
            EXPECT_TRUE(rx[i].sequence_id > prev_seq, "monotonic sequence_id");
            prev_seq = rx[i].sequence_id;
        }
    }

    /* Verify canonical tag dictionary has ZERO FNV-1a collisions across all 76 unique JKXR tags */
    const char *all_tags[] = {
        "DamageBlaster", "DamageSaber", "DamageDisruptor", "DamageShock",
        "DamageForceGrip", "DamageForceDrain", "DamageExplosion", "DamageMelee",
        "DamageFall", "DamageBurn", "DamageDrown", "DamageGas", "DamageCrush",
        "DamageShield", "ShieldBreak", "PlayerDeath",
        "SaberIgnite", "SaberExtinguish", "SaberSwing", "SaberClash", "SaberLock",
        "SaberDeflect", "SaberHitFlesh", "SaberHitDroid", "SaberScrapeWall",
        "SaberThrow", "SaberCatch",
        "StunBaton", "MeleeHit", "MeleeSwing", "BryarPistol", "BryarPistolCharged",
        "E11Blaster", "E11BlasterAlt", "Disruptor", "DisruptorSniper",
        "Bowcaster", "BowcasterCharged", "HeavyRepeater", "RepeaterConcussion",
        "DEMP2", "DEMP2Overload", "Flechette", "FlechetteMine", "RocketLauncher",
        "ConcussionRifle", "ConcussionBeam", "ThermalDetonator", "TripMinePlace",
        "DetPackPlace", "DetPackDetonate", "EmplacedGun", "VehicleFire", "WeaponCharge",
        "ForcePush", "ForcePull", "ForceLightning", "ForceGrip", "ForceDrain",
        "ForceHeal", "ForceSpeed", "ForceJump", "ForceAbsorb", "ForceAbsorbHit",
        "ForceProtect", "ForceProtectHit", "ForceRage", "ForceSense", "ForceMindTrick",
        "Explosion3D", "ScreenShake", "Landing", "WaterSplash", "Footstep",
        "HeartbeatLub", "HeartbeatDub", "BactaHeal", "ShieldStation", "AmmoStation",
        "PickupHealth", "PickupShield", "PickupAmmo", "PickupWeapon", "PickupItem",
        "WeaponSwitch", "StabiliseLock", "UseButton", "SelectorTick", "ScopeZoom", "Flashlight"
    };
    std::set<uint32_t> seen;
    for (const char *tag : all_tags) {
        uint32_t h = lh_fnv1a_hash(tag);
        EXPECT_TRUE(h != 0u, tag);
        EXPECT_TRUE(seen.insert(h).second, "FNV-1a collision detected in tag table");
    }

    g_tests_passed++;
}

static void test_wave6_fallback_yaw_c2_spreads_and_anti_tetanus() {
    LH_JKXR_ResetState();
    drain_rx();
    LH_EventPacket rx[8];

    /* 1. Wave 6 SetActiveGame emitted cleanly when configuring UDP transport */
    EXPECT_TRUE(lh_udp_send_set_active_game("standalone-JKXR"), "SetActiveGame control TX");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload_type == LH_PAYLOAD_CONTROL, "control packet");
    EXPECT_TRUE(rx[0].payload.control.control_op == LH_CONTROL_SET_ACTIVE_GAME, "SET_ACTIVE_GAME op");
    EXPECT_TRUE(memcmp(rx[0].payload.control.data.game_id, "standalone-JKXR", 15) == 0, "game_id standalone-JKXR");

    /* 2. Fallback damage relative yaw computation (player-relative viewaxis projection) */
    EXPECT_NEAR(LH_JKXR_ComputeFallbackRelativeYaw(1.0f, 0.0f), 0.0f, 0.1f, "fallback front -> 0 deg");
    EXPECT_NEAR(LH_JKXR_ComputeFallbackRelativeYaw(0.0f, 1.0f), 90.0f, 0.1f, "fallback left -> +90 deg");
    EXPECT_NEAR(LH_JKXR_ComputeFallbackRelativeYaw(0.0f, -1.0f), -90.0f, 0.1f, "fallback right -> -90 deg");
    EXPECT_NEAR(fabsf(LH_JKXR_ComputeFallbackRelativeYaw(-1.0f, 0.0f)), 180.0f, 0.1f, "fallback back -> +/-180 deg");
    EXPECT_NEAR(LH_JKXR_ComputeFallbackRelativeYaw(0.0f, 0.0f), 0.0f, 0.01f, "fallback zero safe");

    LH_JKXR_ResetState();
    LH_JKXR_SetTestNowMs(10000ULL);
    EXPECT_TRUE(LH_JKXR_ProcessFallbackDamage(LH_JKXR_ComputeFallbackRelativeYaw(0.0f, 1.0f), 25), "fallback left");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && packet_sanity_ok(rx[0]), "fallback left valid");
    EXPECT_NEAR(rx[0].entry_pos[0], -1.0f, 0.02f, "fallback left TCS X=-1.0");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "fallback torso SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.decay_ms >= 85.0f, "fallback decay >= 85 ms");

    /* 3. Genuine C.2 Trajectory for heavy Disruptor hit (dmg >= 45 on torso) */
    const float origin[3]    = { 0.0f, 0.0f, 0.0f };
    const float dir_front[3] = { -1.0f, 0.0f, 0.0f };
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 75, 0, 0, 0, LH_MOD_SNIPER, LH_HL_CHEST), "heavy disruptor c2");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && packet_sanity_ok(rx[0]), "heavy disruptor emits C.2 packet");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_PENETRATION) != 0, "C.2 PENETRATION flag");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "C.2 torso SUPPRESS_EMS");
    EXPECT_NEAR(rx[0].entry_pos[2], 1.0f, 0.02f, "C.2 entry Z=+1.0 (front)");
    EXPECT_NEAR(rx[0].payload.trajectory.exit_dir[0], 0.0f, 0.02f, "C.2 exit_dir X=0");
    EXPECT_NEAR(rx[0].payload.trajectory.exit_dir[2], -1.0f, 0.02f, "C.2 exit_dir Z=-1 (back)");
    EXPECT_TRUE(rx[0].payload.trajectory.penetration_depth >= 0.55f, "C.2 penetration depth");
    EXPECT_TRUE(rx[0].payload.trajectory.exit_energy >= 0.50f, "C.2 exit energy");

    lh_udp_set_intensity(0.5f);
    EXPECT_TRUE(LH_JKXR_ProcessDamage(origin, 0.0f, 24, dir_front, nullptr, nullptr, 75, 0, 0, 0, LH_MOD_SNIPER, LH_HL_CHEST), "c2 scaled");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && packet_sanity_ok(rx[0]), "C.2 scaled valid");
    EXPECT_NEAR(rx[0].payload.trajectory.exit_dir[2], -1.0f, 0.02f, "C.2 intensity scaling preserves exit_dir");
    lh_udp_set_intensity(1.0f);

    /* 4. Differentiated per-class weapon torso spreads + torso_decay >= 85 ms */
    LH_JKXR_WeaponId weaps[] = {
        LH_JKXR_WEAP_BRYAR_PISTOL, LH_JKXR_WEAP_E11_BLASTER, LH_JKXR_WEAP_BOWCASTER,
        LH_JKXR_WEAP_HEAVY_REPEATER, LH_JKXR_WEAP_DISRUPTOR
    };
    float exp_spreads[] = { 0.34f, 0.48f, 0.68f, 0.58f, 0.95f };
    for (size_t i = 0; i < 5; ++i) {
        bool alt = (weaps[i] == LH_JKXR_WEAP_DISRUPTOR);
        EXPECT_TRUE(LH_JKXR_ProcessWeaponFire(weaps[i], alt, 0.0f, true, false), "weapon fire");
        n = recv_packets(rx, 8);
        EXPECT_TRUE(n >= 2 && rx[1].zone_hint == LH_ZONE_TORSO, "weapon torso layer");
        EXPECT_NEAR(rx[1].spread_radius, exp_spreads[i], 0.02f, "differentiated torso spread");
        EXPECT_TRUE(rx[1].payload.synth.decay_ms >= 85.0f, "weapon torso decay >= 85 ms");
    }

    /* 5. ForceRage single central Z=0.0 packet */
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_RAGE, true, false, 1.0f), "ForceRage");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_TORSO, "ForceRage single central pkt");
    EXPECT_NEAR(rx[0].entry_pos[2], 0.0f, 0.01f, "ForceRage Z=0.0");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_BYPASS_LIMITER) != 0 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "ForceRage flags");

    /* 6. All 4 Anti-Tetanus loops (>= 220 ms EMS gap) + StopByHash on idle timeout */
    LH_JKXR_ResetState();
    drain_rx();
    LH_JKXR_SetTestNowMs(20000ULL);
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_LIGHTNING, false, false, 1.0f), "Lightning t=0");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[1].flags & LH_FLAG_PREFER_EMS) != 0 && rx[1].payload.synth.decay_ms <= 60.0f, "Lightning cold EMS <= 60ms");
    EXPECT_TRUE(LH_JKXR_GetActiveSustainedMask() != 0u, "sustained mask armed");

    LH_JKXR_SetTestNowMs(20100ULL);
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_LIGHTNING, false, false, 1.0f), "Lightning t=+100");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Lightning +100ms vibro ONLY (no EMS)");

    LH_JKXR_SetTestNowMs(20290ULL);
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_LIGHTNING, false, false, 1.0f), "Lightning t=+290");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[1].flags & LH_FLAG_PREFER_EMS) != 0, "Lightning +290ms EMS >= 220ms gap");

    /* ForceGrip, SaberClash, SaberLock rapid tick EMS suppression and <= 75 ms watchdog refresh */
    LH_JKXR_SetTestNowMs(21000ULL);
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_GRIP, true, false, 1.0f), "Grip t=0");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[1].flags & LH_FLAG_PREFER_EMS) != 0, "Grip cold EMS");
    EXPECT_TRUE(rx[0].payload.synth.decay_ms >= 95.0f && rx[0].payload.synth.decay_ms <= 105.0f,
                "ForceGrip decay in 95..105 ms");
    LH_JKXR_SetTestNowMs(21075ULL);
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_GRIP, true, false, 1.0f), "Grip t=+75 (< 80 ms watchdog margin)");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Grip +75ms vibro ONLY");

    LH_JKXR_SetTestNowMs(22000ULL);
    EXPECT_TRUE(LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_CLASH, LH_JKXR_HAND_DOMINANT, true, 1.0f), "Clash t=0");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3 && (rx[2].flags & LH_FLAG_PREFER_EMS) != 0, "Clash cold EMS");
    LH_JKXR_SetTestNowMs(22100ULL);
    EXPECT_TRUE(LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_CLASH, LH_JKXR_HAND_DOMINANT, true, 1.0f), "Clash t=+100");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Clash +100ms vibro ONLY");

    LH_JKXR_SetTestNowMs(23000ULL);
    EXPECT_TRUE(LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_LOCK, LH_JKXR_HAND_BOTH, true, 1.0f), "Lock t=0");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 5 && (rx[3].flags & LH_FLAG_PREFER_EMS) != 0, "Lock cold EMS");
    LH_JKXR_SetTestNowMs(23075ULL);
    EXPECT_TRUE(LH_JKXR_ProcessSaberEvent(LH_JKXR_SABER_LOCK, LH_JKXR_HAND_BOTH, true, 1.0f), "Lock t=+75 (< 80 ms watchdog margin)");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Lock +75ms vibro ONLY");

    /* Staleness StopByHash when idle > 180 ms */
    LH_JKXR_ProcessFrameState(24000ULL, true, false, false, 100, 0, 100, true, false, false, true, true, false, false);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n >= 1 && rx[0].payload_type == LH_PAYLOAD_CONTROL &&
                rx[0].payload.control.control_op == LH_CONTROL_STOP_BY_HASH, "FrameState idle StopByHash");
    EXPECT_TRUE(LH_JKXR_GetActiveSustainedMask() == 0u, "sustained mask cleared after StopByHash");

    /* ResetState emits StopByHash for any active sustained loop before zeroing state */
    LH_JKXR_SetTestNowMs(25000ULL);
    EXPECT_TRUE(LH_JKXR_ProcessForcePower(LH_JKXR_FORCE_GRIP, true, false, 1.0f), "Arm ForceGrip before ResetState");
    drain_rx();
    EXPECT_TRUE(LH_JKXR_GetActiveSustainedMask() != 0u, "ForceGrip sustained bit armed");
    LH_JKXR_ResetState();
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n >= 1 && rx[0].payload_type == LH_PAYLOAD_CONTROL &&
                rx[0].payload.control.control_op == LH_CONTROL_STOP_BY_HASH &&
                rx[0].payload.control.data.stop.effect_hash == lh_fnv1a_hash("ForceGrip"),
                "ResetState emits StopByHash for active ForceGrip");
    EXPECT_TRUE(LH_JKXR_GetActiveSustainedMask() == 0u, "sustained mask cleared after ResetState");

    LH_JKXR_SetTestNowMs(0ULL);
    g_tests_passed++;
}

int main() {
#ifdef JK2_MODE
    const char *mode = "Jedi Outcast (JK2_MODE)";
#else
    const char *mode = "Jedi Academy (JKA)";
#endif
    printf("=== Running LibreHaptics JKXR C++17 Unit + UDP Loopback Suite [%s] ===\n", mode);
    setup_loopback_rx();

    test_abi_layout_and_hashes();
    test_tcs_projection();
    test_jka_vs_jko_enum_mappers();
    test_damage_ghoul2_shield_dedup_and_lethal_order();
    test_lightsabers();
    test_star_wars_arsenal();
    test_force_powers();
    test_environment_pickups_and_frame_state();
    test_all_lh_test_triggers_and_tag_uniqueness();
    test_wave6_fallback_yaw_c2_spreads_and_anti_tetanus();

    LH_JKXR_Shutdown();
    if (g_rx_fd >= 0) close(g_rx_fd);

    printf("=== [%s] Results: %d passed, %d failed ===\n", mode, g_tests_passed, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
