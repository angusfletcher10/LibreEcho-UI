"""Verified, one-way import of private Dot call archives over USB.

The HTTP service only reads local entries. Device filenames are generated
from validated numeric call IDs and never taken from a browser path.
"""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import subprocess
import sys
import tempfile
import threading

if __package__:
    from . import feed
else:
    import feed

ID = re.compile(r'[1-9][0-9]{0,15}-[1-9][0-9]{0,18}-(?:0|[1-9][0-9]{0,15})')
HASH = re.compile('[0-9a-f]{64}')
JSON_LIMIT = 128*1024
AUDIO_LIMIT = 120*16000*4+44
ERRORS = (OSError, ValueError, KeyError, TypeError, AttributeError,
          RecursionError, subprocess.SubprocessError)
DEVICE = '/data/libreecho/agentd/conversations.jsonl.d'
CHECK = r"""
set -eu
grep -qx target_id=biscuit /etc/libreecho/target
grep -qx PARTNAME=expdb /sys/class/block/mmcblk0p7/uevent
test "$(od -An -tx1 -N16 /dev/mmcblk0p7 | tr -d ' \n' | cut -c1-8)" = 88168858
test ! -L /data/libreecho/agentd
test "$(stat -c '%u:%a' /data/libreecho/agentd)" = 0:700
"""
CHECK_DIR = f"""
test ! -L {DEVICE}
cd {DEVICE}
test "$(stat -c '%u:%a' .)" = 0:700
private() {{
    test ! -L "$1" && test -f "$1" && test "$(stat -c '%u:%a:%h' "$1")" = 0:600:1
}}
"""


def directory():
    base = (Path.home()/'Library/Application Support' if sys.platform == 'darwin'
            else Path(os.environ.get('XDG_DATA_HOME') or Path.home()/'.local/share'))
    return base/'LibreEcho'/'Conversations'


def call_id(value):
    if not isinstance(value, str) or not ID.fullmatch(value):
        raise ValueError('Invalid archive ID')
    return value


def entry_id(row):
    return call_id('{started_ms}-{capture_id}-{trigger_sample}'.format(**row))


def parse(data, key):
    raw = json.loads(data.decode('utf-8'))
    summary = feed.conversation(raw['summary'])
    if (type(raw.get('v')) is not int or raw['v'] != 1 or summary['state'] != 'ended'
            or entry_id(summary) != key):
        raise ValueError('Archive clock mismatch')
    feed.validate_rows(raw['deltas'])
    feed.validate_rows(raw['events'], True)
    if (len(raw['deltas']) != summary['fragments'] or
            len(raw['events']) != summary.get('events', 0) or
            raw['events_dropped'] != summary.get('events_dropped', 0) or
            any(type(raw[k]) is not int for k in ('audio_frames', 'rendered_frames', 'events_dropped'))
            or not 0 <= raw['rendered_frames'] <= raw['audio_frames'] <= 120*16000 or
            raw['audio_frames'] % 256 or raw['rendered_frames'] % 256):
        raise ValueError('Archive row count mismatch')
    status = raw['audio_status']
    if ((raw['audio_frames'] and status not in ('partial', 'stereo' if raw['rendered_frames'] else 'mic')) or
            (not raw['audio_frames'] and status not in
             ('earlier', 'unconnected', 'interrupted', 'unavailable', 'quota', 'failed'))):
        raise ValueError('Archive track mismatch')
    return dict(id=key, summary=summary, **{k: raw[k] for k in (
        'deltas', 'events', 'events_dropped', 'audio_status', 'audio_frames', 'rendered_frames')})


def validate_wav(data, frames):
    size = 4*frames
    header = struct.pack('<4sI8sIHHIIHH4sI', b'RIFF', 36+size, b'WAVEfmt ', 16,
                         1, 2, 16000, 64000, 4, 16, b'data', size)
    if not frames or len(data) != 44+size or not data.startswith(header):
        raise ValueError('Wrong call recording format or duration')


