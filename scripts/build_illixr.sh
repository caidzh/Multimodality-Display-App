#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/build_illixr.sh [options]

Configure/build an existing optional ILLIXR checkout. This script does not clone
ILLIXR or choose an integration/plugin profile.

  --source PATH       Source (default: third_party/ILLIXR)
  --build-dir PATH    Build tree (default: build-deps/illixr)
  --prefix PATH       Local prefix (default: local/illixr)
  --profile PATH      Reviewed ILLIXR YAML profile (recommended)
  --build-type TYPE   CMake build type (default: RelWithDebInfo)
  --install           Run cmake --install after building
  -h, --help          Show this help

Depending on revision/profile, upstream CMake may fetch external projects.
Inspect both before running this helper.
EOF
}

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
repo_root="$(cd -- "$script_dir/.." && pwd -P)"
source_dir="$repo_root/third_party/ILLIXR"
build_dir="$repo_root/build-deps/illixr"
install_prefix="$repo_root/local/illixr"
profile=""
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
    --source|--build-dir|--prefix|--profile|--build-type)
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
        --profile) profile="$(absolute_path "$value")" ;;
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
if [[ -n "$profile" ]]; then
  profile="$(realpath -m -- "$profile")"
fi

reject_dangerous_output "build directory" "$build_dir"
reject_dangerous_output "install prefix" "$install_prefix"
reject_overlap "source" "$source_dir" "build directory" "$build_dir"
reject_overlap "source" "$source_dir" "install prefix" "$install_prefix"
reject_overlap "build directory" "$build_dir" "install prefix" "$install_prefix"
if [[ -n "$profile" ]]; then
  if path_is_within "$profile" "$build_dir" || path_is_within "$profile" "$install_prefix"; then
    printf 'Refusing a profile located inside a build or install output: %s\n' "$profile" >&2
    exit 2
  fi
fi

if [[ ! -f "$source_dir/CMakeLists.txt" ]]; then
  printf 'ILLIXR CMake source not found at: %s\n' "$source_dir" >&2
  printf 'Acquire/review official source separately; this script does not clone it.\n' >&2
  exit 1
fi

if [[ -n "$profile" && ! -f "$profile" ]]; then
  printf 'ILLIXR profile does not exist: %s\n' "$profile" >&2
  exit 1
fi

cmake_args=(
  -S "$source_dir"
  -B "$build_dir"
  -DCMAKE_BUILD_TYPE="$build_type"
  -DCMAKE_INSTALL_PREFIX="$install_prefix"
)
if [[ -n "$profile" ]]; then
  cmake_args+=("-DYAML_FILE=$profile")
else
  printf 'No profile selected; using only the revision defaults.\n'
fi

printf 'ILLIXR source: %s\nBuild tree:   %s\nInstall root: %s\n' \
  "$source_dir" "$build_dir" "$install_prefix"
printf 'Review reminder: upstream configuration may fetch dependencies.\n'

cmake "${cmake_args[@]}"
cmake --build "$build_dir" --parallel

if ((do_install)); then
  cmake --install "$build_dir"
else
  printf 'Build complete. Re-run with --install to populate the local prefix.\n'
fi
