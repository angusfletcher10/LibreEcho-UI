"""Transport and loopback tests. No USB or microphone access."""
from contextlib import closing, ExitStack
import http.client
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from . import feed


def listener(sample, ids=(41,)):
    head = struct.pack('<Q11i4x', sample, 1, len(ids), *ids, *([0]*(4-len(ids))),
                       *([120]*4), sample//256)
    return head+b''.join(bytes([k])*512 for k in range(1, 7))


def decode(block):
    n, size = struct.unpack_from('<II', block)
    assert len(block) == 8+n+size
    return json.loads(block[8:8+n]), [block[i:i+512] for i in range(8+n, len(block), 512)]


class Monitor(unittest.TestCase):
    def test_tracking_profile_with_unassigned_wake(self):
        # Exercise the four streams together. An unassigned wake must leave
        # the agent on the calibrated centre even with an active track.
        path = '/run/libreecho/hybrid.x12Abc/ears.sock'
        ack = b'{"ok":true}\n'
        wake = dict(event='wake_detected', data=dict(detection_sample=0, source_id=0,
                                                   azimuth_deg=-1, model='alexa_v0.1'))
        header = dict(type='audio', sample=0, raw_bytes=6912, samples=256,
                      sources=[dict(id=41, snr_db=6.2, held=False)])
        streams = {
            (feed.WAKE, 'subscribe'): ack + json.dumps(wake).encode() + b'\n',
            (feed.WAKE, 'stream_audio'): ack + struct.pack('<IHHQII', 0x3153564c, 1, 0, 0, 256, 0)
                                        + bytes([1])*512,
            (path, 'stream_sources'): json.dumps(header).encode() + b'\n'
                                      + bytes([8])*6912 + bytes([3])*512,
            (path, 'subscribe_listener'): b''.join(listener(i*256) for i in range(4)),
        }

        def connect(stack, target, command):
            incoming, outgoing = socket.socketpair()
            stack.enter_context(incoming)
            stack.enter_context(outgoing)
            outgoing.settimeout(1)
            outgoing.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 32768)
            outgoing.sendall(streams.pop((target, command)))
            return incoming

        with patch.object(subprocess, 'check_output', return_value=path+'\n'), \
                patch.object(feed, 'open_stream', connect), closing(feed.live(lambda: False)) as packets:
            meta, audio = decode(next(packets))
        self.assertFalse(streams)
        self.assertEqual(meta['wakes'], [[0, 0, -1, False]])
        self.assertEqual(meta['sources'][0]['id'], 41)
        self.assertEqual(audio[3], audio[0])
        self.assertNotEqual(audio[3], audio[2])
        self.assertEqual(audio[4:], [bytes([8])*512]*7)

    def test_fragmented_streams_with_different_start_samples(self):
        sync = feed.Align()
        mic = b''.join(bytes([10, k, k+1]) for k in range(9))
        header = dict(type='audio', sample=256, raw_bytes=6912, samples=256,
                      sources=[dict(id=41, snr_db=6.2, held=True)])
        wire = (b'{"type":"source_added","sample":256,"id":41}\n'
                + json.dumps(header).encode()+b'\n'+mic*256+bytes([3])*512)
        buf = bytearray()
        for i in range(0, len(wire), 67):
            buf.extend(wire[i:i+67])
            sync.accept('raw', buf)
        agent = struct.pack('<IHHQII', 0x3153564c, 1, 0, 25600, 256, 0)+bytes([29])*512
        sync.accept('agent', bytearray(agent))
        wake = dict(event='wake_detected', data=dict(detection_sample=25600, source_id=41,
                                                    azimuth_deg=120, model='alexa_v0.1'))
        sync.accept('wake', bytearray(json.dumps(wake).encode()+b'\n'))
        sync.accept('ears', bytearray(b''.join(listener(25600+i*256) for i in range(4))))
        meta, audio = decode(next(sync.render()))
        self.assertEqual(meta['sample'], 25600)
        self.assertEqual(meta['bearing'], 101)  # discovery arrives one hop later
        self.assertEqual(meta['sources'][0], dict(id=41, angle=120, held=True, snr=6.2))
        self.assertEqual(meta['wakes'], [[25600, 41, 120, False]])
        self.assertEqual(audio[:4], [bytes([k])*512 for k in (1, 2, 3, 29)])
        self.assertEqual(audio[4:], [bytes([k, k+1])*256 for k in range(7)])

    def test_discovery_alignment_and_reused_slot(self):
        sync = feed.Align()
        frames = []
        for i in range(5):
            frame = bytearray(listener(i*256, (7 if i == 0 else 10,)))
            frame[568:1080] = bytes([i])*512
            frames.append(frame)
        sync.accept('ears', bytearray(b''.join(frames)))
        (first, a), (second, b) = map(decode, sync.render())
        self.assertEqual((first['sources'][0]['id'], second['sources'][0]['id']), (7, 10))
        self.assertEqual(a[1], bytes([1])*512)
        self.assertEqual(b[1], bytes([2])*512)
        self.assertNotIn('raw', first)
        self.assertNotIn('agent', first)

    def test_gap_or_duplicate_speaker_stops_session(self):
        with self.assertRaises(ValueError):
            feed.Align().accept('ears', bytearray(listener(0)+listener(512)))
        with self.assertRaises(ValueError):
            feed.unpack_listener(listener(0, (42, 42)))

    def native_trace(self, stack):
        root = Path(__file__).resolve().parents[3]
        track = root/'src/adapter/tracking'
        build = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-pthread',
                        '-I', track, Path(__file__).with_name('trace.c'),
                        track/'wake/hybrid.c', root/'tests/test_monitor_model.c',
                        '-lm', '-o', build/'wake-trace'], check=True, timeout=15)
        return feed.WakeTrace(stack, build)

    def trial(self, blocks):
        """Each entry is (Discovery angle, [(ID, angle, amplitude), ...])."""
        with ExitStack() as stack:
            trace = self.native_trace(stack)
            rows = []
            # The Discovery bearing at the next boundary belongs to the
            # completed block. Deliberately give intervening hops a different one.
            for i in range(len(blocks)*5+1):
                index = i//5
                _, sources = blocks[min(index, len(blocks)-1)]
                bearing = blocks[index-1][0] if i and i%5 == 0 else 90
                ids = [s[0] for s in sources]+[0]*(4-len(sources))
                angles = [s[1] for s in sources]+[0]*(4-len(sources))
                head = struct.pack('<Q11i4x', i*256, 1, len(sources), *ids, *angles, bearing)
                pcm = b''.join(amp if isinstance(amp, bytes) else struct.pack('<h', amp)*256
                               for _, _, amp in sources)
                result = trace.push(head+bytes(1024)+pcm.ljust(2048, b'\0'), i*256)
                if result:
                    rows.append(result['trial'])
            self.assertEqual(len(rows), len(blocks))
            return rows

    def test_priority_minus_80_dbfs_and_quiet_release(self):
        # Mix amplitudes 3 and 4 around 3.2768 RMS without rounding to
        # an integer PCM sample. Repeat the same 16 ms hop five times.
        def block(fours):
            pcm = struct.pack('<256h', *([4]*fours + [3]*(256-fours)))
            return (0, [(1, 90, pcm)])

        below, above = block(63), block(64)
        rows = self.trial([below, above]+[below]*5)
        self.assertEqual([r['candidates'][0]['active'] for r in rows], [0, 1, 1, 1, 1, 1, 0])
        self.assertIsNone(rows[0]['source'])
        self.assertEqual(rows[1]['source']['id'], 1)
        self.assertGreater(rows[1]['candidates'][0]['penalty'], 0)
        self.assertEqual(rows[2]['candidates'][0]['penalty'], 0)
        self.assertIsNone(rows[-1]['source'])

    def test_priority_single_track_wrap_and_hold(self):
        lone = [(1, 350, 1400)]
        rows = self.trial([(10, lone), (11, lone), (10, lone), (11, lone)])
        self.assertIsNone(rows[0]['source'])
        self.assertEqual(rows[0]['candidates'][0]['gap'], 20)
        self.assertGreater(rows[0]['candidates'][0]['score'], .55)
        self.assertEqual(rows[1]['source']['id'], 1)
        self.assertEqual(rows[1]['source']['support'], 1)  # covered block cannot vote
        self.assertEqual(rows[1]['hold'], 2)
        self.assertIsNone(rows[2]['source'])  # covering the source breaks the hold
        self.assertEqual(rows[2]['hold'], 0)

    def test_priority_buffer_order_and_reset(self):
        # A single high score should reserve exactly two more turns for B.
        a, b = (1, 45, 100), (2, 145, 100)
        rows = self.trial([(0, [a, (2, 145, 1400)]), (0, [b, a]), (0, [a, b]),
                           (0, [b, a]), (0, [a, b])])
        self.assertEqual([r['source']['id'] for r in rows], [2, 2, 2, 1, 2])
        self.assertEqual([r['hold'] for r in rows[:3]], [2, 1, 0])
        self.assertEqual(rows[3]['calls'], 4)
        self.assertEqual(rows[3]['source']['support'], 0)
        # Force a switch. The delayed stream must catch up in order rather
        # than dropping its high first score.
        rows = self.trial([(0, [a, (2, 145, 1400)]),
                           (0, [(1, 45, 1400), b]), (145, [b, a])])
        self.assertEqual(rows[2]['calls'], 3)
        self.assertEqual(rows[2]['source']['score'], 0)
        self.assertEqual(rows[2]['source']['support'], 1)
        rows = self.trial([(45, [a])]*9 + [(0, [a])])
        self.assertEqual((rows[-1]['calls'], rows[-1]['skipped']), (6, 4))

    def test_priority_can_wake_without_a_rival(self):
        rows = self.trial([(100, [(42, 30, 1400)])]*5)
        self.assertEqual(rows[3]['hit']['source_id'], 42)
        self.assertEqual(rows[3]['hit']['path'], 'source')
        self.assertEqual(rows[3]['hit']['sample'], 1280)
        self.assertEqual(rows[3]['hit']['emitted_sample'], 4*1280+256)

    def test_priority_persistence_outlives_id_but_not_silence(self):
        tv = (44, 357, 100)
        replacement = (50, 2, 100)
        newcomer = (61, 120, 100)
        rows = self.trial([(220, [tv])]*376 + [(220, [replacement, newcomer])]*2
                          + [(220, [replacement])]*2 + [(220, [(50, 2, 0)])]*375)
        self.assertGreater(rows[350]['candidates'][0]['penalty'], rows[50]['candidates'][0]['penalty'])
        self.assertEqual(rows[376]['source']['id'], 61)
        self.assertEqual(rows[376]['calls'], 1)
        weights = {s['id']:s['penalty'] for s in rows[376]['candidates']}
        self.assertAlmostEqual(weights[50], .9)
        self.assertLess(weights[61], .05)
        # The newcomer leaves on the lookahead packet for block 377.
        self.assertEqual(rows[377]['source']['id'], 50)  # soft penalty
        self.assertEqual(rows[377]['calls'], 2)  # new ID owns only its own audio
        self.assertEqual(rows[-1]['candidates'][0]['penalty'], 0)
        self.assertIsNone(rows[-1]['source'])

    def test_native_trace_on_listener_clock(self):
        with ExitStack() as stack:
            trace = self.native_trace(stack)
            sync = feed.Align(trace)
            # Start mid-block with an isolated voice and a quieter rival.
            # Discovery joins during arbitration and wins the tie.
            for i in range(2, 34):
                head = struct.pack('<Q11i4x', i*256, 1, 2, 41, 42, 0, 0, 120, 200, 0, 0, 120)
                loud = struct.pack('<256h', *([1400]*256))
                quiet = struct.pack('<256h', *([100]*256))
                frame = head+quiet+(loud if i > 10 else quiet)+loud+quiet+bytes(1024)
                sync.accept('ears', bytearray(frame))
            rows = [decode(packet)[0] for packet in sync.render()]
            blocks = [r['trace'] for r in rows if 'trace' in r]
            self.assertEqual([b['sample'] for b in blocks], list(range(1280, 7681, 1280)))
            self.assertTrue(all(r['sample'] == r['trace']['sample'] for r in rows if 'trace' in r))
            self.assertEqual(blocks[1]['source']['id'], 41)
            self.assertEqual(blocks[1]['source']['support'], 1)
            self.assertEqual(blocks[2]['source']['support'], 2)
            self.assertTrue(blocks[2]['source']['speech'])
            self.assertEqual(blocks[2]['decide'], 5*1280+256)
            self.assertIsNone(blocks[3]['hit'])
            hit = blocks[4]['hit']
            self.assertEqual((hit['path'], hit['source_id']), ('spatial', 41))
            self.assertEqual(hit['emitted_sample'], 5*1280+256)
            self.assertEqual(blocks[5]['lockout'], hit['sample']+28000)
            self.assertFalse(any(row['wakes'] for row in rows))

    def test_missing_detector_keeps_device_score_and_audio(self):
        with ExitStack() as stack:
            empty = Path(stack.enter_context(tempfile.TemporaryDirectory()))
            sync = feed.Align(feed.WakeTrace(stack, empty))
            event = dict(event='wake_detected', data=dict(detection_sample=0, source_id=41,
                         azimuth_deg=120, model='alexa_v0.1', score=.873))
            sync.accept('wake', bytearray(json.dumps(event).encode()+b'\n'))
            sync.accept('ears', bytearray(b''.join(listener(i*256) for i in range(4))))
            meta, audio = decode(next(sync.render()))
            self.assertEqual(meta['wakes'], [[0, 41, 120, False, .873]])
            self.assertNotIn('trace', meta)
            self.assertEqual(audio[1], bytes([2])*512)

    def test_trace_follows_replay_and_silent_gaps(self):
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
running=true;
const discovery={score:.71,peak:.71,speech:1,support:1};
for (let i=2;i<23;i++) {
  const sample=i*hop;
  const trace=i%5===0 && i!==15?{sample,discovery}:null;
  ingest({sample,sources:[],trace,wakes:[]},new Int16Array(hop*2));
}
assert.equal(traceAt(2),undefined);
assert.equal(traceAt(3).sample,1280);
assert.equal(traceAt(7.99).sample,1280);
assert.equal(traceAt(8).sample,2560);
assert.equal(traceAt(14),null);
assert.equal(traceAt(end).sample,5120);
assert.equal(blockTarget(3,1),8);
assert.equal(blockTarget(8,1),null);
assert.equal(blockTarget(10,-1),3);
assert.match(traceState(traceAt(8)),/second score/);
assert.match(traceState({...traceAt(3),decide:4096}),/160 ms/);
assert.match(traceState({...traceAt(3),lockout:2000}),/Cooldown/);
assert.match(wakeLabel({id:7,angle:10,score:.872}),/0.872/);
assert.equal(wakes.length,0);
const trial={source:{id:42},hit:{source_id:42}};
const trace={sample:25*hop,discovery,source:{id:12},trial};
for(let i=23;i<=25;i++)
  ingest({sample:i*hop,sources:[],trace:i===25?trace:null,wakes:[]},new Int16Array(hop*2));
