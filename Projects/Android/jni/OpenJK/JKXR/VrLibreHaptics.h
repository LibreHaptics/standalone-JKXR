/**
 * LibreHaptics (Loom Engine) Spatial Telemetry & Synthesis Bridge for JKXR
 * File: VrLibreHaptics.h (ABI v1.1 + LHFX v1.1)
 *
 * Native OpenJK VR integration with 100% parity across:
 *   - Star Wars Jedi Knight II: Jedi Outcast (libjogamearm.so, -DJK2_MODE)
 *   - Star Wars Jedi Knight: Jedi Academy    (libjagamearm.so)
 *
 * Streams strict 64-byte LH_EventPacket datagrams (single or batched N*64B)
 * over non-blocking POSIX UDP (127.0.0.1:19800) to LibreHaptics Player Lite
 * (:loom_service).
 *
 * Defensive modding guarantees:
 *   - Zero background threads (strictly synchronous main thread, monotonic rate-limited)
 *   - Zero heap allocations on hot path (stack-allocated LH_EventPacket batches)
 *   - Non-blocking socket (O_NONBLOCK / MSG_DONTWAIT) with silent error isolation
 *   - Explicit EMS modality bits (LH_FLAG_PREFER_EMS vs LH_FLAG_SUPPRESS_EMS) on every packet
 */

#ifndef VR_LIBREHAPTICS_H
#define VR_LIBREHAPTICS_H

#include <stdint.h>
#include <stdbool.h>
#include "lh_udp_client.h"

#if defined(__GNUC__) || defined(__clang__)
#define LH_JKXR_API __attribute__((visibility("default")))
#else
#define LH_JKXR_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Spatial Projection & Classification Types (OpenJK +Z Up -> LibreHaptics TCS)
 * ============================================================================ */

typedef struct {
    float   x;
    float   y;
    float   z;
    uint8_t zone_hint;
    bool    is_headshot;
} LH_JKXR_TcsHitPoint;

/* OpenJK Ghoul2 anatomical hit locations (identical in JKA & JKO) */
typedef enum {
    LH_HL_NONE = 0,
    LH_HL_FOOT_RT,
    LH_HL_FOOT_LT,
    LH_HL_LEG_RT,
    LH_HL_LEG_LT,
    LH_HL_WAIST,
    LH_HL_BACK_RT,
    LH_HL_BACK_LT,
    LH_HL_BACK,
    LH_HL_CHEST_RT,
    LH_HL_CHEST_LT,
    LH_HL_CHEST,
    LH_HL_ARM_RT,
    LH_HL_ARM_LT,
    LH_HL_HAND_RT,
    LH_HL_HAND_LT,
    LH_HL_HEAD
} LH_JKXR_HitLoc;

/* OpenJK meansOfDeath_t (exact match to bg_public.h for both JK2_MODE & JKA) */
typedef enum {
    LH_MOD_UNKNOWN = 0,
    LH_MOD_SABER,
    LH_MOD_BRYAR,
    LH_MOD_BRYAR_ALT,
    LH_MOD_BLASTER,
    LH_MOD_BLASTER_ALT,
    LH_MOD_DISRUPTOR,
    LH_MOD_SNIPER,
    LH_MOD_BOWCASTER,
    LH_MOD_BOWCASTER_ALT,
    LH_MOD_REPEATER,
    LH_MOD_REPEATER_ALT,
    LH_MOD_DEMP2,
    LH_MOD_DEMP2_ALT,
    LH_MOD_FLECHETTE,
    LH_MOD_FLECHETTE_ALT,
    LH_MOD_ROCKET,
    LH_MOD_ROCKET_ALT,
#ifndef JK2_MODE
    LH_MOD_CONC,
    LH_MOD_CONC_ALT,
#endif
    LH_MOD_THERMAL,
    LH_MOD_THERMAL_ALT,
    LH_MOD_DETPACK,
    LH_MOD_LASERTRIP,
    LH_MOD_LASERTRIP_ALT,
    LH_MOD_MELEE,
    LH_MOD_SEEKER,
    LH_MOD_FORCE_GRIP,
#ifndef JK2_MODE
    LH_MOD_FORCE_LIGHTNING,
    LH_MOD_FORCE_DRAIN,
#endif
    LH_MOD_EMPLACED,
    LH_MOD_ELECTROCUTE,
    LH_MOD_EXPLOSIVE,
    LH_MOD_EXPLOSIVE_SPLASH,
    LH_MOD_KNOCKOUT,
    LH_MOD_ENERGY,
    LH_MOD_ENERGY_SPLASH,
    LH_MOD_WATER,
    LH_MOD_SLIME,
    LH_MOD_LAVA,
    LH_MOD_CRUSH,
    LH_MOD_IMPACT,
    LH_MOD_FALLING,
    LH_MOD_SUICIDE,
    LH_MOD_TRIGGER_HURT
#ifndef JK2_MODE
    , LH_MOD_GAS
#endif
} LH_JKXR_OpenJkMod;

