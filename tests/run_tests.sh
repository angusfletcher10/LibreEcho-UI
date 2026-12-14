#!/bin/sh
set -eu
# Tempfile-based children inherit a private directory, never a host /tmp path.
mkdir -p "${TMPDIR:-$PWD/build}"
# Keep the parent short for nested Unix socket paths in service fixtures.
SUITE_TMP=$(mktemp -d "${TMPDIR:-$PWD/build}/XXXXXX")
TMPDIR=$SUITE_TMP
export TMPDIR
cleanup(){
    for child in "${pid:-0}" "${agent_pid:-0}"; do
        if [ "$child" -gt 1 ]; then kill "$child" 2>/dev/null || true; wait "$child" 2>/dev/null || true; fi
    done
    rm -rf "$SUITE_TMP"
}
trap cleanup EXIT INT TERM
PORT=${LIBREECHO_TEST_PORT:-18082}
URL="http://127.0.0.1:$PORT"
CFG=./build/test-suite-config.json
rm -f "$CFG" "$CFG.bak" "$CFG.tmp" "$CFG.setup-complete"
# Radio stations are stored beside the configuration; a previous run leaves
# them behind and test_api.sh expects none.
rm -f ./build/radio-stations.json ./build/radio-stations.json.bak ./build/radio-stations.json.tmp
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Isrc tests/test_unit.c src/json.c src/config_store.c -o build/test-unit
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_news.c src/news.c src/json.c -o build/test-news
./build/test-news
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_wifi_motion.c src/wifi_motion.c -o build/test-wifi-motion
./build/test-wifi-motion
./build/test-unit
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_json_text.c src/json.c -o build/test-json-text
./build/test-json-text
# #522: the self-signed HTTPS pair must survive restarts; links the real src/tls.c.
if [ -n "${ESPHOMED_TEST_TLS_PREFIX:-}" ]; then
    TP=$ESPHOMED_TEST_TLS_PREFIX
    cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Werror -Isrc -I"$TP/include" tests/test_tls_self_signed.c src/tls.c \
        "$TP/lib/libmbedtls.a" "$TP/lib/libmbedx509.a" "$TP/lib/libmbedcrypto.a" -o build/test-tls-self-signed
    ./build/test-tls-self-signed
else
    echo "SKIP test-tls-self-signed: set ESPHOMED_TEST_TLS_PREFIX to a staged mbedTLS 3.6.7 prefix"
fi
make build/test-update-identity
./build/test-update-identity
python3 tests/test_github_link_contract.py
python3 tests/test_acoustic_events_placeholder.py
python3 tests/test_acoustic_events_review_contract.py
python3 tests/test_about_supported_devices.py
python3 tests/test_setup_wifi_ui_contract.py
sh tests/test_active_device_ping.sh
sh tests/test_timezone_setup.sh
sh tests/test_pycache_untracked.sh
python3 tests/test_pr244_review_contract.py
python3 tests/test_pr245_review_contract.py
make build/test-network-health build/test-adapter-client-events build/test-gateway-probe build/test-networkd-health build/test-networkd-health-lidar build/test-networkd-scan-security build/test-networkd-ap-scan build/test-nl80211-scan-transport build/test-bt-mgmt-events build/test-bt-agt build/test-bt-gadget build/test-bt-spp-liveness build/test-bt-wall-clock build/test-bt-pairing-events build/test-factory-reset
./build/test-networkd-scan-security
./build/test-networkd-ap-scan
./build/test-nl80211-scan-transport
./build/test-network-health
./build/test-adapter-client-events
./build/test-gateway-probe
./build/test-factory-reset
make build/test-factory-reset-linux
./build/test-factory-reset-linux
make build/test-reboot-bootloader-request
./build/test-reboot-bootloader-request
sh tests/test_factory_reset_bluetooth_contract.sh
sh tests/test_factory_reset_quiesce_contract.sh
sh tests/test_factory_reset_api.sh
sh tests/test_backup_roundtrip.sh
sh tests/test_persistent_state_backup_contract.sh
make build/test-backend-linux-wifi-emission
make build/test-auth-sessions
./build/test-auth-sessions
make build/test-auth-transport
./build/test-auth-transport
make build/test-inherited-fds
./build/test-inherited-fds
make build/test-update-upload-cleanup
./build/test-update-upload-cleanup
make build/test-http-worker-registry
./build/test-http-worker-registry
python3 tests/test_http_worker_registry_contract.py
python3 tests/test_pr141_review_contract.py
python3 tests/test_https_trust_contract.py
sh tests/test_pr137_review_contract.sh
sh tests/test_pr139_review_contract.sh
make build/test-backend-linux-wifi-emission build/test-thermal-zone-selection build/test-light-sensor
./build/test-backend-linux-wifi-emission
./build/test-thermal-zone-selection
./build/test-light-sensor
./build/test-bt-mgmt-events
./build/test-bt-agt
./build/test-bt-gadget
./build/test-bt-spp-liveness
./build/test-bt-wall-clock
./build/test-bt-pairing-events
python3 tests/test_networkd_health_integration.py
python3 tests/test_backend_linux_wifi_contract.py
sh tests/test_network_liveness_contract.sh
sh tests/test_init_service_control.sh
sh tests/test_init_process_finding.sh
sh tests/test_watchdog_stop_recovery_contract.sh
sh tests/test_bluetooth_pairing_contract.sh
sh tests/test_bluetooth_pairing_code_ui.sh
sh tests/test_bluetooth_io_capability_contract.sh
sh tests/test_bluetooth_profile_contract.sh
sh tests/test_bluetooth_profile_service_contract.sh
sh tests/test_bluetooth_device_metadata_contract.sh
sh tests/test_bluetooth_cache_bust_contract.sh
sh tests/test_bluetooth_mgmt_observability_contract.sh
sh tests/test_bluetooth_enable_persistence.sh
# Compiles btd.c into the test so the real status writer and discovery
# bookkeeping run. No -Werror here: the daemon source carries two
# platform-dependent warnings this test must not silence for the main build.
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic \
    -Isrc -Isrc/adapter tests/test_bluetooth_status_capacity.c \
    src/adapter/bt_mgmt_events.c src/adapter/bt_pairing_events.c \
    src/adapter/bt_adv_proxy.c src/adapter/bt_gadget.c src/adapter/bt_agt.c \
    src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -o build/test-bluetooth-status-capacity
