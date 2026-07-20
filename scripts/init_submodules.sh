#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: scripts/init_submodules.sh [--update] [--recursive]

Default: inspect declared submodules without downloading anything.

  --update      Initialize/update declared submodules at pinned commits.
  --recursive   Include nested submodules; valid only with --update.
  -h, --help    Show this help.

This helper never adds a submodule and never chooses or advances a revision.
Review the larger download graph before using --recursive.
EOF
}

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
repo_root="$(cd -- "$script_dir/.." && pwd -P)"
do_update=0
recursive=0

while (($#)); do
  case "$1" in
    --update) do_update=1 ;;
    --recursive) recursive=1 ;;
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

if ((recursive && !do_update)); then
  printf '%s\n' '--recursive requires --update.' >&2
  exit 2
fi

if [[ ! -f "$repo_root/.gitmodules" ]]; then
  printf 'No .gitmodules file exists; no submodules are declared. Nothing to do.\n'
  exit 0
fi

printf 'Declared submodules:\n'
git -C "$repo_root" config --file .gitmodules \
  --get-regexp '^submodule\..*\.(path|url)$' || true
printf '\nPinned checkout status:\n'
git -C "$repo_root" submodule status || true

if ((!do_update)); then
  printf '\nInspection only. Re-run with --update to initialize pinned revisions.\n'
  exit 0
fi

args=(submodule update --init)
if ((recursive)); then
  args+=(--recursive)
fi
git -C "$repo_root" "${args[@]}"
