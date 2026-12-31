#!/bin/bash
# Build customrounds with CMake for CS2 linuxsteamrt64.
#
# Usage:
#   cd CustomRounds && bash build_cmake.sh
#   CR_NATIVE=1 bash build_cmake.sh   # local build (Ubuntu 20.04/22.04 only)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORK_ROOT="$(cd "$ROOT/.." && pwd)"
DEPS="${DEPS_ROOT:-$WORK_ROOT/deps}"

if [ "${CR_IN_DOCKER:-0}" = "1" ]; then
  BUILD="$ROOT/build"
else
  if [[ "$ROOT" == /mnt/* ]]; then
    BUILD="${CR_BUILD_DIR:-$HOME/.cache/customrounds/build}"
  else
    BUILD="$ROOT/build"
  fi
fi

DOCKER_IMAGE="${CR_DOCKER_IMAGE:-customrounds-cmake-builder}"

cr_host_glibc_ok() {
  if [ -f /etc/os-release ]; then
    # shellcheck disable=SC1091
    . /etc/os-release
    case "${VERSION_ID:-}" in
      20.04|22.04) return 0 ;;
    esac
  fi
  if command -v ldd >/dev/null 2>&1; then
    local ver
    ver="$(ldd --version 2>/dev/null | head -1 | grep -oE '[0-9]+\.[0-9]+' | head -1 || true)"
    case "$ver" in
      2.3[0-5]|2.2[0-9]|2.1[0-9]|2.[0-9]) return 0 ;;
    esac
  fi
  return 1
}

if [ "${CR_NATIVE:-0}" != "1" ] && [ "${CR_IN_DOCKER:-0}" != "1" ]; then
  if cr_host_glibc_ok; then
    echo "==> Ubuntu 20.04/22.04 (or GLIBC <= 2.35) detected — native build"
    CR_NATIVE=1
  elif ! command -v docker >/dev/null 2>&1; then
    cat >&2 <<'EOF'
ERROR: Docker is required for a CS2-compatible build on this host.

Options:
  1) Install Docker, then re-run: bash build_cmake.sh
  2) Build inside Ubuntu 20.04/22.04 (WSL distro), then re-run
EOF
    exit 1
  fi
fi

if [ "${CR_NATIVE:-0}" != "1" ] && [ "${CR_IN_DOCKER:-0}" != "1" ]; then
  if ! docker image inspect "$DOCKER_IMAGE" >/dev/null 2>&1; then
    echo "==> Building Docker image $DOCKER_IMAGE (one-time)"
    docker build -f "$ROOT/Dockerfile.cmake" -t "$DOCKER_IMAGE" "$ROOT"
  fi

  echo "==> Building customrounds inside Docker ($DOCKER_IMAGE)"
  docker run --rm \
    -v "$WORK_ROOT:/work" \
    -e CR_IN_DOCKER=1 \
    -e CR_NATIVE=1 \
    "$DOCKER_IMAGE" \
    bash -lc "sed -i 's/\r$//' /work/CustomRounds/build_cmake.sh && bash /work/CustomRounds/build_cmake.sh"
  exit $?
fi

mkdir -p "$DEPS"

if command -v apt-get >/dev/null 2>&1; then
  missing=()
  command -v cmake >/dev/null 2>&1 || missing+=(cmake)
  command -v git >/dev/null 2>&1 || missing+=(git)
  command -v g++ >/dev/null 2>&1 || missing+=(build-essential)
  if [ ${#missing[@]} -gt 0 ]; then
    cat >&2 <<EOF
Missing packages: ${missing[*]}

Install once:
  sudo apt-get update
  sudo apt-get install -y build-essential cmake git
EOF
    exit 1
  fi
fi

if [ "$BUILD" != "$ROOT/build" ]; then
  echo "==> Build dir (Linux fs): $BUILD"
fi

if [ ! -f "$DEPS/s2sdk-cs2/public/engine2/ivengineserver2.h" ]; then
  echo "==> Cloning s2sdk-cs2"
  rm -rf "$DEPS/s2sdk-cs2"
  git clone --branch cs2 --depth 1 https://github.com/alliedmodders/s2sdk.git "$DEPS/s2sdk-cs2"
fi

if [ ! -f "$DEPS/metamod-source/core/ISmmPlugin.h" ]; then
  echo "==> Cloning metamod-source"
  git clone --recursive --depth 1 https://github.com/alliedmodders/metamod-source.git "$DEPS/metamod-source"
fi

chmod +x "$DEPS/s2sdk-cs2/devtools/bin/linux/protoc" 2>/dev/null || true

cmake -S "$ROOT" -B "$BUILD" \
  -DCMAKE_BUILD_TYPE=Release \
  -DHL2SDK_PATH="$DEPS/s2sdk-cs2" \
  -DMMS_PATH="$DEPS/metamod-source"

cmake --build "$BUILD" -j"$(nproc)"

SO="$BUILD/addons/customrounds/bin/linuxsteamrt64/customrounds.so"
if [ -f "$SO" ] && command -v objdump >/dev/null 2>&1; then
  MAX_GLIBC="$(objdump -T "$SO" 2>/dev/null | grep -oE 'GLIBC_[0-9.]+' | sort -u -V | tail -1 || true)"
  if [ -n "$MAX_GLIBC" ]; then
    echo "==> Max GLIBC symbol required: $MAX_GLIBC"
  fi
fi

echo "=== BUILD OK ==="
find "$BUILD/addons" -type f
if [ "$BUILD" != "$ROOT/build" ] && [ -d "$BUILD/addons" ]; then
  # Не трогаем весь $ROOT/build (часто root от Docker на /mnt/d) — только addons.
  DEST_ADDONS="$ROOT/build/addons"
  if ! mkdir -p "$DEST_ADDONS" 2>/dev/null; then
    echo "==> WARN: cannot mkdir $DEST_ADDONS (permission?). Artifact stays at:" >&2
    echo "    $SO" >&2
  else
    # Сносим только целевые артефакты, не CMakeFiles от чужой сборки.
    rm -rf "$DEST_ADDONS/customrounds" "$DEST_ADDONS/metamod" 2>/dev/null || true
    if cp -a "$BUILD/addons/." "$DEST_ADDONS/" 2>/dev/null; then
      echo "==> Copied addons -> $DEST_ADDONS"
    else
      echo "==> WARN: copy to $DEST_ADDONS failed (permission?). Use:" >&2
      echo "    $SO" >&2
    fi
  fi
fi
