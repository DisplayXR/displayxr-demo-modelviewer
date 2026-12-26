#!/usr/bin/env bash
# Copyright 2026, The DisplayXR Project and its contributors
# SPDX-License-Identifier: Apache-2.0
#
# The browser's sample thumbnails, rendered by the viewer itself (macOS dev build, against
# the runtime's sim_display): the same renderer, default lighting and backdrop wall that
# open the model, so a thumbnail matches what opens. Step 1 of 2; make_thumbs.py crops.
#
#   ./scripts/sample_thumbs/capture_thumbs.sh <capture_dir> [stem ...]
#   python3 scripts/sample_thumbs/make_thumbs.py --measure <capture_dir> <stem> [...]
#   python3 scripts/sample_thumbs/make_thumbs.py <capture_dir> android/src/main/assets/thumbs <stem> [...]
#
# Needs ./scripts/build_macos.sh first (it fetches the large samples into .sample-cache/ and
# copies every sample next to the binary). No stems = every sample in the table below.
#
# Per model it launches ./scripts/run_macos_dev.sh twice and file-triggers the vk_native
# atlas capture ($TMPDIR/displayxr_atlas_trigger) each time: once as shipped, once with
# DXR_MODELVIEWER_BACKDROP_TINT=neutral, where only the wall differs, which gives
# make_thumbs.py the exact silhouette. Writes <capture_dir>/<stem>.png + <stem>_mask.png.
#
# THE RIG. sim_display in its 3D mode renders the viewer's two views (the atlas, 2x1). A
# thumbnail is small, so its depth is kept modest and about centred on the glass:
# - DXR_DP_SIM_DISPLAY_NOMINAL_Z_M=1.2: the viewer twice as far from the panel as sim_display's
#   default 0.6 m, which halves the disparity for the same framing;
# - DXR_MODELVIEWER_SHIFT_ANGLE=0.475: 47.5 % of the model's depth in front of the glass instead
#   of a third (model_orbit.h, ScreenPlane). A row's last field overrides it: Dexi keeps the
#   viewer's third. (The committed set was captured with the knob's earlier meaning, k = 0.05,
#   which put (1 - k) / 2 of the depth in front: the same 47.5 %.)
# Measured on the committed set (2nd to 98th percentile per model): disparity between
# -1.7 % and +2.2 % of the thumbnail's width (make_thumbs.py --measure: + = behind). The
# viewer's own tracking is off (DXR_TRACKING_PROVIDERS=0, DXR_VIEWER_POSE_PAGE=none) so the
# eyes sit at the nominal viewer, and hand tracking is off so nothing in front of the camera turns the model.
#
# THE POSE. DXR_MODELVIEWER_START_POSE=<azimuth>,<elevation>,<zoom> turns the viewer's own fit
# to a hero angle (zoom < 1 leaves the crop room inside the view);
# a negative elevation looks down on the model.
# DXR_MODELVIEWER_ANIM_HOLD=<clip>:<seconds> holds an animated model on a good frame. Both are
# capture knobs of the macOS leg (macos/main.mm, ApplyAutoFitForLoadedScene).
set -euo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
BIN_DIR="$REPO/build/macos"
OUT="${1:?usage: capture_thumbs.sh <capture_dir> [stem ...]}"
shift
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

# stem | file next to the binary | azimuth,elevation,zoom | animation hold (clip:seconds, or -)
#   | share of the depth in front of the glass (optional; default 0.475)
TABLE="
sample|sample.glb|28,-10,0.8|-
red_sentinel_robot|red_sentinel_robot.glb|30,-10,0.72|-
horse_head|horse_head.glb|35,-12,0.8|-
marble_bust|marble_bust.glb|-70,-8,0.8|-
CesiumMan|CesiumMan.glb|50,-8,0.8|0:0.7
monster_hunter_jagernaut|monster_hunter_jagernaut.glb|-20,-15,0.6|0:1.0
sneaker|sneaker.glb|0,0,0.75|-
jetpack_cat|jetpack_cat.glb|30,-10,0.8|0:1.0
sea_turtle|sea_turtle.glb|20,-25,0.7|0:1.0
Dexi|Dexi.glb|20,-8,0.95|1:1.0|0.3333
"

TMP="$(mktemp -d)"
trap '/bin/rm -rf "$TMP"' EXIT

capture_once() {  # <model path> <out png> [env ...]
    local model="$1" png="$2"; shift 2
    /bin/rm -f "$TMP/displayxr_atlas.png" "$TMP/displayxr_atlas_trigger"
    env TMPDIR="$TMP" \
        DXR_MODELVIEWER_DETERMINISTIC=1 DXR_MODELVIEWER_IDLE_RESET_S=0 DXR_MODELVIEWER_BROWSER=0 \
        DXR_INPUT_OPEN_TRACKING_HANDS_ENABLE=0 DXR_TRACKING_PROVIDERS=0 DXR_VIEWER_POSE_PAGE=none \
        SIM_DISPLAY_OUTPUT=sbs DXR_DP_SIM_DISPLAY_START_3D=1 DXR_DP_SIM_DISPLAY_NOMINAL_Z_M=1.2 \
        DXR_MODELVIEWER_MODEL="$model" "$@" \
        "$REPO/scripts/run_macos_dev.sh" > "${png%.png}.log" 2>&1 &
    local pid=$!
    sleep "${THUMB_WAIT_S:-9}"
    touch "$TMP/displayxr_atlas_trigger"
    for _ in $(seq 1 20); do [ -f "$TMP/displayxr_atlas.png" ] && break; sleep 0.5; done
    sleep 1
    kill "$pid" 2>/dev/null || true
    sleep 1
    kill -9 "$pid" 2>/dev/null || true
    if [ -f "$TMP/displayxr_atlas.png" ]; then
        mv "$TMP/displayxr_atlas.png" "$png"
        echo "captured $png"
    else
        echo "NO CAPTURE: $png (log: ${png%.png}.log)" >&2
        return 1
    fi
}

capture() {  # capture_once, retried: a launch now and then dies while the runtime probes plug-ins
    for attempt in 1 2 3; do
        capture_once "$@" && return 0
        echo "  retry $attempt" >&2
    done
    return 1
}

echo "$TABLE" | while IFS='|' read -r stem file pose hold front; do
    [ -n "$stem" ] || continue
    if [ $# -gt 0 ] && [[ " $* " != *" $stem "* ]]; then continue; fi
    model="$BIN_DIR/$file"
    [ -f "$model" ] || { echo "missing $model: build first (./scripts/build_macos.sh)" >&2; exit 1; }
    knobs=(DXR_MODELVIEWER_START_POSE="$pose" DXR_MODELVIEWER_SHIFT_ANGLE="${front:-0.475}")
    [ "$hold" != "-" ] && knobs+=(DXR_MODELVIEWER_ANIM_HOLD="$hold")
    capture "$model" "$OUT/$stem.png" "${knobs[@]}" DXR_MODELVIEWER_BACKDROP_TINT=model
    capture "$model" "$OUT/${stem}_mask.png" "${knobs[@]}" DXR_MODELVIEWER_BACKDROP_TINT=neutral
done
