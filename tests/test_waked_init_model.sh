#!/bin/sh
# Owner-staged wake model selection in init/libreecho-waked.init: a valid
# selection runs the stock detector against it, and every kind of bad
# selection, including one that fails to load, falls back to the stock model.
set -eu

T=$(mktemp -d /tmp/libreecho-waked-init-XXXXXX)
INIT=$(pwd)/init/libreecho-waked.init
cleanup() {
    if [ -s "$T/waked.pid" ]; then kill "$(cat "$T/waked.pid")" 2>/dev/null || true; fi
    rm -rf "$T"
}
trap cleanup EXIT

mkdir -p "$T/bin" "$T/root/usr/local/sbin" "$T/models"
SHARE=$T/root/usr/local/share/libreecho
STOCK=$SHARE/openwakeword
model() {
    mkdir -p "$1"
    for f in melspectrogram.onnx embedding_model.onnx alexa_v0.1.onnx; do
        echo onnx >"$1/$f"
    done
}
model "$STOCK"
: >"$T/payload"
printf '#!/bin/sh\nexit 0\n' >"$T/bin/mount"
cp "$T/bin/mount" "$T/bin/umount"
cat >"$T/bin/start-stop-daemon" <<'EOF'
#!/bin/sh
mode=; pidfile=; daemon=
while [ "$#" -gt 0 ]; do
    case "$1" in
        -S) mode=start ;; -K) mode=stop ;;
        -p) pidfile=$2; shift ;; -x) daemon=$2; shift ;;
        -R) shift ;; --) shift; break ;;
    esac
    shift
done
if [ "$mode" = stop ]; then
    kill "$(cat "$pidfile")" 2>/dev/null || true
    exit 0
fi
"$daemon" "$@" </dev/null >/dev/null 2>&1 &
echo "$!" >"$pidfile"
EOF
# Records its arguments; a model directory named bad-load fails like an
# unloadable model does, by exiting at startup.
cat >"$T/root/usr/local/sbin/libreecho-waked" <<EOF
#!/bin/sh
echo "\$*" >>"$T/args"
case "\$*" in *"/bad-load "*) exit 1 ;; esac
exec sleep 20
EOF
chmod +x "$T/bin/"* "$T/root/usr/local/sbin/libreecho-waked"
python3 -c 'import socket,sys; socket.socket(socket.AF_UNIX).bind(sys.argv[1])' "$T/mic.sock"

run() {
    PATH="$T/bin:$PATH" PAYLOAD="$T/payload" RUNTIME_ROOT="$T/root" \
    PIDFILE="$T/waked.pid" LOGFILE="$T/waked.log" SOCKET="$T/wake.sock" \
    MIC_SOCKET="$T/mic.sock" REFERENCE_SOCKET="$T/ref.sock" \
    VAD_FLOOR_FILE="$T/none" AEC_FILE="$T/none" DUMP_FILE="$T/none" \
    WAKE_MODEL_FILE="$T/wake-model" WAKE_MODEL_BASE="$T/models" \
    WAKE_SECOND_FILE="$T/wake-second" \
    WAKE_MODEL_SETTLE_SECONDS=1 timeout 20 sh "$INIT" "$1" 2>>"$T/stderr"
}

# expect <case> <model-dir> [<model-dir> ...]: each start's --model-dir, in order.
expect() {
    name=$1; shift
    : >"$T/args"
    run start
    count=0
    for dir in "$@"; do
        count=$((count + 1))
        line=$(sed -n "${count}p" "$T/args")
        case "$line" in
            *"--model-dir $dir "*) ;;
            *) echo "FAIL $name: start $count used: $line" >&2; cat "$T/stderr" >&2; exit 1 ;;
        esac
    done
    [ "$(wc -l <"$T/args")" -eq "$count" ] || {
        echo "FAIL $name: expected $count start(s)" >&2; cat "$T/args" >&2; exit 1; }
    run status >/dev/null || { echo "FAIL $name: waked not running" >&2; exit 1; }
    run stop
    echo "waked init: $name"
}

expect "legacy single-engine payload" "$STOCK"
if grep -Eq -- '--mww-model-dir|--config ' "$T/args"; then
    echo "FAIL: legacy daemon received dual-only options" >&2; exit 1
fi
mkdir -p "$STOCK/microwakeword/alexa"
expect "legacy nested dual payload" "$STOCK"
grep -Fq -- "--mww-model-dir $STOCK/microwakeword/alexa --config " "$T/args"

STOCK=$SHARE/wakeword/openwakeword
MWW=$SHARE/wakeword/microwakeword/alexa
mkdir -p "$MWW"
if run start; then
    echo "FAIL: incomplete new payload borrowed old models" >&2; exit 1
fi
model "$STOCK"
expect "sibling model directories take precedence" "$STOCK"
grep -Fq -- "--mww-model-dir $MWW --config " "$T/args"
MODEL_ROOT=$SHARE/openwakeword MWW_MODEL_ROOT=$T/override expect "explicit overrides" "$SHARE/openwakeword"
grep -Fq -- "--mww-model-dir $T/override --config " "$T/args"

model "$T/models/mine"
echo mine >"$T/wake-model"
expect "a staged model is selected" "$T/models/mine"

echo "../mine" >"$T/wake-model"
expect "a path-like model name falls back to stock" "$STOCK"

model "$T/models/partial"
rm "$T/models/partial/alexa_v0.1.onnx"
echo partial >"$T/wake-model"
expect "an incomplete model falls back to stock" "$STOCK"

model "$T/models/linked"
rm "$T/models/linked/alexa_v0.1.onnx"
ln -s "$STOCK/alexa_v0.1.onnx" "$T/models/linked/alexa_v0.1.onnx"
echo linked >"$T/wake-model"
expect "a symlinked model file falls back to stock" "$STOCK"

model "$T/models/bad-load"
echo bad-load >"$T/wake-model"
expect "a model that fails to load restarts on stock" "$T/models/bad-load" "$STOCK"
grep -q "owner-staged model failed to start; using stock model" "$T/stderr"

# expect_second <case> <folder-or-empty>: the last start's --second-model-dir,
# or none when empty. The second word never changes the primary model.
expect_second() {
    name=$1; folder=$2
    : >"$T/args"
    run start
    line=$(tail -n 1 "$T/args")
    if [ -n "$folder" ]; then
        case "$line" in
            *"--second-model-dir $folder"*) ;;
            *) echo "FAIL $name: $line" >&2; cat "$T/stderr" >&2; exit 1 ;;
        esac
    else
        case "$line" in
            *--second-model-dir*) echo "FAIL $name: $line" >&2; exit 1 ;;
        esac
    fi
    run stop
    echo "waked init: $name"
}

rm -f "$T/wake-model"
rm -f "$T/wake-second"
expect_second "no second word file runs one word" ""
echo mine >"$T/wake-second"
expect_second "a staged folder is the second word" "$T/models/mine"
echo "../mine" >"$T/wake-second"
expect_second "a path-like second word is ignored" ""
echo linked >"$T/wake-second"
expect_second "a second word with a symlinked classifier is ignored" ""
echo missing >"$T/wake-second"
expect_second "a second word with no folder is ignored" ""