./build/test-bluetooth-status-capacity
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic \
    -Isrc -Isrc/adapter tests/test_bluetooth_bond_persistence.c \
    src/adapter/bt_mgmt_events.c src/adapter/bt_pairing_events.c \
    src/adapter/bt_adv_proxy.c src/adapter/bt_gadget.c src/adapter/bt_agt.c \
    src/adapter/adapter_server.c src/log.c \
    -o build/test-bluetooth-bond-persistence
./build/test-bluetooth-bond-persistence
make build/test-bt-adv-proxy
./build/test-bt-adv-proxy
make build/test-esphome-ble-proxy
./build/test-esphome-ble-proxy
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_bluetooth_discoverable_order.c \
    src/adapter/bt_mgmt_events.c src/adapter/bt_pairing_events.c \
    src/adapter/bt_adv_proxy.c src/adapter/bt_gadget.c src/adapter/bt_agt.c \
    src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -o build/test-bluetooth-discoverable-order
./build/test-bluetooth-discoverable-order
make build/test-sdp-wire-format
./build/test-sdp-wire-format
make build/test-avdtp-wire-format
./build/test-avdtp-wire-format
make build/test-bt-a2dp-source
./build/test-bt-a2dp-source
make build/test-avrcp-wire-format
./build/test-avrcp-wire-format
sh tests/test_network_scan_contract.sh
sh tests/test_setup_account_first.sh
make build/test-setup-workers
./build/test-setup-workers
sh tests/test_setup_optional_adapters.sh
sh tests/test_login_brand_contract.sh
grep -q '"SAVE_CONFIG\\n"' src/adapter/networkd.c
sh tests/test_led_pattern_ownership.sh
make build/libreecho-ledd build/libreecho-buttond
python3 tests/test_buttond_led_restart.py
make build/test-action-sample build/test-dnd-audio build/test-cue-rate-limit build/test-audiod-review build/test-led-night-review build/test-button-settings build/test-alarm-time-consistency build/test-buttond-privacy build/test-buttond-events build/test-buttond-actions build/test-buttond-timing build/test-buttond-gesture build/test-watchdog-policy
./build/test-action-sample
# Owner event sounds (#410): WAV conversion/store and audiod playback.
make build/test-sound-store build/test-event-sound
./build/test-sound-store
./build/test-event-sound
./build/test-dnd-audio
./build/test-cue-rate-limit
./build/test-audiod-review
make build/test-audiod-lidar
./build/test-audiod-lidar
./build/test-led-night-review
./build/test-button-settings
./build/test-alarm-time-consistency
./build/test-buttond-privacy
./build/test-buttond-events
./build/test-buttond-actions
./build/test-buttond-timing
./build/test-buttond-gesture
make build/test-wake-led-profile
./build/test-wake-led-profile
make build/test-listening-ring
./build/test-listening-ring
sh tests/test_voice_listening_led_profile.sh
sh tests/test_startup_animation.sh
python3 tests/test_web_startup_readiness.py
./build/test-watchdog-policy
make build/libreecho-watchdogd
sh tests/test_watchdogd_recovery.sh
sh tests/test_watchdog_voice_mode.sh
make build/libreecho-waked
WAKED_REQUIRED=1 python3 tests/test_waked_subscriber_slots.py
WAKED_REQUIRED=1 python3 tests/test_waked_listen.py
WAKED_REQUIRED=1 python3 tests/test_waked_clap.py
WAKED_REQUIRED=1 python3 tests/test_waked_smoke_alarm.py
WAKED_REQUIRED=1 python3 tests/test_waked_nearest_answers.py
sh tests/test_watchdogd_shutdown_contract.sh
python3 tests/test_watchdog_service_table.py
make build/libreecho-timerd build/libreecho-watchdogd
python3 tests/test_watchdog_timer_recovery.py
python3 tests/test_install_completeness.py
python3 tests/test_watchdog_build_contract.py
python3 tests/test_target_build_switch.py
make build/test-wake-decode
./build/test-wake-decode
make build/test-wake-mel
./build/test-wake-mel
make build/test-wake-classifier
./build/test-wake-classifier
make build/test-wake-model
./build/test-wake-model
make build/test-voice-clip-store
./build/test-voice-clip-store
make build/test-config-import-radio build/test-config-import-radio-lidar build/test-lidar-hub-api
./build/test-config-import-radio
./build/test-config-import-radio-lidar
./build/test-lidar-hub-api
make build/test-wake-health build/test-wake-health-api
./build/test-wake-health
./build/test-wake-health-api
sh tests/test_buttond_contract.sh
sh tests/test_input_capability_state_contract.sh
sh tests/test_bluetooth_startup_readiness_contract.sh
sh tests/test_bluetooth_startup_optionality_contract.sh
sh tests/test_bluetooth_decoder_state_contract.sh
make build/test-wake-led
make build/test-clap-detector
./build/test-clap-detector
make build/test-smoke-alarm-detector
./build/test-smoke-alarm-detector
sh tests/test_microphone_fanout_contract.sh
sh tests/test_audio_retention_contract.sh
python3 tests/test_baby_monitor_stream_contract.py
python3 tests/test_startup_state_contract.py
node tests/test_sidebar_status_startup.js
python3 tests/test_wake_word_ui_contract.py
make test-wake-runtime-dual
cc -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wpedantic \
  -Werror -Isrc \
  tests/test_config_wake.c src/config_store.c src/json.c -o build/test-config-wake
