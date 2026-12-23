// The only audio history lives here. An ID never follows a reused track slot.
const $ = id => document.getElementById(id);
const rate=16000, hop=256, step=hop/rate, capacity=3750;
const colors=['#ffba75','#b297ff','#71bbff','#fe8ba8','#bae683'];
const mint='#6cf3cb';
const clamp=(n,a,b)=>Math.max(a,Math.min(b,n));
const pad=n=>String(n).padStart(2,'0');
const deg=a=>String(a).padStart(3,'0')+'°';
const zero=new Int16Array(hop);
const frames=new Array(capacity);
const at=i=>i>=oldest()&&i<end ? frames[i%capacity] : undefined;
const oldest=()=>Math.max(0,end-capacity);
const fixed={
  discovery:{name:'Discovery',sub:'Noise suppressed',color:mint,icon:'focus'},
  center:{name:'Center mic',sub:'Calibrated input',color:'#a4bed5',icon:'mic'},
  uplink:{name:'Call mic',sub:'Before Opus encoding',color:'#77d6ff',icon:'mic'},
  speaker:{name:'Dot speaker',sub:'System playback mix',color:'#ffcb7a',icon:'volume'},
  agent:{name:'Legacy feed',sub:'Wake service audio',color:'#8bdecf',icon:'agent'}
};
const micAngles=[150,210,270,330,30,90,null];
const micKeys=micAngles.map((angle,i)=>{
  const key='mic'+i;
  fixed[key]={name:'Mic '+(i+1),sub:angle===null?'Center · raw':'Outer · '+deg(angle),
    color:'#85ccf9',angle,icon:'mic'};
  return key;
});
let patterns=false, probeAngle=null;
let end=0, first=0, wakes=[], active='discovery', tab='mixes', trails=true;
// Capture and playback are independent. A stopped capture still owns its
// buffered frames, but has no network connection and cannot follow live.
let live=true, stopped=false, cursor=0, dragging=false, listening=false, muted=false;
let playRequest=0;
let latestTrace=-1, latestDecision=-1;
const pendingTraces=new Map();
let speed=1, loop=null, selecting=false, expired=false;
let zoomSpan=0, viewLeft=0, gesture=null;
const minLoop=.05/step, minView=.1/step;
const snap=tick=>Math.round(tick*hop)/hop;
const lower=()=>loop?.a??oldest(), upper=()=>loop?.b??end;
let ctx, volume, limiter, origin, schedule, nodes=[], connection, running=false;
let sessionTimer, retryTimer, retryCount=0, casting=false;
const activity=[];
const rowNodes=new Map(), pointNodes=new Map();
const selectedColor=()=>fixed[active]?.color || sourceColor(active);
const sourceColor=id=>activity.findLast(track=>track.id===id)?.color || colors[(id-1)%colors.length];
const title=key=>fixed[key]?.name ?? 'Source '+key;
const channel=(frame,key)=>frame?.pcm.get(key);
const level=(frame,key)=>frame?.power.get(key) ?? 0;
const dbfs=x=>x ? 20*Math.log10(x) : -Infinity;
const height=x=>clamp((dbfs(x)+74)/64,0,1);
const rms=data=>Math.sqrt(data.reduce((sum,v)=>sum+v*v,0)/hop)/32768;
const icon=name=>'<svg aria-hidden="true"><use href="#'+name+'"/></svg>';
function timecode(tick) {
  const ms=Math.round(tick*step*1000);
  return pad(Math.floor(ms/60000))+':'+pad(Math.floor(ms/1000)%60)+'.'+String(ms%1000).padStart(3,'0');
}

// The legacy LVS1 header carries no route ID. In hybrid mode the samples
// are copied from exactly one aligned input. Keep uncertainty explicit
// when two tracks coincide, instead of guessing from the wake or loudness.
export function agentRoute(pcm,sources) {
  const feed=pcm.get('agent');
  if (!feed) return {key:null,label:'Feed unavailable'};
  if (!feed.some(x=>x!==0)) return {key:null,label:'Silent · input unknown'};
  let match=null;
  for (const key of ['center',...sources.map(s=>s.id)]) {
    const data=pcm.get(key);
    if (!data || data.length!==feed.length || !feed.every((v,i)=>v===data[i])) continue;
    if (match!==null) return {key:null,label:'Multiple inputs match'};
    match=key;
  }
  return match===null ? {key:null,label:'No matching input'} :
    {key:match,label:'Input from '+title(match)};
}

export function wakeLabel(wake) {
  if (wake.button) return 'Button · no speaker assigned';
  const name=wake.id>0 ? title(wake.id) : 'Unassigned';
  return name+(wake.angle>=0?' · '+deg(wake.angle):'')+
    (Number.isFinite(wake.score)?' · '+wake.score.toFixed(3):'');
}

function lastWake(n) {
  return wakes.findLast(w=>w.n<=n);
}

function wakeSource(n) {
  const event=lastWake(n);
  return event && !event.button && event.id>0 && (n-event.n)*step<5 ? event.id : null;
}

// Listener.call marks the actual capture interval. A wake alone never proves
// that a session opened. Preserve each observed snapshot for paused replay.
let savedCalls=[], selectedCall=null, lastCall=null, pollBusy=false, archiveRequest;
const callHeaders={'X-Dot-Monitor':'1'};
function trackCall(frame,previous,n) {
  if (!frame.call) return;
  frame.callStart=previous?.callStart??n;
  frame.diagnostics=frame.diagnostics??previous?.diagnostics;
  frame.observed=frame.observed??previous?.observed;
}

async function refreshCalls() {
  if (casting) return;
  archiveRequest?.abort();
  const request=archiveRequest=new AbortController();
  const timer=setTimeout(()=>request.abort(),4000);
  const note=$('callNote'),picker=$('callPicker');
  try {
    const res=await fetch('/conversations',{method:'POST',headers:callHeaders,signal:request.signal});
    if (!res.ok) throw Error();
    const rows=await res.json();
    if (request!==archiveRequest) return;
    savedCalls=rows;
    const chosen=selectedCall?.started_ms;
    selectedCall=rows.find(c=>c.started_ms===chosen)??null;
    picker.replaceChildren(new Option('Follow timeline',''));
    for (const c of rows) {
      const date=new Date(c.started_ms).toLocaleString(undefined,{month:'short',day:'numeric',
        hour:'2-digit',minute:'2-digit',second:'2-digit'});
      picker.add(new Option(date+' · '+(c.elapsed_ms/1000).toFixed(1)+' s · '+c.reason,String(c.started_ms)));
    }
    picker.value=selectedCall?String(selectedCall.started_ms):'';
    note.textContent=rows.length?'':'Completed calls will appear here after the Dot saves them.';
  } catch {
    if (request===archiveRequest) note.textContent='Saved calls unavailable · Check the USB connection.';
  } finally { clearTimeout(timer); }
}

async function pollCall() {
  const request=connection,frame=at(end-1);
  if (pollBusy || casting || !request || !frame?.call) return;
  pollBusy=true;
  try {
    const response=await fetch('/conversation',{method:'POST',headers:callHeaders,signal:request.signal});
    if (!response.ok) return;
    const c=await response.json(), current=at(end-1);
    if (!c || request!==connection || current?.callStart!==frame.callStart ||
        c.state==='ended' || c.trigger_sample>current.sample) return;
    current.diagnostics=c;
    current.observed=end-1;
  } catch { /* The microphone and replay stay available on older firmware. */ }
  finally { pollBusy=false; }
}

function showCall(n,frame) {
  const inCall=!!frame?.call && !selectedCall;
  const stale=inCall && (n-frame.observed)*step>1.5;
  const c=selectedCall??(inCall?(stale?null:frame.diagnostics):live?lastCall:null);
  const status=$('callState');
  $('callPanel').hidden=!c && !inCall;
  const failed=c?.reason && !['button','standby','stop','timeout'].includes(c.reason);
  status.dataset.kind=failed?'error':inCall?'active':'';
  if (!inCall && !c) {
    status.textContent=end && !live?'No call here':'Waiting for a call';
    return;
  }
  const label={connecting:'Connecting',connected:'WebRTC connected',local:'Local capture',ended:'Ended'};
  status.textContent=c?.reason?(selectedCall?'Saved':'Last call')+' · '+c.reason:
    (live?'':'Replay · ')+(label[c?.state]??'Microphone active');
  const wake=inCall?lastWake(frame.callStart):null;
  const near=wake && (frame.callStart-wake.n)*step<3?wake:null;
  const angle=c?.azimuth_deg??near?.angle;
  const source=c?.source_id??near?.id;
  $('callTrigger').textContent=angle===-1?'Action':source?'Alexa · Source '+source:angle>=0?'Alexa':'—';
  $('callBeam').textContent=inCall?(frame.call===37?'Center':deg((frame.call-1)*10)):
    (angle===-1?'Center':deg(angle)+' at wake');
  const elapsed=c?.elapsed_ms??(n-frame.callStart)*16;
  $('callDuration').textContent=(!c && frame.callStart===0?'≥ ':'')+(elapsed/1000).toFixed(1)+' s';
  $('callSetup').textContent=c?.ready_ms>=0?c.ready_ms+' ms':'—';
  $('callSent').textContent=c?.ready_ms>=0?(c.sent_ms/1000).toFixed(1)+' s':'—';
  $('callQueue').textContent=c?c.queue_ms+' / '+c.peak_ms+' ms':'—';
  const events=$('callEvents'),key=JSON.stringify(c?.speakers??[]);
  if (events.dataset.key!==key) {
    events.dataset.key=key;
    events.replaceChildren(...(c?.speakers??[]).map(([ms,who])=>{
      const item=document.createElement('span');
      item.className=who==='A'?'reply':'';
      item.textContent=(who==='A'?'GPT':'You')+'  '+(ms/1000).toFixed(1)+'s';
      return item;
    }));
  }
  const info=[];
  if (!c) info.push('Waiting for agentd diagnostics');
  if (c?.changes) info.push((c.changes>16?'Last 16 of '+c.changes:'Transcript activity')+' · Times from call start');
  if (c?.reason==='transport-stalled') {
    const why={11:'worker socket full',32:'worker socket closed',4:'write interrupted',0:'partial write'};
    info.push('Microphone write failed · '+(why[c.write_errno]??'unknown cause')+' (errno '+c.write_errno+')');
  }
  $('callInfo').textContent=info.join(' · ');
}

