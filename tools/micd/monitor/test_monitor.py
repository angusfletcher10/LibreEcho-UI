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
    def test_live_comparisons_align_center_and_directional_inputs(self):
        sync = feed.Align()
        for i, (call, mode, turn) in enumerate(((2, 1, 0), (37, 3, 37), (3, 2, 3),
                                              (0, 0, 0), (37, 3, 0), (4, 4, 4),
                                              (0, 0, 0), (0, 0, 0))):
            frame = bytearray(listener(256*i))
            frame[55] = call
            header = struct.pack('<QIhBB4f4BB3x', 55, 0x314d454c, -1, turn,
                                 0, 0, 0, 0, 0, 0, 0, 0, 0, mode)
            block = frame+header+bytes(3584)+bytes([i])*512+bytes(512)
            sync.accept('monitor', bytearray(block))
        center, hold, tail, idle, button = map(decode, sync.render())
        for packet, angle, mode, stamp in ((center, 37, 3, 1), (hold, 3, 2, 2), (button, 4, 4, 5)):
            self.assertEqual((packet[0]['call'], packet[0]['call_mode']), (angle, mode))
            self.assertEqual(packet[1][-1], bytes([stamp])*512)
        for packet in (tail, idle):
            self.assertNotIn('uplink', packet[0])
        for args in ({}, dict(action=True, wake=1), dict(action=1, wake=3),
                     dict(wake=1, action=1, timeout=999), dict(wake='0', action=1)):
            with self.assertRaises(ValueError):
                feed.debug_settings(args)
        self.assertEqual(list(feed.debug_settings(dict(action=0, wake=2))), ['wake', 'action'])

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
        stats.update(sent=10, ice_ms=770, prepared_ms=180, batch_ms=200, batch_send_ms=4,
                     padded_ms=100, trimmed_ms=60,
                     unexpected='not part of the monitor contract')
        full = feed.conversation(dict(row, media=stats, fragments=3, dropped=0,
                                      capture_id='11234', emitted_sample=512))
        self.assertNotIn('unexpected', full['media'])
        self.assertEqual(full['media']['sent'], 10)
        self.assertEqual(full['media']['prepared_ms'], 180)
        self.assertEqual(full['media']['padded_ms'], 100)
        self.assertEqual(full['media']['trimmed_ms'], 60)
        self.assertEqual(full['media']['ice_ms'], 770)
        self.assertEqual(full['media']['batch_send_ms'], 4)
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

    @staticmethod
    def run_monitor(checks):
        app = Path(__file__).with_name('monitor.js').read_text()
        subprocess.run(['node', '--input-type=module'], input=app+checks, text=True,
                       cwd=Path(__file__).parent, check=True, timeout=10)

    def test_renew_does_not_undo_a_reset_or_another_tabs_override(self):
        old = dict(wake=2, action=0)
        for current in (dict(wake=0, action=0), dict(wake=1, action=1)):
            with patch.object(feed, 'read_debug', return_value=current), \
                    patch.object(feed, 'open_stream') as send:
                self.assertEqual(feed.set_debug(old, renew=True), current)
                send.assert_not_called()

    def test_saved_calls_start_without_a_live_subscription(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const events=new EventTarget();
globalThis.window=events;
globalThis.location={hash:'#conversations'};
let starts=0;
connect=()=>{starts++};
startLive();
assert.equal(starts,0);
location.hash='#debug';
events.dispatchEvent(new Event('hashchange'));
assert.equal(starts,1);
location.hash='#live';
events.dispatchEvent(new Event('hashchange'));
assert.equal(starts,1);
""")

    def test_controls_order_and_read_only_on_reconnect(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const inputs={wakeMic:{value:'0'},actionMic:{value:'0'}};
const fields={wakeMic:{},actionMic:{},micReset:{},debugState:{}};
for (const id of Object.keys(inputs)) {
  fields[id].querySelector=s=>{
    if(s.includes('value=')) inputs[id].value=s.match(/\d+/)[0];
    return inputs[id];
  };
}
globalThis.document={getElementById:id=>fields[id]};
connection=new AbortController();
end=1;
const paths=[], calls=[];
let release;
globalThis.fetch=async (path,req)=>{
  paths.push(path);
  if(path==='/settings') return {ok:true,json:async()=>({wake:1,action:0})};
  const body=JSON.parse(req.body);
  calls.push(body);
  if(calls.length===1) await new Promise(resolve=>release=resolve);
  return {ok:true,json:async()=>body};
};
await sendControls(true);
assert.deepEqual(paths,['/settings']);
assert.equal(inputs.wakeMic.value,'1');
assert.equal(fields.debugState.textContent,'Temporary override on Dot');
inputs.wakeMic.value='2';
const pending=sendControls();
selectDefaults();
await sendControls();
assert.equal(calls.length,1);
release();
await pending;
await new Promise(setImmediate);
assert.deepEqual(calls,[{wake:2,action:0},{wake:0,action:0}]);
assert.equal(fields.debugState.textContent,'Using defaults');
inputs.wakeMic.value='1';
let renew;
const realTimeout=globalThis.setTimeout;
globalThis.setTimeout=(fn,ms)=>ms===4000?(renew=fn):realTimeout(fn,ms);
await sendControls();
await renew();
assert.deepEqual(paths.slice(-2),['/debug','/renew']);
clearControls();
assert(fields.wakeMic.disabled && fields.actionMic.disabled);
""")

    def test_interleaved_transcript_and_replay(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const c={started_ms:5000,capture_id:'36028797018963971',trigger_sample:1000,
  elapsed_ms:8000,fragments:12,state:'connected'};
const item=new Conversation(c);
const rows=[
  ['U',0,200,720,' Say red'],['U',200,400,940,' red.'],
  ['A',900,1100,1510,'Red'],['A',1400,1600,2250,' red'],
  ['U',2100,2300,2700,'Stop'],['A',2000,2200,2710,'!'],
  ['U',2300,2500,2850,'. What'],['A',2400,2600,2930,'\n🚤'],
  ['U',2600,2800,3200,' colour'],['A',4500,4700,5120,'Blue'],
  ['U',2800,3000,5140,'?'],['A',4700,4900,5200,'.']
];
const page={...item.key,next:5,count:12,deltas:rows.slice(0,5)};
item.append(page);
assert.throws(()=>item.append(page));
assert.throws(()=>item.update({...c,capture_id:'36028797018963972'}));
assert.throws(()=>item.append({...item.key,trigger_sample:2000,deltas:[]}));
item.append({...item.key,next:12,count:12,deltas:rows.slice(5)});
const display=ms=>item.messages(ms).map(m=>[m.role,m.text,m.overlap]);
assert.deepEqual(display(),[['user',' Say red red.',false],
  ['assistant','Red red!\n🚤',true],['user','Stop. What colour?',true],['assistant','Blue.',false]]);
assert.deepEqual(display(0),[]);
assert.deepEqual(display(720),[['user',' Say red',false]]);
assert.deepEqual(display(2700),[['user',' Say red red.',false],
  ['assistant','Red red',false],['user','Stop',false]]);
assert.equal(item.messages().at(-1).id,9);
assert.equal(display(5130)[2][1],'Stop. What colour');
assert.equal(display(5130)[3][1],'Blue');
assert.equal(cueClock(59990),'1:00.0');
const untimed=new Conversation({...c,fragments:5});
untimed.append({...untimed.key,count:5,next:5,deltas:[
 ['U',-1,-1,500,'<b>'],['U',-1,-1,1100,'hello</b>'],
 ['A',-1,-1,1700,'Hello'],['U',-1,-1,1800,'again'],
 ['U',-1,-1,6000,'after a pause']]});
assert.deepEqual(untimed.messages().map(m=>m.text),['<b>hello</b>','Hello','again','after a pause']);
assert(untimed.messages().every(m=>m.startMs===null && !m.overlap));
const brief=new Conversation({...c,fragments:3});
brief.append({...brief.key,count:3,next:3,deltas:[
  ['U',0,200,250,'Stop.'],['A',200,700,850,'Okay.'],['U',700,900,970,' Resume.']]});
assert.deepEqual(brief.messages().map(m=>m.text),['Stop.','Okay.',' Resume.']);
assert(brief.messages().every(m=>!m.overlap));
""")

    def test_display_spacing_and_call_trigger(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const c={started_ms:4000,capture_id:'123',trigger_sample:0,
  azimuth_deg:0,elapsed_ms:3100,fragments:3,state:'ended',reason:'button'};
const item=new Conversation(c);
item.append({...item.key,count:3,next:3,deltas:[
  ['U',0,200,800,' Sail . Use'],['U',200,400,1200,' five sentences'],
  ['U',400,600,1500,' . ']]});
assert.equal(displayTranscript(item.messages()[0].text),'Sail. Use five sentences.');
assert.equal(displayTranscript(item.messages(1200)[0].text),'Sail. Use five sentences');
assert.equal(item.messages()[0].text,' Sail . Use five sentences . ');
assert.equal(displayTranscript(' day ?\n “café” ! Red  red , .5\u202f? '),
  'day?\n “café”! Red  red, .5\u202f?');
const options=[];
globalThis.document={getElementById:()=>({replaceChildren(){},add(o){options.push(o)}})};
globalThis.Option=class {constructor(text,value){this.text=text;this.value=value}};
savedCalls=[c,{...c,started_ms:9000,azimuth_deg:-1,reason:'standby'}];
fillPicker();
assert.match(options[0].text,/Alexa · 3.1 s · Stopped by button$/);
assert.equal(options[0].value,callId(c));
assert.match(options[1].text,/Action · 3.1 s · Standby$/);
""")

    def test_pending_transcript_finishes_only_its_own_call(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const c={started_ms:4000,capture_id:'36028797018963971',trigger_sample:256,
  emitted_sample:768,elapsed_ms:1000,fragments:1,state:'connected'};
const ended={...c,state:'ended',elapsed_ms:3150,fragments:3};
const other={...ended,capture_id:'36028797018963972'};
const rows=[['U',0,100,350,'red'],['A',200,300,1300,'Blue'],['A',300,400,1450,'.']];
let resume, requests=[];
globalThis.fetch=async(path,options)=>{
  assert.equal(path,'/transcript');
  assert.equal(options.method,'POST');
  assert.equal(options.cache,'no-store');
  assert.equal(options.headers['X-Dot-Monitor'],'1');
  const key=JSON.parse(options.body);
  assert.equal(callId(key),callId(c));
  requests.push(key.cursor);
  if (key.cursor===0) await new Promise(done=>{resume=done});
  const count=key.cursor===0?1:3;
  return {ok:true,async json(){return {...key,count,next:count,deltas:rows.slice(key.cursor,count)}}};
};
const loading=loadText(c);
lastEnded=4;
endings.set(lastEnded,{sample:51000,callStart:lastEnded,capture_id:c.capture_id,
                       call:37,diagnostics:c});
reconcileEnded([other]);
assert.equal(lastCall,null);
reconcileEnded([other,ended]);
assert.equal(callId(lastCall),callId(ended));
assert.equal(endings.size,0);
resume();
await loading;
assert.deepEqual(requests,[0,1]);
const item=getConversation(c);
assert.equal(item.summary.state,'ended');
assert.equal(item.messages()[1].text,'Blue.');
assert.equal(item.state,'ready');
globalThis.fetch=async()=>({ok:true,async json(){return null}});
await loadText(other);
assert.equal(getConversation(other).state,'expired');
assert.equal(getConversation(other).messages().length,0);
assert.equal(item.messages().length,2);
// A temporary USB failure must preserve the completed page. Refresh
// resumes at its cursor and cannot duplicate the first word.
const partial={...ended,started_ms:5000};
const retry=getConversation(partial);
retry.append({...retry.key,count:3,next:1,deltas:rows.slice(0,1)});
globalThis.fetch=async()=>({ok:false});
await loadText(partial);
assert.equal(retry.state,'offline');
assert.equal(retry.messages()[0].text,'red');
globalThis.fetch=async(_,options)=>{
  const key=JSON.parse(options.body);
  assert.equal(key.cursor,1);
  return {ok:true,async json(){return {...key,count:3,next:3,deltas:rows.slice(1)}}};
};
await loadText(partial,true);
assert.equal(retry.state,'ready');
assert.deepEqual(retry.messages().map(m=>m.text),['red','Blue.']);
globalThis.fetch=async()=>({ok:true,async json(){return null}});
// Selecting expired archive rows must not evict the last live transcript.
for (let n=0;n<8;n++) {
  selectedCall={...other,started_ms:100+n};
  await loadText(selectedCall);
}
selectedCall=null;
assert.equal(conversations.get(callId(lastCall)),item);
// Stop or a capture reset can race even with a completed HTTP request.
const next={...c,started_ms:6000};
globalThis.fetch=async()=>new Promise(ok=>{resume=ok});
const waiting=loadText(next);
const held=getConversation(next);
unsubscribe();
resume({ok:true,async json(){return {...held.key,count:1,next:1,deltas:rows.slice(0,1)}}});
await waiting;
assert.equal(held.rows.length,0);
selectedCall=ended;
for(let i=0;i<8;i++) getConversation({...c,started_ms:10000+i});
assert.equal(conversations.size,4);
assert.equal(conversations.get(callId(c)),item);
""")

    def test_transcript_cues_stay_in_one_audio_interval(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
running=true;
const c={started_ms:4000,capture_id:'36028797018963971',trigger_sample:20*hop,
  emitted_sample:20*hop,elapsed_ms:2600,fragments:2,state:'connected'};
function frame(call,id=c.capture_id) {
  const channels=call?4:2;
  ingest({sample:end*hop,sources:[],wakes:[],call,capture_id:id,
          uplink:!!call,speaker:!!call},new Int16Array(channels*hop));
}
for(let i=0;i<22;i++) frame(0);
for(let i=0;i<160;i++) frame(37);
frame(0);
for(let i=0;i<120;i++) frame(37);
const user={role:'user',receivedMs:2000,lastReceivedMs:2100};
const reply={role:'assistant',receivedMs:2300,lastReceivedMs:2510};
const point=messageCue(c,reply);
assert.deepEqual(messageCue(c,user),{key:'uplink',start:22,tick:22});
assert.equal(point.key,'speaker');
assert.equal(point.tick,154);
assert.equal(cueEnd(c,reply,point),182); // Later call is already in memory.
assert.equal(messageCue({...c,capture_id:'36028797018963972'},reply),null);
assert.equal(messageCue(c,{...reply,receivedMs:2900}),null);
assert(matchesCall({...c,state:'ended'},at(181),0,181*hop));
assert(!matchesCall({...c,state:'ended'},at(190),0,190*hop));
at(154).pcm.delete('speaker');
assert.equal(messageCue(c,reply).tick,155);
end=capacity+156;
assert.equal(messageCue(c,user),null);
assert.equal(messageCue(c,reply),null);
""")

    def test_message_preview_is_finite_even_when_tab_is_asleep(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
globalThis.document={getElementById:()=>({})};
draw=()=>{};
running=true;
const played=[];
ctx={currentTime:0,async resume(){},
  createBuffer(_,size){
    const data=new Float32Array(size);
    return {getChannelData:()=>data};
  },
  createBufferSource(){
    return {playbackRate:{},connect(){},disconnect(){},stop(){},
            start(){played.push(this)}};
  }
};
const c={started_ms:5100,capture_id:'36028797018963971',trigger_sample:0,
  emitted_sample:0,elapsed_ms:1600,fragments:2,state:'ended'};
const item=getConversation(c);
savedCalls=[c];
item.append({...item.key,count:2,next:2,deltas:[
  ['U',0,200,400,'Hi'],['A',600,1000,1200,'Hello']]});
for(let i=0;i<160;i++) {
  const call=i!==100;
  const data=new Int16Array((call?4:2)*hop);
  if (call) {
    data.fill(i<100?41:-1,2*hop,3*hop);
    data.fill(i<100?42:-1,3*hop);
  }
  ingest({sample:i*hop,sources:[],wakes:[],call:call?37:0,capture_id:c.capture_id,
          uplink:call,speaker:call},data);
}
for (const [i,m] of item.messages().entries()) {
  jumpToMessage(c,m);
  assert.equal(active,i?'speaker':'uplink');
  const start=cursor;
  playMessage(c,m);
  await Promise.resolve();
  const node=played.at(-1), samples=node.buffer.getChannelData(0);
  assert.equal(node.loop,false);
  assert(samples.every(s=>s*32768===41+i));
  assert.equal(samples.length,(i?100-start:50)*hop);
  ctx.currentTime+=8;
  pumpAudio();
  assert(!listening && !live);
  assert.equal(cursor,(i?100:50)-1/hop);
}
assert.equal(played.length,2);
""")

    def test_two_sided_replay_levels_limits_and_transport_changes(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const levelBox={checked:true};
globalThis.document={getElementById:id=>id==='levelVoices'?levelBox:{}};
draw=()=>{};
running=true;
const played=[];
ctx={currentTime:0,async resume(){},
  createBuffer(_,length,hz) {
    assert.equal(hz,16000);
    const data=new Float32Array(length);
    return {getChannelData:()=>data};
  },
  createBufferSource(){
    return {playbackRate:{},connect(){},disconnect(){},stop(){this.done=true},
            start(){played.push(this)}};
  }
};
const c={started_ms:5100,capture_id:'1234',trigger_sample:10*hop,
  emitted_sample:10*hop,elapsed_ms:1600,fragments:3,state:'ended'};
savedCalls=[c];
const item=getConversation(c);
for(let i=0;i<160;i++) {
  const call=i!==9 && i!==110;
  const data=new Int16Array((call?4:2)*hop);
  if (call) {
    // A quiet mic and louder speaker, then a soft tail. Neighboring
    // calls have a negative sample on both channels.
    data.fill(i<10||i>110?-1:i<48?160:0,2*hop,3*hop);
    data.fill(i<10||i>110?-1:i<32?0:i<65?16000:64,3*hop);
  }
  ingest({sample:i*hop,sources:[],wakes:[],call:call?37:0,capture_id:c.capture_id,
          uplink:call,speaker:call},data);
}
item.append({...item.key,count:3,next:2,deltas:[
 ['U',0,600,460,'Stop'],['A',450,720,750,'Yes']]});
assert.equal(bothCue(c,item.messages()),null);
await playMessage(c,null);
assert.equal(played.length,0);
item.append({...item.key,count:3,next:3,deltas:[['A',720,800,900,'.']]});
assert.equal(bothCue({...c,state:'connected'},item.messages()),null);
await playMessage(c,null);
const clip=played[0].buffer.getChannelData(0);
assert.equal(clip.length,100*hop);
assert(clip.every(s=>s>=0 && s<=.9));
assert(Math.abs(clip[4*hop]-.1)<1e-6 && Math.abs(clip[45*hop]-.1)<1e-6);
assert(Math.abs(clip[30*hop]-.2)<1e-6);
assert.equal(clip[0],0);
assert.equal(clip.at(-1),0);
assert.equal(at(40).pcm.get('speaker')[0],16000);
assert.equal(at(40).pcm.get('uplink')[0],160);
ctx.currentTime=origin+75*step;
setSpeed(.5);
assert(played[0].done);
assert.equal(played[1].buffer.getChannelData(0)[hop],clip[66*hop]);
// Seeking must stop the preview. A pending Web Audio resume cannot
// start ordinary playback in a later call.
seek(135);
assert(!listening && !previewEnd && played[1].done);
let resume;
ctx.resume=()=>new Promise(done=>{resume=done});
const pending=playMessage(c,null);
seek(120);
resume();await pending;
assert(!listening && played.length===2);
ctx.resume=async()=>{throw Error('unavailable')};
await playMessage(c,null);
assert(!previewEnd && !listening && replayError);
ctx.resume=async()=>{};
setSpeed(1);
await playMessage(c,null);
assert(!replayError);
// Roll past the first block while the playback head is still valid.
ctx.currentTime=origin+50*step;
end=capacity+11;
pumpAudio();
assert(listening && playhead()===50);
assert.equal(bothCue(c,item.messages()),null);
ctx.currentTime+=12;
assert.equal(playhead(),110-1/hop);
pumpAudio();
assert(!listening && cursor===110-1/hop && !previewEnd);
assert.equal(voiceGain(new Float32Array(1600),16000),1);
assert(voiceGain(new Float32Array(1600).fill(.0001),16000)<=40);
const spike=new Float32Array(1600);spike[20]=1;
assert(voiceGain(spike,16000)<=.45);
""")

    def test_call_shorter_than_a_poll(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const c={started_ms:4200,capture_id:'1234',trigger_sample:0,emitted_sample:0,
         elapsed_ms:220,state:'ended',fragments:0};
running=true;
for (let i=0;i<18;i++)
  ingest({capture_id:'1234',call:i>0&&i<14?37:0,sample:i*hop,sources:[],wakes:[]},
         new Int16Array(hop*2));
endings.set(1,at(13));
reconcileEnded([c]);
assert.equal(lastCall,c);
live=false;
stopped=true;
const replay=callAt(5,at(5));
assert.equal(callId(replay.owner),callId(c));
assert.equal(replay.c,undefined);
assert.equal(replay.owner.state,undefined);
assert.equal(replay.elapsed,80);
assert.equal(replay.following,true);
assert.equal(callAt(0,at(0)).c,null);
assert.equal(callAt(15,at(15)).c,null);
assert.equal(callAt(17,at(17)).c,c);
""")

    def test_adjacent_calls_reconcile_once_each(self):
        self.run_monitor(r"""
import assert from 'node:assert/strict';
const a={started_ms:1000,capture_id:'1234',trigger_sample:hop,emitted_sample:hop,
         elapsed_ms:112,state:'ended',fragments:0};
const b={...a,started_ms:1128,trigger_sample:9*hop,emitted_sample:9*hop,elapsed_ms:96};
running=true;
for (let i=0;i<16;i++)
  ingest({capture_id:a.capture_id,call:i>0&&i!==8&&i<15?37:0,sample:i*hop,sources:[],wakes:[]},
         new Int16Array(hop*2));
endings.set(1,at(7));endings.set(9,at(14));
reconcileEnded([a]);
assert.equal(endings.size,1);
assert.equal(lastCall,null);
reconcileEnded([a]);
assert.equal(endings.size,1);
reconcileEnded([b,a]);
assert.equal(lastCall,b);
assert.equal(callId(at(2).segment.identity),callId(a));
assert.equal(callId(at(10).segment.identity),callId(b));
live=false;
cursor=4;
assert.equal(displayedCall(),a);
// Repeat in reverse delivery order. B can be emitted on the idle hop
// immediately after A, before the feed starts showing its call flag.
delete at(7).segment.identity;
delete at(14).segment.identity;
endings.set(1,at(7));endings.set(9,at(14));
const earlyB={...b,trigger_sample:8*hop,emitted_sample:8*hop};
reconcileEnded([earlyB]);
reconcileEnded([earlyB,a]);
assert.equal(callId(at(2).segment.identity),callId(a));
assert.equal(callId(at(10).segment.identity),callId(earlyB));
""")

    def test_conversation_replay(self):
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
        self.run_monitor(checks)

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
        self.run_monitor(checks)

    def test_isolated_scores_follow_ids_across_workers_and_pause(self):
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
        self.run_monitor(checks)

    def test_browser_beam_gain_and_replay(self):
        # Run the actual browser model without a DOM or a device.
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
        self.run_monitor(checks)

    def test_agent_feed_matches_audio_independently_of_wake(self):
        checks = """
import assert from 'node:assert/strict';
assert.equal(title('agent'),'Wake feed');
assert.equal(callInput({call:1,call_mode:2}),'000° · Holding');
assert.equal(callInput({call:37,call_mode:3}),'Center mic');
assert.equal(callInput({call:36,call_mode:4}),'350° · Discovery');
assert.equal(callInput({call:2,call_mode:1}),'010° · Following');
assert.equal(callInput({}), 'Idle');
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
        self.run_monitor(checks)

    def test_hold_step_replay_and_end_of_capture(self):
        checks = """
import assert from 'node:assert/strict';
// Drive the real receiver and player with a synthetic clock, without
// a canvas, USB connection or speaker.
const controls=new Map();
globalThis.document={getElementById(id){
  if (!controls.has(id)) controls.set(id,{classList:{add(){},remove(){}},lastElementChild:{},
    querySelector:()=>({value:'0'})});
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
        self.run_monitor(checks)

    def test_zoom_sample_boundaries_loop_clock_and_source_switch(self):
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
        self.run_monitor(checks)

    def test_browser_origin_and_demo_feed(self):
        with subprocess.Popen([sys.executable, '-B', str(Path(__file__).parent), '--port', '0',
                               '--demo', '--minutes', '1'], stdout=subprocess.PIPE) as server:
            try:
                self.assertTrue(select.select([server.stdout], [], [], 5)[0])
                host = server.stdout.readline().decode().split('http://')[1].split('/')[0]
                for method, path, headers, expected in (
                        ('GET', '/', {}, 200), ('GET', '/conversation.mjs', {}, 200),
                        ('GET', '/feed', {}, 404),
                        ('GET', '/feed.py', {}, 404), ('GET', '/', {'Host': 'elsewhere'}, 403),
                        ('POST', '/feed', {}, 403),
                        ('POST', '/conversation', {}, 403),
                        ('POST', '/conversations', {}, 403),
                        ('POST', '/transcript', {}, 403),
                        ('POST', '/debug', {}, 403), ('GET', '/debug', {}, 404),
                        ('POST', '/debug', {'X-Dot-Monitor': '1', 'Origin': 'http://'+host}, 400),
                        ('GET', '/transcript', {}, 404),
                        ('POST', '/transcript', {'X-Dot-Monitor': '1', 'Origin': 'http://'+host}, 400),
                        ('POST', '/transcript', {'X-Dot-Monitor': '1', 'Origin': 'http://'+host,
                                                'Content-Type': 'application/json',
                                                'Transfer-Encoding': 'chunked', 'Content-Length': '1'}, 400),
                        ('POST', '/transcript', {'X-Dot-Monitor': '1', 'Origin': 'http://'+host,
                                                'Content-Type': 'application/json',
                                                'Content-Length': '257'}, 400),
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
