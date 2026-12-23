#!/bin/sh
set -eu
work=$(mktemp -d "${TMPDIR:-/tmp}/agent-live.XXXXXX")
trap 'rm -rf "$work"' EXIT
cc -std=c99 -D_POSIX_C_SOURCE=200809L -Isrc -c src/json.c -o "$work/json.o"
cc -std=c99 -Isrc -c src/adapter/llm_http.c -o "$work/http.o"
c++ -D_DARWIN_C_SOURCE -std=c++17 -Wall -Wextra -Werror -Isrc -Isrc/adapter tests/test_agent_live.cpp \
    '-DLE_AGENT_KEY="fixture.key"' src/adapter/agent_live.cpp src/adapter/agent_signaling.cpp \
    "$work/json.o" "$work/http.o" -o "$work/check"
(cd "$work" && ./check)