function ingest(meta, samples) {
  if (!end) first=meta.sample;
  if (meta.sample !== first+end*hop) throw Error('Discontinuous clock');
  const keys=['center','discovery',...meta.sources.map(s=>s.id)];
  if (meta.agent) keys.push('agent');
  if (meta.raw) keys.push(...micKeys);
  if (meta.uplink) keys.push('uplink');
  if (meta.speaker) keys.push('speaker');
  if (samples.length!==keys.length*hop) throw Error('Channel count changed');
  const pcm=new Map(),power=new Map();
  keys.forEach((key,i)=>{
    const data=samples.subarray(i*hop,(i+1)*hop);
    pcm.set(key,data);power.set(key,rms(data));
  });
  // Each historical segment keeps its own color and row, even after the
  // track expires. Only simultaneous IDs must occupy different lanes.
  for (let i=activity.length-1;i>=0;i--)
    if (activity[i].last<=end-capacity) activity.splice(i,1);
  const inUse=new Set();
  for (const source of meta.sources) {
    const existing=activity.findLast(track=>track.id===source.id && track.last===end-1);
    if (existing) { existing.last=end;inUse.add(existing.row); }
  }
  for (const source of meta.sources) {
    if (activity.some(track=>track.last===end && track.id===source.id)) continue;
    const row=colors.findIndex((_,i)=>!inUse.has(i));
    inUse.add(row);
    activity.push({id:source.id,first:end,last:end,color:colors[row],row});
  }
  // Discovery audio for this hop was generated on the next hop. Its
  // delayed 512-sample analysis window therefore starts at end - 60.
  const noise=background.update(meta.sample/hop+1,at(end-60),at(end-59));
  const route=agentRoute(pcm,meta.sources);
  // The Dot scores on a different thread and sends results on its own
  // clocked subscription. Attach late rows to their audio, and keep up to
  // a second of early rows until those samples reach the ring.
  const {traces=[],...frame}=meta;
  const previous=at(end-1);
  trackCall(frame,previous,end);
  if (previous?.call && !frame.call) {
    lastCall=null;
    if (casting) lastCall={...previous.diagnostics,state:'ended',reason:'standby'};
    else if (connection) {
      const request=connection, id=previous.diagnostics?.started_ms;
      setTimeout(async()=>{
        if (connection!==request) return;
        await refreshCalls();
        if (connection===request && id && savedCalls[0]?.started_ms===id) lastCall=savedCalls[0];
      },400);
    }
  }
  frames[end%capacity]={...frame,pcm,power,noise,route};
  end++;
  if (pendingTraces.has(end-1)) {
    traces.push(pendingTraces.get(end-1));
    pendingTraces.delete(end-1);
  }
  for (const row of traces) {
    const n=(row.sample-first)/hop;
    if (!Number.isInteger(n) || n<oldest() || n>=end+rate/hop || row.sample%(hop*blockHops)) continue;
    if (n>=end) {
      pendingTraces.set(n,row);
      continue;
    }
    at(n).trace=row;
    latestTrace=Math.max(n,latestTrace);
    if (row.hit) latestDecision=Math.max(n,latestDecision);
  }
  for (const [sample,id,angle,button,score] of meta.wakes) {
    const n=Math.round((sample-first)/hop);
    if (n>=oldest() && n<=end+5) wakes.push({n,id,angle,button,score});
  }
  while (wakes[0]?.n<oldest()) wakes.shift();
  if (loop && loop.a<oldest()) {
    // Never substitute reused ring slots for the passage being compared.
    loop=null;
    expired=true;
    pauseAt(oldest());
  }
  if (!running) {
    running=true;
    $('notice').hidden=true;
    $('playAudio').disabled=false;
    $('capture').hidden=false;
    status(casting?'Demo input':'USB connected',casting?'demo':'ready');
  }
  if (end>=180) retryCount=0;
}

