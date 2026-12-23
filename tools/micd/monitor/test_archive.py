"""Synthetic media only. No ADB service, speakers or microphones."""
from contextlib import contextmanager
import http.client
import re
import select
import sys
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from . import archive

KEY = '1000-12345-256'


def fixture():
    summary = dict(state='ended', started_ms=1000, trigger_sample=256, source_id=2,
                   capture_id='12345', emitted_sample=512, fragments=2, dropped=0,
                   events=1, events_dropped=0, azimuth_deg=60, elapsed_ms=3000,
                   ready_ms=900, queue_ms=16, peak_ms=900, sent_ms=2980, write_errno=0,
                   reason='button', speakers=[[950, 'U'], [2500, 'A']], changes=2)
    entry = dict(v=1, summary=summary, deltas=[['U', 0, 120, 950, 'Test question'],
                 ['A', 500, 750, 1200, 'Sample reply']], events=[[995, 'session.started', -1]],
                 events_dropped=0, audio_status='stereo', audio_frames=256, rendered_frames=256)
    wav = struct.pack('<4sI8sIHHIIHH4sI', b'RIFF', 1060, b'WAVEfmt ', 16, 1, 2,
                      16000, 64000, 4, 16, b'data', 1024) + bytes(1024)
    return entry, wav


class Device:
    def __init__(self):
        self.entry, self.wav = fixture()
        self.acked = self.pulls = 0
        self.cut = False
        self.crash = False
        self.link = False
        self.held = True

    def pending(self):
        return {KEY: self.held}

    def hashes(self, key, audio):
        assert key == KEY
        return [hashlib.sha256(data).hexdigest() for data in
                (json.dumps(self.entry).encode(), self.wav)[:1+int(audio)]]

    def pull(self, key, stage, audio):
        self.pulls += 1
        (stage/'conversation.json').write_text(json.dumps(self.entry))
        if self.link:
            (stage/'audio.wav').symlink_to(stage/'conversation.json')
        elif audio:
            (stage/'audio.wav').write_bytes(self.wav[:-2] if self.cut else self.wav)

    def acknowledge(self, key, hashes):
        if self.crash:
            raise ConnectionError
        assert self.held and hashes == self.hashes(key, True)
        self.acked += 1
        self.held = False


@contextmanager
def setup():
    with tempfile.TemporaryDirectory() as base:
        device = Device()
        root = Path(base)/'private'/'library'
        library = archive.Library(root, device)
        library.load()
        yield device, root, library


