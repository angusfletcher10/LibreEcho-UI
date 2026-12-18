#!/bin/sh
set -eu
URL=${LIBREECHO_TEST_URL:-http://127.0.0.1:18082}
CFG=${LIBREECHO_TEST_CONFIG:-./build/test-suite-config.json}
curl -fsS "$URL/api/v1/audio" | jq -e '.ok and (.data.microphone_gain | type == "number") and (.data.microphone_gain_hardware == {available:false}) and (.data.microphone_input_gain_hardware == {available:false})' >/dev/null
curl -fsS "$URL/api/v1/device" | jq -e '.data.product == "radar"' >/dev/null
OS_VERSION=$(tr -d '\r\n' < VERSION)
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
expect(){ printf '%s' "$1" | grep -q "$2" || { echo "expected $2 in $1" >&2; exit 1; }; }
expect "$(curl -fsS "$URL/api/v1/status")" '"backend":"mock"'
curl -fsS "$URL/api/v1/status" | jq -e '.ok and (.data.light_lux | type == "number")' >/dev/null
code=$(curl -sS -o /tmp/le-light-post.out -w '%{http_code}' -X POST "$URL/api/v1/light" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-light-head.out -w '%{http_code}' -I "$URL/api/v1/light")
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-light-get.out -w '%{http_code}' "$URL/api/v1/light")
[ "$code" = 501 ]
# Do not disturb: GET reports the switch, PUT persists it (mock backend).
curl -fsS "$URL/api/v1/dnd" | jq -e '.ok and .data.enabled == false' >/dev/null
code=$(curl -sS -o /tmp/le-dnd-post.out -w '%{http_code}' -X POST "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-dnd-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/dnd" -H 'Content-Type: application/json' --data '{"enabled":true}')
[ "$code" = 403 ]
code=$(curl -sS -o /tmp/le-dnd-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":"true"}')
[ "$code" = 400 ]
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":true}' | jq -e '.ok and .data.enabled == true' >/dev/null
curl -fsS "$URL/api/v1/dnd" | jq -e '.ok and .data.enabled == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/dnd" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":false}' | jq -e '.ok and .data.enabled == false' >/dev/null
curl -fsS "$URL/api/v1/network" | jq -e '.ok and .data.connectivity == "healthy" and .data.recovery_stage == "none" and .data.gateway_reachable == true and .data.liveness_failures == 0' >/dev/null
expect "$(curl -fsS "$URL/api/v1/device")" "\"os_version\":\"LibreEcho OS $OS_VERSION\""
curl -fsS "$URL/api/v1/config" | jq -e --arg version "LibreEcho OS $OS_VERSION" '.ok and .data.os_version == $version' >/dev/null
expect "$(curl -fsS "$URL/api/v1")" '"swagger":"/swagger.html"'
# 0.14 split the old assistant history ring in two: the canonical private
# voice-turn collection stays on /assistant/history, while the legacy latency
# shape used by the Simulation page moved to /assistant/latency.
latency=$(curl -fsS "$URL/api/v1/assistant/latency")
printf '%s' "$latency" | jq -e '.ok and .data.history_generation == 1 and (.data.turns | length == 1) and .data.turns[0].first_pcm_ms == 3100' >/dev/null
history=$(curl -fsS "$URL/api/v1/assistant/history")
printf '%s' "$history" | jq -e '.ok and .data.capacity == 10 and .data.history_generation == 1 and (.data.turns | length == 1) and .data.turns[0].id == 4242 and (.data.turns[0].transcript_preview | type == "string")' >/dev/null
curl -fsS "$URL/api/v1/assistant/history/4242" | jq -e '.ok and .data.id == 4242 and (.data.transcript | type == "string")' >/dev/null
code=$(curl -sS -o /tmp/le-voice-entry-unknown.out -w '%{http_code}' "$URL/api/v1/assistant/history/999")
[ "$code" = 404 ]
code=$(curl -sS -o /tmp/le-live-get.out -w '%{http_code}' "$URL/api/v1/live")
[ "$code" = 503 ]
code=$(curl -sS -o /tmp/le-live-post.out -w '%{http_code}' -X POST "$URL/api/v1/live" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-live-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/live" -H 'Content-Type: application/json' --data '{"enabled":true}')
[ "$code" = 403 ]
for body in '{"enabled":"true"}' '{"nested":{"enabled":true}}' '{"note":"\"enabled\":true"}'; do
    code=$(curl -sS -o /tmp/le-live-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/live" -H "$CSRF" -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ]
done
code=$(curl -sS -o /tmp/le-history-method.out -w '%{http_code}' -X POST "$URL/api/v1/assistant/history" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
# DELETE clears the canonical voice ring only; the latency ring is untouched.
code=$(curl -sS -o /tmp/le-voice-delete.out -w '%{http_code}' -X DELETE "$URL/api/v1/assistant/history" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 200 ]
curl -fsS "$URL/api/v1/assistant/history" | jq -e '.ok and .data.history_generation == 2 and (.data.turns | length == 0)' >/dev/null
curl -fsS "$URL/api/v1/assistant/latency" | jq -e '.ok and .data.history_generation == 1 and (.data.turns | length == 1)' >/dev/null
clear_code=$(curl -fsS -o /tmp/le-history-clear.out -w '%{http_code}' -X POST "$URL/api/v1/assistant/history/clear" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$clear_code" = 200 ]
# The POST /assistant/history/clear route scrubs both rings.
curl -fsS "$URL/api/v1/assistant/latency" | jq -e '.ok and .data.history_generation == 2 and (.data.turns | length == 0)' >/dev/null
curl -fsS "$URL/api/v1/assistant/history" | jq -e '.ok and .data.history_generation == 3 and (.data.turns | length == 0)' >/dev/null
code=$(curl -sS -o /tmp/le-usb-nul.out -w '%{http_code}' "$URL/api/v1/storage/usb?path=Music%00/Other")
[ "$code" = 400 ]
curl -sS -X POST "$URL/api/v1/assistant/respond" -H "$CSRF" -H 'Content-Type: application/json' --data '{"text":"slow test"}' >/tmp/le-assistant-respond.out &
respond_pid=$!
timeout 1 curl -fsS "$URL/api/v1/assistant/latency" | jq -e '.ok and (.data.turns | length == 0)' >/dev/null
wait "$respond_pid"
# Owner-staged wake models: listing, the selection and chunk rejections, and a
# staged folder that fails the check is refused and cleaned up. The test
# server keeps its configuration in ./build, so models live in ./build/wakeword-models.
curl -fsS "$URL/api/v1/wake-word/models" | jq -e '.ok and .data.stock.name == "alexa_v0.1" and .data.stock.wake_word == "Alexa" and (.data.models | type == "array")' >/dev/null
code=$(curl -sS -o /tmp/le-wake-model-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H 'Content-Type: application/json' --data '{"model":"alexa_v0.1"}')
[ "$code" = 403 ]
code=$(curl -sS -o /tmp/le-wake-model-missing.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{"model":"no-such-word"}')
[ "$code" = 404 ]
code=$(curl -sS -o /tmp/le-wake-model-traversal.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{"model":"../etc"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-model-nofield.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-model-stock.out -w '%{http_code}' -X PUT "$URL/api/v1/wake-word/model" -H "$CSRF" -H 'Content-Type: application/json' --data '{"model":"alexa_v0.1"}')
[ "$code" = 200 ]
code=$(curl -sS -o /tmp/le-wake-chunk-name.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/bad%20name/files/alexa_v0.1.onnx" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"AAAA"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-chunk-file.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/files/other.bin" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"AAAA"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-chunk-b64.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/files/alexa_v0.1.onnx" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"a!b"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-wake-chunk.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/files/melspectrogram.onnx" -H "$CSRF" -H 'Content-Type: application/json' --data '{"offset":0,"data":"AAAA"}')
[ "$code" = 200 ]
code=$(curl -sS -o /tmp/le-wake-commit.out -w '%{http_code}' -X POST "$URL/api/v1/wake-word/models/test-word/commit" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 422 ]
grep -q 'Model rejected' /tmp/le-wake-commit.out
code=$(curl -sS -o /tmp/le-wake-delete.out -w '%{http_code}' -X DELETE "$URL/api/v1/wake-word/models/test-word" -H "$CSRF")
[ "$code" = 404 ]
expect "$(curl -fsS "$URL/api/v1/setup")" '"completed":false'
expect "$(curl -fsS "$URL/")" 'First-boot setup'
code=$(curl -sS -o /tmp/le-bad-setup.out -w '%{http_code}' -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' --data '{"hostname":"bad host"}')
[ "$code" = 400 ]
setup='{"hostname":"kitchen-echo","ssid":"LibreNet-IoT","security":"wpa2","password":"top-secret","volume":52,"wake_word":"LibreEcho","wake_sensitivity":72,"local_only":true,"diagnostic_telemetry":false}'
expect "$(curl -fsS -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' --data "$setup")" '"completed":true'
expect "$(curl -fsS "$URL/api/v1/config")" '"setup_completed":true'
expect "$(curl -fsS "$URL/")" 'LibreEcho Control Centre'
code=$(curl -sS -o /tmp/le-repeat-setup.out -w '%{http_code}' -X POST "$URL/api/v1/setup" -H "$CSRF" -H 'Content-Type: application/json' --data "$setup")
[ "$code" = 409 ]
code=$(curl -sS -o /tmp/le-invalid-wifi-security.out -w '%{http_code}' \
    -X POST "$URL/api/v1/network/wifi/connect" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ssid":"LibreNet-IoT","password":"top-secret","security":"none"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-wifi-security.out -w '%{http_code}' \
    -X POST "$URL/api/v1/network/wifi/connect" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ssid":"LibreNet-IoT","password":"top-secret","security":"open\\nrest"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-features.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"https":"false","simulation":true}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" | jq -e '.ok and .data.simulation == false' >/dev/null
code=$(curl -sS -o /tmp/le-malformed-usb-feature.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"usb_host":"false","simulation":true}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" | jq -e '.ok and .data.simulation == false' >/dev/null
code=$(curl -sS -o /tmp/le-malformed-mac-type.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/network" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"ssh":false,"wifi_mac":123}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/network" | jq -e '.ok and .data.ssh == true' >/dev/null
mac64=$(python3 -c 'print("a" * 64)')
code=$(curl -sS -o /tmp/le-malformed-mac-length.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/network" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data "{\"wifi_mac\":\"$mac64\"}")
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-radio-enabled.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/integrations/radio" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"station_count":1,"station_0_word":"test","station_0_name":"Test","station_0_url":"https://example.com/test","station_0_enabled":"yes"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-malformed-radio-name.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/integrations/radio" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"station_count":1,"station_0_word":"test","station_0_name":123,"station_0_url":"http://example.com/test"}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/integrations/radio" | jq -e '.ok and (.data.stations | length) == 0' >/dev/null
! grep -q 'top-secret' "$CFG"
curl -fsS "$URL/openapi.json" | grep -Eq '"openapi"[[:space:]]*:[[:space:]]*"3.0.3"'
features=$(curl -fsS "$URL/api/v1/system/features")
printf '%s' "$features" | jq -e '.ok and .data.acoustic_events == false and .data.acoustic_events_available == false' >/dev/null
for flag in simulation https acoustic_events usb_host; do
    code=$(curl -sS -o "/tmp/le-nested-$flag.out" -w '%{http_code}' \
        -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "{\"wrapper\":{\"$flag\":true}}")
    [ "$code" = 400 ]
done
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"simulation":false,"wrapper":{"https":true,"acoustic_events":true,"usb_host":true}}' |
    jq -e '.ok and .data.simulation == false and .data.https == false and .data.acoustic_events == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"acoustic_events":true}' |
    jq -e '.ok and .data.acoustic_events == true and .data.acoustic_events_available == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"simulation":false,"acoustic_events":false}' |
    jq -e '.ok and .data.simulation == false and .data.acoustic_events == false' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-acoustic-mixed.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"simulation":true,"acoustic_events":"enabled"}')
[ "$code" = 400 ]
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"acoustic\u005fevents":true}' |
    jq -e '.ok and .data.acoustic_events == true and .data.acoustic_events_available == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"acoustic_events":false}' >/dev/null
for payload in \
    '{"acoustic_events":true,"acoustic_events":"enabled"}' \
    '{"acoustic_events":true,"acoustic_events":false}' \
    '{"acoustic_events":true,"acoustic\u005fevents":"enabled"}'; do
    code=$(curl -sS -o /tmp/le-duplicate-acoustic.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$payload")
    [ "$code" = "400" ]
done
curl -fsS "$URL/api/v1/system/features" |
    jq -e '.ok and .data.acoustic_events == false' >/dev/null
code=$(curl -sS -o /tmp/le-nested-acoustic.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"wrapper":{"acoustic_events":true}}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" |
    jq -e '.ok and .data.simulation == false and .data.acoustic_events == false and .data.acoustic_events_available == false' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-acoustic-usb-mixed.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/features" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"usb_host":false,"simulation":true,"acoustic_events":"enabled"}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/system/features" |
    jq -e '.ok and .data.simulation == false and .data.acoustic_events == false' >/dev/null
expect "$(curl -fsS "$URL/swagger.html")" 'API reference · LibreEcho'
expect "$(curl -fsS "$URL/js/swagger.js")" 'executeOperation'
expect "$(curl -fsS "$URL/api/v1/device")" '"serial":"DEV-MOCK'
spotify=$(curl -fsS "$URL/api/v1/spotify")
printf '%s' "$spotify" | jq -e '.ok and .data.installed == true and .data.enabled == false and .data.playing == false and .data.device_name == "LibreEcho (mock)" and .data.status == "stopped"' >/dev/null
code=$(curl -sS -o /tmp/le-spotify-head.out -w '%{http_code}' -I "$URL/api/v1/spotify")
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-spotify-method.out -w '%{http_code}' -X POST "$URL/api/v1/spotify" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
spotify_name='LibreEcho "Test" \\ Speaker'
spotify_name_payload=$(jq -cn --arg value "$spotify_name" '{action:"set-spotify-device-name",value:$value}')
curl -fsS -X POST "$URL/api/v1/dev/mock" -H "$CSRF" -H 'Content-Type: application/json' --data "$spotify_name_payload" | jq -e '.ok' >/dev/null
curl -fsS "$URL/api/v1/spotify" | jq -e --arg name "$spotify_name" '.ok and .data.device_name == $name' >/dev/null
curl -fsS -X POST "$URL/api/v1/dev/mock" -H "$CSRF" -H 'Content-Type: application/json' --data '{"action":"set-spotify-device-name","value":"LibreEcho (mock)"}' >/dev/null
curl -fsS "$URL/api/v1/playback" | jq -e \
    '.ok and .data.state == "playing" and
     .data.source == "airplay2" and .data.buses.media == true and
     .data.metadata.available == true and
     .data.metadata.title == "Open Source Radio"' >/dev/null
curl -fsS "$URL/api/v1/led" | jq -e \
    '.ok and (.data.visualizer_enabled == true) and
     (.data.visualizer_active == false) and
     (.data.visualizer_owner == "") and
     (.data.visualizer_mood == "idle") and
     (.data.visualizer_levels | length == 12) and
     (.data.pixels | length == 12) and
     all(.data.pixels[]; (.r >= 0 and .r <= 255) and
                         (.g >= 0 and .g <= 255) and
                         (.b >= 0 and .b <= 255))' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"visualizer_enabled":false}' |
    jq -e '.ok and .data.visualizer_enabled == false and
           .data.visualizer_active == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"visualizer_enabled":true}' |
    jq -e '.ok and .data.visualizer_enabled == true' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-visualizer.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"visualizer_enabled":"yes"}')
[ "$code" = 400 ]
# Directional listening ring (PR #531): opt-in, so off until the owner sets it.
curl -fsS "$URL/api/v1/led" | jq -e '.ok and .data.listening_direction == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"listening_direction":true}' |
    jq -e '.ok and .data.listening_direction == true and
           .data.visualizer_enabled == true' >/dev/null
curl -fsS "$URL/api/v1/led" | jq -e '.data.listening_direction == true' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-direction.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"listening_direction":"yes"}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/led" | jq -e '.data.listening_direction == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"listening_direction":false}' |
    jq -e '.ok and .data.listening_direction == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/led/profile" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"name":"listening","r":72,"g":216,"b":118,"brightness":80}' | \
    jq -e '.ok and .data.profiles.listening != null' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-led-profile.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/led/profile" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"name":"unknown","r":72,"g":216,"b":118}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/baby-monitor" | jq -e \
    '.ok and .data.sources[0].channels == 1 and
     .data.sources[0].valid_bits == 16 and
     .data.active_microphone_channels == 7 and
     .data.inactive_transport_channels == [7,8] and
     .data.calibration.fallback == 16384 and
     .data.calibration.selected_logical_mics == [0,1,3,4] and
     .data.calibration.applied_to_raw_stream == false' >/dev/null
curl -fsS "$URL/api/v1/microphones/beams" | jq -e \
    '.ok and .data.running and .data.simulated and
     (.data.beams | length) == 12 and .data.beams[3].deg == 90 and
     .data.doa_deg >= 0 and .data.doa_deg < 360 and
     ([.data.beams[].power_db] | max) == .data.peak_db' >/dev/null
code=$(curl -sS -o /tmp/le-baby-stream.out -w '%{http_code}' "$URL/api/v1/baby-monitor/stream?source=0:0")
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-baby-stream-encoded.out -w '%{http_code}' "$URL/api/v1/baby-monitor/stream?source=0%3A24&channel=0")
[ "$code" = 501 ]
grep -q 'not_supported' /tmp/le-baby-stream-encoded.out
code=$(curl -sS -o /tmp/le-baby-stream-invalid-encoding.out -w '%{http_code}' "$URL/api/v1/baby-monitor/stream?source=0%ZZ24&channel=0")
[ "$code" = 400 ]
grep -q 'invalid_request' /tmp/le-baby-stream-invalid-encoding.out
curl -fsS "$URL/api/v1/bluetooth" | jq -e \
    '.data.profile_state == "pairing-only" and
     (.data.profile_error | length) > 0 and
     (.data.profile_services.sdp == false) and
     (.data.profile_services.a2dp_sink == false) and
     (.data.profile_services.avrcp == false) and
     (.data.profile_services.rfcomm == false) and
     (.data.profile_services.bnep == false) and
     (.data.profile_services.hidp == false)' >/dev/null
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"enabled":true}' | jq -e '.ok and .data.enabled == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"connectable":false}' | jq -e '.ok and .data.capabilities.connectable == false' >/dev/null
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"discoverable":true}' | jq -e '.ok and .data.capabilities.discoverable == true' >/dev/null
# Echo Wall Clock: off by default (no SPP), resync refused while off, the
# switch round-trips, and resync is accepted (and CSRF-protected) while on.
curl -fsS "$URL/api/v1/bluetooth" | jq -e '.data.wall_clock.enabled == false and .data.wall_clock.connected == false and .data.profile_services.rfcomm == false' >/dev/null
code=$(curl -sS -o /tmp/le-clock-resync-off.out -w '%{http_code}' -X POST "$URL/api/v1/bluetooth/clock-resync" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 503 ]
jq -e '.ok == false and .data == null and (.error.code | type) == "string"' /tmp/le-clock-resync-off.out >/dev/null
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"wall_clock":true}' | jq -e '.ok and .data.wall_clock.enabled == true and .data.profile_state == "pairing-only"' >/dev/null
code=$(curl -sS -o /tmp/le-clock-resync-csrf.out -w '%{http_code}' -X POST "$URL/api/v1/bluetooth/clock-resync" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 403 ]
curl -fsS -X POST "$URL/api/v1/bluetooth/clock-resync" -H "$CSRF" -H 'Content-Type: application/json' --data '{}' | jq -e '.ok and .data.resynced == true' >/dev/null
code=$(curl -sS -o /tmp/le-clock-resync-get.out -w '%{http_code}' "$URL/api/v1/bluetooth/clock-resync")
[ "$code" != 200 ]
curl -fsS -X PUT "$URL/api/v1/bluetooth" -H "$CSRF" -H 'Content-Type: application/json' --data '{"wall_clock":false}' | jq -e '.ok and .data.wall_clock.enabled == false and .data.profile_services.rfcomm == false' >/dev/null
curl -fsS -X POST "$URL/api/v1/bluetooth/scan" -H "$CSRF" -H 'Content-Type: application/json' --data '{}' | jq -e '.ok and .data.scanning == true' >/dev/null
# Starting a scan clears the previous results; the device is only discovered,
# and so only pairable, once the scan has ended on its own.
i=0
while curl -fsS "$URL/api/v1/bluetooth" | jq -e '.data.scanning == true' >/dev/null; do
    i=$((i+1)); [ "$i" -lt 30 ] || { echo 'bluetooth scan never finished' >&2; exit 1; }
    sleep 0.5
