#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/build_monado.sh [options]

Configure/build an existing Monado checkout. This script does not clone source,
install system packages, or write outside selected build/prefix paths.

  --source PATH       Source (default: third_party/monado)
  --build-dir PATH    Build tree (default: build-deps/monado)
  --prefix PATH       Local prefix (default: local/monado)
  --build-type TYPE   CMake build type (default: RelWithDebInfo)
  --install           Run cmake --install after building
  -h, --help          Show this help
EOF
}

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
repo_root="$(cd -- "$script_dir/.." && pwd -P)"
source_dir="$repo_root/third_party/monado"
build_dir="$repo_root/build-deps/monado"
install_prefix="$repo_root/local/monado"
build_type="RelWithDebInfo"
do_install=0

absolute_path() {
  local candidate="$1"
  if [[ "$candidate" == /* ]]; then
    realpath -m -- "$candidate"
  else
    realpath -m -- "$repo_root/$candidate"
  fi
}

path_is_within() {
  local child="$1"
  local parent="$2"
  [[ "$child" == "$parent" || "$child" == "$parent/"* ]]
}

reject_dangerous_output() {
  local label="$1"
  local candidate="$2"
  if [[ "$candidate" == "/" || "$candidate" == "/usr" || "$candidate" == /usr/* ]]; then
    printf 'Refusing unsafe %s: %s\n' "$label" "$candidate" >&2
    exit 2
  fi
  if path_is_within "$repo_root" "$candidate"; then
    printf 'Refusing %s that is the repository root or one of its ancestors: %s\n' \
      "$label" "$candidate" >&2
    exit 2
  fi
}

reject_overlap() {
  local first_label="$1"
  local first_path="$2"
  local second_label="$3"
  local second_path="$4"
  if path_is_within "$first_path" "$second_path" || path_is_within "$second_path" "$first_path"; then
    printf 'Refusing overlapping %s and %s paths: %s ; %s\n' \
      "$first_label" "$second_label" "$first_path" "$second_path" >&2
    exit 2
  fi
}

if ! command -v realpath >/dev/null 2>&1; then
  printf 'Required tool is unavailable: realpath\n' >&2
  exit 1
fi

while (($#)); do
  case "$1" in
    --source|--build-dir|--prefix|--build-type)
      if (($# < 2)); then
        printf 'Missing value for %s\n' "$1" >&2
        exit 2
      fi
      option="$1"
      value="$2"
      shift 2
      case "$option" in
        --source) source_dir="$(absolute_path "$value")" ;;
        --build-dir) build_dir="$(absolute_path "$value")" ;;
        --prefix) install_prefix="$(absolute_path "$value")" ;;
        --build-type) build_type="$value" ;;
      esac
      ;;
    --install)
      do_install=1
      shift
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
done

# Resolve existing symlinks and lexical ".." segments before any safety check.
source_dir="$(realpath -m -- "$source_dir")"
build_dir="$(realpath -m -- "$build_dir")"
install_prefix="$(realpath -m -- "$install_prefix")"

reject_dangerous_output "build directory" "$build_dir"
reject_dangerous_output "install prefix" "$install_prefix"
reject_overlap "source" "$source_dir" "build directory" "$build_dir"
reject_overlap "source" "$source_dir" "install prefix" "$install_prefix"
reject_overlap "build directory" "$build_dir" "install prefix" "$install_prefix"

if [[ ! -f "$source_dir/CMakeLists.txt" ]]; then
  printf 'Monado CMake source not found at: %s\n' "$source_dir" >&2
  printf 'Acquire/review official source separately; this script does not clone it.\n' >&2
  exit 1
fi

for tool in cmake ninja; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    printf 'Required tool is unavailable: %s\n' "$tool" >&2
    exit 1
  fi
done

printf 'Monado source: %s\nBuild tree:   %s\nInstall root: %s\n' \
  "$source_dir" "$build_dir" "$install_prefix"

cmake -S "$source_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_BUILD_TYPE="$build_type" \
  -DCMAKE_INSTALL_PREFIX="$install_prefix"
cmake --build "$build_dir" --parallel

if ((do_install)); then
  cmake --install "$build_dir"
else
  printf 'Build complete. Re-run with --install to populate the local prefix.\n'
fi
