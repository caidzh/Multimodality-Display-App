#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/setup_system_dependencies.sh [options]

Print Debian/Ubuntu packages used by this project. No changes are made unless
--install is supplied.

  --install              Run apt-get update/install after printing the list.
  --with-openxr          Include OpenXR/Vulkan development packages.
  --with-monado-build    Include Monado source-build dependencies.
  -h, --help             Show this help.

Review names for your distribution and selected upstream revision.
EOF
}

do_install=0
with_openxr=0
with_monado=0

while (($#)); do
  case "$1" in
    --install) do_install=1 ;;
    --with-openxr) with_openxr=1 ;;
    --with-monado-build)
      with_monado=1
      with_openxr=1
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      printf 'Unknown option: %s\n' "$1" >&2
      usage >&2
      exit 2
      ;;
  esac
  shift
done

packages=(
  build-essential ca-certificates cmake ffmpeg git ninja-build pkg-config
  python3 python3-pip python3-venv
)

if ((with_openxr)); then
  packages+=(glslang-tools libopenxr-dev libopenxr-loader1 libvulkan-dev)
fi

if ((with_monado)); then
  packages+=(
    curl libavcodec-dev libbsd-dev libcjson-dev libegl1-mesa-dev
    libeigen3-dev libgl1-mesa-dev libglvnd-dev libhidapi-dev libopencv-dev
    libsdl2-dev libudev-dev libusb-1.0-0-dev libuvc-dev libv4l-dev
    libwayland-dev libx11-dev libx11-xcb-dev libxcb-randr0-dev libxrandr-dev
    libxxf86vm-dev patch unzip wget
  )
fi

printf 'Debian/Ubuntu package set (%d packages):\n' "${#packages[@]}"
printf '  %s\n' "${packages[@]}"

if ((!do_install)); then
  printf '\nInspection only. Re-run with --install to modify the system.\n'
  exit 0
fi

if ! command -v apt-get >/dev/null 2>&1; then
  printf 'apt-get is unavailable; install equivalent packages manually.\n' >&2
  exit 1
fi

apt_prefix=()
if ((EUID != 0)); then
  if ! command -v sudo >/dev/null 2>&1; then
    printf 'Root privileges are required and sudo is unavailable.\n' >&2
    exit 1
  fi
  apt_prefix=(sudo)
fi

printf '\nInstalling with apt-get. This changes the host package database.\n'
"${apt_prefix[@]}" apt-get update
"${apt_prefix[@]}" apt-get install --no-install-recommends "${packages[@]}"