done
curl -fsS -X POST "$URL/api/v1/bluetooth/pair" -H "$CSRF" -H 'Content-Type: application/json' --data '{"address":"10:20:30:40:50:60","type":0,"io_capability":3}' | jq -e '.ok and (.data.known_devices | length) == 1' >/dev/null
curl -fsS -X POST "$URL/api/v1/bluetooth/unpair" -H "$CSRF" -H 'Content-Type: application/json' --data '{"address":"10:20:30:40:50:60","type":0}' | jq -e '.ok and (.data.known_devices | length) == 0' >/dev/null
curl -fsS "$URL/api/v1/network" | jq -e '.ok and (.data.connectivity == "unknown" or .data.connectivity == "healthy") and .data.recovery_stage == "none" and ((.data.gateway_reachable | type) == "boolean" or .data.gateway_reachable == null) and .data.liveness_failures == 0' >/dev/null
expect "$(curl -fsS "$URL/api/v1/network/wifi/scan")" 'LibreNet-5G'
# Home Assistant onboarding link: defaults to homeassistant.local, owner-editable,
# validated as a plain http(s) address, persisted, and never exposes the key outside HA mode.
curl -fsS "$URL/api/v1/home-assistant" | jq -e '.ok and .data.url == "http://homeassistant.local:8123" and .data.default_url == "http://homeassistant.local:8123" and .data.encryption_key == ""' >/dev/null
# The voice status document keeps its fixed home_assistant shape and never carries the key.
curl -fsS "$URL/api/v1/voice-pipeline" | jq -e '.data.home_assistant | has("encryption_key") | not' >/dev/null
code=$(curl -sS -o /tmp/le-ha-url-post.out -w '%{http_code}' -X POST "$URL/api/v1/home-assistant" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
for body in '{"url":"javascript:alert(1)"}' '{"url":"http://ha\"><img>"}' '{"url":"ftp://ha.local"}' '{"url":"http://"}' '{"url":"http://ha local"}' '{"url":7}' '{}'; do
    code=$(curl -sS -o /tmp/le-ha-url-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/home-assistant" -H "$CSRF" -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ] || { echo "HA url accepted: $body" >&2; exit 1; }
done
code=$(curl -sS -o /tmp/le-ha-url-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/home-assistant" -H 'Content-Type: application/json' --data '{"url":"http://ha.example.test:8123"}')
[ "$code" = 403 ]
curl -fsS -X PUT "$URL/api/v1/home-assistant" -H "$CSRF" -H 'Content-Type: application/json' --data '{"url":"http://ha.example.test:8123"}' |
    jq -e '.ok and .data.url == "http://ha.example.test:8123"' >/dev/null
jq -e '.home_assistant_url == "http://ha.example.test:8123"' "$CFG" >/dev/null
curl -fsS "$URL/api/v1/voice-pipeline" | jq -e \
    '.ok and .data.mode == "local" and
     .data.stt.engine == "sherpa" and
     .data.tts.engine == "sherpa" and
     .data.wake_word.processing == "on-device"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"local","max_utterance_ms":6000,"end_silence_ms":1500,"vad_floor_rms":45}' |
    jq -e '.ok and .data.listening.max_utterance_ms == 6000 and
           .data.listening.end_silence_ms == 1500 and
           .data.listening.vad_floor_rms == 45' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-listening-type.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"local","max_utterance_ms":"7000"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-invalid-listening-atomic.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"invalid","max_utterance_ms":7000}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.data.listening.max_utterance_ms == 6000' >/dev/null
# #401: noise suppression on the assistant audio is off by default, a
# boolean only, persisted as voice_noise_suppression, and leaves the other
# listening settings alone.
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.data.listening.noise_suppression == false' >/dev/null
jq -e '.voice_noise_suppression == false' "$CFG" >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"local","noise_suppression":true}' |
    jq -e '.ok and .data.listening.noise_suppression == true and
           .data.listening.max_utterance_ms == 6000' >/dev/null
jq -e '.voice_noise_suppression == true' "$CFG" >/dev/null
for body in '{"mode":"local","noise_suppression":"true"}' \
            '{"mode":"local","noise_suppression":1}' \
            '{"mode":"local","noise_suppression":false,"noise_suppression":true}'; do
    code=$(curl -sS -o /tmp/le-invalid-noise-suppression.out -w '%{http_code}' \
        -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
        -H 'Content-Type: application/json' --data "$body")
    [ "$code" = 400 ] || { echo "noise_suppression accepted: $body" >&2; exit 1; }
done
curl -fsS "$URL/api/v1/voice-pipeline" |
    jq -e '.data.listening.noise_suppression == true' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"local","noise_suppression":false}' |
    jq -e '.data.listening.noise_suppression == false' >/dev/null
