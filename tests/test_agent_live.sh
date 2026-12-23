#!/bin/sh
set -eu
work=$(mktemp -d "${TMPDIR:-/tmp}/agent-live.XXXXXX")
trap 'rm -rf "$work"' EXIT
cc -std=c99 -D_POSIX_C_SOURCE=200809L -Isrc -c src/json.c -o "$work/json.o"
cc -std=c99 -Isrc -c src/adapter/llm_http.c -o "$work/http.o"
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Isrc -c src/adapter/adapter_client.c -o "$work/client.o"
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Isrc -c src/log.c -o "$work/log.o"
cc -D_POSIX_C_SOURCE=200809L -std=c99 -Isrc -c src/adapter/timer_schedule.c -o "$work/schedule.o"
set -- '-DLE_AGENT_OPERATIONS="./operations"' '-DLE_AGENT_HOME="./home.json"' \
    '-DLE_AGENT_HOME_TOKEN="./home.token"' '-DLE_AGENT_TOOLS="fixture.tools"' '-DLE_AGENT_KEY="fixture.key"' \
    src/adapter/agent_live.cpp src/adapter/agent_delegate.cpp src/adapter/agent_tools.cpp \
    src/adapter/agent_proposal.cpp src/adapter/agent_actions.cpp src/adapter/agent_home.cpp \
    "$work/schedule.o" "$work/json.o" "$work/http.o" "$work/client.o" "$work/log.o" -pthread
c++ -D_DARWIN_C_SOURCE -std=c++17 -Wall -Wextra -Werror -Isrc -Isrc/adapter tests/test_agent_live.cpp \
    src/adapter/agent_signaling.cpp "$@" -o "$work/check"
(cd "$work" && ./check)
c++ -D_DARWIN_C_SOURCE -std=c++17 -Wall -Wextra -Werror -Isrc -Isrc/adapter \
    tests/test_agent_delegate.cpp src/adapter/agent_signaling.cpp "$@" -o "$work/delegate"
(cd "$work" && ./delegate)
c++ -D_DARWIN_C_SOURCE -std=c++17 -Wall -Wextra -Werror -Isrc -Isrc/adapter \
    tests/test_agent_tools.cpp "$@" -o "$work/tools"
(cd "$work" && ./tools)
c++ -D_DARWIN_C_SOURCE -std=c++17 -Wall -Wextra -Werror -Isrc -Isrc/adapter \
    tests/test_agent_actions.cpp "$@" -o "$work/actions"
time_flags=
if [ "$(uname -s)" = Darwin ]; then time_flags="-D_DARWIN_C_SOURCE -Dst_mtim=st_mtimespec"; fi
cc -std=c99 -D_POSIX_C_SOURCE=200809L $time_flags -Isrc src/adapter/timerd.c \
    src/adapter/adapter_server.c "$work/schedule.o" "$work/client.o" "$work/json.o" \
    "$work/log.o" -lpthread -lm -o "$work/timerd"
test_actions=$PWD/tests/test_agent_actions.py
(cd "$work" && python3 -B "$test_actions")
c++ -D_DARWIN_C_SOURCE -std=c++17 -Wall -Wextra -Werror -Isrc -Isrc/adapter \
    '-DLE_AGENT_CONVERSATIONS="./timeline"' tests/test_agent_archive.cpp \
    src/adapter/agent_archive.cpp -o "$work/archive"
(cd "$work" && ./archive)

# Use two public system roots. No network or signing keys are needed.
export LE_AGENT_CA_BUNDLE="$work/roots.pem"
python3 -B - >"$LE_AGENT_CA_BUNDLE" <<'PY'
import ssl
roots = ssl.create_default_context().get_ca_certs(binary_form=True)
assert len(roots) >= 2
for cert in roots[:2]:
    print(ssl.DER_cert_to_PEM_cert(cert))
PY
index=$work/index
sh tools/agent-ca-index stage "$LE_AGENT_CA_BUNDLE" "$index"
selected() {
    sh tools/agent-ca-index run "$index" sh -c 'printf "%s" "$LE_AGENT_CA_BUNDLE"'
}
test "$(selected)" = "capath:$index/roots"
cp "$LE_AGENT_CA_BUNDLE" "$work/original"
printf '\n# rotated\n' >>"$LE_AGENT_CA_BUNDLE"
test "$(selected)" = "$LE_AGENT_CA_BUNDLE"
mv "$work/original" "$LE_AGENT_CA_BUNDLE"
set -- "$index"/roots/*
test "$#" -eq 2
cp "$1" "$index/roots/01234567.3"
test "$(selected)" = "$LE_AGENT_CA_BUNDLE"
rm "$index/roots/01234567.3"
mkdir "$index/roots/01234567.3"
test "$(selected)" = "$LE_AGENT_CA_BUNDLE"
rmdir "$index/roots/01234567.3"
mkfifo "$index/roots/01234567.3"
test "$(selected)" = "$LE_AGENT_CA_BUNDLE"
rm "$index/roots/01234567.3"
mv "$1" "$work/saved"
ln -s "$work/saved" "$1"
test "$(selected)" = "$LE_AGENT_CA_BUNDLE"
rm "$1"
test "$(selected)" = "$LE_AGENT_CA_BUNDLE"
cp "$2" "$1"
test "$(selected)" = "$LE_AGENT_CA_BUNDLE"
mv "$work/saved" "$1"
test "$(selected)" = "capath:$index/roots"
echo 'agentd issuer lookup, rotated bundle and index integrity: ok'
