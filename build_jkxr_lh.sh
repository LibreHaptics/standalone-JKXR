#!/usr/bin/env bash
# =============================================================================
# Build & Verification Script for JKXR + LibreHaptics (Meta Quest arm64-v8a)
# Covers BOTH Star Wars Jedi Outcast (libjogamearm.so) & Jedi Academy (libjagamearm.so)
# =============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_TYPE="${1:-Release}" # Release or Debug
VERSION_NAME="1.2.0.3"

export JAVA_HOME="${JAVA_HOME:-${HOME}/Android/Jdk17}"
export ANDROID_HOME="${ANDROID_HOME:-${HOME}/Android/Sdk}"
export ANDROID_SDK_ROOT="${ANDROID_HOME}"

echo "=== [1/4] Compiling & running native C++17 unit + UDP loopback tests (JKA + JKO) ==="
TEST_BIN_JKA="${ROOT_DIR}/build_test_lh_jkxr_jka"
TEST_BIN_JKO="${ROOT_DIR}/build_test_lh_jkxr_jko"

g++ -std=c++17 -Wall -Wextra -Werror -O2 -DLH_STANDALONE_TEST \
    -I"${ROOT_DIR}/Projects/Android/jni/OpenJK/JKXR" \
    "${ROOT_DIR}/test_lh_jkxr.cpp" \
    "${ROOT_DIR}/Projects/Android/jni/OpenJK/JKXR/VrLibreHaptics.cpp" \
    -lm -o "${TEST_BIN_JKA}"
"${TEST_BIN_JKA}"
rm -f "${TEST_BIN_JKA}"

g++ -std=c++17 -Wall -Wextra -Werror -O2 -DLH_STANDALONE_TEST -DJK2_MODE \
    -I"${ROOT_DIR}/Projects/Android/jni/OpenJK/JKXR" \
    "${ROOT_DIR}/test_lh_jkxr.cpp" \
    "${ROOT_DIR}/Projects/Android/jni/OpenJK/JKXR/VrLibreHaptics.cpp" \
    -lm -o "${TEST_BIN_JKO}"
"${TEST_BIN_JKO}"
rm -f "${TEST_BIN_JKO}"

echo ""
echo "=== [2/4] Building JKXR APK (${BUILD_TYPE}, arm64-v8a, JKO + JKA) ==="
BUILD_ROOT="${ROOT_DIR}"
MIRROR_DIR=""
if [[ "${ROOT_DIR}" == *" "* ]]; then
    MIRROR_DIR="${HOME}/.cache/jkxr_lh_build"
    mkdir -p "${MIRROR_DIR}"
    rsync -a --delete \
        --exclude='.git' \
        --exclude='Projects/Android/build' \
        --exclude='Projects/Android/.cxx' \
        --exclude='Projects/Android/.gradle' \
        "${ROOT_DIR}/" "${MIRROR_DIR}/"
    BUILD_ROOT="${MIRROR_DIR}"
fi

pushd "${BUILD_ROOT}/Projects/Android" >/dev/null
"${JAVA_HOME}/bin/java" -Xmx4096m \
    "-Dorg.gradle.appname=gradlew" \
    -classpath "${BUILD_ROOT}/Projects/Android/gradle/wrapper/gradle-wrapper.jar" \
    org.gradle.wrapper.GradleWrapperMain \
    packBaseResources packJOResources packJAResources "assemble${BUILD_TYPE}" --no-daemon "${@:2}"
popd >/dev/null

APK_LOWER="$(echo "${BUILD_TYPE}" | tr '[:upper:]' '[:lower:]')"
BUILT_APK="${BUILD_ROOT}/Projects/Android/build/outputs/apk/${APK_LOWER}/jkxr-${APK_LOWER}.apk"
if [[ ! -f "${BUILT_APK}" ]]; then
    BUILT_APK="$(find "${BUILD_ROOT}/Projects/Android/build/outputs/apk/${APK_LOWER}" -maxdepth 1 -name "*.apk" | head -n 1 || true)"
fi

if [[ -z "${BUILT_APK}" || ! -f "${BUILT_APK}" ]]; then
    echo "ERROR: Expected APK not found under ${BUILD_ROOT}/Projects/Android/build/outputs/apk/${APK_LOWER}" >&2
    find "${BUILD_ROOT}/Projects/Android/build/outputs/apk" -name "*.apk" 2>/dev/null || true
    exit 1
fi