jq -e '.voice_noise_suppression == false' "$CFG" >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"custom","stt_wyoming_uri":"tcp://127.0.0.1:10300","stt_model":"whisper-small","tts_wyoming_uri":"tcp://127.0.0.1:10200","tts_voice":"en_GB-alan-medium"}' |
    jq -e '.ok and .data.mode == "custom" and
           .data.stt.engine == "wyoming" and
           .data.tts.engine == "wyoming"' >/dev/null
curl -fsS "$URL/api/v1/privacy" |
    jq -e '.ok and .data.local_only == false' >/dev/null
code=$(curl -sS -o /tmp/le-local-only-conflict.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"local_only":true}')
[ "$code" = 409 ]
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"audio_retention":"local","audio_retention_hours":168,"audio_retention_max_mb":16}' |
    jq -e '.ok and .data.audio_retention_mode == "local" and .data.audio_retention_hours == 168 and .data.audio_retention_max_mb == 16 and .data.audio_remote_destination.effective_mode == "local"' >/dev/null
code=$(curl -sS -o /tmp/le-retention-http.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data '{"audio_retention":"remote","audio_remote_url":"http://nas.example/audio"}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-retention-no-url.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data '{"audio_retention":"remote"}')
[ "$code" = 400 ]
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"audio_retention":"remote","audio_retention_hours":720,"audio_retention_max_mb":256,"audio_remote_url":"https://nas.example/retained-audio"}' |
    jq -e '.ok and .data.audio_retention_mode == "remote" and .data.audio_retention_hours == 720 and .data.audio_retention_max_mb == 256 and .data.audio_remote_destination.available == false and .data.audio_remote_destination.state == "unavailable" and .data.audio_remote_destination.effective_mode == "none" and .data.audio_remote_destination.fallback == "disabled" and (.data.audio_remote_destination.last_error | contains("unavailable"))' >/dev/null