class Dot:
    @staticmethod
    def shell(command):
        # Older USB shells can report success even when a remote test failed.
        result = subprocess.run(['adb', '-d', 'shell', CHECK + command + '\necho DONE'],
                                timeout=12, check=True, capture_output=True)
        lines = result.stdout.decode('ascii').splitlines()
        if not lines or lines[-1] != 'DONE':
            raise ConnectionError('Incomplete USB operation')
        return lines[:-1]

    def pending(self):
        lines = self.shell(CHECK_DIR + r"""
for file in *.json; do
    test -e "$file" || continue
    private "$file"
    key=${file%.json}
    audio=0
    if test -e "$key.wav" || test -L "$key.wav"; then
        private "$key.wav"
        audio=1
    fi
    printf '%s %s\n' "$key" "$audio"
done
""")
        result = {}
        for line in lines:
            key, flag = line.split()
            if flag not in ('0', '1') or key in result or len(result) >= 64:
                raise ValueError('Unrecognized archive inventory')
            result[call_id(key)] = flag == '1'
        return result

    def hashes(self, key, audio):
        call_id(key)
        command = CHECK_DIR
        for ext, limit in [('json', JSON_LIMIT)] + ([('wav', AUDIO_LIMIT)] if audio else []):
            name = f'{key}.{ext}'
            command += f"""private {name}
test "$(stat -c %s {name})" -le {limit}
sha256sum {name} | cut -d' ' -f1
"""
        values = self.shell(command)
        if len(values) != 1+int(audio) or not all(HASH.fullmatch(h) for h in values):
            raise ValueError('No verified device checksum')
        return values

    @staticmethod
    def pull(key, stage, audio):
        call_id(key)
        for ext, filename in [('json', 'conversation.json'), ('wav', 'audio.wav')][:1+int(audio)]:
            subprocess.run(['adb', '-d', 'pull', f'{DEVICE}/{key}.{ext}', str(stage/filename)],
                           capture_output=True, timeout=25, check=True)

    def acknowledge(self, key, hashes):
        # Recheck both immutable files and the physical target in this
        # very shell. Never unlink JSON, a pending write or a glob.
        call_id(key)
        if len(hashes) != 2 or not all(HASH.fullmatch(h) for h in hashes):
            raise ValueError('Missing verification')
        self.shell(CHECK_DIR + f"""
private {key}.json && private {key}.wav &&
test "$(sha256sum {key}.json | cut -d' ' -f1)" = {hashes[0]} &&
test "$(sha256sum {key}.wav | cut -d' ' -f1)" = {hashes[1]} &&
rm {key}.wav && test ! -e {key}.wav || exit 1
""")


def private_dir(path):
    st = path.lstat()
    if (not stat.S_ISDIR(st.st_mode) or st.st_uid != os.geteuid() or
            stat.S_IMODE(st.st_mode) != 0o700):
        raise ValueError('Unsafe archive directory')


def sync_dir(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def read(path, limit, commit=False):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, 'rb') as src:
        st = os.fstat(fd)
        if (not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid() or
                st.st_nlink != 1 or not 0 < st.st_size <= limit):
            raise ValueError('Unsafe archive file')
        if commit:
            os.fchmod(fd, 0o600)
            os.fsync(fd)
            if hasattr(fcntl, 'F_FULLFSYNC'):
                fcntl.fcntl(fd, fcntl.F_FULLFSYNC)
        elif stat.S_IMODE(st.st_mode) != 0o600:
            raise ValueError('Public archive file')
        data = src.read(limit+1)
        if len(data) != st.st_size:
            raise ValueError('Short read')
        return data


def checked_files(folder, key, want_audio=False, commit=False):
    private_dir(folder)
    hashes = read(folder/'checksums', 132, commit).decode('ascii').splitlines()
    if len(hashes) not in (1, 2) or not all(HASH.fullmatch(h) for h in hashes):
        raise ValueError('Invalid manifest')
    data = read(folder/'conversation.json', JSON_LIMIT, commit)
    if hashlib.sha256(data).hexdigest() != hashes[0]:
        raise ValueError('Invalid transcript checksum')
    item = parse(data, key)
    item['audio'] = len(hashes) == 2
    audio = None
    if item['audio'] and want_audio:
        audio = read(folder/'audio.wav', AUDIO_LIMIT, commit)
        if hashlib.sha256(audio).hexdigest() != hashes[1]:
            raise ValueError('Invalid recording checksum')
        validate_wav(audio, item['audio_frames'])
    return item, audio, hashes