/* Canonical Star Wars damage synthesis categories */
typedef enum {
    LH_JKXR_DMG_BLASTER = 0,
    LH_JKXR_DMG_SABER,
    LH_JKXR_DMG_DISRUPTOR,
    LH_JKXR_DMG_SHOCK,
    LH_JKXR_DMG_FORCE_GRIP,
    LH_JKXR_DMG_FORCE_DRAIN,
    LH_JKXR_DMG_EXPLOSION,
    LH_JKXR_DMG_MELEE,
    LH_JKXR_DMG_FALL,
    LH_JKXR_DMG_BURN,
    LH_JKXR_DMG_DROWN,
    LH_JKXR_DMG_GAS,
    LH_JKXR_DMG_CRUSH
} LH_JKXR_DamageKind;

/* Engine-agnostic Star Wars weapon identifiers */
typedef enum {
    LH_JKXR_WEAP_NONE = 0,
    LH_JKXR_WEAP_SABER,
    LH_JKXR_WEAP_MELEE,
    LH_JKXR_WEAP_STUN_BATON,
    LH_JKXR_WEAP_BRYAR_PISTOL,
    LH_JKXR_WEAP_E11_BLASTER,
    LH_JKXR_WEAP_DISRUPTOR,
    LH_JKXR_WEAP_BOWCASTER,
    LH_JKXR_WEAP_HEAVY_REPEATER,
    LH_JKXR_WEAP_DEMP2,
    LH_JKXR_WEAP_FLECHETTE,
    LH_JKXR_WEAP_ROCKET_LAUNCHER,
    LH_JKXR_WEAP_CONCUSSION,
    LH_JKXR_WEAP_THERMAL,
    LH_JKXR_WEAP_TRIP_MINE,
    LH_JKXR_WEAP_DET_PACK,
    LH_JKXR_WEAP_EMPLACED_GUN,
    LH_JKXR_WEAP_VEHICLE
} LH_JKXR_WeaponId;

/* Lightsaber hand selection */
typedef enum {
    LH_JKXR_HAND_DOMINANT = 0, /* Primary VR hand (right if right_handed, else left) */
    LH_JKXR_HAND_OFFHAND  = 1, /* Off-hand (left if right_handed, else right; JKA saber[1]) */
    LH_JKXR_HAND_BOTH     = 2  /* Dual sabers / saberstaff / 2-handed */
} LH_JKXR_HandSel;

/* Lightsaber event types */
typedef enum {
    LH_JKXR_SABER_IGNITE = 0,
    LH_JKXR_SABER_EXTINGUISH,
    LH_JKXR_SABER_SWING,
    LH_JKXR_SABER_CLASH,
    LH_JKXR_SABER_LOCK,
    LH_JKXR_SABER_DEFLECT,
    LH_JKXR_SABER_HIT_FLESH,
    LH_JKXR_SABER_HIT_DROID,
    LH_JKXR_SABER_SCRAPE_WALL,
    LH_JKXR_SABER_THROW,
    LH_JKXR_SABER_CATCH
} LH_JKXR_SaberEvent;

/* Jedi & Sith Force power identifiers */
typedef enum {
    LH_JKXR_FORCE_NONE = 0,
    LH_JKXR_FORCE_PUSH,
    LH_JKXR_FORCE_PULL,
    LH_JKXR_FORCE_LIGHTNING,
    LH_JKXR_FORCE_GRIP,
    LH_JKXR_FORCE_DRAIN,
    LH_JKXR_FORCE_HEAL,
    LH_JKXR_FORCE_SPEED,
    LH_JKXR_FORCE_JUMP,
    LH_JKXR_FORCE_ABSORB,
    LH_JKXR_FORCE_ABSORB_HIT,
    LH_JKXR_FORCE_PROTECT,
    LH_JKXR_FORCE_PROTECT_HIT,
    LH_JKXR_FORCE_RAGE,
    LH_JKXR_FORCE_SENSE,
    LH_JKXR_FORCE_MIND_TRICK
} LH_JKXR_ForcePowerId;

/* Pickup categories (each with its own independent debounce timer) */
typedef enum {
    LH_JKXR_PICKUP_HEALTH = 0,
    LH_JKXR_PICKUP_SHIELD,
    LH_JKXR_PICKUP_AMMO,
    LH_JKXR_PICKUP_WEAPON,
    LH_JKXR_PICKUP_ITEM
} LH_JKXR_PickupKind;