code=$(curl -sS -o /tmp/le-retention-clear-url.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data '{"audio_remote_url":""}')
[ "$code" = 400 ]
curl -fsS "$URL/api/v1/privacy" | jq -e '.data.audio_retention_mode == "remote" and .data.audio_remote_destination.url == "https://nas.example/retained-audio"' >/dev/null
code=$(curl -sS -o /tmp/le-retention-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/privacy" -H 'Content-Type: application/json' --data '{"audio_retention":"none"}')
[ "$code" = 403 ]
curl -fsS "$URL/api/v1/config/export" | jq -e '.ok and .data.privacy_audio_mode == "remote" and .data.privacy_audio_remote_url == "https://nas.example/retained-audio"' >/dev/null
! curl -fsS "$URL/api/v1/config/export" | grep -Eqi 'password|secret|bearer|api[_-]?key'
exported=$(curl -fsS "$URL/api/v1/config/export" | jq -c '.data')
curl -fsS -X POST "$URL/api/v1/config/import" -H "$CSRF" -H 'Content-Type: application/json' --data "$exported" | jq -e '.ok and .data.restored == true' >/dev/null
curl -fsS "$URL/api/v1/privacy" | jq -e '.data.audio_retention_mode == "remote" and .data.audio_remote_destination.effective_mode == "none"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"mode":"local"}' >/dev/null
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"local_only":true}' |
    jq -e '.ok and .data.local_only == true' >/dev/null
