#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/setup_conda_environment.sh [--create | --update]

Without an action, print the plan and make no changes.

  --create   Create from environment.yml, then install data_processor editable.
  --update   Update without pruning, then reinstall data_processor editable.
  -h, --help Show this help.

This script does not acquire HD-EPIC data.
EOF
}

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
repo_root="$(cd -- "$script_dir/.." && pwd -P)"
environment_file="$repo_root/environment.yml"
environment_name="multimodality-display"
action="inspect"

while (($#)); do
  case "$1" in
    --create|--update)
      if [[ "$action" != inspect ]]; then
        printf 'Choose exactly one of --create or --update.\n' >&2
        exit 2
      fi
      action="${1#--}"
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

printf 'Environment: %s\nDefinition:  %s\n' "$environment_name" "$environment_file"

if [[ "$action" == inspect ]]; then
  printf 'Inspection only. Re-run with --create or --update to change Conda state.\n'
  exit 0
fi

if ! command -v conda >/dev/null 2>&1; then
  printf 'conda is unavailable in this shell. Initialize Conda first.\n' >&2
  exit 1
fi

if [[ "$action" == create ]]; then
  conda env create --file "$environment_file"
else
  conda env update --name "$environment_name" --file "$environment_file"
fi

conda run --name "$environment_name" \
  python -m pip install --editable "$repo_root/data_processor"

printf 'Ready. Activate with: conda activate %s\n' "$environment_name"
