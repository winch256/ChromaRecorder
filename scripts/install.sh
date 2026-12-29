#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../container/env.sh"

if [ ! -f "$MOD_GEODE" ]; then
    echo "Missing build artifact: $MOD_GEODE" >&2
    echo "Run ./container/build-all.sh first." >&2
    exit 1
fi

mkdir -p "$MODS_DIR" "$OUTPUT_DIR" "$CONFIG_DIR"
install -m 0644 "$MOD_GEODE" "$MODS_DIR/$(basename "$MOD_GEODE")"

# Seed the paths detected above as first-run fallbacks. The mod always uses
# the helper bundled inside the .geode, but this file lets an existing bottle
# use the installer-created output folder without editing settings by hand,
# and winePrefix supports C:\ path conversion.
json_escape() {
    local value="$1"
    value="${value//\\/\\\\}"
    value="${value//\"/\\\"}"
    printf '%s' "$value"
}

cat > "$CONFIG_DIR/install-defaults.json" <<EOF
{
  "winePrefix": "$(json_escape "$BOTTLE_PREFIX")",
  "outputDirectory": "$(json_escape "$OUTPUT_DIR")"
}
EOF

echo "Installed:"
echo "  mod:    $MODS_DIR/$(basename "$MOD_GEODE")"
echo "  helper: bundled in the .geode (with bundled AMF ffmpeg + runtime)"
echo "  output: $OUTPUT_DIR"
echo
echo "The mod works without editing path settings: it uses the bundled helper"
echo "and creates the output folder automatically. Z:\\ and C:\\ paths are"
echo "converted to Linux sandbox paths, so spaces and shell metacharacters are"
echo "supported."