function status(label,state='') {
  $('status').className=state;
  $('status').lastElementChild.textContent=label;
}
function notice(text,detail,busy) {
  $('notice').hidden=false;
  $('noticeTitle').textContent=text;
  $('detail').textContent=detail;
  $('notice').querySelector('.spinner').hidden=!busy;
  $('retry').hidden=busy;
}
function unsubscribe() {
  clearTimeout(sessionTimer);
  clearTimeout(retryTimer);
  retryTimer=null;
  connection?.abort();
  connection=null;
}
function stopCapture() {
  if (!end || stopped) return;
  stopped=true;
  pauseAt(playhead());
  unsubscribe();
  status('Capture stopped','stopped');
  $('capture').classList.add('start');
  $('capture').innerHTML=icon('antenna')+'<span>New capture</span>';
  $('capture').title='Start a fresh capture after clearing this history';
  $('historyState').textContent='Capture stopped · History held in this tab';
  $('tip').hidden=true;
  draw();
}
function reset() {
  unsubscribe();
  playRequest++;
  stopAudio();
  ctx?.close().catch(()=>{});
  ctx=volume=limiter=null;
  running=listening=dragging=stopped=false;
  speed=1;loop=gesture=null;selecting=expired=false;
  zoomSpan=viewLeft=0;
  end=cursor=0;
  latestTrace=latestDecision=-1;
  pendingTraces.clear();
  background=new Background();
  first=0;wakes=[];activity.length=0;frames.fill(undefined);
  lastCall=null;
  live=true;
  if (typeof active==='number') active='discovery';
  $('capture').hidden=true;
  $('capture').classList.remove('start');
  $('capture').innerHTML=icon('stop')+'<span>Stop capture</span>';
  $('capture').title='Stop receiving audio in this tab and keep its history';
  $('historyState').textContent='60 seconds of audio in memory';
  $('playAudio').disabled=true;
  $('tip').hidden=true;
  updatePlay();
}
function disconnect() {
  reset();
  archiveRequest?.abort();archiveRequest=null;
  savedCalls=[];selectedCall=null;
  $('callPicker').replaceChildren(new Option('Follow timeline',''));
  $('callNote').textContent='';
  $('powerButton').setAttribute('aria-label','Connect to Dot');
  $('powerButton').title='Connect to Dot';
  status('Disconnected');
  notice('Monitor disconnected','Audio history cleared. The Dot continues running.',false);
}
async function connect() {
  reset();
  const request=new AbortController();
  connection=request;
  $('powerButton').setAttribute('aria-label','Disconnect and clear history');
  $('powerButton').title='Disconnect and clear history';
  status('Connecting');
  if (!retryCount) refreshCalls();
  notice('Connecting to the Dot','Checking the USB audio feed…',true);
  const guard=ms=>{
    clearTimeout(sessionTimer);
    sessionTimer=setTimeout(()=>request.abort(),ms);
  };
  guard(7500);
  try {
    const response=await fetch('/feed',{method:'POST',headers:{'X-Dot-Monitor':'1'},
      cache:'no-store',signal:request.signal});
    if (!response.ok) throw Error('Connection refused');
    casting=response.headers.get('X-Input')==='demo';
    $('device').textContent=casting?'Synthetic room':'Echo Dot  ·  2nd gen';
    const reader=response.body.getReader();
    const decoder=new TextDecoder();
    let tail=new Uint8Array(0);
    while (connection===request) {
      const {done,value}=await reader.read();
      if (done || connection!==request) break;
      guard(1800);
      const data=new Uint8Array(tail.length+value.length);
      data.set(tail); data.set(value,tail.length);
      const view=new DataView(data.buffer);
      let i=0;
      while (i+8<=data.length) {
        const header=view.getUint32(i,true), size=view.getUint32(i+4,true);
        if (header>16384 || size>16384 || size%512) throw Error('Invalid packet');
        if (i+8+header+size>data.length) break;
        i+=8;
        const meta=JSON.parse(decoder.decode(data.subarray(i,i+header)));
        i+=header;
        ingest(meta,new Int16Array(data.buffer.slice(i,i+size)));
        i+=size;
      }
      tail=data.slice(i);
    }
  } catch {
    // A capture gap ends this session. Clear queued playback before retrying.
  } finally {
    if (connection===request) {
      reset();
      const again=++retryCount<=4;
      status('Offline');
      notice('No live audio','Check USB, the hybrid listener and the Dot’s mute button.'+
        (again?' Retrying…':''),again);
      $('powerButton').title=again?'Stop reconnecting':'Connect to Dot';
      if (again) retryTimer=setTimeout(connect,Math.min(8000,1500*retryCount));
    }
  }
}
function stopAudio() {
  for (const node of nodes) {
    node.onended=null;
    node.stop();
    node.disconnect();
  }
  nodes=[];
}
// Assemble exactly the requested half-open sample range, including partial
// first and last hops. Missing track IDs are silent, even after slot reuse.
function audioBuffer(from,to) {
  const length=Math.round((to-from)*hop);
  const sound=ctx.createBuffer(1,length,rate);
  const data=sound.getChannelData(0);
  for(let sample=Math.round(from*hop),i=0;i<length;) {
    const pcm=channel(at(Math.floor(sample/hop)),active)||zero;
    const start=sample%hop, count=Math.min(length-i,hop-start);
    for(let j=0;j<count;j++) data[i++]=pcm[start+j]/32768;
    sample+=count;
  }
  return sound;
}
function playBuffer(sound,when,offset,repeat=false) {
  const node=ctx.createBufferSource();
  node.buffer=sound;
  node.loop=repeat;
  node.playbackRate.value=speed;
  node.connect(volume);
  node.onended=()=>{node.disconnect();nodes=nodes.filter(s=>s!==node)};
  nodes.push(node);
  node.start(when,offset);
}
function restartAudio() {
  stopAudio();
  if (!listening || !ctx || !end || dragging) return;
  if (loop) {
    if (cursor<loop.a || cursor>=loop.b) cursor=loop.a;
    // AudioBufferSourceNode repeats at the sample boundary, independently
    // of the paint loop and timer throttling in a background tab.
    const buffer=audioBuffer(loop.a,loop.b);
    const when=ctx.currentTime;
    origin=when-cursor*step/speed;
    playBuffer(buffer,when,(cursor-loop.a)*step,true);
    return;
  }
  const start=live ? Math.max(oldest(),end-13) : clamp(cursor,oldest(),end);
  if (start===end) {pauseAt(end);return}
  schedule=Math.floor(start);
  origin=ctx.currentTime+.025-start*step/speed;
  pumpAudio();
}
// Keep fractional hops until we look up a frame. A 100 ms step is exactly
// 1,600 samples (6.25 hops), so rounding every step would drift by 40 ms/s.
function playhead() {
  if (!end) return 0;
  if (listening && !dragging && ctx) {
    const elapsed=Math.round((ctx.currentTime-origin)*speed*rate)/hop;
    if (loop) return loop.a+(Math.max(cursor,elapsed)-loop.a)%(loop.b-loop.a);
    return clamp(elapsed,live?oldest():Math.max(cursor,oldest()),end);
  }
  return live ? end : clamp(cursor,oldest(),end);
}
function pumpAudio() {
  if (!listening || dragging || !ctx || !end || loop) return;
  const head=playhead();
  const interval=step/speed;
  if (stopped && schedule===end) {
    if (head>=end) pauseAt(end);
    return;
  }
  if (!stopped && speed<1 && (schedule<oldest() || origin+oldest()*interval>ctx.currentTime+.026)) {
    pauseAt(oldest());
    return;
  }
  // The first block may start well inside a hop. At ¼× its skipped
  // prefix can exceed the scheduling lead, even when playback is on time.
  const next=live?schedule:Math.max(cursor,schedule);
  if (schedule<oldest() || origin+next*interval<ctx.currentTime-.005 ||
      (live && end-head>36)) {
    if (!stopped && speed===1 && (live || end-head<20)) live=true;
    else cursor=head;
    restartAudio();
    return;
  }
  if (!stopped && !live && speed===1 && end-head<=13) {
    live=true;restartAudio();return;
  }
  while (schedule<end && origin+schedule*interval<ctx.currentTime+.135) {
    const count=Math.min(end-schedule,5);
    const sound=audioBuffer(schedule,schedule+count);
    const offset=live ? 0 : Math.max(0,cursor-schedule)*step;
    playBuffer(sound,origin+schedule*interval+offset/speed,offset);
    schedule+=count;
  }
}
function updatePlay() {
  const label=listening?'Pause':live?'Listen':!loop&&stopped&&cursor===end?'Replay':'Play';
  $('playAudio').innerHTML=icon(listening?'pause':'play')+'<span>'+label+'</span>';
  $('playAudio').title=listening?'Pause (Space)':'Start headphone playback (Space)';
}
function pauseAt(tick) {
  if (!end) return;
  playRequest++;
  // During capture the end boundary belongs to the next incoming frame.
  // Pin the current sample so its direction and levels stay put on pause.
  cursor=clamp(tick,lower(),loop||stopped?upper():end-1/hop);
  live=listening=false;
  stopAudio();
  updatePlay();
}
async function togglePlay() {
  if (!end) return;
  if (listening) return pauseAt(playhead());
  const request=++playRequest;
  try {
    if (!ctx) {
      ctx=new AudioContext({latencyHint:'interactive'});
      volume=ctx.createGain();
      limiter=ctx.createDynamicsCompressor();
      limiter.threshold.value=-4; limiter.ratio.value=20; limiter.knee.value=2;
      volume.connect(limiter).connect(ctx.destination);
      gain();
    }
    await ctx.resume();
    if (request!==playRequest || !ctx || !end) return;
    if (!loop && stopped && cursor===end) cursor=oldest();
    listening=true;
    restartAudio();
  } catch {
    $('output').textContent='Check your audio output';
  }
  updatePlay();
}
function gain() {
  const v=Number($('gain').value);
  $('db').textContent=muted?'Muted':(v>0?'+':'')+v+' dB';
  $('gain').style.setProperty('--gain',100*(v+42)/66+'%');
  $('mute').innerHTML=icon(muted?'muted':'volume');
  $('mute').setAttribute('aria-label',muted?'Unmute playback':'Mute playback');
  if (volume) volume.gain.setTargetAtTime(muted?0:10**(v/20),ctx.currentTime,.008);
}
function choose(key) {
  if (!running) return;
  if (!live) cursor=playhead();
  active=key;
  tab=micKeys.includes(key)?'mics':'mixes';
  restartAudio();
  draw();
}
function seek(n) {
  if (!end) return;
  live=!stopped && !loop && n>=end;
  if (live) speed=1;
  cursor=clamp(n,lower(),upper());
  restartAudio();
  updatePlay();
}
function skip(seconds) { seek(playhead()+seconds/step); }
function stepBy(direction) { pauseAt(playhead()+direction*(rate/10)/hop); }
function setSpeed(value) {
  const head=playhead();
  speed=value;
  // At the live edge, give slow playback five seconds of history to start.
  if (live && speed!==1) {
    live=false;
    cursor=Math.max(oldest(),end-5/step);
  } else if (!live) cursor=head;
  restartAudio();
  updatePlay();
}
function goLive() {
  if (!end || stopped) return;
  loop=null;selecting=expired=false;
  seek(end);
}
function clearLoop() {
  const head=playhead();
  selecting=expired=false;
  if (!loop) return;
  loop=null;
  cursor=head;
  restartAudio();
  updatePlay();
}
function hitTest(event,box) {
  const r=box.getBoundingClientRect();
  return clamp((event.clientX-r.left-2)/(r.width-4),0,1);
}
function timelineWindow(head=playhead()) {
  if (gesture) return gesture.view;
  if (!zoomSpan) return {left:end-windowSize(),size:windowSize()};
  const size=Math.min(end-oldest(),zoomSpan);
  // The live listening head trails the newest packet by the playout latency.
  if (live) viewLeft=Math.min(end-size,head-.8*size);
  else if (head<viewLeft || head>viewLeft+size) {
    const fits=loop && loop.b-loop.a<=size;
    viewLeft=(fits?(loop.a+loop.b)/2:head)-size/2;
  }
  viewLeft=clamp(viewLeft,oldest(),end-size);
  return {left:viewLeft,size};
}
function zoomTo(size,center) {
  if (gesture || !end) return;
  zoomSpan=size && size<end-oldest()?Math.max(minView,size):0;
  viewLeft=center-zoomSpan/2;
  draw();
}
function zoomBy(factor) {
  const span=zoomSpan || end-oldest();
  zoomTo(span*factor,playhead());
}
function selection(a,b) {
  if (end-oldest()<minLoop || Math.max(a,b)<oldest() || Math.min(a,b)>end) return null;
  const left=clamp(snap(Math.min(a,b)),oldest(),end-minLoop);
  return {a:left,b:clamp(snap(Math.max(a,b)),left+minLoop,end)};
}
function edgeAt(tick,scale) {
  if (!loop) return null;
  const da=Math.abs(loop.a-tick),db=Math.abs(loop.b-tick);
  return Math.min(da,db)*scale<=9 ? (da<=db?loop.b:loop.a) : null;
}
function scrub(e) {
  if (!end || (gesture && gesture.id!==e.pointerId)) return;
  const x=hitTest(e,bar),view=timelineWindow();
  const tick=snap(view.left+x*view.size);
  const scale=(bar.clientWidth-4)/view.size;
  const edge=edgeAt(tick,scale);
  const mark=selecting || e.shiftKey || edge!==null;
  bar.style.cursor=edge!==null?'ew-resize':mark?'crosshair':'pointer';
  if (e.type==='pointerdown') {
    if (gesture || e.button!==0) return;
    const head=playhead();
    gesture={id:e.pointerId,view,mark,anchor:edge??tick,head,live};
    bar.setPointerCapture(e.pointerId);
    dragging=true;
    stopAudio();
    if (mark) live=false;
  }
  const n=Math.min(end-1,Math.floor(tick));
  const box=$('wave').getBoundingClientRect();
  const lane=Math.floor((e.clientY-box.top-(box.height-39))/5);
  const track=activity.find(t=>t.row===lane && t.first<=n && t.last>=n);
  const marker=!track && wakes.find(w=>Math.abs(tick-w.n)*scale<7);
  const tip=$('tip');
  tip.hidden=!end;
  tip.style.left=clamp(x*100,9,91)+'%';
  tip.textContent=track && !dragging && !mark ? title(track.id) : marker && !dragging && !mark ? wakeLabel(marker) :
    n<oldest()?'No history':tick===end&&!stopped?'Live':timecode(tick);
  if (!gesture) return;
  if (gesture.mark) {
    gesture.draft=selection(gesture.anchor,tick);
    cursor=clamp(tick,oldest(),end);
  } else {
    seek(marker && e.type==='pointerdown'?marker.n-70:tick);
    if (track && e.type==='pointerdown') choose(track.id);
  }
}
function finishScrub(e) {
  if (!gesture || gesture.id!==e.pointerId) return;
  const drag=gesture;
  gesture=null;
  dragging=false;
  $('tip').hidden=true;
  if (drag.mark) {
    if (drag.draft && drag.draft.a>=oldest() && e.type!=='pointercancel') {
      loop=drag.draft;
      cursor=loop.a;
      live=selecting=expired=false;
    } else {
      cursor=drag.head;
      live=drag.live && !stopped;
    }
  }
  restartAudio();
  updatePlay();
  draw();
}
const bar=typeof document==='undefined'?null:$('scrub');
function bindControls() {
  $('refreshCalls').onclick=refreshCalls;
  $('callPicker').onchange=e=>{
    selectedCall=savedCalls.find(c=>String(c.started_ms)===e.target.value)??null;
  };
  $('scorePlot').onclick=e=>{
    const {left,size}=timelineWindow();
    pauseAt(left+hitTest(e,e.currentTarget)*size);
  };
  for(const [name,direction] of [['priorBlock',-1],['nextBlock',1]]) {
    $(name).onclick=()=>{
      const tick=blockTarget(playhead(),direction);
      if (tick!==null) pauseAt(tick);
    };
  }
  $('decision').onclick=()=>{
    if (latestDecision>=lower() && latestDecision<upper()) pauseAt(latestDecision);
  };
  $('discoveryScore').onclick=()=>choose('discovery');
  for (const key of ['source','second']) {
    $(key+'Score').onclick=()=>{
      const s=at(displayBlock(playhead()))?.trace?.[key];
      if (s) choose(s.id);
    };
  }
  bar.onpointerdown=bar.onpointermove=scrub;
  bar.onpointercancel=bar.onlostpointercapture=finishScrub;
  bar.onpointerleave=()=>{$('tip').hidden=true};
  $('zoomIn').onclick=()=>zoomBy(.5);
  $('zoomOut').onclick=()=>zoomBy(2);
  $('fit').onclick=()=>zoomTo(0,0);
  $('fitLoop').onclick=()=>{if(loop) zoomTo((loop.b-loop.a)*1.16,(loop.a+loop.b)/2)};
  $('loop').onclick=()=>{
    if (loop || selecting) clearLoop();
    else {selecting=true;expired=false}
    draw();
  };
  $('speed').onchange=e=>{setSpeed(Number(e.target.value));e.target.blur()};
  const overview=$('overview');
  overview.onpointerdown=overview.onpointermove=e=>{
    if (!end || !zoomSpan || gesture) return;
    if (e.type==='pointerdown') overview.setPointerCapture(e.pointerId);
    if (!overview.hasPointerCapture(e.pointerId)) return;
    const point=oldest()+hitTest(e,overview)*(end-oldest());
    seek(snap(point));
    viewLeft=cursor-zoomSpan/2;
  };
  $('playAudio').onclick=togglePlay;
  $('mute').onclick=()=>{muted=!muted;gain()};
  $('gain').oninput=()=>{muted=false;gain()};
  $('live').onclick=()=>live?pauseAt(playhead()):goLive();
  $('capture').onclick=()=>{
    if (!stopped) return stopCapture();
    $('replace').returnValue='';
    $('replace').showModal();
  };
  $('replace').onclose=()=>{
    if ($('replace').returnValue==='start' && stopped) {retryCount=0;connect()}
  };
  $('wake').onclick=()=>{if (wakes.length) seek(wakes.at(-1).n-70)};
  $('next100').onclick=()=>stepBy(1);
  $('back100').onclick=()=>stepBy(-1);
  $('next5').onclick=()=>skip(5);
  $('back5').onclick=()=>skip(-5);
  $('powerButton').onclick=()=>{if(stopped||connection||retryTimer)disconnect();else{retryCount=0;connect()}};
  $('retry').onclick=()=>{retryCount=0;connect()};
  $('about').onclick=()=>$('info').showModal();
  $('patterns').onclick=()=>{
    patterns=!patterns;
    $('patterns').setAttribute('aria-checked',String(patterns));
    $('patternBar').hidden=!patterns;
    probeAngle=null;
    draw();
  };
  $('frequency').onchange=draw;
  $('discoveryKey').onclick=()=>choose('discovery');
  const map=$('radar').parentElement;
  map.onpointermove=e=>{
    if(!patterns)return;
    const bounds=map.getBoundingClientRect();
    const x=e.clientX-bounds.left-bounds.width/2,y=e.clientY-bounds.top-bounds.height/2;
    probeAngle=Math.hypot(x,y)<12?null:(Math.round(Math.atan2(x,-y)*360/tau)+360)%360;
  };
  map.onpointerleave=()=>{probeAngle=null};
  $('trails').onclick=()=>{trails=!trails;$('trails').setAttribute('aria-checked',String(trails))};
  $('mixes').onclick=()=>{tab='mixes';draw()};
  $('mics').onclick=()=>{tab='mics';draw()};
  window.addEventListener('keydown',e=>{
    if (gesture || $('info').open || $('replace').open || ['INPUT','SELECT'].includes(e.target.tagName) || e.ctrlKey||e.metaKey||e.altKey) return;
    if(e.code==='Space') {if(!e.repeat) togglePlay()}
    else if(e.code==='ArrowLeft') e.shiftKey?skip(-5):stepBy(-1);
    else if(e.code==='ArrowRight') e.shiftKey?skip(5):stepBy(1);
    else if(e.code==='KeyL' && !stopped) goLive();
    else if(e.key==='+' || e.key==='=') zoomBy(.5);
    else if(e.key==='-') zoomBy(2);
    else if(e.key==='0') zoomTo(0,0);
    else if(e.key==='Escape') clearLoop();
    else if(e.code==='KeyM') $('mute').click();
    else if(e.code==='Home') seek(oldest());
    else if(e.code==='End') seek(end);
    else return;
    e.preventDefault();
  });
  window.addEventListener('pagehide',disconnect);
}