./build/test-config-wake
python3 tests/test_wake_choice.py
node tests/test_wifi_security_interaction.js
sh tests/test_local_llm_ui_contract.sh
python3 tests/test_home_location_panel_contract.py
python3 tests/test_weather_provider_contract.py
python3 tools/test_virtual_echo.py
python3 tests/test_now_playing_ui_contract.py
make build/test-noise-playback
./build/test-noise-playback
node tests/test_noise_now_playing.js
python3 tests/test_config_persist_contract.py
python3 tests/test_web_ui_behaviour_contract.py
node tests/test_reboot_reconnect.js
node tests/test_kernel_log_ui.js
node tests/test_sendspin_ui.js
node tests/test_led_brightness_gate.js
sh tests/test_update_size_contract.sh
node tests/test_timers_ui.js
node tests/test_own_sounds_ui.js
node tests/test_frontend_state_ui.js
node tests/test_smart_home_hub_ui.js shared
node tests/test_smart_home_hub_ui.js lidar
node tests/test_update_identity_ui.js
node tests/test_device_name_ui.js
node tests/test_timezone_ui.js
node tests/test_baby_monitor_ui.js
node tests/test_peer_pairing_ui.js
node tests/test_voice_assistant_ha_mode_ui.js
node tests/test_privacy_disclosure_ui.js
node tests/test_privacy_future_reporting_ui.js
node tests/test_assistant_clock_format_ui.js
node tests/test_assistant_pipeline_wait_ui.js
node tests/test_stop_without_wake_ui.js
node tests/test_chatgpt_auth_gate_ui.js
node tests/test_home_location_lookup_ui.js
node tests/test_mute_lamp_ui.js
node tests/test_reply_volume_ui.js
node tests/test_eq_ui.js
node tests/test_noise_suppression_ui.js
node tests/test_doa_ui.js
python3 tests/test_issue_34.py
python3 tests/test_issue_94.py
python3 tests/voice-e2e/test_audio_quality.py
sh tests/test_device_identity.sh
# The CPU online-mask fixture requires a Linux sysfs-shaped runtime and is run
# separately; keep the aggregate suite deterministic across CI runners.
# sh tests/test_cpu_online_mask.sh
python3 tests/test_public_source_safety.py
python3 tests/test_diagnostic_export_contract.py
python3 tests/test_feature_provenance_contract.py
node tests/test_provenance_ui.js
make build/test-authority-provenance
./build/test-authority-provenance
# Real signed cross-repository integration runs in provenance-integration.yml
# with its exact Platform checkout; it is distinct from the mock C reader test.
make build/test-feature-provenance
./build/test-feature-provenance
make build/test-boot-control
./build/test-boot-control
make build/test-diagnostic-export
./build/test-diagnostic-export
make build/libreecho-web
python3 tests/test_feature_provenance_http.py
sh tests/test_source_provenance.sh
sh tests/test_ota_channel_contract.sh
sh tests/test_update_failure_contract.sh
sh tests/test_update_upload_reason_messages.sh
sh tests/test_update_identity_contract.sh
sh tests/test_stt_listening_config_contract.sh
sh tests/test_pr95_followups_contract.sh
sh tests/test_setup_connectivity_contract.sh
sh tests/test_voice_pipeline_restart_contract.sh
sh tests/test_service_env_isolation_contract.sh
make build/test-service-cancel-linux
./build/test-service-cancel-linux
make build/test-service-env-isolation
./build/test-service-env-isolation
make build/test-voice-pipeline-env-isolation
./build/test-voice-pipeline-env-isolation
python3 tests/test_voice_latency_bench.py
make build/test-voice-pipeline-restart
./build/test-voice-pipeline-restart
make build/test-config-import-linux
./build/test-config-import-linux
make build/test-home-assistant-discovery
./build/test-home-assistant-discovery
sh tests/test_wake_led.sh
sh tests/test_led_visualizer.sh
make build/libreecho-radiod
make build/test-radiod-json
./build/test-radiod-json
make build/test-radiod-mp3-frames
./build/test-radiod-mp3-frames
# 0.14 feature batch: LED output/music core, sleep/nursery audio, private voice
# history, recovery AP lifecycle, and the optional pinned Opus decoder. The
# Opus arm needs a complete static prefix; tests/test_feature_batch_build.sh
# stages one from the host static development packages when OPUS_PREFIX is not
# supplied.
sh tests/test_led_core.sh
sh tests/test_led_no_timer_fx.sh
sh tests/run_sleep_audio_tests.sh
sh tests/voice_history_harness.sh
make build/libreecho-agentd build/libreecho-networkd
make build/test_network_recovery build/test-networkd-recovery
./build/test_network_recovery
python3 tests/test_network_recovery_lifecycle.py
python3 tests/test_history_worker_responsiveness.py
sh tests/run_recovery_backend_integration.sh
sh tests/test_feature_batch_api.sh
sh tests/test_feature_batch_noise_heartbeat.sh
node tests/test_feature_batch_ui.js
node tests/test_theme_ui.js
node tests/test_i18n_ui.js
sh tests/test_feature_batch_build.sh
sh tests/test_radio_icy_metadata.sh
HELIX_OBJS="build/helix-aac/aacdec.o build/helix-aac/aactabs.o build/helix-aac/bitstream.o build/helix-aac/buffers.o build/helix-aac/dct4.o build/helix-aac/decelmnt.o build/helix-aac/dequant.o build/helix-aac/fft.o build/helix-aac/filefmt.o build/helix-aac/huffmanaac.o build/helix-aac/hufftabs.o build/helix-aac/imdct.o build/helix-aac/noiseless.o build/helix-aac/pns.o build/helix-aac/sbr.o build/helix-aac/sbrfft.o build/helix-aac/sbrfreq.o build/helix-aac/sbrhfadj.o build/helix-aac/sbrhfgen.o build/helix-aac/sbrhuff.o build/helix-aac/sbrimdct.o build/helix-aac/sbrmath.o build/helix-aac/sbrqmf.o build/helix-aac/sbrside.o build/helix-aac/sbrtabs.o build/helix-aac/stproc.o build/helix-aac/tns.o build/helix-aac/trigtabs.o"
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_radio_ts.c src/adapter/radio_ts.c \
    -o build/test-radio-ts