APK_PATH="${ROOT_DIR}/Projects/Android/build/outputs/apk/${APK_LOWER}/$(basename "${BUILT_APK}")"
if [[ -n "${MIRROR_DIR}" ]]; then
    mkdir -p "$(dirname "${APK_PATH}")"
    cp -f "${BUILT_APK}" "${APK_PATH}"
fi

echo ""
echo "=== [3/4] Staging release artifact ==="
FINAL_APK="${APK_PATH}"
if [[ "${APK_LOWER}" == "release" ]]; then
    RELEASE_COPY="${ROOT_DIR}/JKXR-${VERSION_NAME}-arm64.apk"
    cp -f "${APK_PATH}" "${RELEASE_COPY}"
    FINAL_APK="${RELEASE_COPY}"
    echo "Copied release APK to: ${RELEASE_COPY}"
fi

echo ""
echo "=== [4/4] Verifying APK contents, signature & LibreHaptics symbols in JKO + JKA ==="
ls -lh "${FINAL_APK}"

APK_LISTING="$(unzip -l "${FINAL_APK}")"

echo "Native arm64-v8a libraries:"
grep -E "lib/arm64-v8a/.*\.so$" <<< "${APK_LISTING}"
for solib in libopenxr_loader.so libgl4es.so librd-gles-jo_arm.so libjogamearm.so libopenjk_jo.so librd-gles-ja_arm.so libjagamearm.so libopenjk_ja.so; do
    grep -q "lib/arm64-v8a/${solib}" <<< "${APK_LISTING}" || { echo "ERROR: Missing lib/arm64-v8a/${solib} in APK!" >&2; exit 1; }
done

echo "Bundled VR asset .pk3 packs:"
grep -E "assets/.*\.pk3$" <<< "${APK_LISTING}"
for pk3 in z_vr_assets_base.pk3 z_vr_assets_jko.pk3 z_vr_assets_jka.pk3; do
    grep -q "assets/${pk3}" <<< "${APK_LISTING}" || { echo "ERROR: Missing assets/${pk3} in APK!" >&2; exit 1; }
done

APKSIGNER_BIN="${ANDROID_HOME}/build-tools/34.0.0/apksigner"
if [[ ! -x "${APKSIGNER_BIN}" ]]; then
    APKSIGNER_BIN="$(find "${ANDROID_HOME}/build-tools" -name apksigner | sort -V | tail -n 1)"
fi
echo "Verifying APK signature with ${APKSIGNER_BIN}:"
PATH="${JAVA_HOME}/bin:${PATH}" "${APKSIGNER_BIN}" verify --verbose --print-certs "${FINAL_APK}"

AAPT2_BIN="${ANDROID_HOME}/build-tools/34.0.0/aapt2"
if [[ ! -x "${AAPT2_BIN}" ]]; then
    AAPT2_BIN="$(find "${ANDROID_HOME}/build-tools" -name aapt2 | sort -V | tail -n 1)"
fi
echo "APK manifest metadata:"
AAPT2_BADGING="$("${AAPT2_BIN}" dump badging "${FINAL_APK}")"
printf '%s\n' "${AAPT2_BADGING}" | awk 'NR<=3'

TMP_SO_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_SO_DIR}"' EXIT
unzip -q -j "${FINAL_APK}" "lib/arm64-v8a/libjogamearm.so" "lib/arm64-v8a/libjagamearm.so" -d "${TMP_SO_DIR}"

NM_BIN="$(find "${ANDROID_HOME}/ndk" -path "*/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-nm" | sort -V | tail -n 1)"
for game_so in libjogamearm.so libjagamearm.so; do
    echo "Checking LibreHaptics symbols in ${game_so} (${NM_BIN}):"
    LH_SYMS="$("${NM_BIN}" -D "${TMP_SO_DIR}/${game_so}" 2>/dev/null | grep -E "LH_JKXR_|lh_udp_" || true)"
    if [[ -z "${LH_SYMS}" ]]; then
        LH_SYMS="$("${NM_BIN}" "${TMP_SO_DIR}/${game_so}" 2>/dev/null | grep -E "LH_JKXR_|lh_udp_" || true)"
    fi
    if [[ -z "${LH_SYMS}" ]]; then
        echo "ERROR: No LH_JKXR_* or lh_udp_* symbols found in ${game_so}!" >&2
        exit 1
    fi
    printf '%s\n' "${LH_SYMS}" | awk 'NR<=15'
    echo "Total matching LibreHaptics symbols in ${game_so}: $(printf '%s\n' "${LH_SYMS}" | wc -l)"
done

echo ""
echo "[OK] JKXR + LibreHaptics APK ready at:"
echo "     ${FINAL_APK}"