code=$(curl -sS -o /tmp/le-invalid-pipeline.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"mode":"custom","stt_wyoming_uri":"http://invalid","tts_wyoming_uri":"tcp://127.0.0.1:10200","stt_model":"whisper-small","tts_voice":"en_GB-alan-medium"}')
[ "$code" = 400 ]
expect "$(curl -fsS "$URL/api/v1/system")" '"ntp":false'
expect "$(curl -fsS "$URL/api/v1/system")" '"clock_valid":true'
expect "$(curl -fsS "$URL/api/v1/system")" '"ntp_state":"unavailable"'
expect "$(curl -fsS "$URL/api/v1/system")" '"rtc_available":false'
# Boot-slot diagnostics: this environment has no recorded boot state, so the
# endpoint reports the absence instead of inventing one.
curl -fsS "$URL/api/v1/system/boot" | jq -e \
    '.ok and .data.available == false and .data.state == "unavailable" and
     .data.confirmed == false and .data.running_slot == "-" and
     .data.running_slot_tries == -1 and .data.boot_count == 0 and
     .data.history == []' >/dev/null
code=$(curl -sS -o /tmp/le-boot-control-method.out -w '%{http_code}' \
    -X POST "$URL/api/v1/system/boot" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 405 ]
curl -fsS "$URL/api/v1/system/update" | jq -e --arg version "$OS_VERSION" \
    '.ok and .data.supported == false and
     .data.current_slot == "-" and .data.inactive_slot == "-" and
     .data.pending_reboot == false and
     .data.max_upload_ceiling_bytes == 33554432 and
     .data.max_upload_bytes <= .data.max_upload_ceiling_bytes and
     .data.max_upload_bytes >= 0 and
     .data.installed_version == ("LibreEcho OS " + $version) and .data.latest_version == "" and
     .data.channel == "stable" and .data.source == "github-releases" and
     .data.source_reachable == "unknown" and
     .data.check_status == "not-checked" and .data.check_error == "" and
     .data.last_check_epoch == 0 and .data.last_success_epoch == 0 and
     .data.automatic_updates == false and
     # The resolved candidate identity is additive: the keys are always present,
     # as strings, and a device with no finished check reports them empty, never
     # stale. Every field of this envelope is read from one snapshot of the check
     # record, so a check that lands mid-read cannot mix fields of two different
     # checks (tests/test_update_identity.c drives that torn-read regression).
     .data.rollback_version == "" and
     (.data.resolved_release_tag | type == "string") and
     (.data.ota_sha256 | type == "string") and
     .data.resolved_release_tag == "" and .data.ota_sha256 == ""' \
    >/dev/null