./build/test-radio-ts
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_radio_hls.c src/adapter/radio_hls.c \
    -o build/test-radio-hls
./build/test-radio-hls
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -DARDUINO -Ithird-party/helix-aac/shim -Ithird-party/helix-aac \
    -Isrc -Isrc/adapter tests/test_radio_aac.c src/adapter/radio_aac.c \
    $HELIX_OBJS -lm -o build/test-radio-aac
./build/test-radio-aac
sh tests/test_radio_hls_stream.sh
sh tests/test_airplay_led_bridge.sh
sh tests/test_home_assistant_discovery.sh
sh tests/test_airplay_setup_persistence.sh
sh tests/test_airplay_mount_failure.sh
python3 tests/test_airplay_premounted_runtime.py
python3 tests/test_airplayd_accept_backlog.py
python3 tests/test_sendspin_service.py
sh tests/test_sendspin_api.sh
python3 tests/test_wyoming_discovery_port.py
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_airplay_metadata.c \
    src/adapter/mdns_client.c src/adapter/mdns_lease.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -lm -o build/test-airplay-metadata
./build/test-airplay-metadata
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_airplay_nqptp_ready.c \
    src/adapter/mdns_client.c src/adapter/mdns_lease.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -lm -o build/test-airplay-nqptp-ready
./build/test-airplay-nqptp-ready
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_airplay_led_bridge_refresh.c \
    src/adapter/mdns_client.c src/adapter/mdns_lease.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -lm -o build/test-airplay-led-bridge-refresh
./build/test-airplay-led-bridge-refresh
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_airplay_mdns_restart.c \
    src/adapter/mdns_client.c src/adapter/mdns_lease.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -lm -o build/test-airplay-mdns-restart
./build/test-airplay-mdns-restart
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_micd.c src/adapter/mic_array_render.c \
    src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -lm -o build/test-micd
./build/test-micd
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_audio_profile.c \
    -o build/test-audio-profile
./build/test-audio-profile
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_audio_profile_lidar.c \
    -o build/test-audio-profile-lidar
./build/test-audio-profile-lidar
# The Lidar path: 8-channel S32 capture, capture_roles lane mapping, the
# separate 48 kHz AEC reference, and the MT8163 passthrough relay.
cc -D_POSIX_C_SOURCE=200809L -DLE_MICD_TARGET -std=c99 -Wall -Wextra \
    -Wpedantic -Werror -Isrc -Isrc/adapter tests/test_micd_lidar.c \
    src/adapter/targets/lidar/micd.c src/adapter/mic_beamformer.c \
    src/adapter/voice_dsp.c src/adapter/adapter_server.c src/log.c \
    -lm -o build/test-micd-lidar