function graphics(canvas) {
  const scale=Math.min(2,devicePixelRatio||1),w=canvas.clientWidth,h=canvas.clientHeight;
  if (canvas.width!==Math.round(w*scale)||canvas.height!==Math.round(h*scale)) {
    canvas.width=Math.round(w*scale);canvas.height=Math.round(h*scale);
  }
  const c=canvas.getContext('2d');
  c.setTransform(scale,0,0,scale,0,0);
  c.clearRect(0,0,w,h);
  return [c,w,h];
}
const tau=Math.PI*2;
const rad=angle=>angle*tau/360-Math.PI/2;
const polar=(angle,r)=>[Math.cos(rad(angle))*r,Math.sin(rad(angle))*r];
function circle(c,x,y,r,fill,stroke,width=1) {
  c.beginPath();c.arc(x,y,r,0,tau);
  if(fill){c.fillStyle=fill;c.fill()}
  if(stroke){c.strokeStyle=stroke;c.lineWidth=width;c.stroke()}
}
function line(c,p,q,color,width=1) {
  c.beginPath();c.moveTo(...p);c.lineTo(...q);c.strokeStyle=color;c.lineWidth=width;c.stroke();
}
function dot(c,r,angle,wake) {
  c.save();
  c.shadowColor='#000d';c.shadowBlur=12;c.shadowOffsetY=5;
  circle(c,0,2,r+1,'#090d10','#050708',2);
  c.shadowColor='transparent';c.shadowOffsetY=0;
  const face=c.createLinearGradient(-r,-r,r,r);
  face.addColorStop(0,'#535b5f');face.addColorStop(.4,'#333a3e');face.addColorStop(1,'#171b20');
  circle(c,0,0,r,face,'#566269',1);
  circle(c,0,0,r-3,null,'#182025',2);
  c.shadowBlur=7;c.shadowColor=wake?'#73dfff':'#56dfc185';
  if (angle!=null) {
    c.strokeStyle=wake?'#83e4ff':'#68ead1';c.lineWidth=2.7;
    c.beginPath();c.arc(0,0,r-3,rad(angle-26),rad(angle+26));c.stroke();
  }
  c.shadowColor='transparent';
  c.scale(r/40,r/40);
  for(const a of micAngles) circle(c,...polar(a||0,a===null?0:32),1.25,'#101518','#5c6668',.5);
  for(const a of [0,90,180,270]) {
    const [x,y]=polar(a,18);
    circle(c,x,y,7.6,'#252b30','#535b5f',.7);
    if(a===90) circle(c,x,y,1.9,'#c8d1d7');
    if(a===270){
      circle(c,x,y,3.5,null,'#c8d1d7');
      line(c,[x-3,y+3],[x+3,y-3],'#c8d1d7');
    }
    if(a===0||a===180)line(c,[x-3.7,y],[x+3.7,y],'#c8d1d7',1.4);
    if(a===0)line(c,[x,y-3.7],[x,y+3.7],'#c8d1d7',1.4);
  }
  c.restore();
}
// Estimated linear responses. The listener supplies bearings, not filter
// coefficients. All complex vectors here have interleaved real/imag parts.
const frequencies=[500,1000,2000,3000,4000];
const M=micAngles.length;
const matrix=()=>new Float64Array(2*M*M);
function steering(hz,angle) {
  const v=new Float64Array(2*M);
  for (let m=0;m<M;m++) {
    const phase=micAngles[m]===null?0:tau*hz*.036/343*Math.cos((angle-micAngles[m])*tau/360);
    v[2*m]=Math.cos(phase);v[2*m+1]=Math.sin(phase);
  }
  return v;
}