/* UI / VR Interaction cues */
typedef enum {
    LH_JKXR_UI_WEAPON_SWITCH = 0,
    LH_JKXR_UI_USE_BUTTON,
    LH_JKXR_UI_SELECTOR_TICK,
    LH_JKXR_UI_SCOPE_ZOOM,
    LH_JKXR_UI_FLASHLIGHT,
    LH_JKXR_UI_BACTA_HEAL,
    LH_JKXR_UI_SHIELD_STATION,
    LH_JKXR_UI_AMMO_STATION
} LH_JKXR_UiEvent;

/* Runtime cvar configuration snapshot synced from OpenJK cgame cvars */
typedef struct {
    bool        enable;
    const char *host;
    int         port;
    float       intensity;
    bool        heartbeat;
    bool        force_fx;
    bool        saber_fx;
    bool        footsteps;
    bool        debug;
} LH_JKXR_Config;

typedef void (*LH_JKXR_PrintfFn)(const char *msg);

/* ============================================================================
 * Lifecycle, Config & Console Commands
 * ============================================================================ */

LH_JKXR_API void LH_JKXR_Init(void);
LH_JKXR_API void LH_JKXR_Shutdown(void);
LH_JKXR_API void LH_JKXR_ResetState(void);
LH_JKXR_API void LH_JKXR_SetPrintfCallback(LH_JKXR_PrintfFn fn);
LH_JKXR_API void LH_JKXR_SyncConfig(const LH_JKXR_Config *cfg);
LH_JKXR_API void LH_JKXR_PrintStatus(
    bool right_handed,
    bool dual_sabers,
    bool weapon_stabilised,
    int health,
    int shield,
    int force_power
);

/* ============================================================================
 * Pure Mapping & Projection Functions (tested directly in host unit suite)
 * ============================================================================ */

/**
 * Projects an OpenJK world-space vector (sourcePos - playerChestPos, idTech 3:
 * +Z up, yaw=0 -> +X forward, +Y left) onto the LibreHaptics pure unit torso
 * cylinder TCS (-X Left / +X Right, -Y Waist / +Y Head, -Z Back / +Z Front).
 */
LH_JKXR_API LH_JKXR_TcsHitPoint LH_JKXR_ProjectWorldDelta(
    float dx,
    float dy,
    float dz,
    float torso_yaw_deg,
    bool has_exact_height
);

/**
 * Classifies an OpenJK meansOfDeath_t + dflags into LH_JKXR_DamageKind
 * (handles JK2_MODE vs JKA enum differences automatically).
 */
LH_JKXR_API LH_JKXR_DamageKind LH_JKXR_ClassifyMod(int openjk_mod, int dflags);

/**
 * Maps an OpenJK weapon_t enum value to LH_JKXR_WeaponId
 * (handles JK2_MODE vs JKA enum differences automatically).
 */
LH_JKXR_API LH_JKXR_WeaponId LH_JKXR_MapOpenJkWeapon(int openjk_weapon);

/**
 * Maps an OpenJK forcePowers_t enum value to LH_JKXR_ForcePowerId
 * (handles JK2_MODE vs JKA enum differences automatically).
 */
LH_JKXR_API LH_JKXR_ForcePowerId LH_JKXR_MapOpenJkForcePower(int openjk_force_power);

/* ============================================================================
 * Gameplay Telemetry Processing Entry Points
 * ============================================================================ */

/**
 * High-precision 3D directional player damage with Ghoul2 hitLoc anatomy,
 * meansOfDeath_t physics synthesis, shield modulation & ShieldBreak detection.
 */
LH_JKXR_API bool LH_JKXR_ProcessDamage(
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
);

/**
 * Fallback directional damage from CG_DamageFeedback — automatically suppressed
 * for 120 ms after any G_Damage() call to guarantee zero double-triggering.
 */
LH_JKXR_API bool LH_JKXR_ProcessFallbackDamage(
    float yaw_deg,
    int damage
);

/**
 * Player death impulse (central torso sub-bass, BYPASS_LIMITER | SUPPRESS_EMS).
 */
LH_JKXR_API bool LH_JKXR_ProcessDeath(void);

/**
 * Lightsaber events (ignite, extinguish, swing, clash, lock, deflect, flesh/droid hit,
 * wall scrape, throw, catch) with exact hand/dual-saber/staff awareness.
 */
LH_JKXR_API bool LH_JKXR_ProcessSaberEvent(
    LH_JKXR_SaberEvent event_type,
    LH_JKXR_HandSel hand,
    bool right_handed,
    float intensity_norm
);