./build/test-micd-lidar
sh tests/test_waked_init_model.sh
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_voice_dsp.c src/adapter/voice_dsp.c \
    -o build/test-voice-dsp
./build/test-voice-dsp
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_mic_beamformer.c \
    src/adapter/mic_beamformer.c src/adapter/voice_dsp.c \
    -lm -o build/test-mic-beamformer
./build/test-mic-beamformer
# M_PI is not in C99, and glibc hides it under a strict _POSIX_C_SOURCE, so this
# built only on toolchains whose headers leak it. It failed to compile on glibc
# and took every test after it down with it.
cc -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_radio_resample.c src/adapter/radio_resample.c \
    -lm -o build/test-radio-resample
./build/test-radio-resample
cc -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_bt_media_resample.c src/adapter/radio_resample.c \
    -lm -o build/test-bt-media-resample
./build/test-bt-media-resample
make build/test-voice-aec build/test-voice-reference build/test-voice-aec-guard build/test-spoken-time build/test-timezone
./build/test-voice-aec
# #401: noise suppressor, and the local pipeline's off/on contract.
make build/test-voice-ns build/test-voice-pipeline-noise
./build/test-voice-ns
./build/test-voice-pipeline-noise
./build/test-voice-reference
./build/test-voice-aec-guard
./build/test-spoken-time
./build/test-timezone
make build/test-voice-stream build/test-sttd build/test-llm-provider \
    build/test-llm-http build/test-llm-store build/test-agentd
make build/test-voice-reply build/test-voice-playback
make build/test-voice-pipeline build/test-voice-whisper
make build/test-voice-listening-feedback
./build/test-voice-stream
./build/test-sttd
./build/test-llm-provider
./build/test-llm-http
./build/test-llm-store
./build/test-agentd
# The voice-history clear/generation race: a clear during in-flight
# recognition must not let the cleared transcript or failure reappear.
make build/test-agentd-voice-history-race
./build/test-agentd-voice-history-race
./build/test-voice-reply
./build/test-voice-playback
# The silent-wake feedback regressions exist in the test-voice-listening-feedback
# recipe, but the aggregate suite must actually execute them; a build-only line
# let `make test` pass even when the Home Assistant path chirped again.
./build/test-voice-listening-feedback
python3 tests/test_voice_listening_callers.py
make build/test-stop-intent
./build/test-stop-intent
python3 tests/test_stop_intent_integration.py
./build/test-voice-whisper
./build/test-voice-pipeline
# Stop without the wake word (#405): the wake-free stop window in the pipeline,
# then the real agent acting on it (timer, reply, chatter, remote STT guard).
make build/test-voice-pipeline-stop-window build/mock-llm-curl
./build/test-voice-pipeline-stop-window
python3 tests/test_stop_without_wake.py
make test-mdns
make test-peer-auth
make test-wake-arbiter
make test-peer-group
make test-peer-settings
make test-peer-announce
# Guard the nested-make provenance contract before the ESPHome section: its
# strict radio-controls build is the first -Werror consumer of the augmented
# CPPFLAGS, so a snapshot mismatch surfaces there. This reproduces the
# parent+child make snapshot change in isolation and fails fast and clearly.
python3 tests/test_ci_nested_make_provenance.py
make test-esphome
python3 tests/test_esphome_shipping.py
python3 tests/test_ha_esphome_wiring.py
python3 tests/test_ci_runtime_environment.py
make test-wyoming-protocol
python3 tests/test_wyoming_engines.py
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_ttsd.c \
    src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
    -o build/test-ttsd
./build/test-ttsd
sh tests/test_timed.sh
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror \
    -Isrc -Isrc/adapter tests/test_timed_epoch.c src/log.c \
    -o build/test-timed-epoch