// Accumulate a scaled outer product x xᴴ into an existing covariance.
function accumulate(a,x,weight,decay=1) {
  for(let i=0;i<M;i++) for(let j=0;j<M;j++) {
    const k=2*(i*M+j);
    a[k]=decay*a[k]+weight*(x[2*i]*x[2*j]+x[2*i+1]*x[2*j+1]);
    a[k+1]=decay*a[k+1]+weight*(x[2*i+1]*x[2*j]-x[2*i]*x[2*j+1]);
  }
}

// Solve Rw = a for a positive-definite, diagonally loaded R. This covers
// both beam.cpp's interferer model and spatial.cpp's measured background.
function solve(noise,load,aim,limit) {
  const a=noise.slice(), v=aim.slice();
  for (let m=0;m<M;m++) a[2*m*(M+1)]+=load;
  for (let i=0;i<M;i++) {
    const d=a[2*(i*M+i)];
    v[2*i]/=d;v[2*i+1]/=d;
    for (let j=i+1;j<M;j++) {
      const k=2*(i*M+j);
      a[k]/=d;a[k+1]/=d;
    }
    for (let r=0;r<M;r++) {
      if (r===i) continue;
      const k=2*(r*M+i), x=a[k], y=a[k+1];
      v[2*r]-=x*v[2*i]-y*v[2*i+1];
      v[2*r+1]-=y*v[2*i]+x*v[2*i+1];
      for (let j=i+1;j<M;j++) {
        const p=2*(r*M+j),q=2*(i*M+j);
        a[p]-=x*a[q]-y*a[q+1];
        a[p+1]-=x*a[q+1]+y*a[q];
      }
    }
  }
  const norm=v.reduce((sum,x,i)=>sum+x*aim[i],0);
  for(let i=0;i<v.length;i++) v[i]/=norm;
  const power=v.reduce((sum,x)=>sum+x*x,0);
  if (limit && power>1) {
    const blend=Math.sqrt((1-1/M)/(power-1/M));
    for(let i=0;i<v.length;i++) v[i]=blend*v[i]+(1-blend)*aim[i]/M;
  }
  return v;
}

export function sourceWeights(hz,angle,sources) {
  const model=matrix();
  for(const s of sources) {
    const diff=Math.abs(angle-s.angle);
    if (Math.min(diff,360-diff)>=30) accumulate(model,steering(hz,s.angle),16/M);
  }
  return solve(model,1,steering(hz,angle),true);
}

export function discoveryWeights(hz,angle,noise=matrix()) {
  let load=1e-5;
  for(let i=0;i<M;i++) load+=.04*noise[2*i*(M+1)]/M;
  return solve(noise,load,steering(hz,angle),false);
}

export function response(w,hz,angle) {
  const v=steering(hz,angle);
  let re=0,im=0;
  for(let i=0;i<w.length;i+=2) {
    re+=w[i]*v[i]+w[i+1]*v[i+1];
    im+=w[i]*v[i+1]-w[i+1]*v[i];
  }
  return 10*Math.log10(Math.max(1e-6,re*re+im*im));
}

// Compute only the five DFT bins used by the array viewer. Snapshot every
// eight hops on the Dot's clock so rewinding never uses future noise.
export class Background {
  constructor() {
    this.noise=frequencies.map(matrix);
    this.design=null;
    this.windows=frequencies.map(hz=>{
      const w=new Float64Array(4*hop);
      for(let i=0;i<2*hop;i++) {
        const gain=Math.sin(Math.PI*(i+.5)/(2*hop))/32768;
        w[2*i]=gain*Math.cos(tau*hz*i/rate);
        w[2*i+1]=-gain*Math.sin(tau*hz*i/rate);
      }
      return w;
    });
  }
  update(tick,prior,current) {
    if (!prior?.raw || !current?.raw) {
      if (this.design) {
        this.design=null;
        this.noise=frequencies.map(matrix);
      }
      return null;
    }
    const band=new Float64Array(2*M);
    for(let b=0;b<frequencies.length;b++) {
      const w=this.windows[b];
      for(let m=0;m<M;m++) {
        const x=prior.pcm.get(micKeys[m]),y=current.pcm.get(micKeys[m]);
        let re=0,im=0;
        for(let i=0;i<hop;i++) {
          re+=x[i]*w[2*i]+y[i]*w[2*(hop+i)];
          im+=x[i]*w[2*i+1]+y[i]*w[2*(hop+i)+1];
        }
        band[2*m]=re;band[2*m+1]=im;
      }
      accumulate(this.noise[b],band,.018,.982);
    }
    if (tick%8===0 || !this.design) this.design=this.noise.map(a=>a.slice());
    return this.design;
  }
}

let background=new Background();

