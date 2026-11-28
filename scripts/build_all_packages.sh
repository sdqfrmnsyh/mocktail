#!/usr/bin/env bash
# Copyright 2026 Mocktail Project Authors
# SPDX-License-Identifier: Apache-2.0
#
# Build every local package format from one source tree:
#   deb       Debian package via CPack
#   rpm       RPM package via CPack
#   arch      pacman package via packaging/arch/PKGBUILD
#   appimage  standalone AppImage via scripts/package_portable.sh
#   flatpak   per-user Flatpak build plus a .flatpak bundle
#
# The runtime build is host-tuned by default (NATIVE=1, LTO=1) because the
# packages are meant for this machine. Pass --portable to build a generic
# binary that can run on other CPUs.

set -Eeuo pipefail
umask 022

SCRIPT_DIR="$(cd -P -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd -P -- "${SCRIPT_DIR}/.." && pwd)"
DIST="${ROOT}/dist"
BUILD_DIR="${ROOT}/build-package"
JOBS="${JOBS:-$(nproc)}"
PORTABLE=0
VERBOSE=1
FORMATS=()

Usage() {
  cat <<'EOF'
Usage: scripts/build_all_packages.sh [OPTIONS] [FORMAT...]

Build one or more Mocktail packages into dist/.

Formats: deb rpm arch appimage flatpak (default: all of them)

Options:
  --portable        Build without -march=native/LTO so the result can run on
                    other x86-64 CPUs. Default is host-tuned.
  --jobs N          Parallel build jobs (default: nproc).
  --build-dir DIR   CMake build directory (default: build-package).
  --dist DIR        Output directory (default: dist).
  --quiet           Only show step headers; full output stays in the logs.
  -h, --help        Show this help.
EOF
}

while (( $# > 0 )); do
  case "$1" in
    --portable) PORTABLE=1; shift ;;
    --jobs)
      (( $# >= 2 )) || { echo "--jobs requires a value" >&2; exit 2; }
      JOBS="$2"; shift 2 ;;
    --build-dir)
      (( $# >= 2 )) || { echo "--build-dir requires a value" >&2; exit 2; }
      BUILD_DIR="$2"; shift 2 ;;
    --dist)
      (( $# >= 2 )) || { echo "--dist requires a value" >&2; exit 2; }
      DIST="$2"; shift 2 ;;
    --quiet) VERBOSE=0; shift ;;
    -h|--help) Usage; exit 0 ;;
    deb|rpm|arch|appimage|flatpak) FORMATS+=("$1"); shift ;;
    *) echo "unknown argument: $1 (try --help)" >&2; exit 2 ;;
  esac