./build/test-timed-epoch
# GPT-Live: preroll ring indexing, the session state machine driven by the mock
# transport, the delegation allow-list, and the whole daemon end-to-end against
# a stand-in waked.
make test-lived
sh tests/test_timed_timeout.sh
make build/libreecho-web
# Owns its own port and private sound directory.
sh tests/test_event_sounds_api.sh
# Device list (#413): browse and advertisement through the real daemon, own ports.
python3 tests/test_network_peers.py
python3 tests/test_peer_pairing.py
python3 tests/test_peer_group.py
python3 tests/test_peer_settings.py
python3 tests/test_peer_announce.py
sh tests/test_setup_first_run.sh
# First-boot provisioning drives the real daemon over loopback with the mock
# backend and owns its own ports, so it runs outside the shared server above.
python3 tests/test_provision_first_boot.py
AGENT_SOCKET="$PWD/build/test-agent.sock"
# Set the parent environment so the web daemon uses this fixture too, rather
# than the production socket or an inherited socket from another test run.
LIBREECHO_AGENT_SOCKET="$AGENT_SOCKET"
export LIBREECHO_AGENT_SOCKET
python3 tests/mock_agent_history.py "$AGENT_SOCKET" >./build/test-agent.log 2>&1 &
agent_pid=$!
i=0
while [ ! -S "$AGENT_SOCKET" ]; do i=$((i+1)); [ "$i" -lt 30 ] || { cat ./build/test-agent.log; exit 1; }; sleep 0.1; done
make build/test-timer-intent
./build/test-timer-intent
make build/test-timer-schedule
./build/test-timer-schedule
make build/test-timer-json
./build/test-timer-json
make build/test-backend-linux-timers
./build/test-backend-linux-timers
make build/test-backend-linux-simulate
./build/test-backend-linux-simulate
make build/test-backend-mock-timers
./build/test-backend-mock-timers
make build/test-timer-persistence build/libreecho-audiod build/libreecho-timerd
./build/test-timer-persistence
sh tests/test_timerd.sh
sh tests/test_timerd_event_sound.sh
make build/libreecho-agentd
sh tests/test_agentd_startup_readiness_contract.sh
sh tests/test_agentd_init_lifecycle_lock.sh
NO_SETSID=1 sh tests/test_agentd_init_lifecycle_lock.sh
sh tests/test_agentd_timers.sh
# Wake clips are kept under a suite-private directory, never /data.
LIBREECHO_VOICE_CLIP_DIR="$SUITE_TMP/voice-clips"
export LIBREECHO_VOICE_CLIP_DIR
./build/libreecho-web --backend mock --config "$CFG" --mock-config ./config/mock-state.json --web-root ./web --listen "127.0.0.1:$PORT" --seed 42 --dev-controls >./build/test-server.log 2>&1 &
pid=$!
i=0
while ! curl -fsS "$URL/api/v1/status" >/dev/null 2>&1; do i=$((i+1)); [ "$i" -lt 30 ] || { cat ./build/test-server.log; exit 1; }; sleep 0.1; done
# Timer HTTP cases require this ready, isolated mock server.
LIBREECHO_TEST_URL="$URL" sh tests/test_timers_api.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_api.sh
LIBREECHO_TEST_URL="$URL" LIBREECHO_TEST_CONFIG="$CFG" sh tests/test_timezone_api.sh
sh tests/test_ntp_api.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_https_trust_api.sh
sh tests/test_https_pem_api.sh
python3 tests/test_voice_clips_contract.py
LIBREECHO_TEST_URL="$URL" sh tests/test_kernel_log_stream.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_auth_navigation.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_diagnostics_export.sh
LIBREECHO_TEST_URL="$URL" LIBREECHO_TEST_CONFIG="$CFG" sh tests/test_config.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_owner_eq_api.sh
LIBREECHO_TEST_URL="$URL" LIBREECHO_TEST_CONFIG="$CFG" sh tests/test_voice_pipeline_ha_transitions.sh
# Starts its own isolated mock server with the readiness overrides, so it does
# not depend on the shared server above.
sh tests/test_voice_pipeline_ha_readiness.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_mock_behaviour.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_bluetooth_scan_contract.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_usb_role_contract.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_limits.sh
make build/test-http-client-state
LIBREECHO_TEST_URL="$URL" ./build/test-http-client-state
# Uses its own padded static fixture and isolated mock server.
sh tests/test_http_send_deadline.sh
LIBREECHO_TEST_URL="$URL" sh tests/test_playback_transport_contract.sh
sh tests/test_memory.sh "$pid"
kill "$pid"
wait "$pid" 2>/dev/null || true
pid=0
sh tests/test_timers_linux_validation.sh
./tools/create-user.sh test-user test-password-123 >./build/test-users
chmod 600 ./build/test-users
./build/libreecho-web --backend mock --config "$CFG" --web-root ./web --listen "127.0.0.1:$PORT" --seed 42 --users-file ./build/test-users >./build/test-users.log 2>&1 &
pid=$!
sleep 1
LIBREECHO_TEST_URL="$URL" LIBREECHO_TEST_USERS=./build/test-users sh tests/test_auth.sh
kill "$pid"
wait "$pid" 2>/dev/null || true
pid=0
printf '{}\n' >./build/bootstrap-config.json
rm -f ./build/bootstrap-users ./build/test-bootstrap.log ./build/bootstrap-config.json.setup-complete
./build/libreecho-web --backend mock --config ./build/bootstrap-config.json --web-root ./web --listen "127.0.0.1:$PORT" --seed 42 --users-file ./build/bootstrap-users >./build/test-bootstrap.log 2>&1 &
pid=$!
sleep 1
LIBREECHO_TEST_URL="$URL" sh tests/test_auth_bootstrap.sh
kill "$pid"
sh tests/test_ssh_status.sh
sh tests/test_local_services_api.sh
sh tests/test_news_api.sh
wait "$pid" 2>/dev/null || true
pid=0
pid=0
./build/libreecho-web --backend mock --config "$CFG" --web-root ./web --listen "127.0.0.1:$PORT" --seed 42 >./build/test-restart.log 2>&1 &
pid=$!
sleep 1
curl -fsS "$URL/api/v1/audio" | grep -q '"volume":37'
curl -fsS "$URL/api/v1/device" | grep -q '"hostname":"persistent-echo"'
curl -fsS "$URL/api/v1/home-assistant" | jq -e '.data.url == "http://ha.example.test:8123"' >/dev/null
curl -fsS "$URL/api/v1/led" | jq -e \
    '.data.colour == {"r":12,"g":34,"b":56} and
     .data.brightness == 43 and .data.visualizer_enabled == false' \
    >/dev/null