// The arrow marks the reported Discovery bearing even when another
// stream is selected. The wedge is a bearing cue, separate from gain.
function bearingCue(c,r,a,col,span,alpha) {
  const g=c.createRadialGradient(0,0,0,0,0,r);
  g.addColorStop(.08,col+'0a');g.addColorStop(.88,col+alpha);g.addColorStop(1,col+'17');
  c.beginPath();c.moveTo(0,0);c.arc(0,0,r,rad(a-span),rad(a+span));c.closePath();
  c.fillStyle=g;c.fill();
  c.strokeStyle=col;c.lineWidth=2;
  c.beginPath();c.arc(0,0,r,rad(a-span),rad(a+span));c.stroke();
  line(c,[0,0],polar(a,r),col+'ca');
}
const beamRadius=db=>.84+clamp(db,-24,6)*.025;
function drawPatterns(c,r,frame,bearing) {
  const hz=Number($('frequency').value);
  const curves=frame.sources.map(s=>({
    id:s.id,color:sourceColor(s.id),weights:sourceWeights(hz,s.angle,frame.sources)
  }));
  if (bearing!=null) curves.push({
    id:'discovery',color:mint,weights:discoveryWeights(hz,bearing,frame.noise?.[frequencies.indexOf(hz)])
  });
  // Dash Discovery over the solid selected contour so both remain visible
  // even if their gains and bearings coincide.
  const order=id=>id==='discovery'?2:Number(id===active);
  curves.sort((a,b)=>order(a.id)-order(b.id));
  for(const {id,color,weights} of curves) {
    const main=id===active;
    const discovery=id==='discovery';
    c.beginPath();
    for (let a=0;a<360;a+=3) {
      const p=polar(a,r*beamRadius(response(weights,hz,a)));
      if(a===0)c.moveTo(...p);else c.lineTo(...p);
    }
    c.closePath();
    c.fillStyle=color+(main?'24':'09');c.fill();
    c.setLineDash(discovery?[6,3]:[]);
    c.lineWidth=main?2.4:discovery?1.9:1.3;
    c.strokeStyle=color+(main||discovery?'ff':'bd');c.stroke();
    c.setLineDash([]);
  }
  const probe=$('probe');
  if(probeAngle===null) {
    probe.textContent=frame.noise?'Inner → outer · −24 to +6 dB':'Discovery · reference pattern';
  } else {
    line(c,[0,0],polar(probeAngle,r),'#dae7ee91');
    let label=deg(probeAngle)+' · dB';
    for(const {id,color,weights} of curves) {
      const db=response(weights,hz,probeAngle);
      circle(c,...polar(probeAngle,r*beamRadius(db)),3,color,'#11191a');
      const name=id==='discovery'?(frame.noise?'D':'D ref'):'#'+id;
      label+='<span style="color:'+color+'">'+name+' '+(db<=-60?'≤−60':db.toFixed(1))+'</span>';
    }
    probe.innerHTML=label;
  }
  c.font='10px ui-monospace,Menlo,monospace';
  c.lineWidth=3;c.strokeStyle='#10191c';c.fillStyle='#c3d3d9';
  for(const db of [-16,-8,0]) {
    const p=polar(320,r*beamRadius(db));
    c.strokeText(String(db),...p);c.fillText(String(db),...p);
  }
}

