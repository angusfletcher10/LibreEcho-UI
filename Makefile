CC ?= cc
CROSS_COMPILE ?=
PREFIX ?= /usr/local
DESTDIR ?=
CSTD ?= -std=c99
WARN = -Wall -Wextra -Wpedantic
OS_VERSION ?= $(shell tr -d '\r\n' < VERSION)
# Snapshot provenance once per make invocation, not once per object recipe.
# Command-line/environment values supplied by Platform remain authoritative.
ifndef SOURCE_COMMIT
SOURCE_COMMIT := $(shell sh tools/source-provenance.sh --field commit 2>/dev/null || printf unknown)
endif
ifndef SOURCE_DIRTY
SOURCE_DIRTY := $(shell sh tools/source-provenance.sh --field dirty 2>/dev/null || printf unknown)
endif
ifndef SOURCE_DIGEST
SOURCE_DIGEST := $(shell sh tools/source-provenance.sh --field digest 2>/dev/null || printf unknown)
endif
# The snapshot is authoritative for this whole build. Export it so a nested make
# (recursive $(MAKE), release, or the test runner) reuses these exact values.
# Otherwise the nested make recomputes provenance; once the suite has changed
# tracked sources its different -DLE_SOURCE_* macros redefine the inherited ones,
# which -Werror turns into a hard failure (e.g. test-esphome-radio-controls).
export SOURCE_COMMIT SOURCE_DIRTY SOURCE_DIGEST
override CPPFLAGS += -D_POSIX_C_SOURCE=200809L -Isrc/adapter -DLE_TLS_AVAILABLE=$(TLS_AVAILABLE) -DLE_OS_VERSION=\"$(OS_VERSION)\" \
    -DLE_SOURCE_COMMIT=\"$(SOURCE_COMMIT)\" -DLE_SOURCE_DIRTY=\"$(SOURCE_DIRTY)\" \
    -DLE_SOURCE_DIGEST=\"$(SOURCE_DIGEST)\"
CFLAGS ?= -O2
BUILD = build
# The product whose per-target sources are compiled (src/adapter/targets/$(TARGET)).
# TARGET= overrides it; the default product is the legacy Radar Puffin board.
TARGET ?= radar_puffin
TARGET_SOURCE_DIR = src/adapter/targets/$(TARGET)
# A target that implements the radio API provides this source; only then is
# the route compiled into the shared web daemon.
RADIO_API_SOURCE = $(wildcard $(TARGET_SOURCE_DIR)/api_radio.c)
ifneq ($(strip $(RADIO_API_SOURCE)),)
override CPPFLAGS += -DLE_RADIO_API=1
endif
WEB_TARGET = $(BUILD)/libreecho-web
# A target may carry web files of its own (src/adapter/targets/$(TARGET)/web).
# stage-web copies them over the shared web tree, so only that product's image
# serves them; a target without the directory stages the shared tree unchanged.
WEB_STAGE = $(BUILD)/web
WEB_TARGET_DIR = $(TARGET_SOURCE_DIR)/web
# A target source replaces the shared daemon's built-in behaviour, so the
# Makefile defines LE_<DAEMON>_TARGET only when that source is present.  Without
# it the daemon compiles its default path and the object does not change.
AUDIOD_TARGET_SOURCE = $(wildcard $(TARGET_SOURCE_DIR)/audiod.c)
ifneq ($(strip $(AUDIOD_TARGET_SOURCE)),)
override CPPFLAGS += -DLE_AUDIOD_TARGET=1
endif
BTD_TARGET_SOURCE = $(wildcard $(TARGET_SOURCE_DIR)/btd.c)
ifneq ($(strip $(BTD_TARGET_SOURCE)),)
override CPPFLAGS += -DLE_BTD_TARGET=1
endif
LEDD_TARGET_SOURCE = $(wildcard $(TARGET_SOURCE_DIR)/ledd.c)
ifneq ($(strip $(LEDD_TARGET_SOURCE)),)
override CPPFLAGS += -DLE_LEDD_TARGET=1
endif
MICD_TARGET_SOURCE = $(wildcard $(TARGET_SOURCE_DIR)/micd.c)
ifneq ($(strip $(MICD_TARGET_SOURCE)),)
override CPPFLAGS += -DLE_MICD_TARGET=1
endif
NETWORKD_TARGET_SOURCE = $(wildcard $(TARGET_SOURCE_DIR)/networkd.c)
ifneq ($(strip $(NETWORKD_TARGET_SOURCE)),)
override CPPFLAGS += -DLE_NETWORKD_TARGET=1
endif
# TARGET changes both the source lists and the -DLE_*_TARGET macros the
# shared daemons compile with, but every host object keeps its build/ path.
# Record the selection in a stamp that every object depends on; the recipe
# rewrites it only when the content changes, so switching TARGET rebuilds the
# affected common objects and an unchanged invocation stays incremental.
TARGET_FLAGS = TARGET=$(TARGET) RADIO_API=0 \
	AUDIOD=$(if $(strip $(AUDIOD_TARGET_SOURCE)),1,0) \
	BTD=$(if $(strip $(BTD_TARGET_SOURCE)),1,0) \
	LEDD=$(if $(strip $(LEDD_TARGET_SOURCE)),1,0) \
	MICD=$(if $(strip $(MICD_TARGET_SOURCE)),1,0) \
	NETWORKD=$(if $(strip $(NETWORKD_TARGET_SOURCE)),1,0)
TARGET_STAMP = $(BUILD)/.target-flags
LOGD_TARGET = $(BUILD)/libreecho-logd
ADAPTER_TARGETS = $(BUILD)/libreecho-networkd $(BUILD)/libreecho-timed $(BUILD)/libreecho-audiod $(BUILD)/libreecho-micd $(BUILD)/libreecho-ledd $(BUILD)/libreecho-buttond $(BUILD)/libreecho-watchdogd $(BUILD)/libreecho-timerd $(BUILD)/libreecho-capture-mux $(BUILD)/libreecho-radiod $(BUILD)/libreecho-btd $(BUILD)/libreecho-airplayd $(BUILD)/libreecho-ttsd $(BUILD)/libreecho-sttd $(BUILD)/libreecho-agentd $(BUILD)/libreecho-esphomed $(BUILD)/libreecho-lived $(BUILD)/libreecho-sttd-wyoming $(BUILD)/libreecho-ttsd-wyoming $(BUILD)/libreecho-mdnsd
NETWORKD_SOURCES = src/adapter/networkd.c src/adapter/network_health.c \
	src/adapter/gateway_probe.c src/adapter/network_recovery.c \
	src/adapter/adapter_server.c src/log.c \
	$(wildcard $(TARGET_SOURCE_DIR)/networkd.c)
TIMED_SOURCES = src/adapter/timed.c src/log.c
AUDIOD_SOURCES = src/adapter/audiod.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
	$(wildcard $(TARGET_SOURCE_DIR)/audiod.c)
MICD_SOURCES = src/adapter/micd.c src/adapter/voice_dsp.c src/adapter/mic_beamformer.c src/adapter/adapter_server.c src/log.c \
	$(wildcard $(TARGET_SOURCE_DIR)/micd.c)
LEDD_SOURCES = src/adapter/ledd.c src/adapter/adapter_server.c src/log.c \
	src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
	src/adapter/led_music_director.c src/adapter/led_music_render.c \
	$(wildcard $(TARGET_SOURCE_DIR)/ledd.c)
BUTTOND_SOURCES = src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c src/adapter/adapter_client.c src/json.c src/log.c
WATCHDOGD_SOURCES = src/adapter/watchdogd.c src/adapter/watchdog_policy.c src/service_env.c src/adapter/adapter_client.c src/json.c src/log.c
CAPTURE_MUX_SOURCES = src/adapter/capture_mux.c src/adapter/mic_array_render.c
RADIOD_SOURCES = src/adapter/radiod.c src/adapter/radio_resample.c src/adapter/radio_aac.c src/adapter/radio_ts.c src/adapter/radio_hls.c src/adapter/radio_opus.c src/adapter/adapter_server.c src/log.c src/json.c $(TLS_SOURCES)
# Optional Ogg Opus decode. The default build keeps radio_opus.c as its honest
# stub and links nothing extra; supplying RADIOD_OPUS_PREFIX -- the pinned
# static prefix built by the Platform tool build_opus.sh -- defines
# LE_RADIOD_ENABLE_OPUS for radiod.c and radio_opus.c together and links the
# three archives. The default make never fetches or builds the stack.
RADIOD_OPUS_PREFIX ?=
RADIOD_OPUS_LIBS ?= $(if $(strip $(RADIOD_OPUS_PREFIX)),\
	$(RADIOD_OPUS_PREFIX)/lib/libopusfile.a $(RADIOD_OPUS_PREFIX)/lib/libopus.a $(RADIOD_OPUS_PREFIX)/lib/libogg.a)
RADIOD_OPUS_CPPFLAGS = $(if $(strip $(RADIOD_OPUS_PREFIX)),\
	-DLE_RADIOD_ENABLE_OPUS -I$(RADIOD_OPUS_PREFIX)/include/opus -I$(RADIOD_OPUS_PREFIX)/include)
BTD_SOURCES = src/adapter/btd.c src/adapter/bt_adv_proxy.c src/adapter/bt_profile.c src/adapter/bt_agt.c src/adapter/bt_gadget.c src/adapter/radio_resample.c src/adapter/bt_mgmt_events.c src/adapter/bt_pairing_events.c src/adapter/bt-sbc/sbc.c src/adapter/bt-sbc/sbc_primitives.c src/adapter/bt-sbc/sbc_primitives_neon.c src/adapter/bt-sbc/sbc_primitives_armv6.c src/adapter/bt-sbc/sbc_primitives_sse.c src/adapter/bt-sbc/sbc_primitives_mmx.c src/adapter/bt-sbc/sbc_primitives_iwmmxt.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c $(wildcard $(TARGET_SOURCE_DIR)/btd.c)
AIRPLAYD_SOURCES = src/adapter/airplayd.c src/adapter/mdns_client.c src/adapter/mdns_lease.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c
TIMERD_SOURCES = src/adapter/timerd.c src/adapter/timer_schedule.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/json.c src/log.c
TTSD_SOURCES = src/adapter/ttsd.c src/adapter/tts_engine_mock.c src/adapter/adapter_server.c src/log.c
TTSD_SHERPA_CXX_SOURCES = src/adapter/tts_engine_sherpa.cpp
STTD_SOURCES = src/adapter/sttd.c src/adapter/stt_engine_mock.c src/adapter/adapter_server.c src/log.c
STTD_SHERPA_CXX_SOURCES = src/adapter/stt_engine_sherpa.cpp
AGENTD_SOURCES = src/adapter/agentd.c src/adapter/stop_intent.c src/adapter/timer_intent.c src/adapter/timer_schedule.c src/adapter/llm_provider.c \
	src/adapter/llm_codex.c src/adapter/llm_openai.c src/adapter/llm_http.c src/adapter/llm_store.c \
	src/adapter/voice_reply.c src/adapter/voice_playback.c \
	src/adapter/voice_pipeline.c src/adapter/voice_stream.c src/adapter/voice_ns.c \
	src/adapter/voice_whisper.c \
	src/adapter/voice_history.c \
	src/adapter/listening_ring.c \
	src/adapter/voice_listening_led.c \
	src/adapter/spoken_time.c \
	src/adapter/adapter_client.c src/adapter/adapter_server.c \
	src/config_store.c src/json.c src/log.c
# ESPHome Noise is mandatory in every shipped build. Host developers may use
# system mbedTLS 3.6 headers/libraries, or an already-staged static prefix:
#   make ESPHOMED_TLS_PREFIX=/path/to/mbedtls all
# Platform builds supply ESPHOMED_NOISE=1, explicit ESPHOMED_TLS_LIBS archives,
# and CPPFLAGS=-I/path/to/include. Missing crypto is a build error, not a stub.
ESPHOMED_NOISE ?= 1
ESPHOMED_TLS_PREFIX ?=
ESPHOMED_TLS_LIBS ?= $(if $(strip $(ESPHOMED_TLS_PREFIX)),$(ESPHOMED_TLS_PREFIX)/lib/libmbedtls.a $(ESPHOMED_TLS_PREFIX)/lib/libmbedx509.a $(ESPHOMED_TLS_PREFIX)/lib/libmbedcrypto.a,-lmbedtls -lmbedx509 -lmbedcrypto)
ifneq ($(strip $(ESPHOMED_TLS_PREFIX)),)
override CPPFLAGS += -I$(ESPHOMED_TLS_PREFIX)/include
endif
ESPHOMED_SOURCES = src/adapter/esphomed.c src/adapter/esphome_proto.c src/adapter/esphome_ble_proxy.c \
	src/adapter/esphome_frame.c src/adapter/esphome_noise.c src/adapter/esphome_playback.c \
	src/adapter/radio_resample.c src/adapter/mdns_client.c src/adapter/mdns_lease.c \
	src/adapter/voice_ns.c src/config_store.c src/json.c