curl -fsS "$URL/api/v1/buttons" | jq -e \
    '.data.short_press == "Play / pause" and
     .data.long_press == "Reboot device"' >/dev/null
curl -fsS "$URL/api/v1/privacy" | jq -e \
    '.data.local_only == false and .data.log_retention_hours == 168' >/dev/null
curl -fsS "$URL/api/v1/integrations" | jq -e \
    '.data.items[] | select(.id == "home-assistant") | .enabled == true' \
    >/dev/null
curl -fsS "$URL/api/v1/spotify" | jq -e \
    '.ok and .data.installed == true and .data.enabled == true and .data.status == "ready"' \
    >/dev/null
curl -fsS "$URL/api/v1/config" | grep -q '"setup_completed":true'
curl -fsS "$URL/" | grep -q 'LibreEcho Control Centre'
echo 'persistence: ok'
kill "$pid"
wait "$pid" 2>/dev/null || true
pid=0
cat >./build/test-time.status <<'EOF'
state=synchronized
source=ntp
synchronized=1
clock_valid=1
rtc_available=1
rtc_persisted=1
last_sync_epoch=1700000000
config_source=image
servers=time.cloudflare.com,time.nist.gov
EOF
cat >./build/test-vendor-import.status <<'EOF'
state=ready
verification=hash-pinned
source_partition=system_a
source_layout=etc/firmware
force_requested=0
error=none
EOF
mkdir -p ./build/test-vendor-config
rm -f ./build/test-vendor-config/vendor-import-force-next-boot
: >./build/test-wlan0
# Boot-slot diagnostics fixture: the records init writes on a device that has
# failed to confirm its slot.
mkdir -p ./build/test-boot-control-root
cat >./build/test-boot-control-root/boot-health <<'EOF'
schema=1
state=failed
mode=first-boot
running_slot=a
selected_slot=a
pending_slot=-
slot_a_priority=15
slot_a_tries=0
slot_a_success=0
slot_b_priority=14
slot_b_tries=7
slot_b_success=0
boot_count=4
attempt=6
passed=1
last_check=startup-ready-marker-missing
strict_graph=0
epoch=1700000000
EOF
printf '%s\n' 4 >./build/test-boot-control-root/boot-count
# Release-identity fixture: the owner's channel selection must win over the
# packaged image channel, in the updater's own resolution order.
printf 'schema=1\nchannel=dev\nenabled=0\n' >./build/test-boot-control-root/automatic-updates
printf '%s\n' stable >./build/test-packaged-update-channel
cat >./build/test-boot-control-root/boot-history <<'EOF'
epoch=1699999000 boot=3 mode=first-boot running=a selected=a pending=- a=15/1/0 b=14/7/0 prev=pending:none prev_slot=a
epoch=1700000000 boot=4 mode=first-boot running=a selected=a pending=- a=15/0/0 b=14/7/0 prev=failed:startup-ready-marker-missing prev_slot=a
EOF
LIBREECHO_UPDATE_ROOT=./build/test-boot-control-root \
LIBREECHO_PACKAGED_CHANNEL_FILE=./build/test-packaged-update-channel \
LIBREECHO_TIME_STATUS=./build/test-time.status \
LIBREECHO_VENDOR_STATUS_PATH=./build/test-vendor-import.status \
LIBREECHO_VENDOR_FORCE_MARKER=./build/test-vendor-config/vendor-import-force-next-boot \
LIBREECHO_WLAN0_PATH=./build/test-wlan0 \
./build/libreecho-web --backend linux --config "$CFG" --web-root ./web --listen "127.0.0.1:$PORT" >./build/test-linux.log 2>&1 &
pid=$!
# Restoring enabled integrations can outlast one second when their daemons
# are absent on the host. Wait for HTTP readiness, keeping failure bounded.
i=0
while ! curl --max-time 1 -fsS "$URL/api/v1/config" >/dev/null 2>&1; do
    i=$((i + 1))
    if ! kill -0 "$pid" 2>/dev/null || [ "$i" -ge 100 ]; then
        cat ./build/test-linux.log
        exit 1
    fi
    sleep 0.1
done
code=$(curl -sS -o "$TMPDIR/le-linux-audio.out" -w '%{http_code}' "$URL/api/v1/audio")
[ "$code" = 200 ]
jq -e '.ok == true and .data.available == false and .data.unavailable == true' "$TMPDIR/le-linux-audio.out" >/dev/null
code=$(curl -sS -o "$TMPDIR/le-linux-config.out" -w '%{http_code}' "$URL/api/v1/config/export")
[ "$code" = 200 ]
jq -e '.ok == true and .data.partial == true and (.data.unsupported | index("wake_word")) != null' "$TMPDIR/le-linux-config.out" >/dev/null
LIBREECHO_TEST_URL="$URL" sh tests/test_diagnostics_export_linux.sh
curl -fsS "$URL/api/v1/setup" | jq -e \
    '.data.vendor_firmware.state == "ready" and
     .data.vendor_firmware.verification == "hash-pinned" and
     .data.vendor_firmware.source_layout == "etc/firmware" and
     .data.vendor_firmware.force_next_boot == false and
     .data.wake_word == "Alexa" and
     .data.wlan0_registered == true' >/dev/null