for endpoint in check apply; do
    code=$(curl -sS -o "/tmp/le-update-$endpoint.out" -w '%{http_code}' \
        -X POST "$URL/api/v1/system/update/$endpoint" -H "$CSRF" \
        -H 'Content-Type: application/json' --data '{}')
    [ "$code" = 501 ]
done
code=$(curl -sS -o /tmp/le-update-channel.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/update/channel" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"channel":"stable"}')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-update-channel-invalid.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/update/channel" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"channel":"bogus"}')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-update-upload.out -w '%{http_code}' \
    -X POST "$URL/api/v1/system/update/upload" -H "$CSRF" \
    -H 'Content-Type: application/x-tar' --data-binary 'not-an-update')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-update-automatic.out -w '%{http_code}' \
    -X PUT "$URL/api/v1/system/update/automatic" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"enabled":true}')
[ "$code" = 501 ]
expect "$(curl -fsS "$URL/api/v1/logs")" '"boot_seconds":'
curl -fsS -D /tmp/le-log-stream.headers "$URL/api/v1/logs/stream" -o /tmp/le-log-stream.out
grep -qi '^content-type: text/event-stream' /tmp/le-log-stream.headers
grep -q '^event: logs$' /tmp/le-log-stream.out
grep -q '^data: {"ok":true' /tmp/le-log-stream.out
code=$(curl -sS -o /tmp/le-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{bad')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-csrf.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H 'Content-Type: application/json' --data '{"volume":20}')
[ "$code" = 403 ]
code=$(curl -sS -o /tmp/le-confirm.out -w '%{http_code}' -X POST "$URL/api/v1/system/reboot" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 403 ]
# Destructive paths share a 3-second window that a refused request also arms,
# so each reboot-bootloader check is spaced past it.
sleep 3.2
code=$(curl -sS -o /tmp/le-bootloader-confirm.out -w '%{http_code}' -X POST "$URL/api/v1/system/reboot-bootloader" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 403 ]
sleep 3.2
code=$(curl -sS -o /tmp/le-bootloader.out -w '%{http_code}' -X POST "$URL/api/v1/system/reboot-bootloader" -H "$CSRF" -H 'Content-Type: application/json' -H 'X-LibreEcho-Confirm: confirm-device-action' --data '{}')
[ "$code" = 200 ]
jq -e '.ok and .data.accepted == true' /tmp/le-bootloader.out >/dev/null
code=$(curl -sS -o /tmp/le-method.out -w '%{http_code}' -X DELETE "$URL/api/v1/buttons" -H "$CSRF")
[ "$code" = 405 ]
code=$(curl -sS -o /tmp/le-method.out -w '%{http_code}' "$URL/api/v1/integrations/home-assistant")
[ "$code" = 405 ]
# Action sounds use audiod's lowercase, 48-character sample-name contract and
# the preview endpoint is POST-only.
for method in GET PUT DELETE; do
    if [ "$method" = GET ]; then
        code=$(curl -sS -o /tmp/le-sample-method.out -w '%{http_code}' \
            -X "$method" "$URL/api/v1/audio/sample" -H "$CSRF")
    else
        code=$(curl -sS -o /tmp/le-sample-method.out -w '%{http_code}' \
            -X "$method" "$URL/api/v1/audio/sample" -H "$CSRF" \
            -H 'Content-Type: application/json' --data '{}')
    fi
    [ "$code" = 405 ]
done
code=$(curl -sS -o /tmp/le-sample-uppercase.out -w '%{http_code}' \
    -X POST "$URL/api/v1/audio/sample" -H "$CSRF" \
    -H 'Content-Type: application/json' --data '{"name":"Action-1"}')
[ "$code" = 400 ]
name49=$(python3 -c 'print("a" * 49)')
code=$(curl -sS -o /tmp/le-sample-too-long.out -w '%{http_code}' \
    -X POST "$URL/api/v1/audio/sample" -H "$CSRF" \
    -H 'Content-Type: application/json' --data "{\"name\":\"$name49\"}")
[ "$code" = 400 ]
name48=$(python3 -c 'print("a" * 48)')
code=$(curl -sS -o /tmp/le-sample-valid.out -w '%{http_code}' \
    -X POST "$URL/api/v1/audio/sample" -H "$CSRF" \
    -H 'Content-Type: application/json' --data "{\"name\":\"$name48\"}")
[ "$code" = 501 ]
buttons=$(curl -fsS -X PUT "$URL/api/v1/buttons" -H "$CSRF" \
    -H 'Content-Type: application/json' \
    --data '{"action_sounds":"action-2,action-3"}')
printf '%s' "$buttons" | jq -e '.ok and .data.action_sounds == "action-2,action-3"' >/dev/null
curl -fsS "$URL/api/v1/buttons" | jq -e \
    '.ok and .data.action_sounds == "action-2,action-3" and (.data.available_sounds | type == "array")' >/dev/null
escaped=$(curl -fsS -X PUT "$URL/api/v1/buttons" -H "$CSRF" -H 'Content-Type: application/json' --data '{"short_press":"say \"hi\"","long_press":"path\\test"}')
printf '%s' "$escaped" | jq -e '.ok and .data.short_press == "say \"hi\"" and .data.long_press == "path\\test"' >/dev/null
curl -fsS "$URL/api/v1/buttons" | jq -e '.ok and .data.short_press == "say \"hi\"" and .data.long_press == "path\\test"' >/dev/null
# Announce API: mock backend returns 501 (not supported), but the endpoint
# must exist and reject empty text with 400.
code=$(curl -sS -o /tmp/le-announce-empty.out -w '%{http_code}' -X POST "$URL/api/v1/audio/announce" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 400 ]
code=$(curl -sS -o /tmp/le-announce-mock.out -w '%{http_code}' -X POST "$URL/api/v1/audio/announce" -H "$CSRF" -H 'Content-Type: application/json' --data '{"text":"Now playing \"Don’t Look Back in Anger\" by Oasis"}')
[ "$code" = 501 ]
code=$(curl -sS -o /tmp/le-announce-stop.out -w '%{http_code}' -X POST "$URL/api/v1/audio/announce/stop" -H "$CSRF" -H 'Content-Type: application/json' --data '{}')
[ "$code" = 501 ]
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"tts_voice":"northern-male"}' | grep -q '"tts_voice":"northern-male"'
# Music volume leveling: experimental, off by default, switchable, boolean-only.
curl -fsS "$URL/api/v1/audio" | grep -q '"volume_leveling":false'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"volume_leveling":true}' | grep -q '"volume_leveling":true'
curl -fsS "$URL/api/v1/audio" | grep -q '"volume_leveling":true'
code=$(curl -sS -o /tmp/le-leveling-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"volume_leveling":"on"}')
[ "$code" = 400 ] || { echo "volume_leveling accepted a non-boolean ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"volume_leveling":false}' | grep -q '"volume_leveling":false'
# Separate reply volume (#409): follows the master until set, own level, back to following, validated.
curl -fsS "$URL/api/v1/audio" | grep -q '"reply_volume_custom":false'
master=$(curl -fsS "$URL/api/v1/audio" | sed -n 's/.*"data":{"volume":\([0-9]*\).*/\1/p')
curl -fsS "$URL/api/v1/audio" | grep -q "\"reply_volume\":$master,"
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"reply_volume":35}' | grep -q '"reply_volume":35,"reply_volume_custom":true'
curl -fsS "$URL/api/v1/audio" | grep -q "\"data\":{\"volume\":$master,"
# A bad reply level is rejected before any other field in the same request is applied.
for bad in '{"reply_volume":101}' '{"reply_volume":-1}' '{"reply_volume":"loud"}' '{"reply_volume":35.5}' '{"reply_volume":4294967346}' '{"reply_volume_custom":true}' '{"reply_volume_custom":"no"}' '{"volume":7,"reply_volume":101}' '{"volume":7,"reply_volume_custom":"no"}'; do
  code=$(curl -sS -o /tmp/le-reply-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
  [ "$code" = 400 ] || { echo "reply volume accepted $bad ($code)" >&2; exit 1; }
done
curl -fsS "$URL/api/v1/audio" | grep -q '"reply_volume":35,"reply_volume_custom":true'
curl -fsS "$URL/api/v1/audio" | grep -q "\"data\":{\"volume\":$master,"
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"reply_volume_custom":false}' | grep -q "\"reply_volume\":$master,\"reply_volume_custom\":false"
# Media duck level: engine default until set, own percent, back to default, validated.
curl -fsS "$URL/api/v1/audio" | grep -q '"duck_percent_custom":false'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"duck_percent":5}' | grep -q '"duck_percent":5,"duck_percent_custom":true'
# A bad duck level is rejected before any other field in the same request is applied.
for bad in '{"duck_percent":101}' '{"duck_percent":-1}' '{"duck_percent":"low"}' '{"duck_percent":5.5}' '{"duck_percent_custom":true}' '{"duck_percent_custom":"no"}' '{"volume":7,"duck_percent":101}'; do
  code=$(curl -sS -o /tmp/le-duck-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data "$bad")
  [ "$code" = 400 ] || { echo "duck percent accepted $bad ($code)" >&2; exit 1; }