assert.equal(traceAt(end).source.id,42);
assert.equal(decisionTick(),23);
priority=false;
assert.equal(traceAt(end).source.id,12);
assert.equal(decisionTick(),-1);
assert.equal(wakes.length,0);
"""
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       check=True, timeout=10)

    def test_browser_beam_gain_and_replay(self):
        # Run the actual browser model without a DOM or a device.
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
for (const hz of [500,1000,2000,3000,4000]) {
  const weights=sourceWeights(hz,355,[{angle:130},{angle:250}]);
  assert(Math.abs(response(weights,hz,355))<1e-6);
  assert(Math.abs(response(weights,hz,-5))<1e-6);
  assert(response(weights,hz,130)<-8);
  assert.deepEqual(sourceWeights(hz,355,[{angle:10}]),sourceWeights(hz,355,[]));
}
// A coherent 2 kHz interferer at 260 degrees, followed by silence.
const pcm=new Map();
for(const [m,a] of [150,210,270,330,30,90,null].entries()) {
  const delay=a===null?0:.036/343*Math.cos((260-a)*Math.PI/180);
  pcm.set('mic'+m,Int16Array.from({length:256},(_,i)=>
    Math.round(9000*Math.cos(2*Math.PI*2000*(i/16000+delay)))));
}
const input={raw:true,pcm},history=new Background();
assert.equal(history.update(60,undefined,input),null);
let past;
for(let t=61;t<=80;t++) past=history.update(t,input,input);
const copy=past[2].slice();
const focus=discoveryWeights(2000,40,past[2]);
assert(Math.abs(response(focus,2000,40))<1e-6);
assert(response(focus,2000,260)<-45);
for(const channel of pcm.values()) channel.fill(0);
for(let t=81;t<=96;t++) history.update(t,input,input);
assert.deepEqual(past[2],copy);
assert.equal(history.update(97,input,undefined),null);
"""
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       check=True, timeout=10)

    def test_agent_feed_matches_audio_independently_of_wake(self):
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
const signals=new Map([['center', new Int16Array(256).fill(9)],
                       [33,new Int16Array(256).fill(7)],
                       [44,new Int16Array(256).fill(7)]]);
