#!/usr/bin/env bash

# This file is intentionally sourceable: an executed child cannot modify its
# caller's environment. Keep it free of global shell-option changes.

runtime_usage() {
  cat <<'EOF'
Usage: source scripts/configure_openxr_runtime.sh /path/to/runtime.json

Validate a runtime manifest and export XR_RUNTIME_JSON in the current shell.
No system or user configuration file is changed. Run `unset XR_RUNTIME_JSON`
to restore normal OpenXR loader discovery.
EOF
}

runtime_is_sourced=0
if [[ "${BASH_SOURCE[0]}" != "$0" ]]; then
  runtime_is_sourced=1
fi

if (($# != 1)) || [[ "${1:-}" == -h || "${1:-}" == --help ]]; then
  runtime_usage
  runtime_status=2
  if (($# == 1)); then
    runtime_status=0
  fi
  if ((runtime_is_sourced)); then
    return "$runtime_status"
  fi
  exit "$runtime_status"
fi

runtime_manifest="$1"
if [[ ! -f "$runtime_manifest" ]]; then
  printf 'Runtime manifest does not exist: %s\n' "$runtime_manifest" >&2
  if ((runtime_is_sourced)); then
    return 1
  fi
  exit 1
fi

if ! command -v python3 >/dev/null 2>&1; then
  printf 'python3 is required to validate the runtime manifest.\n' >&2
  if ((runtime_is_sourced)); then
    return 1
  fi
  exit 1
fi

if ! python3 - "$runtime_manifest" <<'PY'
import json
from pathlib import Path
import sys

path = Path(sys.argv[1])
try:
    manifest = json.loads(path.read_text(encoding="utf-8"))
    runtime = manifest["runtime"]
    library_path = runtime["library_path"]
    if manifest.get("file_format_version") != "1.0.0":
        raise ValueError("file_format_version must be 1.0.0")
    if not isinstance(library_path, str) or not library_path:
        raise ValueError("runtime.library_path must be a non-empty string")
except (OSError, json.JSONDecodeError, KeyError, TypeError, ValueError) as exc:
    print(f"Invalid OpenXR runtime manifest: {exc}", file=sys.stderr)
    raise SystemExit(1)
PY
then
  if ((runtime_is_sourced)); then
    return 1
  fi
  exit 1
fi

if command -v realpath >/dev/null 2>&1; then
  runtime_manifest="$(realpath -- "$runtime_manifest")"
else
  runtime_manifest="$(cd -- "$(dirname -- "$runtime_manifest")" && pwd -P)/$(basename -- "$runtime_manifest")"
fi

if ((runtime_is_sourced)); then
  export XR_RUNTIME_JSON="$runtime_manifest"
  printf 'XR_RUNTIME_JSON=%s\n' "$XR_RUNTIME_JSON"
else
  printf 'This helper must be sourced so the variable persists:\n'
  printf '  source %q %q\n' "${BASH_SOURCE[0]}" "$runtime_manifest"
fi
