"""Transport and loopback tests. No USB or microphone access."""
from contextlib import closing
import http.client
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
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
    def test_call_audio_uses_rendered_beam_and_separate_mixer_clock(self):
        sync = feed.Align()
        buf = bytearray()
        for i, call in enumerate((0, 5, 6, 0, 37, 0, 0, 0)):
            frame = bytearray(listener(i*256))
            frame[55] = call
            header = struct.pack('<QIhBB4f4B4x', 2**57+1, 0x314d454c, 2510, call,
                                 int(bool(call)), 7.125, 0, 0, 0, 1, 0, 0, 0)
            block = frame+header+b''.join(bytes([k+i])*512 for k in range(10, 19))
            for start in range(0, len(block), 913):
                buf.extend(block[start:start+913])
                sync.accept('monitor', buf)
        idle, wake, tail, gap, button = map(decode, sync.render())
        self.assertEqual(idle[0]['capture_id'], str(2**57+1))
        self.assertEqual(idle[0]['sources'][0]['snr'], 7.1)
        self.assertTrue(idle[0]['sources'][0]['held'])
        self.assertEqual(idle[1][-7:], [bytes([i])*512 for i in range(10, 17)])
        self.assertEqual(wake[1][-2:], [bytes([19])*512, bytes([19])*512])
        self.assertEqual(wake[0]['aec_delay'], 2510)
        self.assertNotIn('uplink', tail[0])
        self.assertNotIn('speaker', gap[0])
        self.assertEqual(button[1][-2:], [bytes([21])*512, bytes([22])*512])
        block[3143] = 1  # Playback data on an idle frame is forbidden.
        with self.assertRaises(ValueError):
            feed.Align().accept('monitor', block)

    def test_call_beam_stays_on_its_own_hop(self):
        sync = feed.Align()
        stream = bytearray()
        for i, beam in enumerate([0, 1, 36, 37, 0, 0, 0, 0]):
            frame = bytearray(listener(i*256))
            frame[55] = beam
            stream.extend(frame)
        sync.accept('ears', stream)
        self.assertEqual([decode(p)[0].get('call') for p in sync.render()], [None, 1, 36, 37, None])

    def test_private_conversation_history(self):
        row = dict(state='ended', started_ms=1000, trigger_sample=256, source_id=2, azimuth_deg=60,
                   elapsed_ms=3000, ready_ms=900, queue_ms=16, peak_ms=900, sent_ms=2980,
                   write_errno=11, reason='transport-stalled', speakers=[[950, 'U'], [2500, 'A']],
                   changes=2, transcript='unexpected text')
        wire = b'bad line\n'+json.dumps(dict(row, speakers=[[1, 'unknown']])).encode()+b'\n'
        wire += json.dumps(row).encode()+b'\n'
        with patch.object(subprocess, 'check_output', return_value=wire):
            saved = feed.saved_conversations()
        self.assertEqual(len(saved), 1)
        self.assertNotIn('transcript', saved[0])
        self.assertEqual(saved[0]['write_errno'], 11)
        stats = {k: 0 for k in feed.MEDIA}
        stats.update(sent=10, unexpected='not part of the monitor contract')
        full = feed.conversation(dict(row, media=stats, fragments=3, dropped=0,
                                      capture_id='11234', emitted_sample=512))
        self.assertNotIn('unexpected', full['media'])
        self.assertEqual(full['media']['sent'], 10)
        self.assertNotIn('transcript', full)
        with self.assertRaises(ValueError):
            feed.conversation(dict(row, media=dict(stats, received=None)))
        with self.assertRaises(ValueError):
            feed.conversation(dict(row, reason='untrusted'))

    def test_transcript_pages_are_scoped_to_one_call(self):
        body = dict(started_ms=1234, capture_id=str(2**57+3), trigger_sample=256, cursor=6)
        key = feed.transcript_key(body)
        self.assertEqual(key['capture_id'], 2**57+3)
        for bad in (dict(cursor=-1), dict(cursor=True), dict(cursor=1537), dict(cmd='listen'),
                    dict(capture_id='0'), dict(capture_id=2**57+3), dict(capture_id='7'*20)):
            with self.assertRaises(ValueError):
                feed.transcript_key(dict(body, **bad))
        def read(page):
            def connect(stack, path, command, params):
                self.assertEqual((path, command, params),
                                 (feed.AGENT_SOCKET, 'conversation_transcript', key))
                incoming, outgoing = socket.socketpair()
                stack.enter_context(incoming)
                stack.enter_context(outgoing)
                outgoing.sendall(json.dumps(dict(ok=page is not None, data=page)).encode()+b'\n')
                return incoming
            with patch.object(feed, 'open_stream', connect):
                return feed.transcript_page(key)
        page = dict(body, count=9, next=8,
                    deltas=[['U', 50, 60, 1000, ' hi\n👋'], ['A', -1, -1, 1050, ' <b>hi</b>']])
        self.assertEqual(read(dict(page, unknown='discarded')), page)
        self.assertIsNone(read(None))
        for bad in (dict(capture_id='22'), dict(cursor=0), dict(next=9), dict(count=0),
                    dict(deltas=[['U', 60, 50, 1000, 'a'], page['deltas'][1]]),
                    dict(deltas=[['X', -1, -1, 1, 'b'], page['deltas'][1]])):
            with self.assertRaises(ValueError):
                read(dict(page, **bad))

    def test_conversation_replay(self):
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
running=true;
const receive=(call,diagnostics)=>ingest({sample:end*hop,sources:[],wakes:[],call,diagnostics},
  new Int16Array(hop*2));