function showMap(n,frame,angle) {
  const bearing=frame?.bearing>=0 ? frame.bearing : null;
  const [c,w,h]=graphics($('radar'));
  c.translate(w/2,h/2);
  const r=Math.max(20,Math.min((w-82)/2,(h-53)/2));
  for(let a=0;a<360;a+=30) {
    c.setLineDash([2,4]);line(c,[0,0],polar(a,r),'#8faab539');c.setLineDash([]);
  }
  const rings=patterns?[-24,-16,-8,0,6].map(beamRadius):[.25,.5,.75,1];
  for(const ring of rings)circle(c,0,0,r*ring,null,ring>=.84?'#47616388':'#66848b39');
  c.textAlign='center';c.textBaseline='middle';
  for(let a=0;a<360;a+=2) {
    const major=a%30===0;
    line(c,polar(a,r-(major?9:a%10===0?6:3)),polar(a,r),major?'#849c9d':'#547078a6',major?1.5:1);
    if(major && (w>420||a%90===0)) {
      c.fillStyle=a%90===0?'#bdced0':'#788b92';
      c.font=(a%90===0?'600 ':'')+'11px ui-monospace,Menlo,monospace';
      c.fillText(a+'°',...polar(a,r+17));
    }
  }
  if (patterns && frame) drawPatterns(c,r,frame,bearing);
  else if (patterns) $('probe').textContent='Waiting for audio';
  if (angle!=null && active!=='discovery') {
    if (patterns || typeof active!=='number') line(c,[0,0],polar(angle,r),selectedColor(),1.5);
    else bearingCue(c,r,angle,selectedColor(),16,'3c');
  }
  if (bearing!=null) {
    if (!patterns) bearingCue(c,r,bearing,mint,24,active==='discovery'?'3c':'22');
    else line(c,[0,0],polar(bearing,r),mint+'ad',1.5);
  }
  const ids=[];
  const wakeId=wakeSource(n);
  const sources=frame?.sources||[];
  for(const source of sources) {
    const key=source.id,col=sourceColor(key),a=source.angle;
    ids.push(key);
    const band=.72;
    const p=polar(a,r*band);
    const v=height(level(frame,key));
    line(c,[0,0],polar(a,r*.98),col+'73',1.2);
    if(trails) {
      for(let j=120;j>0;j-=3) {
        const past=at(n-j)?.sources.find(s=>s.id===key);
        if(!past)continue;
        c.globalAlpha=.55*(1-j/125);
        circle(c,...polar(past.angle,r*(band-.15*j/120)),2.3,col);
      }
      c.globalAlpha=1;
    }
    circle(c,...p,14+v*12,col+'0a',col+'45');
    circle(c,...p,17+v*24,null,col+'20');
    let button=pointNodes.get(key);
    if (!button) {
      button=document.createElement('button');button.className='point';
      button.innerHTML='<i></i><em>#'+key+'<span> → Legacy</span></em>';
      button.onclick=()=>choose(key);
      $('points').append(button);pointNodes.set(key,button);
    }
    const matchesLegacy=frame.route.key===key;
    button.querySelector('em span').hidden=!matchesLegacy;
    button.classList.toggle('wakeSource',wakeId===key);
    button.setAttribute('aria-label','Select source '+key+' at '+a+' degrees'+
      (wakeId===key?', wake source':'')+(matchesLegacy?', matches the legacy feed':''));
    button.title=button.getAttribute('aria-label');
    button.classList.toggle('left',Math.abs(p[0])+button.lastElementChild.offsetWidth+25>w/2 ? p[0]>0 : p[0]<0);
    button.classList.toggle('selected',key===active);
    button.style.setProperty('--color',col);
    button.style.left=(p[0]+w/2)+'px';button.style.top=(p[1]+h/2)+'px';
  }
  for(const [id,el] of pointNodes)if(!ids.includes(id)){el.remove();pointNodes.delete(id)}
  if (bearing!=null) {
    c.save();c.rotate(rad(bearing));
    c.beginPath();c.moveTo(r+5,0);c.lineTo(r-9,-6);c.lineTo(r-6,0);c.lineTo(r-9,6);
    c.closePath();c.lineWidth=2;c.strokeStyle='#0e191a';c.stroke();c.fillStyle=mint;c.fill();c.restore();
  }
  const recent=lastWake(n);
  const pulse=recent && n-recent.n<85 && recent.angle>=0;
  dot(c,clamp(r*.248,29,54),pulse?recent.angle:bearing,pulse);
  $('discoveryAngle').textContent=bearing==null?'—':deg(bearing);
  $('selectedKey').hidden=active==='discovery';
  $('count').textContent=ids.length+(ids.length===1?' source':' sources');
  $('direction').textContent=angle==null?'—':deg(angle);
}
function mini(canvas,n,key,color) {
  const [c,w,h]=graphics(canvas);
  const bars=Math.floor(w/3);
  for(let i=0;i<bars;i++) {
    const v=height(level(at(n-Math.floor((bars-1-i)*76/bars)),key));
    const size=Math.max(2,v**1.6*h);
    c.fillStyle=v?color+'d4':color+'46';
    c.fillRect(i*3,(h-size)/2,1.7,size);
  }
}
function showList(n,frame) {
  const raw=tab==='mics';
  const wake=lastWake(n), wakeId=wakeSource(n);
  $('mics').setAttribute('aria-pressed',String(raw));
  $('mixes').setAttribute('aria-pressed',String(!raw));
  const sources=frame?.sources||[];
  const keys=raw?micKeys:['discovery','center','agent',...sources.map(s=>s.id)];
  if (!raw && (frame?.capture_id && frame.call || frame?.uplink || frame?.speaker ||
      ['uplink','speaker'].includes(active))) keys.unshift('uplink','speaker');
  if (!raw && typeof active==='number' && !keys.includes(active)) keys.push(active);
  for (const [key,button] of rowNodes) {
    if(!keys.includes(key)) {button.remove();rowNodes.delete(key)}
  }
  const list=$('list');
  for (const [index,key] of keys.entries()) {
    let button=rowNodes.get(key);
    const info=fixed[key],source=sources.find(s=>s.id===key);
    const col=info?.color||sourceColor(key);
    if(!button) {
      button=document.createElement('button');button.className='channel';
      button.style.setProperty('--color',col);
      button.innerHTML='<span class="badgeIcon">'+icon(info?.icon||'target')+
        '</span><span class="track"><span class="channelTitle"><strong></strong>'+
        '<span class="wakeBadge" hidden>Wake</span><span class="agentBadge" hidden>→ Legacy</span>'+
        '</span><small></small></span><canvas aria-hidden="true"></canvas><span class="level"></span>';
      button.onclick=()=>choose(key);
      button.querySelector('strong').textContent=title(key);
      rowNodes.set(key,button);
    }
    if (list.children[index]!==button) list.insertBefore(button,list.children[index]||null);
    const available=!!channel(frame,key);
    const matchesLegacy=frame?.route.key===key;
    button.querySelector('.agentBadge').hidden=!matchesLegacy;
    button.querySelector('.wakeBadge').hidden=key!==wakeId;
    button.classList.toggle('gone',!available);
    button.setAttribute('aria-pressed',String(active===key));
    let sub=info?.sub || 'Out of track';
    if (key==='agent' && frame) sub=frame.route.label;
    else if (source) {
      sub=deg(source.angle);
      if (source.snr!=null) sub+=' · '+source.snr.toFixed(1)+' dB SNR';
      if (source.held) sub+=' · Held';
    } else if(frame && !available) sub=info?'Unavailable':'Source ended';
    button.querySelector('small').textContent=sub;
    button.title=(key==='agent'?'Legacy audio from the wake service':title(key))+' · '+sub+
      (matchesLegacy?' · Matches the legacy feed exactly':'')+
      (wakeId===key?' · Assigned to the last Alexa wake':'');
    const amp=dbfs(level(frame,key));
    button.querySelector('.level').textContent=Number.isFinite(amp)?amp.toFixed(1):'—';
    mini(button.querySelector('canvas'),n,key,col);
  }
  let empty=list.querySelector('.nosource');
  if (!sources.length&&!raw) {
    if(!empty){
      empty=document.createElement('div');empty.className='nosource';list.append(empty);
    }
    empty.textContent=!frame?'Waiting for audio':live?'Tracked sources appear here as the room changes.':'No tracked sources at this moment.';
  } else empty?.remove();
  $('hint').classList.toggle('attributed',!!wake);
  $('hint').textContent=wake?'Last wake · '+wakeLabel(wake):
    raw?'Physical microphone channels':'No wake at this point in history';
  $('hint').title=wake?'Reported by the Dot. Source numbers describe directions, not identities.':'Waiting for a wake event';
}
function windowSize() {
  if (stopped) return end-oldest();
  return Math.min(capacity,Math.max(625, Math.ceil(end/625)*625));
}
function showEditor(head,left,size,region) {
  const length=end-oldest(), zoomed=zoomSpan>0;
  $('zoomIn').disabled=Math.min(length,size)<=minView;
  $('zoomOut').disabled=$('fit').disabled=!zoomed;
  $('loop').disabled=length<minLoop;
  $('loop').setAttribute('aria-pressed',String(!!loop || selecting));
  $('loop').lastElementChild.textContent=loop?'Clear loop':selecting?'Cancel':'Select loop';
  $('loop').title=loop?'Clear this loop (Esc)':'Drag to select a loop, or Shift-drag directly';
  const info=$('loopRange');
  info.classList.toggle('marked',!!region || selecting);
  info.textContent=region ? timecode(region.a)+' – '+timecode(region.b)+' · '+((region.b-region.a)*step).toFixed(3)+' s' :
    selecting?'Drag across the waveform':expired?'Loop expired · stop capture to keep a loop':'Shift-drag on the waveform to loop';
  info.title=region&&!stopped?'Stop capture to keep this loop beyond the last minute':info.textContent;
  $('fitLoop').hidden=!loop;
  $('speed').disabled=!end;
  if ($('speed').value!==String(speed)) $('speed').value=String(speed);
  $('speed').classList.toggle('slow',speed!==1);
  if (!stopped) {
    const remaining=loop?Math.ceil((loop.a+capacity-end)*step):0;
    $('historyState').textContent=loop?'Loop expires in '+remaining+'s · Stop capture to keep it':
      '60 seconds of audio in memory';
  }
  const overview=$('overview');
  overview.hidden=!zoomed;
  if (zoomed) {
    const rect=overview.firstElementChild;
    rect.style.left=100*(left-oldest())/length+'%';
    rect.style.width=100*size/length+'%';
    overview.lastElementChild.style.left=100*(head-oldest())/length+'%';
    overview.setAttribute('aria-valuemin',(oldest()*step).toFixed(3));
    overview.setAttribute('aria-valuemax',(end*step).toFixed(3));
    overview.setAttribute('aria-valuenow',(head*step).toFixed(3));
  }
}
// Zoom past one bar per hop using the actual samples inside each bar.
function detailLevel(key,from,to) {
  let sum=0,count=0;
  for(let sample=from;sample<to;) {
    const pcm=channel(at(Math.floor(sample/hop)),key);
    const start=sample%hop,length=Math.min(to-sample,hop-start);
    if (pcm) {
      for(let i=start;i<start+length;i++) sum+=pcm[i]*pcm[i];
      count+=length;
    }
    sample+=length;
  }
  return count?Math.sqrt(sum/count)/32768:null;
}
// Scores are stamped at the end of each absolute 1280-sample block.
// A capture may start mid-block. Never borrow a later score or reuse one
// after a missing block, even when the ring wraps.
const blockHops=5;
const blockAt=n=>n-(first/hop+n)%blockHops;
function displayBlock(head) {
  const n=blockAt(Math.min(end-1,Math.floor(head)));
  // On the live edge the Dot may still be scoring. Show the latest
  // available block with its delay, never interpolate a gap in replay.
  return live && latestTrace>=oldest() && latestTrace<n && n-latestTrace<rate/hop ? latestTrace : n;
}
function traceState(t) {
  if (!t) {
    if (!end) return 'Waiting for audio';
    if (latestTrace>=oldest()) return 'No score at this time';
    return end<63?'Waiting for scores…':'No scores from Dot';
  }
  if (t.conversation) return 'Wake detection paused · Conversation';
  const hit=t.hit;
  if (hit) {
    const path=hit.path==='spatial'?'Discovery':'Isolated';
    return 'Wake · '+path+' → '+(hit.source_id?title(hit.source_id):'Unassigned')+
      ' · '+hit.confidence.toFixed(3);
  }
  if (t.decide) return 'Comparing hits · '+(t.decide-t.sample-hop)/16+' ms left';
  if (t.lockout>t.sample) return 'Cooldown · '+((t.lockout-t.sample)/rate).toFixed(2)+' s';
  return 'Listening';
}
function blockTarget(head,direction) {
  const n=displayBlock(head)+direction*blockHops;
  return n>=lower() && n<upper() && at(n)?.trace?n:null;
}
function showSelection(t) {
  const candidates=t?.candidates??[];
  $('selection').hidden=!candidates.length && !t?.guarded;
  $('work').textContent=t?.guarded?'Isolated scoring paused · Dot busy':
    t?.policy==='priority'?t.calls+' isolated block'+(t.calls===1?'':'s')+
    (t.skipped?' · '+t.skipped+' expired':''):'';
  const list=$('candidates');
  while (list.children.length>candidates.length) list.lastElementChild.remove();
  candidates.forEach((s,i)=>{
    let button=list.children[i];
    if (!button) {
      button=document.createElement('button');
      button.onclick=()=>choose(Number(button.dataset.id));
      list.append(button);
    }
    button.dataset.id=s.id;
    button.style.setProperty('--color',sourceColor(s.id));
    button.classList.toggle('picked',s.status==='selected');
    const state=s.status[0].toUpperCase()+s.status.slice(1);
    button.textContent='#'+s.id+' · '+state+' · '+s.gap+'° · '+Math.round(s.penalty*100)+'% penalty';
    button.title='Listen to '+title(s.id)+' · Dot selection, separation from Discovery and direction penalty';
  });
}
function showScore(t,key) {
  const button=$(key+'Score'),s=t?.[key];
  const discovery=key==='discovery';
  button.disabled=!s;
  button.querySelector('b').textContent=discovery?'Discovery':s?title(s.id):'Isolated';
  button.querySelector('output').textContent=s?s.score.toFixed(3):'—';
  button.querySelector('small').textContent=s?
    'Peak '+s.peak.toFixed(3)+' · '+s.support+'/3 · '+(s.speech?'Speech':'No speech'):
    t?.conversation?'Paused':!t?'No score yet':discovery?'Waiting for audio':'No isolated score';
  button.style.color=s?.id?sourceColor(s.id):'';
  if (!discovery) {
    button.title=s?'Listen to '+title(s.id)+
      (s.calls==null?'':' · '+s.calls+' block'+(s.calls===1?'':'s'))+
      (s.skipped?' · '+s.skipped+' expired':''):'';
    // Older one-worker listeners report a single hold at the row level.
    const hold=s?.hold??(key==='source' && !t?.second?t?.hold:0);
    const badge=button.querySelector('.hold');
    badge.hidden=!s || !hold;
    badge.textContent=badge.hidden?'':'Hold '+(hold*80)+' ms';
  }
}
function showTrace(head,left,size) {
  const n=displayBlock(head),t=at(n)?.trace;
  const policy=t?.policy??at(latestTrace)?.trace?.policy;
  const delay=t?.discovery && live && n<blockAt(Math.min(end-1,Math.floor(head)))?
    ' · Score age '+Math.round((head-n)*step*1000)+' ms':'';
  $('traceMode').textContent=(casting?'Simulated':'Dot')+
    (policy==='priority'?' · Priority':policy==='hybrid'?' · Hybrid':'')+delay;
  $('traceState').textContent=traceState(t);
  if (!$('detector').open) return;
  const panel=$('tracePanel');
  panel.hidden=latestTrace<oldest();
  if (panel.hidden) return;
  showSelection(t);
  $('secondScore').hidden=policy==='hybrid' ||
    (t?.second===undefined && at(latestTrace)?.trace?.second===undefined);
  for (const key of ['discovery','source','second']) showScore(t,key);
  $('priorBlock').disabled=blockTarget(head,-1)===null;
  $('nextBlock').disabled=blockTarget(head,1)===null;
  const last=$('decision'),decision=latestDecision;
  last.hidden=decision<oldest();
  last.disabled=decision<lower() || decision>=upper();
  if (!last.hidden) last.textContent='Last decision · '+timecode(decision);
  const event=lastWake(head);
  $('dotEvent').textContent=(casting?'Demo':'Dot')+' · '+(event?timecode(event.n)+' · '+wakeLabel(event):'No wake yet');
  const [c,w,h]=graphics($('scorePlot'));
  const x=n=>2+(n-left)*(w-4)/size,y=v=>h-6-v*(h-12);
  c.setLineDash([4,4]);
  for (const v of [.20,.55]) line(c,[0,y(v)],[w,y(v)],'#65717e91');
  c.setLineDash([]);
  const start=blockAt(Math.max(oldest(),Math.floor(left)))-blockHops;
  for (let n=start;n<Math.min(end,left+size);n+=blockHops) {
    const row=at(n)?.trace;
    if (!row) continue;
    const a=x(n),b=x(Math.min(end,n+blockHops));
    if (row.decide) {
      c.fillStyle='#bc91ff24';
      c.fillRect(x(n+1),0,x(Math.min(end,n+blockHops+1))-x(n+1),h);
    }
    const prior=at(n-blockHops)?.trace;
    for (const key of ['source','second','discovery']) {
      const s=row[key];
      if (!s) continue;
      const color=s.id?sourceColor(s.id):mint;
      // A source can move to the other worker without changing its ID.
      const prev=s.id ? (prior?.source?.id===s.id ? prior.source : prior?.second) : prior?.discovery;
      const level=y(s.score);
      if (prev && prev.id===s.id) line(c,[a,y(prev.score)],[a,level],color,1.5);
      line(c,[a,level],[b,level],color,1.8);
    }
    if (row.hit) {
      const marker=x((row.hit.emitted_sample-first)/hop);
      line(c,[marker,0],[marker,h],'#c4a1ff',2);
    }
  }
  line(c,[x(head),0],[x(head),h],'#f0faff',1.6);
}