done
(( ${#FORMATS[@]} > 0 )) || FORMATS=(deb rpm arch appimage flatpak)

NATIVE=ON
LTO=ON
if (( PORTABLE )); then
  NATIVE=ON
  LTO=ON
fi

LOG_DIR="${BUILD_DIR}/package-logs"
mkdir -p "${DIST}" "${LOG_DIR}"

FAILED=()
DONE=()

Log() {
  printf '[packages] %s\n' "$*" >&2
}

Timestamp() {
  printf '[packages] %s %s\n' "$(date +%H:%M:%S)" "$*" >&2
}

STEP_INDEX=0
STEP_TOTAL=$(( ${#FORMATS[@]} + 1 ))

RunStep() {
  local name="$1"
  shift
  local log="${LOG_DIR}/${name}.log"
  local start=$SECONDS
  local status=0
  STEP_INDEX=$(( STEP_INDEX + 1 ))
  printf '\n[packages] (%d/%d) %s — log: %s\n' \
    "${STEP_INDEX}" "${STEP_TOTAL}" "${name}" "${log}" >&2
  local run_cmd=( "$@" )
  if (( VERBOSE )); then
    Timestamp "+ step started"
    "${run_cmd[@]}" 2>&1 | tee "${log}" || status=${PIPESTATUS[0]}
    Timestamp "+ step finished"
  else
    "$@" >"${log}" 2>&1 || status=$?
  fi
  if (( status == 0 )); then
    DONE+=("${name}")
    printf '[packages] %s: ok in %ds\n' "${name}" "$(( SECONDS - start ))" >&2
  else
    FAILED+=("${name}")
    printf '[packages] %s: FAILED (exit %d, %ds)\n' \
      "${name}" "${status}" "$(( SECONDS - start ))" >&2
    if (( ! VERBOSE )); then
      tail -n 25 "${log}" >&2 || true
    fi
  fi
}

ConfigureRuntime() {
  local cmake_args=(
    -S "${ROOT}"
    -B "${BUILD_DIR}"
    -G Ninja
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_INSTALL_PREFIX=/usr
    -DCMAKE_INSTALL_LIBDIR=lib
    -DBUILD_TESTING=OFF
    -DMOCKTAIL_NATIVE_OPTIMIZATION="${NATIVE}"
    -DMOCKTAIL_ENABLE_LTO="${LTO}"
  )
  cmake "${cmake_args[@]}"
  cmake --build "${BUILD_DIR}" --parallel "${JOBS}"
}

StepDeb() {
  cpack --config "${BUILD_DIR}/CPackConfig.cmake" -G DEB -B "${DIST}/deb"
}

StepRpm() {
  cpack --config "${BUILD_DIR}/CPackConfig.cmake" -G RPM -B "${DIST}/rpm"
}

StepArch() {
  mkdir -p "${DIST}/arch"
  (
    cd -- "${ROOT}/packaging/arch"
    PKGDEST="${DIST}/arch" MOCKTAIL_SOURCE_DIR="${ROOT}" \
      makepkg --noconfirm --cleanbuild --force
  )
}

StepAppImage() {
  "${ROOT}/scripts/package_portable.sh" \
    --build-dir "${BUILD_DIR}" \
    --libc glibc \
    --mode standalone \
    --output "${DIST}/portable" \
    --appimage "${DIST}/Mocktail-x86_64-glibc-standalone.AppImage"
}

StepFlatpak() {
  "${ROOT}/scripts/build_flatpak.sh" \
    --build-dir "${ROOT}/build-flatpak" \
    --manifest "${ROOT}/packaging/flatpak/space.bigrat.mocktail.json" \
    --jobs "${JOBS}"
  mkdir -p "${DIST}/flatpak"
  local repo="${XDG_DATA_HOME:-${HOME}/.local/share}/flatpak/repo"
  flatpak build-bundle --arch=x86_64 "${repo}" \
    "${DIST}/flatpak/space.bigrat.mocktail-x86_64.flatpak" \
    space.bigrat.mocktail
}

StepRuntime() {
  ConfigureRuntime
}

case " ${FORMATS[*]} " in
  *" flatpak "*)
    if ! command -v flatpak-builder >/dev/null 2>&1; then
      Log "warning: flatpak-builder is missing; the flatpak package will fail"
    fi
    ;;
esac

RunStep runtime StepRuntime

for format in "${FORMATS[@]}"; do
  case "${format}" in
    deb) RunStep deb StepDeb ;;
    rpm) RunStep rpm StepRpm ;;
    arch) RunStep arch StepArch ;;
    appimage) RunStep appimage StepAppImage ;;
    flatpak) RunStep flatpak StepFlatpak ;;
  esac
done

printf '\n[packages] summary\n' >&2
for name in "${DONE[@]:-}"; do
  [[ -n "${name}" ]] && printf '  ok    %s\n' "${name}" >&2
done
for name in "${FAILED[@]:-}"; do
  [[ -n "${name}" ]] && printf '  fail  %s\n' "${name}" >&2
done

printf '\n[packages] artifacts under %s\n' "${DIST}" >&2
find "${DIST}" -maxdepth 3 -type f \
  \( -name '*.deb' -o -name '*.rpm' -o -name '*.pkg.tar.zst' \
     -o -name '*.AppImage' -o -name '*.flatpak' \) \
  -printf '  %10s  %p\n' >&2 || true

(( ${#FAILED[@]} == 0 ))