ESPHOMED_TEST_TLS_PREFIX ?= $(ESPHOMED_TLS_PREFIX)
ESPHOMED_CRYPTO_PYTHON ?= python3
ESPHOMED_AIO_PYTHON ?= python3
# The real-HA gate is separate from native-client interoperability.
ESPHOME_HA_PYTHON ?=
LIVED_SOURCES = src/adapter/lived.c src/adapter/live_session.c \
	src/adapter/live_ring.c src/adapter/live_transport_mock.c \
	src/adapter/live_transport_realtime.c src/adapter/live_audio_out.c \
	src/adapter/live_tools.c src/adapter/timer_intent.c src/adapter/radio_resample.c \
	src/adapter/live_b64.c src/adapter/ws_client.c src/adapter/live_dns.c \
	src/adapter/llm_store.c src/adapter/live_ha.c \
	src/adapter/adapter_client.c src/adapter/adapter_server.c src/json.c src/log.c
LOGD_SOURCES = src/logd.c src/log.c
TLS_SOURCES = $(if $(and $(strip $(WEB_TLS_LIBS)),$(strip $(RADIOD_TLS_LIBS))),src/tls.c,src/tls_stub.c)
TLS_AVAILABLE = $(if $(and $(strip $(WEB_TLS_LIBS)),$(strip $(RADIOD_TLS_LIBS))),1,0)
SOURCES = src/main.c src/http_server.c src/inherited_fds.c $(TLS_SOURCES) src/api.c src/sound_store.c src/news.c src/provision.c src/update_identity.c src/diagnostic_export.c src/boot_control.c src/feature_provenance.c src/authority_provenance.c src/factory_reset.c src/auth.c src/backend.c src/backend_mock.c src/backend_linux.c src/config_store.c src/event_bus.c src/json.c src/log.c src/service_env.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/adapter/wyoming_client.c src/adapter/voice_stream.c src/wake_model.c src/wake_model_store.c src/peers.c src/adapter/mdns_client.c src/adapter/mdns_lease.c src/peer_auth.c src/peer_link.c src/peer_group.c src/peer_settings.c src/peer_announce.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c $(RADIO_API_SOURCE)
OBJECTS = $(SOURCES:src/%.c=$(BUILD)/%.o)
CONFIG_IMPORT_RADIO_OBJECTS = $(filter-out $(BUILD)/main.o $(BUILD)/http_server.o $(BUILD)/api.o,$(OBJECTS))
# A target that provides api_radio.c already contributes its object above.
# The Lidar variant rule links that source itself, so drop the object to link
# it exactly once when TARGET=lidar.
RADIO_API_OBJECT = $(RADIO_API_SOURCE:src/%.c=$(BUILD)/%.o)
CONFIG_IMPORT_RADIO_LIDAR_OBJECTS = $(filter-out $(RADIO_API_OBJECT),$(CONFIG_IMPORT_RADIO_OBJECTS))
NETWORKD_OBJECTS = $(NETWORKD_SOURCES:src/%.c=$(BUILD)/%.o)
TIMED_OBJECTS = $(TIMED_SOURCES:src/%.c=$(BUILD)/%.o)
AUDIOD_OBJECTS = $(AUDIOD_SOURCES:src/%.c=$(BUILD)/%.o)
MICD_OBJECTS = $(MICD_SOURCES:src/%.c=$(BUILD)/%.o)
LEDD_OBJECTS = $(LEDD_SOURCES:src/%.c=$(BUILD)/%.o)
BUTTOND_OBJECTS = $(BUTTOND_SOURCES:src/%.c=$(BUILD)/%.o)
WATCHDOGD_OBJECTS = $(WATCHDOGD_SOURCES:src/%.c=$(BUILD)/%.o)
TIMERD_OBJECTS = $(TIMERD_SOURCES:src/%.c=$(BUILD)/%.o)
CAPTURE_MUX_OBJECTS = $(CAPTURE_MUX_SOURCES:src/%.c=$(BUILD)/%.o)
RADIOD_CODEC_SOURCES = src/adapter/radio_aac.c src/adapter/radio_ts.c src/adapter/radio_hls.c src/adapter/radio_resample.c
RADIOD_OBJECTS = $(RADIOD_SOURCES:src/%.c=$(BUILD)/%.o) $(HELIX_AAC_OBJECTS)
# Vendored Helix fixed-point AAC decoder (third-party/helix-aac). Upstream code
# is built as shipped with its warnings off; LibreEcho's own wrapper
# (src/adapter/radio_aac.c) keeps the strict flags and sees the decoder headers
# through HELIX_AAC_CPPFLAGS only.
HELIX_AAC_CPPFLAGS = -DARDUINO -Ithird-party/helix-aac/shim -Ithird-party/helix-aac
HELIX_AAC_SOURCES = $(filter-out %/shim,$(wildcard third-party/helix-aac/*.c))
HELIX_AAC_OBJECTS = $(HELIX_AAC_SOURCES:third-party/helix-aac/%.c=$(BUILD)/helix-aac/%.o)
BTD_OBJECTS = $(BTD_SOURCES:src/%.c=$(BUILD)/%.o)
AIRPLAYD_OBJECTS = $(AIRPLAYD_SOURCES:src/%.c=$(BUILD)/%.o)
TTSD_OBJECTS = $(TTSD_SOURCES:src/%.c=$(BUILD)/%.o)
STTD_OBJECTS = $(STTD_SOURCES:src/%.c=$(BUILD)/%.o)
AGENTD_OBJECTS = $(AGENTD_SOURCES:src/%.c=$(BUILD)/%.o)
ESPHOMED_OBJECTS = $(ESPHOMED_SOURCES:src/%.c=$(BUILD)/%.o)
LIVED_OBJECTS = $(LIVED_SOURCES:src/%.c=$(BUILD)/%.o)
LOGD_OBJECTS = $(LOGD_SOURCES:src/%.c=$(BUILD)/%.o)
comma := ,
GC_LDFLAGS ?= $(if $(filter Darwin,$(shell uname -s)),-Wl$(comma)-dead_strip,-Wl$(comma)--gc-sections)

.PHONY: all adapters clean release provenance test install test-wyoming-protocol test-esphome check-esphomed-crypto test-voice-listening-feedback
all: CPPFLAGS += -DLE_DEV_CONTROLS=1
all: $(WEB_TARGET) $(LOGD_TARGET) adapters

.PHONY: stage-web
stage-web:
	rm -rf $(WEB_STAGE)
	mkdir -p $(WEB_STAGE)
	cp -R web/. $(WEB_STAGE)/
	if [ -d $(WEB_TARGET_DIR) ]; then cp -R $(WEB_TARGET_DIR)/. $(WEB_STAGE)/; fi
	if [ -f src/adapter/targets/$(TARGET)/openapi-paths.json ]; then python3 tools/merge-openapi-paths.py $(WEB_STAGE)/openapi.json src/adapter/targets/$(TARGET)/openapi-paths.json; fi

# WEB_TLS_LIBS, like RADIOD_TLS_LIBS, must follow the objects for a static link.
$(WEB_TARGET): $(OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(OBJECTS) $(LDFLAGS) $(WEB_TLS_LIBS) -o $@

$(LOGD_TARGET): $(LOGD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(LOGD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-networkd: $(NETWORKD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(NETWORKD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-timed: $(TIMED_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(TIMED_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-audiod: $(AUDIOD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(AUDIOD_OBJECTS) $(LDFLAGS) -lm -o $@

$(BUILD)/libreecho-micd: $(MICD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(MICD_OBJECTS) $(LDFLAGS) -lm -o $@

$(BUILD)/libreecho-ledd: $(LEDD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(LEDD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-buttond: $(BUTTOND_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(BUTTOND_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-watchdogd: $(WATCHDOGD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(WATCHDOGD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-timerd: $(TIMERD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(TIMERD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-capture-mux: $(CAPTURE_MUX_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(CAPTURE_MUX_OBJECTS) $(LDFLAGS) -lm -o $@

# RADIOD_TLS_LIBS is empty unless a TLS build supplies it; the libraries must
# follow the objects so a static link resolves in one pass.
$(BUILD)/libreecho-radiod: $(RADIOD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(RADIOD_OBJECTS) $(RADIOD_OPUS_LIBS) $(LDFLAGS) -lm $(RADIOD_TLS_LIBS) -o $@

$(BUILD)/libreecho-btd: $(BTD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(BTD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-airplayd: $(AIRPLAYD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(AIRPLAYD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-ttsd: $(TTSD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(TTSD_OBJECTS) $(LDFLAGS) -lpthread -lm -o $@

$(BUILD)/libreecho-sttd: $(STTD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(STTD_OBJECTS) $(LDFLAGS) -o $@

$(BUILD)/libreecho-agentd: $(AGENTD_OBJECTS)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(AGENTD_OBJECTS) $(LDFLAGS) \
		-lpthread -lm -o $@

# The shared supervisor ships in the image like the other daemons, so it is
# built with the same language level, warnings and feature macros rather than a
# one-off command line.
$(BUILD)/libreecho-mdnsd: src/adapter/mdnsd.c src/adapter/mdns_lease.c src/adapter/mdns_lease.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -Isrc -Isrc/adapter \
		src/adapter/mdnsd.c src/adapter/mdns_lease.c $(LDFLAGS) -o $@

.PHONY: test-mdns
test-mdns:
	mkdir -p $(BUILD)
	$(CC) -std=c99 -Wall -Wextra -Werror -Isrc/adapter tests/test_mdns_lease.c src/adapter/mdns_lease.c -o $(BUILD)/test-mdns-lease
	./$(BUILD)/test-mdns-lease
	python3 tests/test_mdns_supervisor.py
	python3 tests/test_mdns_hostname.py
	python3 tests/test_mdns_client.py
	python3 tests/test_mdns_wyoming.py
	python3 tests/test_mdns_esphome.py
	python3 tests/test_mdns_sendspin.py
	python3 tests/test_mdns_libreecho.py
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_peers.c src/peers.c -o $(BUILD)/test-peers
	./$(BUILD)/test-peers

# Signed device-to-device messages (#450): HMAC, pairing code, key file,
# forged/replayed packets refused, device-list proof.
.PHONY: test-peer-auth
test-peer-auth:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_peer_auth.c src/peer_auth.c src/peer_link.c src/json.c -o $(BUILD)/test-peer-auth
	./$(BUILD)/test-peer-auth

# Only the nearest device answers (#408): claim format, ranking, timing,
# switch and pairing, forged/replayed claims refused, over loopback UDP.
.PHONY: test-wake-arbiter
test-wake-arbiter:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_wake_arbiter.c src/adapter/wake_arbiter.c src/peer_auth.c src/json.c -lm -o $(BUILD)/test-wake-arbiter
	./$(BUILD)/test-wake-arbiter

# Device groups (#448): store, malformed files, the action names.
.PHONY: test-peer-group
test-peer-group:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_peer_group.c src/peer_group.c -o $(BUILD)/test-peer-group
	./$(BUILD)/test-peer-group

# Broadcast announcements (#412): the body rules for the spoken text.
.PHONY: test-peer-announce
test-peer-announce:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_peer_announce.c src/peer_announce.c -o $(BUILD)/test-peer-announce
	./$(BUILD)/test-peer-announce

# Settings copy (#449): the copy list and its boundary (no identity, network or secrets).
.PHONY: test-peer-settings
test-peer-settings:
	mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Wall -Wextra -Wpedantic -Werror -Isrc tests/test_peer_settings.c src/peer_settings.c -o $(BUILD)/test-peer-settings
	./$(BUILD)/test-peer-settings

# Sendspin adapter contract: dependency-free, safe for the default suite. It pins
# the offline/player-only CMake shape and that the heavy SDK lane stays opt-in.
.PHONY: test-sendspin-contract
test-sendspin-contract:
	python3 tests/test_sendspin_adapter_contract.py

# Opt-in heavy lane: builds the real pinned Sendspin RC1 SDK + the adapter fixture
# through the reviewed ARMHF runtime. Selected explicitly (SENDSPIN_PLATFORM_DIR);
# fails closed when its pinned inputs are not provisioned. Never part of `make test`.
.PHONY: test-sendspin-sdk
test-sendspin-sdk:
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDSPIN_PLATFORM_DIR)/tools/mt8163-arm32/sendspin/test_sdk_build.py" || { printf '%s\n' "Sendspin SDK runner missing under: $(SENDSPIN_PLATFORM_DIR)" >&2; exit 1; }
	python3 "$(SENDSPIN_PLATFORM_DIR)/tools/mt8163-arm32/sendspin/test_sdk_build.py" -v

# Verified host SDK + production-engine-loop lane, distinct from ARM/QEMU.
# Two grouped players (real engine + sendspind each) against the pinned
# aiosendspin server: click alignment with and without DAC clock drift.
# Opt-in; SENDSPIN_SERVER_PYTHON is a Python with aiosendspin's dependencies.
.PHONY: test-sendspin-interop
test-sendspin-interop:
	SENDSPIN_PLATFORM_DIR="$(SENDSPIN_PLATFORM_DIR)" SENDSPIN_ARCHIVE_DIR="$(SENDSPIN_ARCHIVE_DIR)" SENDSPIN_SERVER_PYTHON="$(SENDSPIN_SERVER_PYTHON)" python3 -B tests/test_sendspin_interop.py

.PHONY: test-sendspin-host test-sendspin-host-sanitize
test-sendspin-host:
	SENDSPIN_PLATFORM_DIR="$(SENDSPIN_PLATFORM_DIR)" SENDSPIN_ARCHIVE_DIR="$(SENDSPIN_ARCHIVE_DIR)" python3 -B tests/test_sendspin_sdk_host.py
test-sendspin-host-sanitize:
	SENDSPIN_PLATFORM_DIR="$(SENDSPIN_PLATFORM_DIR)" SENDSPIN_ARCHIVE_DIR="$(SENDSPIN_ARCHIVE_DIR)" python3 -B tests/test_sendspin_sdk_host.py --sanitize

# Sendspin native bridge: the C++20 companion's acknowledged, generation-fenced
# engine client, tested offline against the real compiled C99 engine (the Platform
# airplay audio_sink.c). Opt-in: it needs a C++20 compiler and the Platform
# airplay sources (SENDSPIN_PLATFORM_DIR), and is never part of the
# dependency-free default suite. `test-sendspin-sink-sanitize` runs the same lane
# under AddressSanitizer + UndefinedBehaviorSanitizer.
CXX ?= c++
SENDPIN_AIRPLAY = $(SENDSPIN_PLATFORM_DIR)/tools/mt8163-arm32/airplay
SENDPIN_CXXFLAGS = -std=c++20 -Wall -Wextra -Werror
SENDPIN_C99FLAGS = $(CSTD) $(WARN) -Werror
SENDPIN_LDLIBS = -lpthread

.PHONY: test-sendspin-sink test-sendspin-sink-sanitize test-sendspin-sink-tsan
test-sendspin-sink:
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDPIN_AIRPLAY)/audio_sink.c" || { printf '%s\n' "Sendspin airplay engine sources missing under: $(SENDPIN_AIRPLAY)" >&2; exit 1; }
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -I "$(SENDPIN_AIRPLAY)" -c "$(SENDPIN_AIRPLAY)/audio_sink.c" -o $(BUILD)/sendspin-audio_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink.cpp -o $(BUILD)/sendspin-engine_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink_session.cpp -o $(BUILD)/sendspin-engine_sink_session.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_sink.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-sink
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_lifecycle.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-lifecycle
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_ack_validation.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-ack-validation
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_session.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-session
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_session_concurrency.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-session-concurrency
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_stream_recovery.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-stream-recovery
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_late_credit.cpp $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-late-credit
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc -Isrc/adapter -c src/adapter/adapter_client.c -o $(BUILD)/sendspin-adapter_client.o
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc -c src/log.c -o $(BUILD)/sendspin-log.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -Isrc -c src/adapter/sendspin/volume_bridge.cpp -o $(BUILD)/sendspin-volume_bridge.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -Itests tests/test_sendspin_volume.cpp $(BUILD)/sendspin-volume_bridge.o $(BUILD)/sendspin-adapter_client.o $(BUILD)/sendspin-log.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-volume
	$(BUILD)/test-sendspin-volume
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -c src/adapter/sendspin/blob_store.cpp -o $(BUILD)/sendspin-blob_store.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_blob_store.cpp $(BUILD)/sendspin-blob_store.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-blob-store
	$(BUILD)/test-sendspin-blob-store
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -Isrc/adapter -c src/adapter/mdns_client.c -o $(BUILD)/sendspin-mdns_client.o
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc/adapter -c src/adapter/mdns_lease.c -o $(BUILD)/sendspin-mdns_lease.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -c src/adapter/sendspin/discovery_lease.cpp -o $(BUILD)/sendspin-discovery_lease.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_discovery.cpp $(BUILD)/sendspin-discovery_lease.o $(BUILD)/sendspin-mdns_client.o $(BUILD)/sendspin-mdns_lease.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-discovery
	$(BUILD)/test-sendspin-discovery
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L $(SENDPIN_C99FLAGS) -Isrc -Isrc/adapter -c src/adapter/adapter_server.c -o $(BUILD)/sendspin-adapter_server.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -c src/adapter/sendspin/control_server.cpp -o $(BUILD)/sendspin-control_server.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -Isrc/adapter tests/test_sendspin_control.cpp $(BUILD)/sendspin-control_server.o $(BUILD)/sendspin-adapter_server.o $(BUILD)/sendspin-adapter_client.o $(BUILD)/sendspin-log.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-control
	$(BUILD)/test-sendspin-control
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin tests/test_sendspin_lead_policy.cpp $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-lead-policy
	$(BUILD)/test-sendspin-lead-policy
	$(BUILD)/test-sendspin-late-credit
	$(BUILD)/test-sendspin-sink
	$(BUILD)/test-sendspin-lifecycle
	$(BUILD)/test-sendspin-ack-validation
	$(BUILD)/test-sendspin-session
	$(BUILD)/test-sendspin-session-concurrency
	$(BUILD)/test-sendspin-stream-recovery

test-sendspin-sink-sanitize: SENDPIN_CXXFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
test-sendspin-sink-sanitize: SENDPIN_C99FLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
test-sendspin-sink-sanitize: SENDPIN_LDLIBS += -fsanitize=address,undefined
test-sendspin-sink-sanitize: test-sendspin-sink

# ThreadSanitizer lane for the main-loop <-> sync-thread boundary. The SDK runs
# on_audio_write() on the sync thread and control callbacks on the main loop, so
# EngineSinkSession must synchronize its own state, not rely on EngineSink's
# per-call mutex. Object files are kept in a separate directory so the TSan
# build never mixes with the ASan/UBSan or plain objects. TSAN_OPTIONS makes any
# race report a hard failure.
SENDPIN_TSAN_BUILD = $(BUILD)/tsan
test-sendspin-sink-tsan:
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDPIN_AIRPLAY)/audio_sink.c" || { printf '%s\n' "Sendspin airplay engine sources missing under: $(SENDPIN_AIRPLAY)" >&2; exit 1; }
	@mkdir -p $(SENDPIN_TSAN_BUILD)
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -I "$(SENDPIN_AIRPLAY)" -c "$(SENDPIN_AIRPLAY)/audio_sink.c" -o $(SENDPIN_TSAN_BUILD)/audio_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink.cpp -o $(SENDPIN_TSAN_BUILD)/engine_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests -c src/adapter/sendspin/engine_sink_session.cpp -o $(SENDPIN_TSAN_BUILD)/engine_sink_session.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -fsanitize=thread -fno-omit-frame-pointer -g -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_session_concurrency.cpp $(SENDPIN_TSAN_BUILD)/engine_sink_session.o $(SENDPIN_TSAN_BUILD)/engine_sink.o $(SENDPIN_TSAN_BUILD)/audio_sink.o $(SENDPIN_LDLIBS) -fsanitize=thread -o $(SENDPIN_TSAN_BUILD)/test-sendspin-session-concurrency
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" $(SENDPIN_TSAN_BUILD)/test-sendspin-session-concurrency

# The runnable companion CLI (src/adapter/sendspind.cpp). This is the
# dependency-free build shape: --help and --check work against the real engine
# over a private SOCK_SEQPACKET socket; --run (the Sendspin SDK path) is built by
# the opt-in CMake target, not here. Never part of the default suite.
.PHONY: build-sendspind
build-sendspind:
	@test -n "$(SENDSPIN_PLATFORM_DIR)" || { printf '%s\n' 'Set SENDSPIN_PLATFORM_DIR to the LibreEcho-Platform checkout' >&2; exit 1; }
	@test -f "$(SENDPIN_AIRPLAY)/audio_sink.c" || { printf '%s\n' "Sendspin airplay engine sources missing under: $(SENDPIN_AIRPLAY)" >&2; exit 1; }
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) $(SENDPIN_C99FLAGS) -I "$(SENDPIN_AIRPLAY)" -c "$(SENDPIN_AIRPLAY)/audio_sink.c" -o $(BUILD)/sendspin-audio_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -c src/adapter/sendspin/engine_sink.cpp -o $(BUILD)/sendspin-engine_sink.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -c src/adapter/sendspin/engine_sink_session.cpp -o $(BUILD)/sendspin-engine_sink_session.o
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" src/adapter/sendspind.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/sendspind

# Smoke-test the companion CLI against a real in-process engine listener.
.PHONY: test-sendspin-companion
test-sendspin-companion: build-sendspind
	$(CROSS_COMPILE)$(CXX) $(SENDPIN_CXXFLAGS) -Isrc/adapter/sendspin -I"$(SENDPIN_AIRPLAY)" -Itests tests/test_sendspin_companion.cpp $(BUILD)/sendspin-engine_sink_session.o $(BUILD)/sendspin-engine_sink.o $(BUILD)/sendspin-audio_sink.o $(SENDPIN_LDLIBS) -o $(BUILD)/test-sendspin-companion
	SENDPIN_COMPANION_BIN="$(abspath $(BUILD)/sendspind)" $(BUILD)/test-sendspin-companion

# Run even when a binary is already present: disabling Noise must never install
# a previously built fixture. The source itself requires the mbedTLS headers.
check-esphomed-crypto:
	@test "$(ESPHOMED_NOISE)" = 1 || { printf '%s\n' 'ESPHOMED_NOISE=1 is mandatory for production' >&2; exit 1; }
	@for lib in mbedtls mbedx509 mbedcrypto; do \
		case " $(ESPHOMED_TLS_LIBS) " in *"-l$$lib "*|*"/lib$$lib.a "*) ;; \
		*) printf '%s\n' "ESPHOMED_TLS_LIBS must include $$lib (mbedTLS 3.6)" >&2; exit 1 ;; esac; \
	done

$(BUILD)/libreecho-esphomed: $(ESPHOMED_OBJECTS) | check-esphomed-crypto
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(ESPHOMED_OBJECTS) $(LDFLAGS) $(ESPHOMED_TLS_LIBS) -lm -o $@

# Full pinned interoperability is mandatory here; --host-only is never a normal
# repository test mode. The runner verifies the installed aioesphomeapi pin.
test-esphome: $(BUILD)/libreecho-radiod $(BUILD)/test-esphome-radio-controls $(BUILD)/test-esphome-remote-timer
	@test -n "$(ESPHOMED_TEST_TLS_PREFIX)" || { printf '%s\n' 'Set ESPHOMED_TEST_TLS_PREFIX to a staged mbedTLS 3.6.7 prefix' >&2; exit 1; }
	python3 tests/test_esphomed_run.py --tls-prefix "$(ESPHOMED_TEST_TLS_PREFIX)" --crypto-python "$(ESPHOMED_CRYPTO_PYTHON)" --aio-python "$(ESPHOMED_AIO_PYTHON)"
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_esphome_control.py
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_esphome_control_http.py
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_esphome_control_init.py
	SPEEXDSP_PREFIX="$(SPEEX_PREFIX)" python3 tests/test_esphome_wake_reload.py
	./$(BUILD)/test-esphome-radio-controls
	python3 tests/test_esphome_radio_controls.py ./$(BUILD)/libreecho-radiod
	./$(BUILD)/test-esphome-remote-timer
	python3 tests/test_esphome_shipping.py

# Execute real HA handlers, not merely the pinned native client.
.PHONY: test-ha-esphome
test-ha-esphome:
	@test -n "$(ESPHOME_HA_PYTHON)" || { printf '%s\n' 'Set ESPHOME_HA_PYTHON to the pinned Python 3.14 HA environment' >&2; exit 1; }
	@test -n "$(ESPHOMED_TEST_TLS_PREFIX)" || { printf '%s\n' 'Set ESPHOMED_TEST_TLS_PREFIX to the staged mbedTLS prefix' >&2; exit 1; }
	ESPHOME_HA_PYTHON="$(ESPHOME_HA_PYTHON)" ESPHOME_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" python3 tests/test_ha_esphome_integration.py

$(BUILD)/test-esphome-radio-controls: tests/test_esphome_radio_controls.c src/adapter/radiod.c \
		$(RADIOD_CODEC_SOURCES) src/adapter/adapter_server.c src/json.c src/log.c $(TLS_SOURCES) $(HELIX_AAC_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections $(GC_LDFLAGS) -Isrc -Isrc/adapter $(HELIX_AAC_CPPFLAGS) \
		$(filter-out src/adapter/radiod.c,$^) $(RADIOD_TLS_LIBS) -lm -o $@

$(BUILD)/test-esphome-remote-timer: tests/test_esphome_remote_timer.c src/adapter/timerd.c \
		src/adapter/timer_schedule.c src/adapter/adapter_server.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections $(GC_LDFLAGS) -Isrc -Isrc/adapter $< \
		src/adapter/timer_schedule.c src/adapter/adapter_server.c src/json.c src/log.c -o $@

$(BUILD)/libreecho-lived: $(LIVED_OBJECTS) $(TLS_SOURCES:src/%.c=$(BUILD)/%.o)
	$(CROSS_COMPILE)$(CC) $(CFLAGS) $(LIVED_OBJECTS) \
		$(TLS_SOURCES:src/%.c=$(BUILD)/%.o) $(LDFLAGS) $(WEB_TLS_LIBS) -o $@

LIVE_TEST_CFLAGS = $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -Isrc -Isrc/adapter

$(BUILD)/test-live-ring: tests/test_live_ring.c src/adapter/live_ring.c
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) $^ -o $@

$(BUILD)/test-live-session: tests/test_live_session.c src/adapter/live_session.c \
		src/adapter/live_ring.c src/adapter/live_transport_mock.c
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) $^ -o $@

$(BUILD)/test-live-tools: tests/test_live_tools.c src/adapter/live_tools.c \
		src/adapter/timer_intent.c src/adapter/adapter_client.c src/adapter/adapter_server.c \
		src/adapter/live_ha.c src/adapter/live_dns.c \
		src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) $^ -o $@

$(BUILD)/test-live-ha: tests/test_live_ha.c src/adapter/live_tools.c src/adapter/live_ha.c \
		src/adapter/live_dns.c src/adapter/timer_intent.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) $^ -o $@
$(BUILD)/test-live-audio-out: tests/test_live_audio_out.c \
		src/adapter/live_audio_out.c src/adapter/radio_resample.c
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) $^ -o $@

$(BUILD)/test-ws-client: tests/test_ws_client.c src/adapter/ws_client.c \
		src/adapter/live_b64.c
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) $^ -o $@

$(BUILD)/test-live-dns: tests/test_live_dns.c src/adapter/live_dns.c
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) $^ -o $@


$(BUILD)/test-lived: tests/test_lived.c $(BUILD)/libreecho-lived
	@mkdir -p $(BUILD)
	$(CC) $(LIVE_TEST_CFLAGS) tests/test_lived.c -o $@

test-lived: $(BUILD)/test-live-ring $(BUILD)/test-live-session \
		$(BUILD)/test-live-tools $(BUILD)/test-live-ha $(BUILD)/test-live-audio-out \
		$(BUILD)/test-ws-client $(BUILD)/test-live-dns $(BUILD)/test-lived
	./$(BUILD)/test-live-ring
	./$(BUILD)/test-live-session
	./$(BUILD)/test-live-tools
	./$(BUILD)/test-live-ha
	./$(BUILD)/test-live-audio-out
	./$(BUILD)/test-ws-client
	./$(BUILD)/test-live-dns
	./$(BUILD)/test-lived
	sh tests/run_live_transport_e2e.sh

$(BUILD)/libreecho-sttd-wyoming: src/adapter/sttd.c \
		src/adapter/stt_engine_wyoming.c src/adapter/wyoming_client.c \
		src/adapter/wyoming_protocol.c src/adapter/adapter_server.c \
		src/adapter/voice_dsp.c src/json.c src/log.c
	$(CROSS_COMPILE)$(CC) $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -Isrc \
		$^ $(LDFLAGS) -lm -o $@

$(BUILD)/libreecho-ttsd-wyoming: src/adapter/ttsd.c \
		src/adapter/tts_engine_wyoming.c src/adapter/wyoming_client.c \
		src/adapter/wyoming_protocol.c src/adapter/adapter_server.c \
		src/json.c src/log.c
	$(CROSS_COMPILE)$(CC) $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -Isrc \
		-DLE_TTSD_ENGINE_WYOMING $^ $(LDFLAGS) -lpthread -lm -o $@

$(BUILD)/test-alarm-time-consistency: tests/test_alarm_time_consistency.c \
	$(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ $(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-button-settings: tests/test_button_settings.c \
	$(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ $(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-boot-control: tests/test_boot_control.c \
	src/boot_control.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@


$(BUILD)/test-buttond-privacy: tests/test_buttond_privacy.c \
	tests/buttond_fixture.h src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
	src/adapter/adapter_client.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $< src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
		src/adapter/adapter_client.c src/json.c src/log.c -o $@

$(BUILD)/test-buttond-events: tests/test_buttond_events.c \
	tests/buttond_fixture.h src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
	src/adapter/adapter_client.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $< src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
		src/adapter/adapter_client.c src/json.c src/log.c -o $@

$(BUILD)/test-buttond-actions: tests/test_buttond_actions.c \
	tests/buttond_fixture.h src/adapter/buttond.c src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
	src/adapter/adapter_client.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $< src/adapter/buttond_timing.c src/adapter/buttond_gesture.c \
		src/adapter/adapter_client.c src/json.c src/log.c -o $@

$(BUILD)/test-action-sample: tests/test_action_sample.c \
	src/adapter/audiod.c src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-sound-store: tests/test_sound_store.c src/sound_store.c src/sound_store.h src/adapter/event_sound.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc tests/test_sound_store.c src/sound_store.c -o $@

$(BUILD)/test-event-sound: tests/test_event_sound.c \
	src/adapter/audiod.c src/adapter/event_sound.h src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-dnd-audio: tests/test_dnd_audio.c \
	src/adapter/audiod.c src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-cue-rate-limit: tests/test_cue_rate_limit.c \
	src/adapter/audiod.c src/adapter/adapter_client.c \
	src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

$(BUILD)/test-buttond-timing: tests/test_buttond_timing.c \
	src/adapter/buttond_timing.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-buttond-gesture: tests/test_buttond_gesture.c \
	src/adapter/buttond_gesture.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-watchdog-policy: tests/test_watchdog_policy.c \
		src/adapter/watchdog_policy.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-service-env-isolation: tests/test_service_env_isolation.c \
		src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

# The wait behind the supervisor's recovery path: a stop request has to end the
# recovery that is in flight, not be waited out.
$(BUILD)/test-service-cancel-linux: tests/test_service_cancel_linux.c \
		src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

# Drives the real worker, queue, thread and decoder against scripted score
# sequences; the test supplies its own le_wake_engine, so no ONNX runtime or
# model is needed to exercise the decoding rules.
$(BUILD)/test-voice-clip-store: tests/test_voice_clip_store.c \
	src/adapter/voice_clip_store.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ -o $@

# The generic variant must build without LE_RADIO_API, so it ignores CPPFLAGS
# even when the surrounding build selected a target that defines it.
$(BUILD)/test-config-import-radio: tests/test_config_import_radio.c \
	$(CONFIG_IMPORT_RADIO_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(filter-out -DLE_RADIO_API=1,$(CPPFLAGS)) \
		$(CSTD) $(WARN) -Werror -Wno-format-truncation -Wno-misleading-indentation -Wno-unused-variable -Isrc -Isrc/adapter $^ $(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-config-import-radio-lidar: tests/test_config_import_radio.c \
	$(CONFIG_IMPORT_RADIO_LIDAR_OBJECTS) src/adapter/targets/lidar/api_radio.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CPPFLAGS) $(CSTD) $(WARN) -Werror -Wno-format-truncation -Wno-misleading-indentation -Wno-unused-variable \
		-DLE_RADIO_API=1 -Isrc -Isrc/adapter tests/test_config_import_radio.c \
		$(CONFIG_IMPORT_RADIO_LIDAR_OBJECTS) src/adapter/targets/lidar/api_radio.c \
		$(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-lidar-hub-api: tests/test_lidar_hub_api.c \
	$(CONFIG_IMPORT_RADIO_LIDAR_OBJECTS) src/adapter/targets/lidar/api_radio.c \
	src/adapter/targets/lidar/gbl_check.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CPPFLAGS) $(CSTD) $(WARN) -Werror -Wno-format-truncation -Wno-misleading-indentation -Wno-unused-variable \
		-DLE_RADIO_API=1 -Isrc -Isrc/adapter tests/test_lidar_hub_api.c \
		$(CONFIG_IMPORT_RADIO_LIDAR_OBJECTS) src/adapter/targets/lidar/api_radio.c \
		$(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-wake-decode: tests/test_wake_decode.c \
	src/adapter/wake_worker.c src/wake_model.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ -lpthread -lm -o $@

$(BUILD)/test-wake-mel: tests/test_wake_mel.cpp src/adapter/wake_mel.h
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/adapter $< -o $@

$(BUILD)/test-wake-classifier: tests/test_wake_classifier.cpp \
	src/adapter/wake_classifier.cpp src/adapter/wake_classifier.h
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc/adapter \
		tests/test_wake_classifier.cpp src/adapter/wake_classifier.cpp -lm -o $@

$(BUILD)/test-wake-model: tests/test_wake_model.c src/wake_model.c \
	src/wake_model_store.c src/config_store.c src/json.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc \
		$^ -o $@

$(BUILD)/test-wake-health: tests/test_wake_health.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-noise-playback: tests/test_noise_playback.c src/api.c src/wake_model.c src/wake_model_store.c src/json.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) $(CSTD) $(WARN) \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter tests/test_noise_playback.c src/json.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c -lm -o $@

$(BUILD)/test-wake-health-api: tests/test_wake_health_api.c \
	$(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter \
		$^ $(LDFLAGS) -lm -lpthread -o $@

$(BUILD)/test-light-sensor: tests/test_light_sensor.c \
	src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-network-health: tests/test_network_health.c \
	src/adapter/network_health.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-adapter-client-events: tests/test_adapter_client_events.c \
		src/adapter/adapter_client.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-timer-intent: tests/test_timer_intent.c \
		src/adapter/timer_intent.c
	@mkdir -p $(BUILD)
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-timer-schedule: tests/test_timer_schedule.c \
		src/adapter/timer_schedule.c
	@mkdir -p $(BUILD)
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-timer-json: tests/test_timer_json.c \
	src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_TIMER_JSON_TEST $(CSTD) $(WARN) \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-backend-mock-timers: tests/test_backend_mock_timers.c \
	src/backend_mock.c src/adapter/timer_schedule.c src/config_store.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_DEV_CONTROLS -DLE_MOCK_TESTING $(CSTD) $(WARN) \
		-Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-timer-persistence: tests/test_timer_persistence.c \
	src/adapter/timerd.c src/adapter/timer_schedule.c \
	src/adapter/adapter_client.c src/adapter/adapter_server.c src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -ffunction-sections -fdata-sections \
		-Wl,--gc-sections -Isrc -Isrc/adapter tests/test_timer_persistence.c \
		src/adapter/timer_schedule.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/json.c src/log.c -o $@

$(BUILD)/test-backend-linux-timers: tests/test_backend_linux_timers.c \
	src/json.c src/log.c src/service_env.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) \
		$(WARN) -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-backend-linux-simulate: tests/test_backend_linux_simulate.c \
	src/json.c src/log.c src/service_env.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) \
		$(WARN) -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-gateway-probe: tests/test_gateway_probe.c \
		src/adapter/gateway_probe.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-bt-mgmt-events: tests/test_bt_mgmt_events.c \
		src/adapter/bt_mgmt_events.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-bt-agt: tests/test_bt_agt.c \
		src/adapter/bt_agt.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-bt-gadget: tests/test_bt_gadget.c \
		src/adapter/bt_gadget.c src/adapter/bt_agt.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

# These two include bt_profile.c, so it is a prerequisite but not an input.
BT_PROFILE_TEST_DEPS = src/adapter/bt_agt.c src/adapter/bt_gadget.c src/log.c \
		src/adapter/radio_resample.c \
		src/adapter/bt-sbc/sbc.c src/adapter/bt-sbc/sbc_primitives.c \
		src/adapter/bt-sbc/sbc_primitives_neon.c \
		src/adapter/bt-sbc/sbc_primitives_armv6.c \
		src/adapter/bt-sbc/sbc_primitives_sse.c \
		src/adapter/bt-sbc/sbc_primitives_mmx.c \
		src/adapter/bt-sbc/sbc_primitives_iwmmxt.c

$(BUILD)/test-bt-spp-liveness: tests/test_bt_spp_liveness.c \
		$(BT_PROFILE_TEST_DEPS) src/adapter/bt_profile.c src/adapter/bt_profile.h
	$(CC) $(CSTD) -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra \
		-Isrc -Isrc/adapter $(filter-out src/adapter/bt_profile.c %.h,$^) -lm -o $@

$(BUILD)/test-bt-wall-clock: tests/test_bt_wall_clock.c \
		$(BT_PROFILE_TEST_DEPS) src/adapter/bt_profile.c src/adapter/bt_profile.h \
		src/adapter/bt_gadget.h
	@mkdir -p $(BUILD)
	$(CC) $(CSTD) -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -O2 -Wall -Wextra \
		-Isrc -Isrc/adapter $(filter-out src/adapter/bt_profile.c %.h,$^) -lm -o $@

$(BUILD)/test-bt-adv-proxy: tests/test_bt_adv_proxy.c \
		src/adapter/bt_adv_proxy.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-esphome-ble-proxy: tests/test_esphome_ble_proxy.c \
		src/adapter/esphome_ble_proxy.c src/adapter/esphome_proto.c \
		src/json.c
	# esphome_proto.c's one-line `if` style trips -Wmisleading-indentation on
	# newer GCC; that file is not touched here, so only that warning is off.
	$(CC) $(CSTD) $(WARN) -Werror -Wno-misleading-indentation -Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-bt-pairing-events: tests/test_bt_pairing_events.c \
		src/adapter/bt_pairing_events.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-networkd-health: $(NETWORKD_SOURCES)
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_NETWORKD_TESTING $(CSTD) \
		$(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

# Same daemon with the Lidar target source and its build-time define, so the
# roaming-profile hook is exercised on the host.
$(BUILD)/test-networkd-health-lidar: \
		$(filter-out src/adapter/targets/lidar/networkd.c,$(NETWORKD_SOURCES)) \
		src/adapter/targets/lidar/networkd.c
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_NETWORKD_TESTING -DLE_NETWORKD_TARGET \
		$(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $^ -o $@

# Recovery AP lifecycle unit and daemon harness (#96). The unit links only the
# portable core; the daemon harness compiles the real networkd.c in
# LE_NETWORKD_TESTING mode and is driven by tests/test_network_recovery_lifecycle.py
# against isolated hostapd/dnsmasq/net-up/net-down oracles.
$(BUILD)/test_network_recovery: tests/test_network_recovery.c \
		src/adapter/network_recovery.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_RECOVERY_UNIT_TESTING $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $^ -o $@

$(BUILD)/test-networkd-recovery: src/adapter/networkd.c src/adapter/network_health.c \
		src/adapter/gateway_probe.c src/adapter/adapter_server.c src/log.c \
		src/adapter/network_recovery.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_NETWORKD_TESTING $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter \
		src/adapter/networkd.c src/adapter/network_health.c \
		src/adapter/gateway_probe.c src/adapter/adapter_server.c src/log.c \
		src/adapter/network_recovery.c -o $@

$(BUILD)/test-networkd-scan-security: tests/test_networkd_scan_security.c \
	src/adapter/networkd.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter tests/test_networkd_scan_security.c -o $@

$(BUILD)/test-networkd-ap-scan: tests/test_networkd_ap_scan.c \
	src/adapter/networkd.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter tests/test_networkd_ap_scan.c -o $@

# The asynchronous recovery-scan transport (UI #288 review): nested family and
# multicast-group reply parsing, a live kernel group subscription, completion
# and dump datagram parsing, and the bounded async dispatch.
$(BUILD)/test-nl80211-scan-transport: tests/test_nl80211_scan_transport.c \
	src/adapter/networkd.c src/adapter/adapter_server.c src/log.c
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_NETWORKD_TESTING $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter tests/test_nl80211_scan_transport.c \
		src/adapter/adapter_server.c src/log.c -o $@

$(BUILD)/test-backend-linux-wifi-emission: tests/test_backend_linux_wifi_emission.c \
		src/backend_linux.c src/json.c src/log.c src/service_env.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-DLE_ADAPTER_NETWORK_SOCK='"/tmp/libreecho-network-backend-test.sock"' \
		-Isrc -Isrc/adapter tests/test_backend_linux_wifi_emission.c \
		src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-thermal-zone-selection: tests/test_thermal_zone_selection.c \
	src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-auth-sessions: tests/test_auth_sessions.c src/auth.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

WEB_TEST_OBJECTS = $(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))

$(BUILD)/test-http-client-state: tests/test_http_client_state.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror $< -o $@

$(BUILD)/test-auth-transport: tests/test_auth_transport.c $(WEB_TEST_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -Isrc $< $(WEB_TEST_OBJECTS) -lm -lpthread -o $@

$(BUILD)/test-update-upload-cleanup: tests/test_update_upload_cleanup.c src/http_server.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc $< -o $@

$(BUILD)/test-inherited-fds: tests/test_inherited_fds.c src/inherited_fds.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-http-worker-registry: tests/test_http_worker_registry.c src/http_server.c src/inherited_fds.c src/tls_stub.c src/adapter/voice_stream.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc \
		tests/test_http_worker_registry.c src/inherited_fds.c src/tls_stub.c \
		src/adapter/voice_stream.c -o $@

$(BUILD)/test-authority-provenance: tests/test_authority_provenance.c src/authority_provenance.c tests/fixtures/authority_provenance_v3.txt
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_AUTHORITY_PROVENANCE_TESTING -DLE_AUTHORITY_V3_FIXTURE='"tests/fixtures/authority_provenance_v3.txt"' $(CSTD) $(WARN) -Werror -Isrc tests/test_authority_provenance.c src/authority_provenance.c -o $@

# The per-tick time budget is lifted so the 256-step cap alone bounds a tick
# and tick-count assertions do not depend on host speed or load.
$(BUILD)/test-feature-provenance: tests/test_feature_provenance.c src/feature_provenance.c src/json.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_FEATURE_TICK_BUDGET_NS=600000000000LL -DLE_FEATURE_PROVENANCE_TESTING $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/test-diagnostic-export: tests/test_diagnostic_export.c src/json.c src/feature_provenance.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc $^ -o $@

$(BUILD)/test-radiod-json: tests/test_radiod_json.c src/adapter/radiod.c src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $(HELIX_AAC_CPPFLAGS) $< src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS) -lm -o $@

$(BUILD)/test-radiod-mp3-frames: tests/test_radiod_mp3_frames.c tests/radiod_mp3_fixture.h src/adapter/radiod.c src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS)
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $(HELIX_AAC_CPPFLAGS) $< src/json.c $(RADIOD_CODEC_SOURCES) $(HELIX_AAC_OBJECTS) -lm -o $@

$(BUILD)/test-factory-reset: tests/test_factory_reset.c src/factory_reset.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

# The reboot, the privilege check, the init scripts and the file-existence probe
# are the four boundaries the reset crosses, so they are wrapped rather than
# replaced: the backend under test is the shipped one, compiled unmodified. The
# test includes src/backend_linux.c itself, so that file is a dependency of the
# rule but not a separately linked object.
$(BUILD)/test-factory-reset-linux: tests/test_factory_reset_linux.c \
		src/backend_linux.c src/factory_reset.c src/json.c src/log.c \
		src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter \
		-Wl,--wrap=le_service_command -Wl,--wrap=geteuid -Wl,--wrap=sync \
		-Wl,--wrap=reboot -Wl,--wrap=access -Wl,--wrap=unlink \
		$< src/factory_reset.c src/json.c src/log.c src/service_env.c -o $@

# Restart-to-installer request file: the test includes backend_linux.c and wraps
# geteuid/reboot so it runs unprivileged and proves the daemon never reboots.
$(BUILD)/test-reboot-bootloader-request: tests/test_reboot_bootloader_request.c \
		src/backend_linux.c src/json.c src/log.c src/service_env.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter \
		-Wl,--wrap=geteuid -Wl,--wrap=reboot \
		$< src/json.c src/log.c src/service_env.c -o $@

$(BUILD)/test-update-identity: tests/test_update_identity.c src/update_identity.c
	@mkdir -p $(BUILD)
	# --wrap lets the torn-read fixture stand at the reader's own open of the
	# record: the test counts every open the reader makes and commits the next
	# check record there, as the update helper's atomic rename would.
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc \
		-Wl,--wrap=fopen $^ -o $@

$(BUILD)/test-wyoming-protocol: tests/test_wyoming_protocol.c \
		src/adapter/wyoming_protocol.c src/json.c
	$(CC) $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

test-wyoming-protocol: $(BUILD)/test-wyoming-protocol
	./$(BUILD)/test-wyoming-protocol

$(BUILD)/test-audiod-review: tests/test_audiod_review.c src/owner_eq.h \
		src/adapter/audiod.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/log.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c \
		-lm -o $@

# The test includes audiod.c, so it compiles with the build-time define and
# links the Lidar target source the daemon would.
$(BUILD)/test-audiod-lidar: tests/test_audiod_lidar.c src/owner_eq.h \
		src/adapter/targets/lidar/audiod.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_AUDIOD_TARGET $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter -c $< -o $(BUILD)/test-audiod-lidar.o
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_AUDIOD_TARGET $(CSTD) $(WARN) -Werror \
		-Isrc -Isrc/adapter $(BUILD)/test-audiod-lidar.o \
		src/adapter/targets/lidar/audiod.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/log.c -lm -o $@

$(BUILD)/test-led-night-review: tests/test_led_night_review.c \
	src/adapter/ledd.c src/adapter/adapter_server.c src/log.c \
	src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
	src/adapter/led_music_director.c src/adapter/led_music_render.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
		src/adapter/led_music_director.c src/adapter/led_music_render.c \
		src/adapter/adapter_server.c src/log.c -o $@

# Compiles ledd.c into the test so the real request handler runs: the wake
# indicator's brightness has to be resolved by the daemon, not asserted about.
$(BUILD)/test-wake-led-profile: tests/test_wake_led_profile.c \
	src/adapter/ledd.c src/adapter/adapter_server.c src/log.c \
	src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
	src/adapter/led_music_director.c src/adapter/led_music_render.c
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< \
		src/adapter/led_output.c src/adapter/music_visualizer_protocol.c \
		src/adapter/led_music_director.c src/adapter/led_music_render.c \
		src/adapter/adapter_server.c src/log.c -o $@

# sherpa-onnx backed ttsd (cross-compiled ARM32, static).  Uses the real
# ZipVoice neural TTS engine instead of the mock sine chirp.  Requires
# SHERPA_PREFIX (sherpa-onnx install) and ORT_BUILD (onnxruntime build dir).
SHERPA_PREFIX ?=
ORT_BUILD ?=
ORT_PREFIX ?=
RE2_ARCHIVE ?=
ESPEAK_SRC ?=
FLITE_SRC ?=
SPEEX_PREFIX ?=
ARM_SPEEX_PREFIX ?=
# The device wake detector (waked) runs openWakeWord on ExecuTorch with the
# XNNPACK delegate.  WAKE_ET_PREFIX is a static ARM32 ExecuTorch install
# (cmake --install); WAKE_PTE_DIR holds the exported feature programs
# melspectrogram.pte and embedding.pte, which are linked into the binary.
WAKE_ET_PREFIX ?=
WAKE_PTE_DIR ?=
WAKE_ARM_CXXFLAGS = -march=armv7-a -mfpu=neon-vfpv4 \
	-mfloat-abi=hard -std=c++17 -O3 -ffunction-sections \
	-fdata-sections -Wall -Wextra -Wpedantic -Werror \
	-Isrc -Isrc/adapter
WAKE_ET_CXXFLAGS = $(WAKE_ARM_CXXFLAGS) -isystem $(WAKE_ET_PREFIX)/include \
	-isystem $(WAKE_ET_PREFIX)/include/executorch/runtime/core/portable_type/c10 \
	-DC10_USING_CUSTOM_GENERATED_MACROS
# Both feature programs are lowered whole to XNNPACK, so no portable operator
# kernels are linked.  The XNNPACK backend registers itself from a static
# initializer that nothing references, so it must be linked whole.
WAKE_ET_ARCHIVES = \
	-Wl,--whole-archive $(WAKE_ET_PREFIX)/lib/libxnnpack_backend.a \
	-Wl,--no-whole-archive \
	$(WAKE_ET_PREFIX)/lib/libextension_module_static.a \
	$(WAKE_ET_PREFIX)/lib/libextension_data_loader.a \
	$(WAKE_ET_PREFIX)/lib/libextension_flat_tensor.a \
	$(WAKE_ET_PREFIX)/lib/libextension_named_data_map.a \
	$(WAKE_ET_PREFIX)/lib/libextension_tensor.a \
	$(WAKE_ET_PREFIX)/lib/libexecutorch.a \
	$(WAKE_ET_PREFIX)/lib/libexecutorch_core.a \
	$(WAKE_ET_PREFIX)/lib/libextension_threadpool.a \
	$(WAKE_ET_PREFIX)/lib/libXNNPACK.a \
	$(WAKE_ET_PREFIX)/lib/libxnnpack-microkernels-prod.a \
	$(WAKE_ET_PREFIX)/lib/libpthreadpool.a \
	$(WAKE_ET_PREFIX)/lib/libcpuinfo.a \
	$(WAKE_ET_PREFIX)/lib/libflatccrt.a
ORT_ARCHIVES = \
	$(ORT_BUILD)/libonnxruntime_session.a \
	$(ORT_BUILD)/libonnxruntime_optimizer.a \
	$(ORT_BUILD)/libonnxruntime_providers.a \
	$(ORT_BUILD)/libonnxruntime_graph.a \
	$(ORT_BUILD)/libonnxruntime_framework.a \
	$(ORT_BUILD)/libonnxruntime_common.a \
	$(ORT_BUILD)/libonnxruntime_mlas.a \
	$(ORT_BUILD)/libonnxruntime_util.a \
	$(ORT_BUILD)/libonnxruntime_flatbuffers.a \
	$(ORT_BUILD)/libonnxruntime_lora.a \
	$(ORT_BUILD)/_deps/onnx-build/libonnx.a \
	$(ORT_BUILD)/_deps/onnx-build/libonnx_proto.a \
	$(ORT_BUILD)/_deps/protobuf-build/libprotobuf-lite.a \
	$(ORT_BUILD)/_deps/flatbuffers-build/libflatbuffers.a \
	$(RE2_ARCHIVE)
ORT_ABSEIL = $$(find $(ORT_BUILD)/_deps/abseil_cpp-build -name '*.a')
SHERPA_CXXFLAGS = -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -std=c++17 -O2 \
	-Isrc -Isrc/adapter -I$(SHERPA_PREFIX)/include -I$(ESPEAK_SRC)/src/include \
	-I$(FLITE_SRC)/include
SHERPA_LDFLAGS = -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
	-static -static-libstdc++ -static-libgcc \
	-L$(SHERPA_PREFIX)/lib

$(BUILD)/tts_engine_sherpa.arm.o: $(TTSD_SHERPA_CXX_SOURCES)
	$(CROSS_COMPILE)g++ $(SHERPA_CXXFLAGS) -c $< -o $@

$(BUILD)/stt_engine_sherpa.arm.o: $(STTD_SHERPA_CXX_SOURCES)
	$(CROSS_COMPILE)g++ $(SHERPA_CXXFLAGS) -c $< -o $@

$(BUILD)/ttsd.arm.o: src/adapter/ttsd.c
	$(CROSS_COMPILE)$(CC) -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-D_POSIX_C_SOURCE=200809L -DLE_TTSD_ENGINE_SHERPA -std=c99 -O2 -Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/sttd.arm.o: src/adapter/sttd.c
	$(CROSS_COMPILE)$(CC) -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/adapter_server.arm.o: src/adapter/adapter_server.c
	$(CROSS_COMPILE)$(CC) -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/log.arm.o: src/log.c
	$(CROSS_COMPILE)$(CC) -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Isrc -c $< -o $@

$(BUILD)/libreecho-ttsd-sherpa: $(BUILD)/ttsd.arm.o $(BUILD)/tts_engine_sherpa.arm.o \
		$(BUILD)/adapter_server.arm.o $(BUILD)/log.arm.o
	$(CROSS_COMPILE)g++ $(SHERPA_LDFLAGS) \
		$(BUILD)/ttsd.arm.o $(BUILD)/tts_engine_sherpa.arm.o \
		$(BUILD)/adapter_server.arm.o $(BUILD)/log.arm.o \
		-L$(FLITE_SRC)/build/arm-linux-gnueabihf/lib \
		-lflite_cmu_us_slt -lflite_cmu_us_awb -lflite_cmu_us_rms \
		-lflite_cmu_us_kal -lflite_usenglish -lflite_cmulex \
		-lflite_cmu_indic_lang -lflite_cmu_grapheme_lang \
		-lflite_cmu_indic_lex -lflite_cmu_grapheme_lex -lflite \
		-lsherpa-onnx-c-api -lsherpa-onnx-core -lsherpa-onnx-cxx-api \
		-lespeak-ng -lpiper_phonemize -lssentencepiece_core \
		-lkaldi-native-fbank-core -lkissfft-float \
		-lsherpa-onnx-fst -lsherpa-onnx-fstfar -lsherpa-onnx-kaldifst-core \
		-lkaldi-decoder-core -lucd \
		-Wl,--start-group $(ORT_ARCHIVES) $(ORT_ABSEIL) -Wl,--end-group \
		-lpthread -ldl -lm -o $@

$(BUILD)/libreecho-sttd-sherpa-arm32: $(BUILD)/sttd.arm.o \
		$(BUILD)/stt_engine_sherpa.arm.o $(BUILD)/adapter_server.arm.o
	$(CROSS_COMPILE)g++ $(SHERPA_LDFLAGS) \
		$(BUILD)/sttd.arm.o $(BUILD)/stt_engine_sherpa.arm.o \
		$(BUILD)/adapter_server.arm.o \
		-lsherpa-onnx-c-api -lsherpa-onnx-core -lsherpa-onnx-cxx-api \
		-lkaldi-native-fbank-core -lkissfft-float \
		-lsherpa-onnx-fst -lsherpa-onnx-fstfar \
		-lsherpa-onnx-kaldifst-core -lkaldi-decoder-core \
		-lespeak-ng -lpiper_phonemize -lssentencepiece_core -lucd \
		-Wl,--start-group $(ORT_ARCHIVES) $(ORT_ABSEIL) -Wl,--end-group \
		-lpthread -ldl -lm -o $@

$(BUILD)/test-voice-ns: tests/test_voice_ns.c src/adapter/voice_ns.c src/adapter/voice_ns.h
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -Isrc/adapter $(filter %.c,$^) -lm -o $@

$(BUILD)/test-voice-pipeline-noise: tests/test_voice_pipeline_noise.c \
		src/adapter/voice_pipeline.c src/adapter/voice_stream.c \
		src/adapter/voice_ns.c src/adapter/voice_whisper.c src/adapter/voice_listening_led.c \
		src/adapter/listening_ring.c \
		src/adapter/adapter_client.c src/adapter/adapter_server.c \
		src/json.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -Isrc/adapter $^ -lpthread -lm -o $@

$(BUILD)/test-voice-aec: tests/test_voice_aec.c src/adapter/voice_aec.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(SPEEX_PREFIX)/include \
		$^ $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/test-sbc-codec: tests/test_sbc_codec.c $(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-sdp-wire-format: tests/test_sdp_wire_format.c \
		$(BUILD)/adapter/bt_profile.o $(BUILD)/adapter/radio_resample.o \
		$(BUILD)/adapter/bt_agt.o $(BUILD)/adapter/bt_gadget.o \
		$(BUILD)/log.o \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-bt-a2dp-source: tests/test_bt_a2dp_source.c \
		src/adapter/bt_a2dp_source.c \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-avdtp-wire-format: tests/test_avdtp_wire_format.c \
		$(BUILD)/adapter/bt_profile.o $(BUILD)/adapter/radio_resample.o \
		$(BUILD)/adapter/bt_agt.o $(BUILD)/adapter/bt_gadget.o \
		$(BUILD)/log.o \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-avrcp-wire-format: tests/test_avrcp_wire_format.c \
		$(BUILD)/adapter/bt_profile.o $(BUILD)/adapter/radio_resample.o \
		$(BUILD)/adapter/bt_agt.o $(BUILD)/adapter/bt_gadget.o \
		$(BUILD)/log.o \
		$(BUILD)/adapter/bt-sbc/sbc.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_neon.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_armv6.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_sse.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_mmx.o \
		$(BUILD)/adapter/bt-sbc/sbc_primitives_iwmmxt.o
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-voice-reference: tests/test_voice_reference.c src/adapter/voice_reference.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(SPEEX_PREFIX)/include \
		$^ $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/test-voice-aec-guard: tests/test_voice_aec_guard.c \
		src/adapter/voice_aec_guard.c src/adapter/voice_aec.c \
		src/adapter/voice_reference.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -Isrc/adapter -I$(SPEEX_PREFIX)/include \
		$^ $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/test-spoken-time: tests/test_spoken_time.c src/adapter/spoken_time.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-timezone: tests/test_timezone.c src/timezone.h
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_timezone.c -o $@

$(BUILD)/test-clap-detector: tests/test_clap_detector.c src/adapter/clap_detector.c src/adapter/clap_detector.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/clap_detector.c -lm -o $@

$(BUILD)/test-smoke-alarm-detector: tests/test_smoke_alarm_detector.c src/adapter/smoke_alarm_detector.c src/adapter/smoke_alarm_detector.h
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< src/adapter/smoke_alarm_detector.c -lm -o $@

$(BUILD)/test-wake-led: tests/test_wake_led.c src/adapter/wake_led.c \
		src/adapter/listening_ring.c src/adapter/adapter_client.c \
		src/json.c src/log.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-voice-stream: tests/test_voice_stream.c \
		src/adapter/voice_stream.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-sttd: tests/test_sttd.c src/adapter/adapter_client.c \
		src/log.c $(BUILD)/libreecho-sttd
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_sttd.c \
		src/adapter/adapter_client.c src/log.c -o $@

$(BUILD)/test-llm-provider: tests/test_llm_provider.c \
		src/adapter/llm_provider.c src/adapter/llm_codex.c \
		src/adapter/llm_openai.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/mock-llm-curl: tests/mock_llm_curl.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror $< -o $@

$(BUILD)/mock-audio-adapter: tests/mock_audio_adapter.c \
		src/adapter/adapter_server.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-llm-http: tests/test_llm_http.c src/adapter/llm_http.c \
		$(BUILD)/mock-llm-curl
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_llm_http.c \
		src/adapter/llm_http.c -o $@

$(BUILD)/test-llm-store: tests/test_llm_store.c src/adapter/llm_store.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-agentd: tests/test_agentd.c src/adapter/adapter_client.c \
		src/log.c $(BUILD)/libreecho-agentd $(BUILD)/mock-llm-curl \
		$(BUILD)/mock-audio-adapter $(BUILD)/libreecho-sttd \
		$(BUILD)/mock-voice-source
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_agentd.c \
		src/adapter/adapter_client.c src/log.c -lpthread -o $@

$(BUILD)/test-agentd-voice-history-race: \
		tests/test_agentd_voice_history_race.c \
		src/adapter/adapter_client.c src/adapter/adapter_server.c \
		src/log.c $(BUILD)/libreecho-agentd $(BUILD)/mock-llm-curl
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_agentd_voice_history_race.c \
		src/adapter/adapter_client.c src/adapter/adapter_server.c \
		src/log.c -lpthread -o $@

$(BUILD)/test-stop-intent: tests/test_stop_intent.c src/adapter/stop_intent.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-voice-reply: tests/test_voice_reply.c \
		src/adapter/voice_reply.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-voice-playback: tests/test_voice_playback.c \
		src/adapter/voice_playback.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -lpthread -o $@

$(BUILD)/mock-voice-source: tests/mock_voice_source.c \
		src/adapter/voice_stream.c src/adapter/adapter_server.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -o $@

$(BUILD)/test-voice-pipeline: tests/test_voice_pipeline.c \
		src/adapter/voice_pipeline.c src/adapter/voice_stream.c \
		src/adapter/voice_ns.c \
		src/adapter/voice_whisper.c \
		src/adapter/voice_listening_led.c src/adapter/listening_ring.c \
		src/adapter/adapter_client.c \
		src/json.c $(BUILD)/libreecho-sttd $(BUILD)/mock-voice-source
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_voice_pipeline.c \
		src/adapter/voice_pipeline.c src/adapter/voice_stream.c \
		src/adapter/voice_ns.c \
		src/adapter/voice_whisper.c \
		src/adapter/voice_listening_led.c src/adapter/listening_ring.c \
		src/adapter/adapter_client.c \
		src/json.c src/log.c -lpthread -lm -o $@

$(BUILD)/test-voice-pipeline-stop-window: tests/test_voice_pipeline_stop_window.c \
		src/adapter/voice_pipeline.c src/adapter/voice_stream.c \
		src/adapter/voice_ns.c src/adapter/voice_whisper.c \
		src/adapter/voice_listening_led.c src/adapter/listening_ring.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/json.c $(BUILD)/libreecho-sttd
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_voice_pipeline_stop_window.c \
		src/adapter/voice_pipeline.c src/adapter/voice_stream.c \
		src/adapter/voice_ns.c src/adapter/voice_whisper.c \
		src/adapter/voice_listening_led.c src/adapter/listening_ring.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/json.c src/log.c -lpthread -lm -o $@

$(BUILD)/test-voice-whisper: tests/test_voice_whisper.c \
		src/adapter/voice_whisper.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc tests/test_voice_whisper.c \
		src/adapter/voice_whisper.c -o $@

$(BUILD)/test-config-import-linux: tests/test_config_import_linux.c \
	src/api.c src/backend.c src/backend_mock.c src/backend_linux.c src/event_bus.c \
	src/auth.c src/log.c src/json.c src/config_store.c src/factory_reset.c \
	src/adapter/adapter_client.c src/adapter/wyoming_client.c src/service_env.c \
	src/adapter/timer_schedule.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/backend.c src/backend_mock.c src/backend_linux.c \
		src/event_bus.c src/auth.c src/log.c src/json.c src/config_store.c \
		src/factory_reset.c src/adapter/adapter_client.c \
		src/adapter/wyoming_client.c src/service_env.c \
		src/adapter/timer_schedule.c -o $@

$(BUILD)/test-voice-pipeline-restart: tests/test_voice_pipeline_restart.c \
	src/api.c src/wake_model.c src/wake_model_store.c src/backend.c src/json.c src/config_store.c src/adapter/wyoming_client.c src/service_env.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/backend.c src/json.c src/config_store.c src/adapter/wyoming_client.c src/service_env.c src/adapter/voice_clip_store.c -o $@

$(BUILD)/test-voice-pipeline-env-isolation: tests/test_voice_pipeline_env_isolation.c \
	src/api.c src/wake_model.c src/wake_model_store.c src/backend.c src/json.c src/config_store.c src/adapter/wyoming_client.c src/service_env.c src/adapter/timer_schedule.c src/adapter/voice_clip_store.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/backend.c src/json.c src/config_store.c src/adapter/wyoming_client.c src/service_env.c src/adapter/voice_clip_store.c -o $@

$(BUILD)/test-home-assistant-discovery: tests/test_home_assistant_discovery_lifecycle.c \
	src/api.c src/wake_model.c src/wake_model_store.c src/backend.c src/json.c src/config_store.c src/adapter/wyoming_client.c \
	src/service_env.c src/adapter/timer_schedule.c
	@mkdir -p $(BUILD)
	$(CC) $(CPPFLAGS) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -ffunction-sections -fdata-sections -Wl,--gc-sections \
		-Isrc -Isrc/adapter $< src/backend.c src/json.c src/config_store.c \
		src/service_env.c src/adapter/wyoming_client.c src/adapter/voice_clip_store.c -o $@

$(BUILD)/test-voice-listening-feedback: \
		tests/test_voice_listening_feedback.c \
		src/adapter/voice_listening_led.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

test-voice-listening-feedback: $(BUILD)/test-voice-listening-feedback $(BUILD)/libreecho-esphomed
	./$(BUILD)/test-voice-listening-feedback
	python3 tests/test_voice_listening_callers.py

$(BUILD)/test-listening-ring: tests/test_listening_ring.c \
		src/adapter/listening_ring.c src/json.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc $^ -o $@

$(BUILD)/libreecho-waked: src/adapter/waked.c src/adapter/voice_aec.c \
		src/adapter/voice_aec_guard.c src/adapter/voice_reference.c src/adapter/voice_dsp.c \
		src/adapter/voice_stream.c src/adapter/clap_detector.c src/adapter/wake_arbiter.c \
		src/adapter/smoke_alarm_detector.c \
		src/adapter/wake_led.c src/adapter/listening_ring.c src/adapter/adapter_client.c \
		src/adapter/adapter_server.c src/log.c src/json.c src/wake_model.c src/peer_auth.c src/adapter/voice_clip_store.c
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(SPEEX_PREFIX)/include \
		$(filter %.c,$^) $(SPEEX_PREFIX)/lib/libspeexdsp.a -lm -o $@

$(BUILD)/libreecho-waked-arm32: src/adapter/waked.c src/adapter/voice_aec.c \
		src/adapter/voice_aec_guard.c src/adapter/voice_reference.c src/adapter/voice_dsp.c \
		src/adapter/voice_stream.c src/adapter/clap_detector.c src/adapter/wake_arbiter.c \
		src/adapter/smoke_alarm_detector.c \
		src/adapter/wake_led.c src/adapter/listening_ring.c src/adapter/adapter_client.c src/adapter/adapter_server.c src/log.c src/json.c src/wake_model.c src/peer_auth.c src/adapter/voice_clip_store.c
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O3 \
		-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-ffunction-sections -fdata-sections -Wall -Wextra \
		-Wpedantic -Werror -Isrc -I$(ARM_SPEEX_PREFIX)/include \
		$(filter %.c,$^) $(ARM_SPEEX_PREFIX)/lib/libspeexdsp.a \
		-static -Wl,--gc-sections -lm -o $@

$(BUILD)/wake_engine_executorch.arm.o: src/adapter/wake_engine_executorch.cpp
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ $(WAKE_ET_CXXFLAGS) -c $< -o $@

$(BUILD)/wake_classifier.arm.o: src/adapter/wake_classifier.cpp
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ $(WAKE_ARM_CXXFLAGS) -c $< -o $@

$(BUILD)/wake_features.arm.o: src/adapter/wake_features.S \
		$(WAKE_PTE_DIR)/melspectrogram.pte $(WAKE_PTE_DIR)/embedding.pte
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)gcc -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		'-DWAKE_MEL_PTE="$(WAKE_PTE_DIR)/melspectrogram.pte"' \
		'-DWAKE_EMBEDDING_PTE="$(WAKE_PTE_DIR)/embedding.pte"' \
		-c $< -o $@

WAKE_ENGINE_ARM_OBJECTS = $(BUILD)/wake_engine_executorch.arm.o \
	$(BUILD)/wake_classifier.arm.o $(BUILD)/wake_features.arm.o

$(BUILD)/test_wake_engine.arm.o: tests/test_wake_engine.cpp
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ $(WAKE_ARM_CXXFLAGS) -c $< -o $@

$(BUILD)/test-wake-engine-arm32: $(WAKE_ENGINE_ARM_OBJECTS) \
		$(BUILD)/test_wake_engine.arm.o
	$(CROSS_COMPILE)g++ -march=armv7-a -mfpu=neon-vfpv4 \
		-mfloat-abi=hard -static -static-libstdc++ -static-libgcc \
		-Wl,--gc-sections -o $@ $^ $(WAKE_ET_ARCHIVES) \
		-lpthread -ldl -lm

$(BUILD)/wake-adapter-client-arm32: tests/wake_adapter_client.c \
		src/adapter/adapter_client.c src/log.c
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Os \
		-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-ffunction-sections -fdata-sections -Wall -Wextra \
		-Wpedantic -Werror -Isrc $^ -static \
		-Wl,--gc-sections -o $@

$(BUILD)/stt-stream-file-client-arm32: tests/stt_stream_file_client.c
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -Os \
		-march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard \
		-ffunction-sections -fdata-sections -Wall -Wextra \
		-Wpedantic -Werror $< -static -Wl,--gc-sections -o $@

$(BUILD)/%.wake.arm.o: src/adapter/%.c
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-DLE_WAKE_ENGINE_ONNX \
		'-DLE_WAKE_ENGINE_LABEL="openwakeword-executorch"' -std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -I$(ARM_SPEEX_PREFIX)/include \
		-c $< -o $@

$(BUILD)/waked.wake.arm.o: src/adapter/adapter.h \
	src/adapter/voice_aec.h src/adapter/voice_aec_guard.h src/adapter/voice_dsp.h \
	src/adapter/voice_reference.h src/adapter/voice_stream.h \
	src/adapter/clap_detector.h src/adapter/wake_arbiter.h \
	src/adapter/smoke_alarm_detector.h \
	src/adapter/wake_led.h \
	src/adapter/wake_worker.h src/json.h
$(BUILD)/wake_arbiter.wake.arm.o: src/adapter/wake_arbiter.h src/peer_auth.h
$(BUILD)/voice_aec.wake.arm.o: src/adapter/voice_aec.h
$(BUILD)/voice_aec_guard.wake.arm.o: src/adapter/voice_aec_guard.h \
	src/adapter/voice_aec.h src/adapter/voice_reference.h
$(BUILD)/clap_detector.wake.arm.o: src/adapter/clap_detector.h
$(BUILD)/smoke_alarm_detector.wake.arm.o: src/adapter/smoke_alarm_detector.h
$(BUILD)/voice_reference.wake.arm.o: src/adapter/voice_reference.h
$(BUILD)/voice_dsp.wake.arm.o: src/adapter/voice_dsp.h
$(BUILD)/wake_worker.wake.arm.o: src/adapter/wake_worker.h \
	src/adapter/wake_engine.h
$(BUILD)/wake_led.wake.arm.o: src/adapter/wake_led.h \
	src/adapter/listening_ring.h
$(BUILD)/wake_engine_executorch.arm.o: src/adapter/wake_engine.h \
	src/adapter/wake_classifier.h src/adapter/wake_mel.h src/le_sha256.h
$(BUILD)/wake_classifier.arm.o: src/adapter/wake_classifier.h

$(BUILD)/log.wake.arm.o: src/log.c
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-DLE_WAKE_ENGINE_ONNX -std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/wake_model.wake.arm.o: src/wake_model.c src/wake_model.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/peer_auth.wake.arm.o: src/peer_auth.c src/peer_auth.h src/le_sha256.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-DLE_WAKE_ENGINE_ONNX -std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

$(BUILD)/json.wake.arm.o: src/json.c src/json.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L \
		-DLE_WAKE_ENGINE_ONNX -std=c99 -O3 -march=armv7-a \
		-mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections \
		-fdata-sections -Wall -Wextra -Wpedantic -Werror \
		-Isrc -Isrc/adapter -c $< -o $@

WAKE_DAEMON_ARM_OBJECTS = $(BUILD)/waked.wake.arm.o \
	$(BUILD)/clap_detector.wake.arm.o \
	$(BUILD)/smoke_alarm_detector.wake.arm.o \
	$(BUILD)/voice_aec.wake.arm.o \
	$(BUILD)/voice_aec_guard.wake.arm.o \
	$(BUILD)/voice_reference.wake.arm.o \
	$(BUILD)/voice_dsp.wake.arm.o \
	$(BUILD)/voice_stream.wake.arm.o \
	$(BUILD)/wake_worker.wake.arm.o \
	$(BUILD)/wake_led.wake.arm.o \
	$(BUILD)/wake_arbiter.wake.arm.o \
	$(BUILD)/peer_auth.wake.arm.o \
	$(BUILD)/voice_clip_store.wake.arm.o \
	$(BUILD)/listening_ring.wake.arm.o \
	$(BUILD)/adapter_client.wake.arm.o \
	$(BUILD)/adapter_server.wake.arm.o \
	$(BUILD)/log.wake.arm.o \
	$(BUILD)/json.wake.arm.o \
	$(BUILD)/wake_model.wake.arm.o \
	$(WAKE_ENGINE_ARM_OBJECTS)

$(BUILD)/libreecho-waked-executorch-arm32: $(WAKE_DAEMON_ARM_OBJECTS)
	$(CROSS_COMPILE)g++ -march=armv7-a -mfpu=neon-vfpv4 \
		-mfloat-abi=hard -static -static-libstdc++ -static-libgcc \
		-Wl,--gc-sections -o $@ $^ \
		$(ARM_SPEEX_PREFIX)/lib/libspeexdsp.a \
		$(WAKE_ET_ARCHIVES) -lpthread -ldl -lm

# Dual runtime. Platform supplies the same pinned TFLM inputs as #592; no
# dependencies or models are fetched by this Makefile.
WAKE_TFLM_INCLUDE ?=
WAKE_TFLM_LIB ?=
WAKE_TFLM_FRONTEND_LIB ?=

$(BUILD)/wake_engine_mww.arm.o: src/adapter/wake_engine_mww.cpp src/adapter/wake_engine_mww.h src/adapter/wake_engine_mww_quantize.h src/wake_model_mww.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ $(WAKE_ARM_CXXFLAGS) $(if $(strip $(WAKE_TFLM_INCLUDE)),-isystem $(WAKE_TFLM_INCLUDE)) -c $< -o $@

$(BUILD)/wake_engine_et.dual.arm.o: src/adapter/wake_engine_executorch.cpp src/adapter/wake_engine_et_symbols.h src/adapter/wake_engine.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)g++ $(WAKE_ET_CXXFLAGS) -DLE_WAKE_DUAL_ENGINE -c $< -o $@

$(BUILD)/%.dual.arm.o: src/adapter/%.c
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -DLE_WAKE_ENGINE_ONNX -DLE_WAKE_DUAL_ENGINE -std=c99 -O3 -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections -fdata-sections -Wall -Wextra -Wpedantic -Werror -Isrc -Isrc/adapter -I$(ARM_SPEEX_PREFIX)/include -MMD -MP -c $< -o $@

$(BUILD)/wake_model_mww.dual.arm.o: src/wake_model_mww.c src/wake_model_mww.h src/json.h
	@mkdir -p $(BUILD)
	$(CROSS_COMPILE)$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O3 -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -ffunction-sections -fdata-sections -Wall -Wextra -Wpedantic -Werror -Isrc -c $< -o $@

WAKE_DUAL_ARM_OBJECTS = $(filter-out $(BUILD)/waked.wake.arm.o $(BUILD)/wake_worker.wake.arm.o $(BUILD)/wake_engine_executorch.arm.o,$(WAKE_DAEMON_ARM_OBJECTS)) \
	$(BUILD)/waked.dual.arm.o $(BUILD)/wake_worker.dual.arm.o \
	$(BUILD)/wake_engine_dual.dual.arm.o $(BUILD)/wake_engine_et.dual.arm.o \
	$(BUILD)/wake_engine_mww.arm.o $(BUILD)/wake_model_mww.dual.arm.o

$(BUILD)/libreecho-waked-dual-arm32: $(WAKE_DUAL_ARM_OBJECTS)
	$(CROSS_COMPILE)g++ -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard -static -static-libstdc++ -static-libgcc -Wl,--gc-sections -o $@ $^ $(ARM_SPEEX_PREFIX)/lib/libspeexdsp.a $(WAKE_ET_ARCHIVES) -Wl,--start-group $(WAKE_TFLM_LIB) $(WAKE_TFLM_FRONTEND_LIB) -Wl,--end-group -lpthread -ldl -lm

$(BUILD)/test-wake-model-mww: tests/test_wake_model_mww.c src/wake_model_mww.c src/json.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc $^ -lm -o $@

$(BUILD)/test-wake-engine-mww-quantize: tests/test_wake_engine_mww_quantize.cpp src/adapter/wake_engine_mww_quantize.h
	@mkdir -p $(BUILD)
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc $< -o $@

$(BUILD)/test-wake-runtime-dual: tests/test_wake_runtime_dual.c src/adapter/waked.c src/adapter/wake_worker.c src/adapter/wake_engine_dual.c src/wake_model.c src/json.c src/adapter/adapter_server.c src/adapter/wake_arbiter.c src/peer_auth.c src/adapter/wake_led.c src/adapter/listening_ring.c src/adapter/adapter_client.c src/adapter/clap_detector.c src/adapter/smoke_alarm_detector.c src/adapter/voice_stream.c src/log.c
	@mkdir -p $(BUILD)
	$(CC) -D_POSIX_C_SOURCE=200809L -DLE_WAKE_ENGINE_ONNX -DLE_WAKE_DUAL_ENGINE -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -ffunction-sections -fdata-sections -Wl,--gc-sections -Isrc -Isrc/adapter $(filter-out src/adapter/waked.c,$^) -lpthread -lm -o $@

.PHONY: test-wake-runtime-dual
test-wake-runtime-dual: $(BUILD)/test-wake-model-mww $(BUILD)/test-wake-engine-mww-quantize $(BUILD)/test-wake-runtime-dual
	$(BUILD)/test-wake-runtime-dual
	$(BUILD)/test-wake-model-mww
	$(BUILD)/test-wake-engine-mww-quantize

adapters: $(ADAPTER_TARGETS)

$(BUILD)/adapter/watchdogd.o $(BUILD)/adapter/esphomed.o $(BUILD)/api.o: src/esphome_health.h src/json.h
$(BUILD)/test-voice-pipeline-restart $(BUILD)/test-voice-pipeline-env-isolation $(BUILD)/test-home-assistant-discovery: tests/esphome_process_fixture.h src/esphome_health.h | $(BUILD)/libreecho-esphomed
$(BUILD)/libreecho-waked $(BUILD)/libreecho-waked-arm32: src/json.h src/adapter/wake_worker.h src/adapter/wake_arbiter.h src/peer_auth.h

# -MMD -MP records which headers each object was built from, so editing a
# header rebuilds what included it.  Without this the tree compiled
# cleanly against stale objects: adding a field to struct api_context
# left main.o holding the old layout, and the daemon failed at runtime
# with "Unable to initialise authentication" for no visible reason.
# -MP emits a phony target per header so a deleted or renamed header
# does not wedge the build with "No rule to make target".
$(BUILD)/helix-aac/%.o: third-party/helix-aac/%.c
	@mkdir -p $(BUILD)/helix-aac
	$(CROSS_COMPILE)$(CC) $(CSTD) $(CFLAGS) $(HELIX_AAC_CPPFLAGS) -w -MMD -MP -c $< -o $@

$(BUILD)/adapter/radio_aac.o: CPPFLAGS += $(HELIX_AAC_CPPFLAGS)

# Opus flag stamp. radiod.c and radio_opus.c must always be compiled with the
# same LE_RADIOD_ENABLE_OPUS state, and switching RADIOD_OPUS_PREFIX on or off
# must rebuild both objects rather than reusing one built for the other state
# (a stale `opus:false` after enabling, or a stale `opus:true` after removing
# the prefix). The stamp's content encodes the exact compile flags; it is
# rewritten only when they change, so an unchanged invocation rebuilds nothing.
RADIOD_OPUS_STAMP = $(BUILD)/.radiod-opus-flags
$(RADIOD_OPUS_STAMP): FORCE
	@mkdir -p $(BUILD)
	@printf '%s\n' '$(RADIOD_OPUS_CPPFLAGS)' | cmp -s - $@ || \
		printf '%s\n' '$(RADIOD_OPUS_CPPFLAGS)' > $@

$(BUILD)/adapter/radiod.o $(BUILD)/adapter/radio_opus.o: CPPFLAGS += $(RADIOD_OPUS_CPPFLAGS)
$(BUILD)/adapter/radiod.o $(BUILD)/adapter/radio_opus.o: $(RADIOD_OPUS_STAMP)

.PHONY: FORCE
FORCE:

$(TARGET_STAMP): FORCE
	@mkdir -p $(BUILD)
	@printf '%s\n' '$(TARGET_FLAGS)' | cmp -s - $@ || \
		printf '%s\n' '$(TARGET_FLAGS)' > $@

$(BUILD)/%.o: src/%.c $(TARGET_STAMP)
	@mkdir -p $(BUILD) $(BUILD)/adapter $(BUILD)/adapter/bt-sbc $(dir $@)
	$(CROSS_COMPILE)$(CC) $(CPPFLAGS) $(CSTD) $(WARN) $(CFLAGS) -MMD -MP -Isrc -c $< -o $@

$(BUILD)/backend_linux.o $(BUILD)/backend_mock.o: VERSION src/version.h

# Pull in the header dependencies recorded by -MMD.  Wildcard rather than a
# computed list so it works before anything has been built, and -include so
# a first build with no .d files present is not an error.
-include $(shell find $(BUILD) -name '*.d' 2>/dev/null)

release: clean
	$(MAKE) TARGET="$(TARGET)" CROSS_COMPILE="$(CROSS_COMPILE)" CC="$(CC)" CPPFLAGS='$(CPPFLAGS)' ESPHOMED_NOISE="$(ESPHOMED_NOISE)" ESPHOMED_TLS_PREFIX="$(ESPHOMED_TLS_PREFIX)" ESPHOMED_TLS_LIBS="$(ESPHOMED_TLS_LIBS)" WEB_TLS_LIBS="$(WEB_TLS_LIBS)" RADIOD_TLS_LIBS="$(RADIOD_TLS_LIBS)" CFLAGS="-Os -ffunction-sections -fdata-sections" LDFLAGS="$(GC_LDFLAGS)" $(WEB_TARGET) $(LOGD_TARGET) $(ADAPTER_TARGETS)
	$(MAKE) provenance

provenance:
	@mkdir -p $(BUILD)
	@sh tools/source-provenance.sh --json > $(BUILD)/source-provenance.json

test:
	$(MAKE) clean
	$(MAKE) all
	ESPHOMED_TEST_TLS_PREFIX="$(ESPHOMED_TEST_TLS_PREFIX)" ESPHOMED_CRYPTO_PYTHON="$(ESPHOMED_CRYPTO_PYTHON)" ESPHOMED_AIO_PYTHON="$(ESPHOMED_AIO_PYTHON)" sh tests/run_tests.sh

install: $(WEB_TARGET) $(LOGD_TARGET) adapters stage-web
	install -d $(DESTDIR)$(PREFIX)/sbin $(DESTDIR)$(PREFIX)/share/libreecho/web $(DESTDIR)/etc/libreecho $(DESTDIR)/etc/init.d $(DESTDIR)/var/log/libreecho
	install -m 0755 $(WEB_TARGET) $(DESTDIR)$(PREFIX)/sbin/libreecho-web
	install -m 0755 $(LOGD_TARGET) $(DESTDIR)$(PREFIX)/sbin/libreecho-logd
	install -m 0755 $(ADAPTER_TARGETS) $(DESTDIR)$(PREFIX)/sbin/
	cp -R $(WEB_STAGE)/. $(DESTDIR)$(PREFIX)/share/libreecho/web/
	install -d $(DESTDIR)$(PREFIX)/share/libreecho/sounds
	install -m 0644 sounds/*.raw $(DESTDIR)$(PREFIX)/share/libreecho/sounds/
	install -m 0600 config/defaults.json $(DESTDIR)/etc/libreecho/web-config.json
	install -m 0755 init/libreecho-web.init init/libreecho-logd.init init/libreecho-networkd.init init/libreecho-timed.init init/libreecho-audiod.init init/libreecho-micd.init init/libreecho-ledd.init init/libreecho-buttond.init init/libreecho-watchdogd.init init/libreecho-timerd.init init/libreecho-radiod.init init/libreecho-btd.init init/libreecho-airplayd.init init/libreecho-ttsd.init init/libreecho-waked.init init/libreecho-sttd.init init/libreecho-agentd.init init/libreecho-esphomed.init init/libreecho-mdnsd.init init/libreecho-lived.init $(DESTDIR)/etc/init.d/
	install -m 0644 config/ntp.conf $(DESTDIR)/etc/libreecho/ntp.conf
	install -d $(DESTDIR)/etc/libreecho/avahi-services
	install -m 0644 config/esphome.service $(DESTDIR)/etc/libreecho/avahi-services/esphome.service

clean:
	rm -f $(BUILD)/libreecho-wyomingd $(BUILD)/libreecho-wyomingd-test $(BUILD)/test-wyomingd $(BUILD)/adapter/wyomingd.o
	rm -f $(shell find $(BUILD) -name '*.d' 2>/dev/null)
	rm -f $(BUILD)/.radiod-opus-flags $(BUILD)/.target-flags
	rm -rf $(BUILD)/opus-host-prefix $(BUILD)/led-core $(BUILD)/voice-history-harness $(BUILD)/web
	rm -f $(BUILD)/tls.o $(BUILD)/tls_stub.o
	rm -f $(CAPTURE_MUX_OBJECTS) $(RADIOD_OBJECTS) $(OBJECTS) $(NETWORKD_OBJECTS) $(TIMED_OBJECTS) $(AUDIOD_OBJECTS) $(MICD_OBJECTS) $(LEDD_OBJECTS) \
		$(LOGD_OBJECTS) $(WATCHDOGD_OBJECTS) $(BTD_OBJECTS) $(AIRPLAYD_OBJECTS) $(TTSD_OBJECTS) \
		$(TIMERD_OBJECTS) \
		$(STTD_OBJECTS) $(AGENTD_OBJECTS) $(ESPHOMED_OBJECTS) $(LIVED_OBJECTS) \
		$(ADAPTER_TARGETS) \
		$(WEB_TARGET) $(LOGD_TARGET)
	rm -f $(BUILD)/libreecho-waked $(BUILD)/libreecho-waked-arm32 \
		$(BUILD)/libreecho-waked-executorch-arm32 \
		$(BUILD)/test-voice-aec $(BUILD)/test-voice-reference \
		$(BUILD)/test-voice-aec-guard \
		$(BUILD)/test-voice-ns $(BUILD)/test-voice-pipeline-noise \
		$(BUILD)/test-network-health $(BUILD)/test-gateway-probe \
		$(BUILD)/test-button-settings $(BUILD)/test-alarm-time-consistency $(BUILD)/test-buttond-privacy \
		$(BUILD)/test-buttond-events $(BUILD)/test-buttond-actions \
		$(BUILD)/test-buttond-timing \
		$(BUILD)/test-action-sample \
		$(BUILD)/test-dnd-audio \
		$(BUILD)/test-networkd-health $(BUILD)/test-networkd-ap-scan \
		$(BUILD)/test-backend-linux-wifi-emission \
		$(BUILD)/test_network_recovery $(BUILD)/test-networkd-recovery \
		$(BUILD)/test-backend-linux-timers $(BUILD)/test-backend-linux-simulate $(BUILD)/test-factory-reset \
		$(BUILD)/test-update-identity \
		$(BUILD)/test-thermal-zone-selection \
		$(BUILD)/test-light-sensor \
		$(BUILD)/test-auth-transport $(BUILD)/test-radiod-json \
		$(BUILD)/test-radiod-mp3-frames \
		$(BUILD)/test-http-worker-registry $(BUILD)/test-http-client-state \
		$(BUILD)/test-wake-decode $(BUILD)/test-wake-classifier \
		$(BUILD)/test-wake-led $(BUILD)/test-clap-detector $(BUILD)/test-smoke-alarm-detector $(BUILD)/test-spoken-time $(BUILD)/test-timezone \
		$(BUILD)/test-voice-stream \
		$(BUILD)/test-sttd $(BUILD)/test-llm-provider \
		$(BUILD)/test-llm-http $(BUILD)/mock-llm-curl \
		$(BUILD)/test-wyoming-protocol $(BUILD)/test-esphome-radio-controls \
		$(BUILD)/test-esphome-remote-timer \
		$(BUILD)/test-audiod-review $(BUILD)/test-led-night-review \
		$(BUILD)/mock-audio-adapter \
		$(BUILD)/test-llm-store \
		$(BUILD)/test-agentd \
		$(BUILD)/test-agentd-voice-history-race \
		$(BUILD)/test-live-ring $(BUILD)/test-live-session \
		$(BUILD)/test-live-tools $(BUILD)/test-live-ha $(BUILD)/test-live-audio-out \
		$(BUILD)/test-ws-client $(BUILD)/test-live-dns $(BUILD)/test-lived \
		$(BUILD)/test-voice-reply \
		$(BUILD)/test-voice-playback \
		$(BUILD)/test-voice-listening-feedback \
		$(BUILD)/test-voice-pipeline-restart \
		$(BUILD)/test-voice-whisper \
		$(BUILD)/test-config-import-linux \
		$(BUILD)/test-service-env-isolation \
		$(BUILD)/test-service-cancel-linux \
		$(BUILD)/test-voice-pipeline-env-isolation \
		$(BUILD)/test-voice-pipeline-stop-window \
		$(BUILD)/test-home-assistant-discovery \
		$(BUILD)/libreecho-sttd-sherpa-arm32 \
		$(BUILD)/sttd.arm.o $(BUILD)/stt_engine_sherpa.arm.o \
		$(BUILD)/test-wake-engine-arm32 $(BUILD)/wake-adapter-client-arm32 \
		$(BUILD)/stt-stream-file-client-arm32 \
		$(BUILD)/*.wake.arm.o $(WAKE_ENGINE_ARM_OBJECTS) \
		$(BUILD)/test_wake_engine.arm.o

# Runs the real HTTP request processor with isolated mock device operations.
$(BUILD)/test-setup-workers: tests/test_setup_workers.c src/http_server.c src/http_config_worker.inc $(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS))
	$(CC) -D_POSIX_C_SOURCE=200809L $(CSTD) $(WARN) -Werror -Isrc -Isrc/adapter $< $(filter-out $(BUILD)/main.o $(BUILD)/http_server.o,$(OBJECTS)) $(LDFLAGS) $(WEB_TLS_LIBS) -lm -lpthread -o $@