receive(0);
receive(3,{state:'connecting'});
receive(4);
receive(5,{state:'connected'});
receive(0);
receive(37);
assert.equal(at(2).diagnostics.state,'connecting');
assert.equal(at(3).diagnostics.state,'connected');
assert.equal(at(3).callStart,1);
assert.equal(at(4).callStart,undefined);
assert.equal(at(5).callStart,5);
assert.equal(at(5).diagnostics,undefined);
"""
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       check=True, timeout=10)

    def test_tracking_profile_with_unassigned_wake(self):
        # Exercise a Dot without a trace feed. An unassigned wake must leave
        # the legacy feed on the calibrated centre even with an active track.
        path = '/run/libreecho/hybrid.x12Abc/ears.sock'
        ack = b'{"ok":true}\n'
        wake = dict(event='wake_detected', data=dict(detection_sample=0, source_id=0,
                                                   azimuth_deg=-1, model='alexa_v0.1', score=.873))
        header = dict(type='audio', sample=0, raw_bytes=6912, samples=256,
                      sources=[dict(id=41, snr_db=6.2, held=False)])
        streams = {
            (path, 'subscribe_monitor'): b'',
            (feed.WAKE, 'subscribe_trace'): b'{"ok":false}\n',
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
            if command == 'subscribe_monitor':
                outgoing.close()
            return incoming

        with patch.object(subprocess, 'check_output', return_value=path+'\n'), \
                patch.object(feed, 'open_stream', connect), closing(feed.live(lambda: False)) as packets:
            meta, audio = decode(next(packets))
        self.assertFalse(streams)
        self.assertNotIn('traces', meta)
        self.assertEqual(meta['wakes'], [[0, 0, -1, False, .873]])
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

    def test_fragmented_late_device_scores_keep_their_own_clock(self):
        sync = feed.Align()
        sync.accept('ears', bytearray(b''.join(listener(i*256) for i in range(16))))
        self.assertTrue(all('traces' not in decode(p)[0] for p in sync.render()))
        rows = [dict(sample=i*1280, policy='priority', source=dict(id=41, score=.71, hold=2),
                     second=dict(id=44, score=.34, hold=1), calls=2, hold=2)
                for i in (1, 2)]
        wire = b''.join(json.dumps(row).encode()+b'\n' for row in rows)
        buf = bytearray(wire[:12])
        sync.accept('trace', buf)
        buf.extend(wire[12:])
        sync.accept('trace', buf)
        sync.accept('ears', bytearray(listener(16*256)+listener(17*256)))
        a, b = map(decode, sync.render())
        self.assertEqual(a[0]['traces'], rows)
        self.assertNotIn('traces', b[0])

    def test_trace_follows_replay_and_silent_gaps(self):
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
running=true;
live=false;
const discovery={score:.71,peak:.71,speech:1,support:1};
function row(i) { return {sample:i*hop,policy:'priority',discovery}; }
function receive(i,traces=[]) {
  ingest({sample:i*hop,sources:[],traces,wakes:[]},new Int16Array(hop*2));
}
const traceAt=head=>at(displayBlock(head))?.trace;
for (let i=2;i<23;i++) {
  // Start midway through a block. Receive two earlier scores together
  // and the third before its audio. One intervening score never arrives.
  receive(i,i===18?[row(0),row(5),row(10),row(20)]:[]);
  if (i===18) assert.equal(latestTrace,8);
}
assert.equal(traceAt(2),undefined);
assert.equal(traceAt(3).sample,1280);
assert.equal(traceAt(7.99).sample,1280);
assert.equal(traceAt(8).sample,2560);
assert.equal(traceAt(14),undefined);
assert.equal(traceAt(end).sample,5120);
assert.equal(blockTarget(3,1),8);
assert.equal(blockTarget(8,1),null);
assert.equal(blockTarget(10,-1),3);
assert.match(traceState(traceAt(8)),/Listening/);
assert.match(traceState({conversation:true,discovery:null}),/paused.*Conversation/);
assert.match(traceState({...traceAt(3),decide:4096}),/160 ms/);
assert.match(traceState({...traceAt(3),lockout:2000}),/Cooldown/);
assert.match(wakeLabel({id:7,angle:10,score:.872}),/0.872/);
assert.equal(wakes.length,0);
for(let i=23;i<=35;i++) receive(i);
live=true;
assert.equal(traceAt(end).sample,5120);
const decision={...row(25),source:{id:42},hit:{source_id:42}};
receive(36,[decision]);
assert.equal(traceAt(end).source.id,42);
live=false;
assert.equal(traceAt(end),undefined);
assert.equal(traceAt(23).source.id,42);
assert.equal(latestDecision,23);
assert.equal(wakes.length,0);
// A late score cannot land in a recycled slot or a different block.
for(let i=37;i<capacity+26;i++) receive(i);
receive(capacity+26,[decision,row(capacity+26),row(3*capacity)]);
assert.equal(traceAt(end),undefined);
assert.equal(pendingTraces.size,0);
assert.equal(at(latestDecision),undefined);
"""
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       check=True, timeout=10)

    def test_isolated_scores_follow_ids_across_workers_and_pause(self):
        app = Path(__file__).with_name('monitor.js').read_text()
        checks = """
import assert from 'node:assert/strict';
running=true;
const controls=new Map(), strokes=[];
globalThis.document={getElementById(id){
  if (!controls.has(id)) {
    const parts={};
    controls.set(id,{open:true,children:[],style:{},querySelector(key){return parts[key]??={};}});
  }
  return controls.get(id);
}};
graphics=()=>[{setLineDash(){}},124,112];
line=(ctx,start,finish,color)=>strokes.push(color);
const discovery={id:0,score:.09,peak:.2,speech:1,support:1};
const source={...discovery,id:11,score:.34,peak:.34,calls:1,skipped:0,hold:2};
const second={...discovery,id:12,score:.12,calls:2,skipped:1,hold:1};
const row={sample:5*hop,policy:'priority',discovery,source,second,hold:2,calls:3,skipped:1};
const previous={...row,sample:0,source:second,second:source};
function receive(traces=[]) {
  ingest({sample:end*hop,sources:[],traces,wakes:[]},new Int16Array(hop*2));
}
while (end<10) receive();
receive([previous,row]);
showTrace(end,0,end);
assert.match($('traceMode').textContent,/Score age 96 ms/);
assert.equal($('secondScore').hidden,false);
assert.equal($('work').textContent,'3 isolated blocks · 1 expired');
for (const [key,s] of [['source',source],['second',second]]) {
  const button=$(key+'Score');
  assert.equal(button.querySelector('b').textContent,'Source '+s.id);
  assert.equal(button.querySelector('output').textContent,s.score.toFixed(3));
  assert.equal(button.querySelector('.hold').textContent,'Hold '+s.hold*80+' ms');
  // Each track keeps its connector between blocks when workers swap.
  assert.equal(strokes.filter(color=>color===sourceColor(s.id)).length,3);
}
receive([{sample:10*hop,policy:'priority',conversation:true,discovery:null,source:null,second:null}]);
while (end<16) receive();
showTrace(end,0,end);
assert.doesNotMatch($('traceMode').textContent,/Score age/);
for (const key of ['discovery','source','second']) {
  const button=$(key+'Score');
  assert(button.disabled);
  assert.equal(button.querySelector('small').textContent,'Paused');
  assert.equal(button.querySelector('output').textContent,'—');
  if (key!=='discovery') assert(button.querySelector('.hold').hidden);
}
// Earlier listeners sent just one hold at the top level.
receive([{sample:15*hop,policy:'priority',discovery,source:{...discovery,id:11},hold:1}]);
showTrace(end,0,end);
assert($('secondScore').hidden);
assert.equal($('sourceScore').querySelector('.hold').textContent,'Hold 80 ms');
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
assert.equal(title('agent'),'Legacy feed');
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
                        ('POST', '/conversation', {}, 403),
                        ('POST', '/conversations', {}, 403),
                        ('POST', '/transcript', {}, 403),
                        ('GET', '/transcript', {}, 404),
                        ('POST', '/transcript', {'X-Dot-Monitor': '1', 'Origin': 'http://'+host}, 400),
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