done
curl -fsS "$URL/api/v1/audio" | grep -q '"duck_percent":5,"duck_percent_custom":true'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"duck_percent_custom":false}' | grep -q '"duck_percent_custom":false'
code=$(curl -sS -o /tmp/le-voice-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"tts_voice":"not-a-voice"}')
[ "$code" = 400 ]
# #63: /audio reports the engine that actually speaks. The local picker only
# applies to the on-device engine; over Wyoming or Home Assistant a voice change
# there would be a silent no-op, so it is refused and nothing is written.
curl -fsS "$URL/api/v1/audio" | jq -e '.data.tts_engine == "sherpa" and .data.tts_voice_settings == "audio" and .data.tts_voice == "northern-male" and (.data.tts_voices | length == 2)' >/dev/null
code=$(curl -sS -o /tmp/le-voice-long.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"tts_voice":"a-voice-id-that-is-far-longer-than-the-limit"}')
[ "$code" = 400 ]
voice_local_only=$(curl -fsS "$URL/api/v1/privacy" | jq -r '.data.local_only')
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data '{"local_only":false}' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"mode":"custom","stt_wyoming_uri":"tcp://127.0.0.1:10300","stt_model":"whisper-small","tts_wyoming_uri":"tcp://127.0.0.1:10200","tts_voice":"en_US-hfc_female-medium"}' >/dev/null
curl -fsS "$URL/api/v1/audio" | jq -e '.data.tts_engine == "wyoming" and .data.tts_voice_settings == "voice-pipeline" and .data.tts_voice == "en_US-hfc_female-medium" and .data.tts_voices == [{"id":"en_US-hfc_female-medium","name":"en_US-hfc_female-medium"}]' >/dev/null
code=$(curl -sS -o /tmp/le-voice-wyoming.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"tts_voice":"southern-female"}')
[ "$code" = 409 ]
jq -e '.ok == false and (.error.message | test("Integrations"))' /tmp/le-voice-wyoming.out >/dev/null
# Other /audio fields in the same body are not applied either when the voice is refused.
code=$(curl -sS -o /tmp/le-voice-wyoming2.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"volume":11,"tts_voice":"southern-female"}')
[ "$code" = 409 ]
curl -fsS "$URL/api/v1/audio" | jq -e '.data.volume != 11' >/dev/null
curl -fsS -X PUT "$URL/api/v1/voice-pipeline" -H "$CSRF" -H 'Content-Type: application/json' --data '{"mode":"local"}' >/dev/null
curl -fsS "$URL/api/v1/audio" | jq -e '.data.tts_engine == "sherpa" and .data.tts_voice == "northern-male"' >/dev/null
curl -fsS -X PUT "$URL/api/v1/privacy" -H "$CSRF" -H 'Content-Type: application/json' --data "{\"local_only\":$voice_local_only}" >/dev/null
# Microphone mixing: beamformer by default, persisted choice, unknown mode rejected.
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_mix":"beamformer"'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"average"}' | grep -q '"microphone_mix":"average"'
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_mix":"average"'
code=$(curl -sS -o /tmp/le-mix-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"echo"}')
[ "$code" = 400 ] || { echo "microphone_mix accepted an unknown mode ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"beamformer"}' | grep -q '"microphone_mix":"beamformer"'
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_lane":-1'
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"single","microphone_lane":3}' | grep -q '"microphone_lane":3'
curl -fsS "$URL/api/v1/audio" | grep -q '"microphone_lane":3'
code=$(curl -sS -o /tmp/le-lane-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_lane":7}')
[ "$code" = 400 ] || { echo "microphone_lane accepted an out-of-range lane ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/audio" -H "$CSRF" -H 'Content-Type: application/json' --data '{"microphone_mix":"beamformer","microphone_lane":-1}' | grep -q '"microphone_lane":-1'
# Wake near-miss clips (issue #407): off by default, bounded, deletable, and
# stored owner-only. The suite points the daemon at a private directory.
voice_dir="${LIBREECHO_VOICE_CLIP_DIR:?voice clip directory is not set}"
rm -rf "$voice_dir"
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.ok and .data.near_miss_enabled == false and .data.count == 0 and (.data.clips | length == 0) and .data.limits.max_count == 32' >/dev/null
code=$(curl -sS -o /tmp/le-clip-invalid.out -w '%{http_code}' -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"near_miss_enabled":"yes"}')
[ "$code" = 400 ] || { echo "voice clips accepted a non-boolean ($code)" >&2; exit 1; }
code=$(curl -sS -o /tmp/le-clip-nocsrf.out -w '%{http_code}' -X PUT "$URL/api/v1/voice/clips" -H 'Content-Type: application/json' --data '{"near_miss_enabled":true}')
[ "$code" = 403 ] || { echo "voice clips accepted a write without CSRF ($code)" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"near_miss_enabled":true}' | jq -e '.data.near_miss_enabled == true' >/dev/null
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.near_miss_enabled == true' >/dev/null
# Stand in for the device writer: one valid 1280-sample WAV at mode 0600.
python3 - "$voice_dir" <<'PY'
import os, struct, sys
d = sys.argv[1]
os.makedirs(d, mode=0o700, exist_ok=True)
pcm = b'\x01\x00' * 1280
header = b'RIFF' + struct.pack('<I', 36 + len(pcm)) + b'WAVEfmt ' + struct.pack('<IHHIIHH', 16, 1, 1, 16000, 32000, 2, 16) + b'data' + struct.pack('<I', len(pcm))
for name in ('near-1700000000-0001', 'near-1700000001-0002'):
    fd = os.open(os.path.join(d, name + '.wav'), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    os.write(fd, header + pcm)
    os.close(fd)
PY
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.count == 2 and .data.clips[0].id == "near-1700000001-0002" and .data.clips[1].kind == "near" and .data.clips[0].bytes == 2604' >/dev/null
curl -fsS -D /tmp/le-clip-headers.out -o /tmp/le-clip.wav "$URL/api/v1/voice/clips/near-1700000000-0001"
grep -qi '^content-type: audio/wav' /tmp/le-clip-headers.out
[ "$(wc -c </tmp/le-clip.wav | tr -d ' ')" = 2604 ] || { echo "voice clip download size mismatch" >&2; exit 1; }
[ "$(head -c 4 /tmp/le-clip.wav)" = RIFF ] || { echo "voice clip download is not a WAV" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' "$URL/api/v1/voice/clips/near-1700000009-0009")
[ "$code" = 404 ] || { echo "missing voice clip did not return 404 ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' "$URL/api/v1/voice/clips/..%2Fsettings")
[ "$code" = 404 ] || { echo "traversal-shaped voice clip id did not return 404 ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X DELETE "$URL/api/v1/voice/clips/near-1700000000-0001" -H "$CSRF")
[ "$code" = 200 ] || { echo "voice clip delete failed ($code)" >&2; exit 1; }
code=$(curl -sS -o /dev/null -w '%{http_code}' -X DELETE "$URL/api/v1/voice/clips/near-1700000000-0001" -H "$CSRF")
[ "$code" = 404 ] || { echo "second voice clip delete did not return 404 ($code)" >&2; exit 1; }
curl -fsS -X POST "$URL/api/v1/voice/clips/clear" -H "$CSRF" | jq -e '.data.removed == 1' >/dev/null
curl -fsS "$URL/api/v1/voice/clips" | jq -e '.data.count == 0' >/dev/null
[ "$(stat -c %a "$voice_dir/settings")" = 600 ] || { echo "voice clip settings are not mode 0600" >&2; exit 1; }
curl -fsS -X PUT "$URL/api/v1/voice/clips" -H "$CSRF" -H 'Content-Type: application/json' --data '{"near_miss_enabled":false}' | jq -e '.data.near_miss_enabled == false' >/dev/null
echo 'api: ok'