function showHistory(head) {
  const [c,width,h]=graphics($('wave'));
  const w=width-4,{left,size}=timelineWindow(head);
  const y=(h-42)/2;
  const x=i=>2+(i-left)*w/size;
  const progress=x(head);
  const col=selectedColor();
  const region=gesture?.draft??loop;
  showEditor(head,left,size,region);
  showTrace(head,left,size);
  const seconds=size*step;
  $('duration').textContent=(stopped||zoomSpan?seconds.toFixed(3):seconds)+'s';
  $('duration').title='Visible time range';
  const tick=[.01,.02,.05,.1,.25,.5,1,2,5,10,15,30].find(t=>t*w/seconds>=72)??60;
  const right=(left+size)*step;
  const start=zoomSpan?right-Math.floor(right/tick)*tick:0;
  for(let i=start;i<=seconds+1e-8;i+=tick) {
    const xx=x(left+size-i/step);
    line(c,[xx,1],[xx,h-23],'#283037');
    c.textAlign=xx>w-34?'right':xx<34?'left':'center';
    c.fillStyle='#8c9aa6';c.font='11px ui-monospace,Menlo,monospace';
    const label=zoomSpan?(right-i).toFixed(2)+'s':i?'−'+Number(i.toFixed(2))+'s':stopped?'End':'Now';
    c.fillText(label,xx,h-4);
  }
  if (region) {
    c.fillStyle='#6cf3cb1c';
    c.fillRect(x(region.a),0,x(region.b)-x(region.a),h-20);
  }
  line(c,[0,y],[width,y],'#313b43');
  // A gold strip follows the microphone ownership byte, including silence.
  c.fillStyle='#ffc77b';
  for (let j=Math.max(oldest(),Math.floor(left));j<Math.min(end,left+size);) {
    if (!at(j)?.call) { j++;continue; }
    const start=j++;
    while (j<Math.min(end,left+size) && at(j)?.call) j++;
    c.fillRect(x(start),1,Math.max(1,x(j)-x(start)),3);
  }
  const count=Math.floor(w/3);
  for(let i=0;i<count;i++) {
    const px=2+i*w/count,from=left+size*i/count,to=left+size*(i+1)/count;
    if(to<oldest()) continue;
    let peak=0,back=0,present=false;
    if (zoomSpan && size<count) {
      const a=Math.floor(from*hop),b=Math.max(a+1,Math.floor(to*hop));
      peak=detailLevel(active,a,b);
      back=detailLevel('center',a,b);
      present=peak!==null;
    } else for(let j=Math.floor(from);j<to;j++) {
      const row=at(j);
      if(!row)continue;
      peak=Math.max(peak,level(row,active));back=Math.max(back,level(row,'center'));
      present ||= row.power.has(active);
    }
    const bar=(v,color)=>{
      const top=Math.max(1,Math.pow(height(v),1.55)*(y-5));
      c.fillStyle=color;c.fillRect(px,y-top,1.85,2*top);
    };
    bar(back,'#3c4953');
    if(present)bar(peak,px<=progress?col+'df':col+'7a');
  }
  for (const t of activity) {
    if (t.last<oldest()) continue;
    const start=x(Math.max(t.first,oldest()));
    c.fillStyle=t.color+(active===t.id?'ff':'9d');
    c.fillRect(start,h-39+t.row*5,Math.max(1,x(t.last+1)-start),3);
  }
  for (const m of wakes) {
    const p=x(m.n);
    line(c,[p,4],[p,h-22],'#ffc479a8',1);
    c.save();c.translate(p,7);c.rotate(Math.PI/4);c.fillStyle='#ffc479';c.fillRect(-4,-4,8,8);c.restore();
  }
  if (region) {
    for (const tick of [region.a,region.b]) {
      const px=x(tick);
      line(c,[px,1],[px,h-20],mint,2);
      c.fillStyle=mint;
      c.fillRect(px-3,y-9,6,18);
      line(c,[px,y-5],[px,y+5],'#0f3f33');
    }
  }
  if(end){
    line(c,[progress,4],[progress,h-19],'#f0faff',1.7);
    circle(c,progress,5,3.5,'#f0faff');
  }
  const behind=(end-head)*step;
  $('time').textContent=timecode(head);
  $('time').title='Time from start of capture';
  $('offset').textContent=live?'':'−'+behind.toFixed(3)+'s '+(stopped?'from end':'from live');
  $('live').hidden=stopped;
  $('live').disabled=!end;
  $('live').classList.toggle('now',live);
  $('live').querySelector('use').setAttribute('href',live?'#pause':'#antenna');
  $('live').lastElementChild.textContent=live?'Pause view':'Go live';
  $('live').title=live?'Pause the display and sound while capture continues':'Return to live (L)';
  $('back5').disabled=$('back100').disabled=!end || head<=lower();
  $('next5').disabled=$('next100').disabled=!end || head>=upper();
  $('wake').hidden=!wakes.length;
  $('wake').title=wakes.length?'Replay last wake · '+wakeLabel(wakes.at(-1)):'';
  $('fieldTime').textContent=end?(live?'LIVE':listening?(loop?'LOOP':'REPLAY'):'PAUSED'):'—';
  bar.setAttribute('aria-valuemin',(oldest()*step).toFixed(3));
  bar.setAttribute('aria-valuemax',(end*step).toFixed(3));
  bar.setAttribute('aria-valuenow',(head*step).toFixed(3));
  bar.setAttribute('aria-valuetext',timecode(head)+(live?' live':''));
}
function draw() {
  const head=playhead(), n=Math.min(end-1,Math.floor(head)), frame=at(n);
  let angle=active==='discovery'?frame?.bearing:fixed[active]?.angle;
  const input=active==='agent'?frame?.route.key:active;
  if(typeof input==='number')angle=frame?.sources.find(s=>s.id===input)?.angle;
  if(angle<0 || !frame)angle=null;
  document.documentElement.style.setProperty('--active',selectedColor());
  $('beamName').textContent=title(active);
  $('choice').textContent=title(active);
  $('output').textContent=active==='agent'&&frame?frame.route.label:
    frame&&!channel(frame,active)?'No signal at this time':'System output';
  showMap(n,frame,angle);showList(n,frame);showCall(n,frame);showHistory(head);
}
let lastDraw=0;
function paint(ms) {
  if (ms-lastDraw>(listening&&(loop||zoomSpan)?32:65)) {draw();lastDraw=ms}
  requestAnimationFrame(paint);
}
if (typeof document!=='undefined') {
  bindControls();
  gain();
  connect();
  setInterval(pumpAudio,25);
  setInterval(pollCall,350);
  requestAnimationFrame(paint);
}