/**
 * Full Star Wars weapon recoil (primary + alt-fire, charge scaling [0..1],
 * L/R handedness, 2H weapon_stabilised shoulder + off-hand coordination).
 */
LH_JKXR_API bool LH_JKXR_ProcessWeaponFire(
    LH_JKXR_WeaponId weapon,
    bool alt_fire,
    float charge_norm,
    bool right_handed,
    bool weapon_stabilised
);

/**
 * Unarmed VR melee swing / hit (WP_MELEE, separate tags MeleeHit vs MeleeSwing).
 */
LH_JKXR_API bool LH_JKXR_ProcessMelee(
    LH_JKXR_HandSel hand,
    bool right_handed,
    bool did_hit
);

/**
 * Progressive weapon charge pulse (Bryar / Bowcaster / Disruptor / DEMP2).
 */
LH_JKXR_API bool LH_JKXR_ProcessWeaponCharge(
    bool right_handed,
    float charge_norm
);

/**
 * Jedi & Sith Force power synthesis (routed to Force hand = off-hand in VR,
 * or both hands for 2H lightning; gated by lh_force_fx).
 */
LH_JKXR_API bool LH_JKXR_ProcessForcePower(
    LH_JKXR_ForcePowerId power,
    bool right_handed,
    bool two_handed,
    float intensity_norm
);

/**
 * 3D near-miss explosion shockwave from G_RadiusDamage (culled > 650u,
 * suppressed if direct explosive damage already emitted within 100 ms).
 */
LH_JKXR_API bool LH_JKXR_ProcessExplosion(
    const float explosion_pos[3],
    float radius,
    float damage,
    const float player_origin[3],
    int view_height,
    float player_yaw_deg
);

/**
 * Camera / world tremor rumble from CGCam_Shake().
 */
LH_JKXR_API bool LH_JKXR_ProcessScreenShake(
    float intensity,
    float duration_ms
);

/**
 * Non-damaging landing thud on feet zone (suppressed within 140 ms of DamageFall).
 */
LH_JKXR_API bool LH_JKXR_ProcessLanding(
    float impact_norm
);

/**
 * Water entry / submersion splash across torso.
 */
LH_JKXR_API bool LH_JKXR_ProcessWaterSplash(
    bool submerged
);

/**
 * Optional subtle footstep pulse on feet zone (gated by lh_footsteps).
 */
LH_JKXR_API bool LH_JKXR_ProcessFootstep(
    float speed_norm
);

/**
 * Item pickups with separate independent debounce timers per category.
 */
LH_JKXR_API bool LH_JKXR_ProcessPickup(
    LH_JKXR_PickupKind kind,
    int amount,
    bool right_handed
);

/**
 * UI, VR gestures, selector ticks, scope zoom, bacta canister, and recharge stations.
 */
LH_JKXR_API bool LH_JKXR_ProcessUiEvent(
    LH_JKXR_UiEvent event_type,
    LH_JKXR_HandSel hand,
    bool right_handed
);

/**
 * Per-frame continuous state processor (called once per rendered frame, never on right eye):
 *  - Detects SaberIgnite / SaberExtinguish transitions for primary & dual saber blades
 *  - Detects 2H weapon_stabilised lock-in edge (StabiliseLock)
 *  - Drives realistic dual-beat low-HP HeartbeatLub / HeartbeatDub (HP 1..35, 72..132 BPM)
 *  - Silences all continuous loops during menus, cinematics, or death
 */
LH_JKXR_API void LH_JKXR_ProcessFrameState(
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
);

/**
 * Interactive console test trigger (`lh_test <effect>`).
 */
LH_JKXR_API bool LH_JKXR_TriggerTestEffect(
    const char *effect_name,
    bool right_handed,
    bool weapon_stabilised
);

/**
 * Computes player-relative horizontal yaw (deg: 0=front, +90=left, -90=right, 180=back)
 * from CG_DamageFeedback viewaxis dot projections before viewkick clamping.
 */
LH_JKXR_API float LH_JKXR_ComputeFallbackRelativeYaw(float raw_front, float raw_left);

/**
 * Emits Wave 6 StopByHash for any active sustained haptic loops and clears the mask.
 */
LH_JKXR_API bool LH_JKXR_StopAllSustained(void);

/**
 * Returns the internal bitmask of currently active sustained haptic loops (diagnostics/tests).
 */
LH_JKXR_API uint32_t LH_JKXR_GetActiveSustainedMask(void);

#ifdef LH_STANDALONE_TEST
LH_JKXR_API void LH_JKXR_SetTestNowMs(uint64_t now_ms);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* VR_LIBREHAPTICS_H */
