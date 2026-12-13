#!/usr/bin/env bash
# =============================================================================
# Quest Sideloading Helper for JKXR + LibreHaptics (Jedi Outcast & Jedi Academy)
#
# Installs the built APK as com.drbeef.jkxr.
# Optionally syncs retail Jedi Outcast (--sync-jko) and/or Jedi Academy (--sync-jka)
# assets*.pk3 files to /sdcard/JKXR/JK2/base and /sdcard/JKXR/JK3/base.
# =============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VERSION_NAME="1.2.0.2"
APK_STAGED="${ROOT_DIR}/JKXR-${VERSION_NAME}-arm64.apk"
APK_RELEASE="${ROOT_DIR}/Projects/Android/build/outputs/apk/release/jkxr-release.apk"
APK_DEBUG="${ROOT_DIR}/Projects/Android/build/outputs/apk/debug/jkxr-debug.apk"
JKO_DIR="${JKO_DIR:-${HOME}/.local/share/Steam/steamapps/common/Jedi Outcast/GameData}"
JKA_DIR="${JKA_DIR:-${HOME}/.local/share/Steam/steamapps/common/Jedi Academy/GameData}"

SYNC_JKO=false
SYNC_JKA=false
APK_PATH=""

for arg in "$@"; do
    case "$arg" in
        --sync-jko) SYNC_JKO=true ;;
        --sync-jka) SYNC_JKA=true ;;
        --sync-all) SYNC_JKO=true; SYNC_JKA=true ;;
        --debug)    APK_PATH="${APK_DEBUG}" ;;
        --release)
            if [[ -f "${APK_STAGED}" ]]; then
                APK_PATH="${APK_STAGED}"
            else
                APK_PATH="${APK_RELEASE}"
            fi
            ;;
        -h|--help)
            echo "Usage: $0 [--release|--debug] [--sync-jko] [--sync-jka] [--sync-all]"
            echo ""
            echo "Environment variables:"
            echo "  JKO_DIR   Path to retail Jedi Outcast GameData (default: ~/.local/share/Steam/steamapps/common/Jedi Outcast/GameData)"
            echo "  JKA_DIR   Path to retail Jedi Academy GameData (default: ~/.local/share/Steam/steamapps/common/Jedi Academy/GameData)"
            exit 0
            ;;
        *)
            echo "Unknown option: $arg" >&2
            exit 1
            ;;
    esac
done

if [[ -z "${APK_PATH}" ]]; then
    if [[ -f "${APK_STAGED}" ]]; then
        APK_PATH="${APK_STAGED}"
    elif [[ -f "${APK_RELEASE}" ]]; then
        APK_PATH="${APK_RELEASE}"
    elif [[ -f "${APK_DEBUG}" ]]; then
        APK_PATH="${APK_DEBUG}"
    else
        echo "ERROR: No built APK found. Run ./build_jkxr_lh.sh first." >&2
        exit 1
    fi
fi

echo "Checking connected ADB device..."
if ! adb get-state >/dev/null 2>&1; then
    echo "ERROR: No Meta Quest detected over ADB. Connect USB and accept the RSA prompt." >&2
    exit 1
fi

echo "Installing ${APK_PATH} ..."
if ! adb install -r "${APK_PATH}"; then
    echo ""
    echo "NOTE: If stock JKXR from SideQuest is installed with a different signing key,"
    echo "uninstall it first (your retail .pk3 files and saves in /sdcard/JKXR are preserved):"
    echo "  adb uninstall com.drbeef.jkxr && adb install \"${APK_PATH}\""
    exit 1
fi

if [[ "${SYNC_JKO}" == "true" ]]; then
    if [[ ! -d "${JKO_DIR}/base" ]]; then
        echo "ERROR: Jedi Outcast 'base' directory not found at ${JKO_DIR}/base" >&2
        echo "Set JKO_DIR=/path/to/JediOutcast/GameData and re-run with --sync-jko." >&2
        exit 1
    fi
    echo "Pushing Jedi Outcast assets*.pk3 to /sdcard/JKXR/JK2/base/ ..."
    adb shell mkdir -p /sdcard/JKXR/JK2/base
    for f in "${JKO_DIR}"/base/assets*.pk3; do
        [[ -f "$f" ]] || continue
        echo "  -> JK2/base/$(basename "$f")"
        adb push "$f" /sdcard/JKXR/JK2/base/
    done
fi

if [[ "${SYNC_JKA}" == "true" ]]; then
    if [[ ! -d "${JKA_DIR}/base" ]]; then
        echo "ERROR: Jedi Academy 'base' directory not found at ${JKA_DIR}/base" >&2
        echo "Set JKA_DIR=/path/to/JediAcademy/GameData and re-run with --sync-jka." >&2
        exit 1
    fi
    echo "Pushing Jedi Academy assets*.pk3 to /sdcard/JKXR/JK3/base/ ..."
    adb shell mkdir -p /sdcard/JKXR/JK3/base
    for f in "${JKA_DIR}"/base/assets*.pk3; do
        [[ -f "$f" ]] || continue
        echo "  -> JK3/base/$(basename "$f")"
        adb push "$f" /sdcard/JKXR/JK3/base/
    done
fi

echo "[OK] Done! Start LibreHaptics Player Lite first, then launch JKXR on your Quest."