const tracks=[{id:33,held:true},{id:44,held:false}];
signals.get(44)[255]=12;
assert.equal(agentRoute(signals,tracks).key,null);
signals.set('agent',signals.get('center').slice());
assert.equal(agentRoute(signals,tracks).key,'center');
signals.set('agent',signals.get(44).slice());
assert.equal(agentRoute(signals,tracks).key,44);
assert.equal(agentRoute(signals,[tracks[0]]).key,null);
signals.get(33)[255]=12;
assert.equal(agentRoute(signals,tracks).key,null);
signals.set('agent',new Int16Array(256));
signals.get('center').fill(0);
assert.equal(agentRoute(signals,tracks).key,null);
assert.deepEqual(wakeLabel({button:false,id:0,angle:12}),'Unassigned · 012°');
assert.equal(wakeLabel({button:true,id:0,angle:-1}),'Button · no speaker assigned');
wakes=[{n:40,id:33,angle:120},{n:500,id:0,angle:130}];
assert.equal(wakeSource(39),null);
assert.equal(wakeSource(50),33);
assert.equal(wakeSource(360),null);
assert.equal(lastWake(450).id,33);
assert.equal(wakeSource(500),null);
"""
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       check=True, timeout=10)

    def test_hold_step_replay_and_end_of_capture(self):
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
// Drive the real receiver and player with a synthetic clock, without
// a canvas, USB connection or speaker.
const controls=new Map();
globalThis.document={getElementById(id){
  if (!controls.has(id)) controls.set(id,{classList:{add(){},remove(){}},lastElementChild:{}});
  return controls.get(id);
}};
draw=()=>{};
const packet=new Int16Array(hop*2);
function push(i) {
  packet[hop]=i;
  ingest({sample:i*hop,wakes:i===100?[[100*hop,42,45,false]]:[],sources:[]},packet.slice());
}
for(let i=0;i<capacity;i++) push(i);
pauseAt(playhead());
const pinned=playhead();
push(capacity);
assert.equal(playhead(),pinned);
assert.equal(at(Math.floor(playhead())).pcm.get('discovery')[0],capacity-1);
assert.equal(oldest(),1);
assert.equal(timecode(end),'01:00.016');
const request=connection=new AbortController();
stopCapture();
assert(request.signal.aborted);
assert.equal(connection,null);
assert.equal(playhead(),pinned);
assert.equal(lastWake(playhead()).id,42);
assert.equal(windowSize(),capacity);

seek(oldest());
stepBy(-1);
assert.equal(playhead(),oldest());
for(let i=1;i<=100;i++) {
  stepBy(1);
  assert.equal((playhead()-oldest())*hop,i*1600);
}
for(let i=0;i<100;i++) stepBy(-1);
assert.equal(playhead(),oldest());
skip(5);
assert.equal((playhead()-oldest())*hop,80000);
seek(end);
stepBy(1);
assert.equal(playhead(),end);
assert.equal(live,false);

// Starting 100 ms before the end must skip the first 192 samples of
// the first hop. No old samples can spill into a new live session.
const chunks=[];
ctx={currentTime:0,async resume(){},
  createBuffer(_,count){return {getChannelData:()=>new Float32Array(count)}},
  createBufferSource(){return {playbackRate:{},connect(){},disconnect(){},stop(){},
    start(when,offset){chunks.push({when,offset})}}}
};
stepBy(-1);
await togglePlay();
assert.equal(chunks[0].offset*rate,192);
assert(Math.abs(chunks[0].when-.025)<1e-8);
ctx.currentTime=.075;
assert.equal((end-playhead())*hop,800);
pumpAudio();
assert.equal(listening,true);
ctx.currentTime=.126;
pumpAudio();
assert.equal(listening,false);
assert.equal(playhead(),end);
assert.equal(live,false);
assert.equal(nodes.length,0);
await togglePlay();
assert.equal(playhead(),oldest());
ctx.currentTime+=.525;
stepBy(-1);
assert.equal((playhead()-oldest())*hop,6400);
assert.equal(listening,false);
assert.equal(nodes.length,0);
"""
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       check=True, timeout=10)

    def test_zoom_sample_boundaries_loop_clock_and_source_switch(self):
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
globalThis.document={getElementById:()=>({})};
draw=()=>{};
const played=[];
ctx={currentTime:0,async resume(){},
  createBuffer(_,samples,hz){
    assert.equal(hz,16000);
    const data=new Float32Array(samples);
    return {getChannelData:()=>data};
  },
  createBufferSource(){
    return {playbackRate:{},connect(){},disconnect(){},stop(){this.done=true},
            start(when,offset){this.when=when;this.offset=offset;played.push(this)}};
  }
};
running=true;
for(let i=0;i<80;i++) {
  const data=Int16Array.from({length:hop*3},(_,j)=>i*hop+j%hop+1);
  data.fill(-4321,hop*2);
  ingest({sample:i*hop,wakes:[],sources:[{id:i===6?41:42}]},data);
}
pauseAt(12);
zoomBy(.5);
assert.deepEqual(timelineWindow(),{left:0,size:40});
zoomTo(1,12);
assert.equal(timelineWindow().size*step,.1);
seek(end-1);
const view=timelineWindow();
assert.equal(view.left+view.size,end);
zoomTo(0,0);
assert.equal(zoomSpan,0);
assert.equal(detailLevel('center',290,291)*32768,291);
assert.equal(detailLevel(42,6*hop,7*hop),null);
assert.equal(selection(-3,-1),null);
assert.equal(selection(4,4).b-selection(4,4).a,minLoop);