mv ./build/test-vendor-import.status ./build/test-vendor-import.status.saved
curl -fsS "$URL/api/v1/setup" | jq -e \
    '.data.vendor_firmware.state == "unavailable" and
     .data.wlan0_registered == true and
     .data.wake_word == "Alexa"' >/dev/null
mv ./build/test-vendor-import.status.saved ./build/test-vendor-import.status
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
curl -fsS -X POST "$URL/api/v1/setup/vendor-import-force-next-boot" \
    -H "$CSRF" -H 'Content-Type: application/json' \
    --data '{"confirm":"force-unverified-owner-local-import"}' | jq -e \
    '.ok and .data.force_next_boot == true and
     .data.verification == "forced-unverified" and
     .data.reboot_required == true' >/dev/null
[ "$(cat ./build/test-vendor-config/vendor-import-force-next-boot)" = \
  "force-unverified-owner-local-import-v1" ]
[ "$(stat -c '%a' ./build/test-vendor-config/vendor-import-force-next-boot)" = 600 ]
curl -fsS "$URL/api/v1/system" | jq -e \
    '.ok and .data.ntp == true and .data.ntp_state == "synchronized" and
     .data.clock_source == "ntp" and .data.rtc_available == true and
     .data.rtc_persisted == true and .data.last_sync_epoch == 1700000000 and
     .data.ntp_servers == "time.cloudflare.com,time.nist.gov"' >/dev/null
echo 'linux unsupported: ok'
kill "$pid"
wait "$pid" 2>/dev/null || true
pid=0
if ./build/libreecho-web --backend mock --listen 0.0.0.0:18084 --web-root ./web >./build/test-insecure-lan.log 2>&1; then
    echo 'unauthenticated LAN bind was not refused' >&2
    exit 1
fi
printf '%s\n' 'test-token-0123456789abcdef' >./build/test-auth-token
chmod 600 ./build/test-auth-token
./build/libreecho-web --backend mock --config "$CFG" --web-root ./web --listen "127.0.0.1:$PORT" --auth-token-file ./build/test-auth-token --allowed-origin http://device.test >./build/test-auth.log 2>&1 &
pid=$!
sleep 1
curl -fsS "$URL/api/v1/config" | grep -q 'bearer-token'
CSRF="X-LibreEcho-CSRF: $(curl -fsS "$URL/api/v1/config" | jq -r '.data.csrf_token')"
code=$(curl -sS -o "$TMPDIR/le-auth.out" -w '%{http_code}' "$URL/api/v1/status")
[ "$code" = 401 ]
curl -fsS "$URL/api/v1/status" -H 'Authorization: Bearer test-token-0123456789abcdef' >/dev/null
code=$(curl -sS -o "$TMPDIR/le-origin.out" -w '%{http_code}' -X PUT "$URL/api/v1/network" -H 'Authorization: Bearer test-token-0123456789abcdef' -H "$CSRF" -H 'Origin: http://evil.test' -H 'Content-Type: application/json' --data '{"hostname":"blocked"}')
[ "$code" = 403 ]
curl -fsS -X PUT "$URL/api/v1/network" -H 'Authorization: Bearer test-token-0123456789abcdef' -H "$CSRF" -H 'Origin: http://device.test' -H 'Content-Type: application/json' --data '{"hostname":"allowed"}' >/dev/null
echo 'authentication and origin: ok'
# Sendspin adapter contract is dependency-free and always runs. The heavy pinned
# SDK build is a separate opt-in lane that fails closed when unprovisioned; it is
# never forced into the default suite.
python3 tests/test_sendspin_adapter_contract.py
if [ "${LIBREECHO_SENDSPIN_SDK:-0}" = "1" ]; then
    : "${SENDSPIN_PLATFORM_DIR:?set SENDSPIN_PLATFORM_DIR for the Sendspin SDK lane}"
    python3 "$SENDSPIN_PLATFORM_DIR/tools/mt8163-arm32/sendspin/test_sdk_build.py" -v
fi
if [ "${LIBREECHO_SENDSPIN_HOST:-0}" = "1" ]; then
    : "${SENDSPIN_PLATFORM_DIR:?set SENDSPIN_PLATFORM_DIR for the host SDK lane}"
    : "${SENDSPIN_ARCHIVE_DIR:?set SENDSPIN_ARCHIVE_DIR for the host SDK lane}"
    make test-sendspin-host
fi
# The C++20 engine-sink client lane is a separate opt-in (needs a C++20 compiler
# and the Platform airplay sources); it is never forced onto the C99-only default.
if [ "${LIBREECHO_SENDPIN_SINK:-0}" = "1" ]; then
    : "${SENDSPIN_PLATFORM_DIR:?set SENDSPIN_PLATFORM_DIR for the Sendspin sink lane}"
    make test-sendspin-sink
fi
echo 'all tests: ok'
