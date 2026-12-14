#!/bin/sh
set -eu
mkdir -p build

# P316 regression: a manual OTA upload whose installer dies with
# ERROR:generation_not_assembled must report a distinct, actionable message at
# the actual renderer (the upload toast reads error.message), not the generic
# signature-failure wording. The harness compiles the real helpers extracted
# from src/http_server.c, so it cannot pass against a stale copy of the mapping.
python3 - <<'PY'
from pathlib import Path
src = Path('src/http_server.c').read_text()
lines = src.splitlines()

def extract(signature):
    for line in lines:
        if line.startswith(signature):
            return line
    raise SystemExit('signature not found: ' + signature)

upload = extract('static int stream_update_upload(')
start = upload.index('update_error_reason(fd,400,"update_rejected",')
statement = upload[start:upload.index(');goto done;', start)+2]

parts = [
    '#include <fcntl.h>\n#include <stdio.h>\n#include <string.h>\n#include <unistd.h>\n',
    'static char captured[2048];static int captured_status;\n',
    'static void response(int fd,int code,const char*type,const void*body,size_t n){(void)fd;(void)type;captured_status=code;size_t m=n<sizeof(captured)-1?n:sizeof(captured)-1;memcpy(captured,body,m);captured[m]=0;}\n',
]
for signature in ('static void update_error(', 'static void update_error_reason(',
                  'static void update_failure_reason('):
    parts.append(extract(signature) + '\n')
parts.append('''int main(int argc, char **argv){
    (void)argc;
    char reason[64];
    int f = open(argv[2], O_RDONLY);
    if (f < 0) return 2;
    update_failure_reason(f, reason, sizeof(reason));
    close(f);
    if (!reason[0]) { printf("PARSED=(none)\\n"); return 3; }
    int fd = 1;
    ''' + statement + '''
    printf("STATUS=%d BODY=%s\\n", captured_status, captured);
    return 0;
}
''')
Path('build/test-update-upload-reason-messages.c').write_text(''.join(parts))
PY
cc -std=c99 -Wall -Wextra -Werror -o build/test-update-upload-reason-messages build/test-update-upload-reason-messages.c

# Feed installer stderr shaped like the real updater output and require the
# three outcomes to stay distinct: incomplete bundle, bad signature, channel
# mismatch, plus the parser's no-token path staying on the generic message.
check_body() {
    printf '%s' "$1" | grep -Fq "\"reason\":\"$2\"" || { echo "missing reason $2 in: $1" >&2; return 1; }
    printf '%s' "$1" | grep -Fq "\"message\":\"$3\"" || { echo "wrong message for $2 in: $1" >&2; return 1; }
}
for token in generation_not_assembled package_signature manifest_update_channel_mismatch; do
    printf 'installer noise line\nERROR:%s\n' "$token" > build/update-upload-stderr.txt
    out=$(build/test-update-upload-reason-messages "$token" build/update-upload-stderr.txt)
    case "$out" in STATUS=400*) ;; *) echo "unexpected status: $out" >&2; exit 1 ;; esac
    body=${out#STATUS=400 BODY=}
    case "$token" in
        generation_not_assembled)
            check_body "$body" "$token" 'Required update files are missing. Use the online updater to download and install this release.' ;;
        package_signature)
            check_body "$body" "$token" 'The signed update failed verification or installation' ;;
        manifest_update_channel_mismatch)
            check_body "$body" "$token" 'The update targets a different release channel than this device' ;;
    esac
done
printf 'installer failed without a reason\n' > build/update-upload-stderr.txt
out=$(build/test-update-upload-reason-messages no-token build/update-upload-stderr.txt || true)
case "$out" in PARSED='(none)') ;; *) echo "expected no-token parse to stay empty, got: $out" >&2; exit 1 ;; esac
rm -f build/test-update-upload-reason-messages build/test-update-upload-reason-messages.c build/update-upload-stderr.txt
echo 'update upload reason messages: ok'