// Neither edge is hop-aligned. Reverse drag, play across multiple
// wraps and switch to a source whose track ID vanishes for one hop.
loop=selection(2147/hop,307/hop);
assert.deepEqual(loop,{a:307/hop,b:2147/hop});
seek(loop.a);
setSpeed(.5);
await togglePlay();
const original=played.at(-1);
assert(original.loop);
assert.equal(original.playbackRate.value,.5);
const data=original.buffer.getChannelData(0);
assert.equal(data.length,1840);
assert.equal(data[0]*32768,308);
assert.equal(data.at(-1)*32768,2147);
ctx.currentTime=(1840*5+623)/(16000*.5);
pumpAudio();
assert.equal(played.length,1);
assert.equal((playhead()-loop.a)*hop,623);
choose(42);
assert(original.done);
const source=played.at(-1);
assert.equal(source.offset*rate,623);
const track=source.buffer.getChannelData(0);
assert.equal(track[0]*32768,-4321);
assert.equal(track[6*hop-307],0);
assert.equal(track[7*hop-307]*32768,-4321);
assert.equal(track.length,data.length);
setSpeed(.25);
assert.equal(played.at(-1).offset*rate,623);
ctx.currentTime+=.1;
assert.equal((playhead()-loop.a)*hop,1023);
clearLoop();
assert.equal(playhead()*hop,307+1023);
assert.equal(played.at(-1).loop,false);
assert.equal(played.at(-1).playbackRate.value,.25);
ctx.currentTime+=.125;
assert.equal(playhead()*hop,307+1423);
// At quarter speed the unplayed prefix of a partial hop can exceed
// the scheduling lead. The first actual sample must still start on time.
seek(10.75);
assert.equal(played.at(-1).offset*rate,192);
assert(Math.abs(played.at(-1).when-ctx.currentTime-.025)<1e-8);
assert(listening);
goLive();
assert(live && speed===1);
pauseAt(0);
loop=selection(0,50);
await togglePlay();
// Simulate filling the entire ring, then overwrite the first selected hop.
end=capacity;
ingest({sample:end*hop,wakes:[],sources:[]},new Int16Array(hop*2));
assert(!loop && !listening && expired);
assert.equal(nodes.length,0);
"""
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       check=True, timeout=10)

    def test_browser_origin_and_demo_feed(self):
        with subprocess.Popen([sys.executable, '-B', str(Path(__file__).parent), '--port', '0',
                               '--demo', '--minutes', '1'], stdout=subprocess.PIPE) as server:
            try:
                self.assertTrue(select.select([server.stdout], [], [], 5)[0])
                host = server.stdout.readline().decode().split('http://')[1].split('/')[0]
                for method, path, headers, expected in (
                        ('GET', '/', {}, 200), ('GET', '/feed', {}, 404),
                        ('GET', '/feed.py', {}, 404), ('GET', '/', {'Host': 'elsewhere'}, 403),
                        ('POST', '/feed', {}, 403),
                        ('POST', '/feed', {'X-Dot-Monitor': '1', 'Origin': 'https://elsewhere'}, 403),
                        ('POST', '/feed', {'X-Dot-Monitor': '1', 'Origin': 'http://'+host}, 200)):
                    conn = http.client.HTTPConnection(host, timeout=3)
                    try:
                        conn.request(method, path, headers=headers)
                        with conn.getresponse() as response:
                            self.assertEqual(response.status, expected)
                            if expected == 200 and method == 'POST':
                                self.assertEqual(response.getheader('Cache-Control'), 'no-store')
                                self.assertEqual(response.getheader('X-Input'), 'demo')
                                head = response.read(8)
                                meta, audio = decode(head+response.read(sum(struct.unpack('<II', head))))
                                self.assertEqual(len(audio), len(meta['sources'])+10)
                    finally:
                        conn.close()
            finally:
                server.terminate()
                server.wait(timeout=5)