class Archive(unittest.TestCase):
    def test_retry_after_rename_verifies_both_tracks_then_removes_once(self):
        with setup() as (device, root, library):
            device.crash = True
            library.run_once()
            self.assertEqual((device.acked, device.pulls, library.status), (0, 1, 'attention'))
            for path in (root, root/KEY):
                self.assertEqual(path.stat().st_mode & 0o777, 0o700)
            for path in (root/KEY).iterdir():
                self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            device.crash = False
            library = archive.Library(root, device)
            library.load()
            for _ in range(2):
                library.run_once()
            self.assertEqual((device.acked, device.pulls, library.status), (1, 1, 'ready'))
            self.assertEqual(library.index()['entries'][0]['preview'], 'Test question')
            self.assertEqual(library.get(KEY)['deltas'], device.entry['deltas'])
            self.assertEqual(library.get(KEY, True), device.wav)
            with patch.object(device, 'pending', side_effect=ConnectionError):
                with self.assertRaises(ConnectionError):
                    library.run_once()
            self.assertEqual(library.get(KEY, True), device.wav)

    def test_truncation_invalid_header_collision_and_disk_failure_retain_dot_audio(self):
        for problem in ('cut', 'bad_header', 'bad_key', 'bad_duration', 'link', 'directory',
                        'collision', 'publish', 'sync'):
            with self.subTest(problem=problem), setup() as (device, root, library):
                if problem == 'cut':
                    device.cut = True
                if problem == 'bad_header':
                    device.wav = b'xxxx'+device.wav[4:]
                if problem == 'bad_key':
                    device.entry['summary']['started_ms'] += 1
                if problem == 'bad_duration':
                    device.entry['audio_frames'] = 512
                if problem == 'link':
                    device.link = True
                if problem == 'directory':
                    (root/KEY).symlink_to(root)
                if problem == 'collision':
                    (root/KEY).mkdir(mode=0o700)
                if problem == 'publish':
                    with patch.object(Path, 'rename', side_effect=OSError):
                        library.run_once()
                elif problem == 'sync':
                    with patch.object(os, 'fsync', side_effect=OSError):
                        library.run_once()
                else:
                    library.run_once()
                self.assertEqual(library.status, 'attention')
                self.assertEqual(library.index()['total'], 0)
                self.assertEqual(device.acked, 0)
                self.assertTrue(device.held)

    def test_reopen_conflict_stale_checksums_and_private_directories(self):
        for name in ('conversation.json', 'audio.wav', 'checksums', None):
            with self.subTest(name=name), setup() as (device, root, library):
                device.crash = True
                library.run_once()
                device.crash = False
                if name:
                    (root/KEY/name).write_bytes(b'changed')
                else:
                    device.entry['deltas'][0][-1] = 'Different'
                library.run_once()
                self.assertEqual(device.acked, 0)
                self.assertEqual(library.status, 'attention')
                (root/KEY).chmod(0o755)
                with self.assertRaises(ValueError):
                    library.get(KEY, True)

    def test_earlier_text_without_audio_never_attempts_ack(self):
        with setup() as (device, _, library):
            device.held = False
            device.entry.update(audio_status='earlier', audio_frames=0, rendered_frames=0)
            library.run_once()
            self.assertEqual(library.status, 'ready')
            self.assertEqual(device.acked, 0)
            self.assertFalse(library.get(KEY)['audio'])
            with self.assertRaises(FileNotFoundError):
                library.get(KEY, True)
            for bad in ('../'+KEY, KEY+'/../key', KEY+'.json', '\n', '0-0-1', 1):
                with self.assertRaises(ValueError):
                    library.get(bad)

    def test_expiring_controls_and_navigation_elements(self):
        root = Path(__file__).parent
        html = (root/'index.html').read_text()
        ids = re.findall(r'\bid="([^"]+)"', html)
        self.assertEqual(len(set(ids)), len(ids))
        for file in ['archive.mjs', 'monitor.js']:
            selectors = set(re.findall(r"\$\('([^']+)'\)", (root/file).read_text()))
            self.assertFalse(selectors-set(ids))
        self.assertEqual(len(re.findall(r'name="(?:wakeMic|actionMic)"[^>]*?aria-describedby=', html)), 5)
        self.assertNotIn('autoplay', html)

    def test_archive_transport_has_no_raw_get_or_cross_origin_access(self):
        with subprocess.Popen([sys.executable, '-B', str(Path(__file__).parent), '--port', '0',
                               '--demo', '--minutes', '1'], stdout=subprocess.PIPE) as server:
            try:
                self.assertTrue(select.select([server.stdout], [], [], 5)[0])
                host = server.stdout.readline().decode().split('http://')[1].split('/')[0]
                def request(path, value, expected=200, method='POST', origin=None):
                    conn = http.client.HTTPConnection(host, timeout=4)
                    try:
                        conn.request(method, path, body=json.dumps(value),
                                     headers={'X-Dot-Monitor':'1', 'Content-Type':'application/json',
                                              'Origin':origin or 'http://'+host})
                        with conn.getresponse() as response:
                            self.assertEqual(response.status, expected)
                            if expected==200:
                                self.assertEqual(response.getheader('Cache-Control'), 'no-store')
                                data = response.read()
                                return data if path=='/recording' else json.loads(data)
                    finally:
                        conn.close()
                for path in ('/archive', '/entry', '/recording', '/events', '/debug', '/renew'):
                    request(path, {}, 404, 'GET')
                    request(path, {}, 403, origin='http://elsewhere.test')
                    request(path, dict(id='../key'), 400)
                request('/debug', dict(action=1, wake=2), 409)
                request('/renew', dict(action=1, wake=2), 409)
                request('/archive', dict(offset=True), 400)
                rows = request('/archive', dict(offset=0))['entries']
                key = dict(id=rows[0]['id'])
                entry = request('/entry', key)
                self.assertEqual(entry['id'], key['id'])
                archive.validate_wav(request('/recording', key), entry['audio_frames'])
                request('/recording', dict(id=rows[1]['id']), 404)
                request('/entry', dict(id=KEY), 404)
                self.assertFalse(request('/archive', dict(offset=2))['entries'])
            finally:
                server.terminate()
                server.wait(timeout=5)

    def test_silent_review_seeking_mixing_stop_and_event_timeline(self):
        script = r"""
import assert from 'node:assert/strict';
import {tracks,mixClip,clipFor,timeline,Playback,mergeIndex} from './archive.mjs';
const raw=new ArrayBuffer(44+6400*4);
const header=new Uint32Array(raw,0,11);
header.set([0x46464952,36+25600,0x45564157,0x20746d66,16,0x00020001,
            16000,64000,0x00100004,0x61746164,25600]);
const samples=new Int16Array(raw,44);
for(let i=0;i<6400;i++) {
  samples[2*i]=240;
  samples[2*i+1]=2600;
}
const stereo=tracks(raw,6400);
assert.throws(()=>tracks(raw,6401));
assert.throws(()=>mixClip(stereo,'both',true,6384,6401));
assert.equal(mixClip(stereo,'assistant',false,0,320)[180],2600/32768);
assert.equal(mixClip(stereo,'user',false,0,320)[180],240/32768);
const normalized=mixClip(stereo,'both',true,0,6400);
assert(normalized[1500]>.18 && Math.max(...normalized)<=.901);
assert(normalized[0]===0 && normalized.at(-1)===0);
assert.deepEqual(clipFor({role:'user',receivedMs:2000,lastReceivedMs:3050},3100),{begin:0,end:3100});
assert.equal(clipFor({role:'assistant',receivedMs:4400,lastReceivedMs:4900},1000),null);
assert.equal(clipFor({id:0,role:'user',receivedMs:4400,lastReceivedMs:5400},9000,{ready_ms:4100}).begin,0);
const call=n=>({id:String(n),started_ms:n});
assert.deepEqual(mergeIndex([call(4),call(2),call(1)],[call(5),call(4),call(3)],5).map(c=>c.id),
  ['5','4','3','2','1']);
const item={summary:{reason:'button'},events:[[0,'call.started',35],[225,'delegation.created',2],
  [620,'timer.read',2],[960,'call.ended',-1]],deltas:[['U',0,50,210,'When?'],['A',550,610,845,'Soon.']]};
assert.deepEqual(timeline(item,500).map(x=>x.at),[0,210,225]);
assert.deepEqual(timeline(item).filter(x=>x.type==='tools').map(x=>x.at),[225,620]);
assert.equal(timeline(item).at(-1).detail,'Stopped by button');
const read=timeline(item).find(e=>e.name==='timer.read');
assert.equal(read.detail,'Request 2');
assert.equal(read.label,'Checking active timers');
const writes=['timer.start','action.proposed','action.waiting','action.recorded',
  'action.dispatched','action.reconciled','action.uncertain','action.duplicate'];
const actions=timeline({...item,deltas:[],events:writes.map((name,i)=>[300+i*15,name,3])});
assert.ok(actions.every(e=>e.type==='tools' && e.label && e.detail==='Request 3'));
assert.match(actions[5].label,/Confirmed/);
assert.match(actions[6].label,/Could not confirm/);
let created=0,started=0,stopped=0;
globalThis.AudioContext=class {
  constructor(){created++;this.state='running';this.currentTime=3}
  async resume(){}
  createBuffer(c,n,rate){assert.equal(rate,16000);return {copyToChannel(x){assert.equal(x.length,n)}}}
  createBufferSource(){return {connect(){},start(){started++},stop(){stopped++},disconnect(){}}}
  async close(){}
};
const player=new Playback(()=>{});
player.stop(60);
assert.equal(created,0);
const pending=player.play(stereo,'both',true,60,310);
player.close();
await pending;
assert.equal(started,0);
await player.play(stereo,'assistant',true,60,320);
player.context.currentTime+=.1;
assert.equal(Math.round(player.time()),160);
player.stop(135);
assert.equal(player.time(),135);
assert.equal(stopped,1);
await player.play(stereo,'user',false,135,375);
player.source.onended();
assert.equal(player.time(),375);
player.close();
assert.equal(player.time(),0);
"""
        subprocess.run(['node', '--input-type=module'], input=script, text=True, check=True,
                       timeout=8, cwd=Path(__file__).parent)

    def test_invalid_acknowledgements_cannot_reach_usb(self):
        dot = archive.Dot()
        with patch.object(subprocess, 'run') as run:
            for key, hashes in ((KEY, ['0'*64]), (KEY, ['0'*64, '1'*63+';']),
                                (KEY+';exit', ['0'*64]*2)):
                with self.assertRaises(ValueError):
                    dot.acknowledge(key, hashes)
            run.assert_not_called()
            run.return_value.stdout = b'error\r\n'
            with self.assertRaises(ConnectionError):
                dot.pending()
