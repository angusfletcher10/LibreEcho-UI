#!/bin/sh
set -eu
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
# Load just the selector, never the service or the host defaults.
sed -n '/^tts_threads() {$/,/^}$/p' init/libreecho-ttsd.init > "$d/selector"
test -s "$d/selector"
. "$d/selector"
unset LE_TTS_THREADS
test "$(tts_threads local "$d/missing")" = 4
for target in biscuit lidar radar_puffin_other; do
    printf 'target_id=%s\n' "$target" > "$d/target"
    test "$(tts_threads local "$d/target")" = 4
done
printf 'target_id=radar_puffin\nrelease_slug=radar-puffin\n' > "$d/target"
test "$(tts_threads local "$d/target")" = 3
test "$(tts_threads custom "$d/target")" = 4
LE_TTS_THREADS=2
test "$(tts_threads local "$d/target")" = 2
grep -Fq 'LE_TTS_THREADS=$(tts_threads "$MODE" /etc/libreecho/target)' init/libreecho-ttsd.init
echo 'TTS thread selection: Radar local, override and fallback ok'