def index_row(item):
    c = item['summary']
    # Give each conversation a recognizable first line. Keep the full text
    # and detailed diagnostics out of the index.
    preview = ''
    for side, _, _, _, text in item['deltas']:
        if side == 'U':
            preview += text
        elif preview:
            break
        if len(preview) >= 100:
            break
    return dict(id=item['id'], audio=item['audio'], preview=preview[:100].strip(),
                **{k: c[k] for k in ('started_ms', 'reason', 'elapsed_ms',
                                     'azimuth_deg', 'fragments')})


class Library:
    def __init__(self, root=None, device=None):
        self.root = root if root is not None else directory()
        self.device = device or Dot()
        self.rows = {}
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.status = 'starting'
        self.problems = 0
        self.invalid = set()
        self.thread = None

    def prepare(self):
        self.root.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        parent = self.root.parent.lstat()
        if (not stat.S_ISDIR(parent.st_mode) or parent.st_uid != os.geteuid() or
                parent.st_mode & 0o022):
            raise ValueError('Unsafe archive location')
        self.root.mkdir(mode=0o700, exist_ok=True)
        private_dir(self.root)

    def cache(self, item):
        with self.lock:
            self.rows[item['id']] = index_row(item)
            self.invalid.discard(item['id'])

    def load(self):
        self.prepare()
        for path in self.root.iterdir():
            if ID.fullmatch(path.name):
                try:
                    self.cache(checked_files(path, path.name)[0])
                except ERRORS:
                    self.invalid.add(path.name)

    def copy(self, key, audio):
        folder = self.root/call_id(key)
        hashes = self.device.hashes(key, audio)
        if len(hashes) != 1+int(audio) or not all(HASH.fullmatch(h) for h in hashes):
            raise ValueError('Missing device checksum')
        if not os.path.lexists(folder):
            # A partial pull is never visible. Staging and the final path
            # share a filesystem. Fail closed on storage or sync errors.
            with tempfile.TemporaryDirectory(dir=self.root, prefix='.import-') as temp:
                stage = Path(temp)/'entry'
                stage.mkdir(mode=0o700)
                self.device.pull(key, stage, audio)
                with (stage/'checksums').open('xb') as f:
                    f.write(('\n'.join(hashes)+'\n').encode('ascii'))
                checked_files(stage, key, want_audio=True, commit=True)
                sync_dir(stage)
                if os.path.lexists(folder):
                    raise FileExistsError
                stage.rename(folder)
        # Repeat the durable read even on a retry. A process can die between
        # the local rename and the remote acknowledgement.
        private_dir(self.root)
        sync_dir(self.root)
        item, _, actual = checked_files(folder, key, want_audio=audio)
        if actual != hashes:
            raise ValueError('Archive conflict')
        self.cache(item)
        if audio and not self.stop.is_set():
            self.device.acknowledge(key, actual)

    def run_once(self):
        self.prepare()
        fd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            pending = self.device.pending()
            problems = 0
            for key, audio in sorted(pending.items(), reverse=True):
                if self.stop.is_set():
                    return
                if key in self.rows and not audio and (self.root/key).exists():
                    continue
                self.status = 'copying'
                try:
                    self.copy(key, audio)
                except ERRORS:
                    problems += 1
            self.problems = problems
            self.status = 'attention' if problems or self.invalid else 'ready'
        finally:
            os.close(fd)

    def run(self):
        try:
            self.load()
        except ERRORS:
            self.status = 'storage'
            return
        while not self.stop.is_set():
            try:
                self.run_once()
            except BlockingIOError:
                self.status = 'busy'
            except ERRORS:
                self.status = 'offline'
            self.stop.wait(6)

    def start(self):
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def close(self):
        self.stop.set()
        if self.thread:
            # A bounded pull may still be finishing. The stop flag prevents
            # a later acknowledgement after the server starts shutting down.
            self.thread.join(timeout=3)

    def index(self, offset=0):
        with self.lock:
            rows = sorted(self.rows.values(), key=lambda row: row['started_ms'], reverse=True)
            return dict(status=self.status, problems=max(self.problems, len(self.invalid)),
                        total=len(rows), entries=rows[offset:offset+80])

    def get(self, key, audio=False):
        private_dir(self.root)
        item, data, _ = checked_files(self.root/call_id(key), key, audio)
        if audio and data is None:
            raise FileNotFoundError
        return data if audio else item
