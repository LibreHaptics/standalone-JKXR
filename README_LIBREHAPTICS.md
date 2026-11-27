# JKXR + LibreHaptics (Jedi Outcast & Jedi Academy VR for Meta Quest)

Native **LibreHaptics (ABI v1.1 + LHFX v1.1)** integration for [Team-Beef-Studios/JKXR](https://github.com/Team-Beef-Studios/JKXR) (OpenJK + OpenXR, `arm64-v8a`), streaming strict 64-byte `LH_EventPacket` frames directly to **LibreHaptics Player Lite** (`org.librehaptics.player.quest`) over non-blocking local UDP (`127.0.0.1:19800`) with `:loom_service` OOM protection (`BIND_AUTO_CREATE | BIND_IMPORTANT`).

Because the shared LibreHaptics core (`JKXR/VrLibreHaptics.cpp` + `JKXR/lh_udp_client.h`) is compiled natively into **both** game libraries inside the unified APK, 100% spatial haptic parity works automatically across both titles:
- **Star Wars Jedi Knight II: Jedi Outcast** (`libjogamearm.so`, `/sdcard/JKXR/JK2/base`)
- **Star Wars Jedi Knight: Jedi Academy** (`libjagamearm.so`, `/sdcard/JKXR/JK3/base` — including Dual Sabers, Saberstaff, Concussion Rifle, Vehicles, Force Drain/Rage/Absorb/Protect/Sense)

---

## Architecture Highlights

- **Zero background threads & zero hot-path heap allocations:** All synthesis runs synchronously on the main game thread with stack-allocated `LH_EventPacket` batches and per-subsystem monotonic rate-limiters.
- **Non-blocking POSIX UDP (`O_NONBLOCK` / `MSG_DONTWAIT`):** Missing or restarting LibreHaptics Player Lite never stalls VR frame pacing or floods logs.
- **Pure TCS Unit Cylinder + Ghoul2 Anatomy:** OpenJK 3D world vectors (`+Z` up, `+X` forward at yaw 0, `+Y` left) are projected onto the normalized unit torso cylinder `(ux, y, uz)` with Ghoul2 `hitLoc` bone overrides (`HL_HEAD`, `HL_ARM_*`, `HL_HAND_*`, `HL_CHEST_*`, `HL_BACK_*`, `HL_WAIST`, `HL_LEG/FOOT_*`), no Z flattening, and no lateral packet duplication.
- **Zero Double-Triggers:** `G_Damage()` deduplicates `CG_DamageFeedback()` fallback within 120 ms, `G_RadiusDamage()` skips `Explosion3D` when direct `DamageExplosion` hits the player, lethal blows always emit directional damage before `PlayerDeath`, and stereo dual-eye rendering guards prevent double-emission on the right eye.
- **Explicit EMS Modality Control (`ABI v1.1`):** Sharp combat strikes (`DamageSaber`, `DamageBlaster`, `DamageDisruptor`, `DamageShock`, `DamageMelee`), saber clashes/locks/deflections/cuts/catches, firearms, Force Push arm impulse, Force Lightning, and Force Grip explicitly set `LH_FLAG_PREFER_EMS`; explosions, shield shatter, saber ignition/extinguish/swings/wall-scrapes, falls, burns, drowning, gas, Force Heal/Speed/Jump/Pull/Absorb/Protect/Rage/Sense/MindTrick, heartbeat, pickups, stations, and UI cues explicitly set `LH_FLAG_SUPPRESS_EMS`.
- **Full Handedness, Dual-Saber & 2H Stabilisation Support:** Routes weapons to the dominant VR hand, Force powers to the VR Force hand (off-hand, or both hands for 2-handed Force Lightning), dual sabers to their exact hand, and 2H stabilised rifles to arm + shoulder (`torso_decay >= 58 ms`, `SUPPRESS_EMS`) + off-hand in a single `effect_hash`-deduplicated batch.
- **Backwards Compatibility Preserved:** Upstream `ExternalHapticsService` hooks in `GLES3JNIActivity.java` remain intact.

---

## Installation on Meta Quest

### Option A — 1-Click via LibreHaptics Player Lite (Recommended)
1. Open **LibreHaptics Player Lite** on your Meta Quest and refresh the game catalog (`↻ GitHub`).
2. Select **JKXR (Jedi Outcast & Jedi Academy VR)** and tap **Install**.
   *(If stock JKXR from SideQuest is installed with a different signing key, uninstall it first — your retail `.pk3` files and saves in `/sdcard/JKXR/` are preserved).*

### Option B — Manual Sideload (SideQuest / ADB)
1. Uninstall stock JKXR if installed from SideQuest (your assets and saves in `/sdcard/JKXR/` remain untouched).
2. Download `JKXR-1.2.0.1-arm64.apk` from **GitHub Releases** (or build locally) and install via SideQuest or ADB:
   ```bash
   ./install_to_quest.sh
   ```
   *(Optional: pass `--sync-jko`, `--sync-jka`, or `--sync-all` to push retail `assets*.pk3` files from Steam / `$JKO_DIR` / `$JKA_DIR` to `/sdcard/JKXR/JK2/base` and `/sdcard/JKXR/JK3/base`.)*

### Running on Headset
1. Launch **LibreHaptics Player Lite** and connect your haptic vest/arms (TrueGear / bHaptics / OWO / DIY).
2. Launch **JKXR** — it automatically binds `:loom_service` (OOM protection) and streams 64-byte `LH_EventPacket` frames to `127.0.0.1:19800`.

---

## OpenJK Console Variables & Commands

| Cvar / Command | Default | Description |
|---|---|---|
| `lh_enable` | `"1"` | Enables / disables LibreHaptics UDP telemetry |
| `lh_host` | `"127.0.0.1"` | `UdpEventReceiver` target IP address |
| `lh_port` | `"19800"` | `UdpEventReceiver` target UDP port |
| `lh_intensity` | `"1.0"` | Global intensity multiplier (`0.0 .. 2.0`) |
| `lh_heartbeat` | `"1"` | Dynamic low-HP heartbeat (*lub-dub*, 72–132 BPM) when HP ≤ 35 |
| `lh_force_fx` | `"1"` | Enables / disables Jedi & Sith Force power haptics |
| `lh_saber_fx` | `"1"` | Enables / disables Lightsaber haptics |
| `lh_footsteps` | `"0"` | Optional subtle footstep pulses on feet zone (off by default) |
| `lh_debug` | `"0"` | Log outgoing packets and `hash=0x...` tags to console / `logcat` |
| `lh_status` | *(command)* | Prints game mode (JKO/JKA), socket state, endpoint, TX/error counts, VR hand, dual sabers, 2H stabilisation, HP/Shield/Force |
| `lh_test <effect>` | *(command)* | Triggers a test pulse (run `lh_test` with no args for the complete list of 90+ effects) |

---

## Custom `.lhfx` Overrides & Muting (`effect_hash`)

Every outgoing parametric `LH_EventPacket` stamps a deterministic 32-bit **FNV-1a (lowercase ASCII)** `effect_hash` at byte offset `0x3C`. Multi-packet batches (e.g., `RocketLauncher`, `ConcussionRifle`, `SaberClash`, `ForcePush`) share the same `effect_hash` so `UdpEventReceiver` deduplicates `.lhfx` overrides cleanly, while every distinct sensation has its own unique tag.

| Category | Effect Tags (`metadata.id`, case-insensitive) |
|---|---|
| **Directional 3D Damage & Ghoul2** | `DamageBlaster`, `DamageSaber`, `DamageDisruptor`, `DamageShock`, `DamageForceGrip`, `DamageForceDrain`, `DamageExplosion`, `DamageMelee`, `DamageFall`, `DamageBurn`, `DamageDrown`, `DamageGas`, `DamageCrush`, `DamageShield`, `ShieldBreak`, `PlayerDeath` |
| **Lightsabers (Single, Dual, Staff)** | `SaberIgnite`, `SaberExtinguish`, `SaberSwing`, `SaberClash`, `SaberLock`, `SaberDeflect`, `SaberHitFlesh`, `SaberHitDroid`, `SaberScrapeWall`, `SaberThrow`, `SaberCatch` |
| **Star Wars Arsenal (JKO + JKA)** | `StunBaton`, `MeleeHit`, `MeleeSwing`, `BryarPistol`, `BryarPistolCharged`, `E11Blaster`, `E11BlasterAlt`, `Disruptor`, `DisruptorSniper`, `Bowcaster`, `BowcasterCharged`, `HeavyRepeater`, `RepeaterConcussion`, `DEMP2`, `DEMP2Overload`, `Flechette`, `FlechetteMine`, `RocketLauncher`, `ConcussionRifle`, `ConcussionBeam`, `ThermalDetonator`, `TripMinePlace`, `DetPackPlace`, `DetPackDetonate`, `EmplacedGun`, `VehicleFire`, `WeaponCharge` |
| **Jedi & Sith Force Powers** | `ForcePush`, `ForcePull`, `ForceLightning`, `ForceGrip`, `ForceDrain`, `ForceHeal`, `ForceSpeed`, `ForceJump`, `ForceAbsorb`, `ForceAbsorbHit`, `ForceProtect`, `ForceProtectHit`, `ForceRage`, `ForceSense`, `ForceMindTrick` |
| **Environment & Physics** | `Explosion3D`, `ScreenShake`, `Landing`, `WaterSplash`, `Footstep` |
| **Vitals, Pickups & VR UI** | `HeartbeatLub`, `HeartbeatDub`, `BactaHeal`, `ShieldStation`, `AmmoStation`, `PickupHealth`, `PickupShield`, `PickupAmmo`, `PickupWeapon`, `PickupItem`, `WeaponSwitch`, `StabiliseLock`, `UseButton`, `SelectorTick`, `ScopeZoom`, `Flashlight` *(canonical `0xE7060113`)* |

- **Zero setup required:** Without custom `.lhfx` assets installed, Player Lite renders all built-in procedural synthesis automatically.
- **Inherit 3D hit coordinates:** Set `spatial.default_position: null` with `spatial.mode: "tcs_point"` in your `.lhfx` asset to inherit live Ghoul2 3D impact coordinates.
- **Mute any effect:** Provide a matching `.lhfx` asset with all layers disabled (`"enabled": false`) or muted (`"is_muted": true`).
- **Inspect live tags:** Enable `lh_debug 1` in the console to print each emitted tag and `hash=0x...` to `logcat`.

---

## Building & Tests

```bash
./build_jkxr_lh.sh          # runs C++17 JKA + JKO unit & UDP loopback tests & builds Release APK
./build_jkxr_lh.sh Debug    # builds Debug variant
```

Release signing:
- Place a gitignored `keystore.properties` (`storeFile`, `storePassword`, `keyAlias`, `keyPassword`) at the repository root, or pass `-Pkey.store=... -Pkey.store.password=... -Pkey.alias=... -Pkey.alias.password=...` after `Release`.
- If omitted, release builds fall back to `Projects/Android/android.debug.keystore` so the APK remains installable and passes `apksigner verify`.

Output APK:
- `JKXR-1.2.0.1-arm64.apk` (staged at repo root for Release builds)
- `Projects/Android/build/outputs/apk/release/jkxr-release.apk`
