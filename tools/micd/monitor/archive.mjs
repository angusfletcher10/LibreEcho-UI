import {Conversation,callId,displayTranscript,voiceGain} from './conversation.mjs';

const $=id=>document.getElementById(id);
const roleName=role=>role==='user'?'You':'GPT-Live';
const pad=x=>String(x).padStart(2,'0');
const clock=(ms,digits=1)=>{
  const total=Math.round(ms/10**(3-digits));
  const s=Math.floor(total/10**digits);
  return Math.floor(s/60)+':'+pad(s%60)+(digits?'.'+String(total%10**digits).padStart(digits,'0'):'');
};
const date=(ms,short=false)=>new Date(ms).toLocaleString(undefined,{
  month:'short',day:'numeric',year:short?undefined:'numeric',hour:'numeric',minute:'2-digit',second:'2-digit'
});
const ended={button:'Stopped by button',standby:'Standby',stop:'Stopped',timeout:'Time limit',
  'wake-disconnected':'Wake service disconnected','transport-ended':'Peer disconnected',
  'transport-error':'WebRTC error','connect-timeout':'Connection timed out',
  'transport-stalled':'Worker stalled','transport-unavailable':'Worker unavailable',
  'startup-overflow':'Setup queue full','capture-ended':'Microphone closed',gap:'Capture gap'};
function element(tag,text,cls) {
  const node=document.createElement(tag);
  if (text!==null) node.textContent=text;
  if (cls) node.className=cls;
  return node;
}

async function post(path,body,signal) {
  const res=await fetch(path,{method:'POST',cache:'no-store',signal,
    headers:{'X-Dot-Monitor':'1','Content-Type':'application/json'},body:JSON.stringify(body)});
  if (!res.ok) throw Error('Request unavailable');
  return path==='/recording'?res.arrayBuffer():res.json();
}

const toolLabels={
  'delegation.created':'GPT-Live asked for help',
  'delegation.superseded':'New speech or a request replaced this one',
  'delegation.rejected':'Missing, stale or invalid request',
  'delegation.duplicate':'Request already seen',
  'delegation.submitted':'Answer sent to GPT-Live',
  'delegation.acknowledged':'GPT-Live received the answer',
  'delegation.send_failed':'Answer could not be delivered',
  'model.started':'Asked the reasoning model',
  'model.completed':'Model returned an answer',
  'model.failed':'Model answer unavailable',
  'decision.started':'Checking the caller’s request',
  'decision.check_lookup':'Double-checking which information you asked for',
  'decision.completed':'Request classified',
  'decision.unresolved':'No confident match',
  'timer.read':'Checking active timers',
  'alarm.read':'Checking upcoming alarms',
  'radio.read':'Checking radio playback',
  'volume.read':'Checking speaker volume',
  'timer.start':'Start a countdown',
  'timer.cancel':'Cancel a countdown',
  'alarm.set':'Set a one-time alarm',
  'alarm.cancel':'Cancel a one-time alarm',
  'radio.pause':'Pause radio playback',
  'radio.resume':'Resume radio playback',
  'radio.stop':'Stop radio playback',
  'home.light_on':'Turn on a light',
  'home.light_off':'Turn off a light',
  'action.proposed':'Checking the requested change',
  'action.needs_clarification':'Missing or conflicting details',
  'action.waiting':'Waiting for a correction',
  'action.recorded':'Saved the request to prevent duplicates',
  'action.dispatched':'Sent the command',
  'action.reconciled':'Confirmed by checking the service again',
  'action.uncertain':'Could not confirm the change',
  'action.duplicate':'Already recorded · checking without a retry',
  'tool.verified':'Confirmed by the device',
  'tool.unavailable':'Could not verify the result',
  'tool.denied':'Unavailable or not permitted'
};

export function timeline(item,through=Infinity) {
  const entries=[];
  for (const [at,name,value] of item.events) {
    if (at>through) continue;
    const type=/^(delegation|decision|tool|action|timer|alarm|playback|home|volume|model|radio|noise)\./.test(name)?'tools':'call';
    let detail=value<0?'':type==='tools'?'Request '+value:String(value);
    if (/^mic\.|^call.started$/.test(name)) detail=value<0?'':value+'°';
    if (name==='call.ended') detail=ended[item.summary.reason]??item.summary.reason;
    const label=type==='tools' ? toolLabels[name] : '';
    entries.push({at,name,detail,type,label});
  }
  for (const [side,start,end,at,text] of item.deltas) {
    if (at>through) continue;
    entries.push({at,type:'words',name:side==='U'?'session.input_transcript.delta':'session.output_transcript.delta',
      detail:text,range:start>=0?clock(start)+'–'+clock(end):''});
  }
  return entries.sort((a,b)=>a.at-b.at);
}

function showEvents(target,item,through=Infinity) {
  const all=timeline(item,through);
  const stick=target.querySelector('.eventScroll');
  const bottom=stick && stick.scrollTop+stick.clientHeight>=stick.scrollHeight-8;
  const scroll=stick?.scrollTop||0;
  const removed=(item.summary.dropped??0)+(item.events_dropped??0);
  let mode=target.querySelector('select')?.value??'all';
  let filter=target.querySelector('select');
  if (!filter) {
    filter=element('select',null);
    filter.setAttribute('aria-label','Filter events');
    for (const [value,label] of [['all','All events'],['tools','Delegation & tools'],
                                 ['call','Call & audio'],['words','Transcript fragments']])
      filter.append(new Option(label,value));
    const head=element('div',null,'eventHead');
    head.append(filter,element('span',''));
    target.append(head,element('ol',null,'eventScroll'));
    target.lastChild.tabIndex=0;
  }
  function render() {
    const list=target.lastChild;
    const rows=all.filter(e=>mode==='all'||e.type===mode);
    filter.nextSibling.textContent=rows.length+' of '+all.length+(removed?' · '+removed+' dropped':'');
    list.replaceChildren(...rows.map(e=>{
      const row=element('li',null,e.type);
      const text=element('span',e.detail);
      if (e.range) text.title='Transcript time '+e.range;
      const code=element('code',e.name);
      if (e.label) {
        const title=element('div',e.label,'eventLabel');
        title.append(code);
        row.append(element('time',clock(e.at,3)),title,text);
      } else row.append(element('time',clock(e.at,3)),code,text);
      return row;
    }));
    if (!rows.length) list.append(element('li',mode==='tools'?'No delegation or tools in this call.':'No events available.','none'));
  }
  filter.onchange=()=>{mode=filter.value;render();target.lastChild.scrollTop=0};
  render();
  target.lastChild.scrollTop=bottom?target.lastChild.scrollHeight:scroll;
}

let liveId,liveRows=[],liveState='',liveRequest,liveRetry=0;
function resetEvents() {
  liveRequest?.abort();
  liveRequest=null;
  liveId='';liveRows=[];liveState='';liveRetry=0;
  $('liveEventRows').replaceChildren();
  $('liveEventCount').textContent='';
}
async function liveEvents({summary:c,rows,through}) {
  const target=$('liveEventRows');
  if (liveId!==callId(c)) {
    resetEvents();
    liveId=callId(c);
  }
  if (!c || liveRequest || Date.now()<liveRetry) return;
  const key=[c.events,c.events_dropped,rows.length,c.dropped,through===Infinity?'now':Math.floor(through/100)].join('/');
  if (key===liveState && target.childElementCount) return;
  const request=liveRequest=new AbortController();
  const {started_ms,capture_id,trigger_sample}=c;
  const guard=setTimeout(()=>request.abort(),4000);
  try {
    while (liveRows.length<c.events) {
      const body={started_ms,capture_id,trigger_sample,cursor:liveRows.length};
      const page=await post('/events',body,request.signal);
      if (request.signal.aborted || callId(page)!==liveId ||
          page.cursor!==liveRows.length || !page.events.length ||
          page.next!==page.cursor+page.events.length || page.next>1536) throw Error();
      liveRows.push(...page.events);
    }
    if (liveRequest!==request) return;
    if (liveRetry) {target.replaceChildren();liveRetry=0}
    showEvents(target,{summary:c,deltas:rows,events:liveRows,events_dropped:c.events_dropped},through);
    $('liveEventCount').textContent=liveRows.length+rows.length;
    liveState=key;
  } catch {
    if (liveRequest===request) {
      target.replaceChildren(element('p','Events unavailable. Retrying…'));
      liveState='';
      liveRetry=Date.now()+5000;
    }
  } finally {
    clearTimeout(guard);
    if (liveRequest===request) liveRequest=null;
  }
}

// The archive contains two separate mono signals on one 16 kHz clock.
// No audio context is needed for the overview or a silent seek.
export function tracks(buffer,frames) {
  const head=new DataView(buffer);
  if (!frames || frames>1920000 || buffer.byteLength!==frames*4+44 ||
      head.getUint32(0)!==0x52494646 || head.getUint32(8)!==0x57415645 ||
      head.getUint32(20,true)!==0x00020001 || head.getUint32(24,true)!==16000 ||
      head.getUint16(34,true)!==16 || head.getUint32(36)!==0x64617461 ||
      head.getUint32(40,true)!==frames*4) throw Error('Bad recording');
  const channels=[new Float32Array(frames),new Float32Array(frames)];
  for (let i=0;i<frames;i++) {
    channels[0][i]=head.getInt16(44+4*i,true)/32768;
    channels[1][i]=head.getInt16(46+4*i,true)/32768;
  }
  return {channels,gains:channels.map(c=>voiceGain(c,16000)),frames};
}

export function mixClip(audio,mode,level,first,end) {
  if (!['user','assistant','both'].includes(mode) || !Number.isInteger(first) ||
      !Number.isInteger(end) || first<0 || end>audio.frames || first>=end)
    throw Error('Invalid playback selection');
  const output=new Float32Array(end-first);
  for (let k=0;k<2;k++) {
    if (mode!=='both' && mode!==(k===0?'user':'assistant')) continue;
    const gain=level?audio.gains[k]:mode==='both'?.5:1;
    const samples=audio.channels[k];
    for (let i=0;i<output.length;i++) output[i]+=gain*samples[first+i];
  }
  for (let i=0;i<Math.min(output.length/2,80);i++) {
    output[i]*=i/80;
    output[output.length-1-i]*=i/80;
  }
  return output;
}

// Live timestamps describe transcript intervals. Replay is on the local
// clock, so use receipt time and allow for recognition or output latency.
export function clipFor(m,duration,c={}) {
  const user=m.role==='user';
  const batch=Math.max(c.ready_ms??0,c.media?.batch_ms??0);
  const begin=user && m.id===0 && m.receivedMs<=batch+2200 ? 0 :
    Math.max(0,m.receivedMs-(user?2200:200));
  const end=Math.min(duration,Math.max(m.lastReceivedMs+(user?350:1200),
    begin+Math.max(600,(m.endMs??0)-(m.startMs??0)+400)));
  return end>begin?{begin,end}:null;
}

function drawWave(view) {
  const canvas=$('archiveWave');
  if (!canvas.clientWidth || !view.item) return;
  const scale=Math.min(2,window.devicePixelRatio||1);
  canvas.width=Math.round(scale*canvas.clientWidth);
  canvas.height=Math.round(scale*canvas.clientHeight);
  const ctx=canvas.getContext('2d'), w=canvas.clientWidth, h=canvas.clientHeight/2;
  ctx.scale(scale,scale);
  for (let k=0;k<2;k++) {
    const y=h*(k+.5),color=k?'#ffcb7a':'#76d3ff';
    ctx.fillStyle=color+'33';
    ctx.fillRect(0,y,w,1);
    ctx.fillStyle=color;
    if (view.audio) {
      const lane=view.audio.channels[k];
      const step=lane.length/w;
      for (let x=0;x<w;x+=2) {
        let peak=0;
        for(let j=Math.floor(x*step);j<Math.min(lane.length,Math.ceil((x+2)*step));j++)
          peak=Math.max(peak,Math.abs(lane[j]));
        if (peak<.00003) continue;
        const height=Math.min(h-3,Math.max(1,h*Math.sqrt(peak*view.audio.gains[k]*1.6)));
        ctx.fillRect(x,y-height/2,1.4,height);
      }
    } else {
      for(const m of view.messages) {
        if (k!==(m.role==='user'?0:1)) continue;
        const left=(m.startMs??m.receivedMs)/view.duration*w;
        const width=((m.endMs??m.lastReceivedMs)-(m.startMs??m.receivedMs))/view.duration*w;
        ctx.beginPath();
        ctx.roundRect(left,y-5,Math.max(3,width),10,3);
        ctx.fill();
      }
    }
  }
}

export class Playback {
  constructor(update) {
    this.update=update;
    this.position=0;
    this.source=this.context=null;
    this.version=0;
  }
  time() {
    return this.source?Math.min(this.end,this.begin+(this.context.currentTime-this.since)*1000):
      this.position;
  }
  stop(ms=this.time()) {
    this.version++;
    if (this.source) {
      this.source.onended=null;
      this.source.stop();
      this.source.disconnect();
      this.source=null;
    }
    this.position=ms;
    this.update();
  }
  close() {
    this.stop(0);
    this.context?.close().catch(()=>{});
    this.context=null;
  }
  async play(audio,mode,level,begin,end) {
    this.stop(begin);
    const version=this.version;
    const ctx=this.context??=new AudioContext();
    await ctx.resume();
    if (version!==this.version || ctx.state!=='running') return;
    const samples=mixClip(audio,mode,level,Math.floor(begin*16),Math.ceil(end*16));
    const buffer=ctx.createBuffer(1,samples.length,16000);
    buffer.copyToChannel(samples,0);
    const source=ctx.createBufferSource();
    source.buffer=buffer;
    source.connect(ctx.destination);
    this.since=ctx.currentTime;
    this.source=source;
    this.begin=begin;
    this.end=end;
    source.onended=()=>{
      if (version!==this.version) return;
      source.disconnect();
      this.source=null;
      this.position=end;
      this.update();
    };
    source.start();
    this.update();
  }
}

class Review {
  constructor() {
    this.duration=1;
    this.player=new Playback(()=>this.controls());
    $('archivePlay').onclick=()=>{
      if (this.player.source) return this.player.stop();
      const start=this.player.position>=this.duration-10?0:this.player.position;
      this.listen($('archiveMix').value,start,this.duration);
    };
    $('archiveSeek').oninput=()=>this.player.stop(Math.min(this.duration,Number($('archiveSeek').value)));
    $('archiveMix').onchange=$('archiveLevel').onchange=()=>this.player.stop();
    $('showEvents').onclick=()=>{
      const target=$('savedEvents');
      this.toggleEvents(target.hidden);
    };
    new ResizeObserver(()=>drawWave(this)).observe($('archiveWave'));
  }
  toggleEvents(on) {
    $('savedEvents').hidden=!on;
    $('showEvents').textContent=on?'Hide events':'Show events';
    $('showEvents').setAttribute('aria-expanded',String(on));
    if (on && this.item) showEvents($('savedEvents'),this.item);
  }
  controls() {
    const active=!!this.player.source, ms=this.player.time();
    $('archivePlay').querySelector('use').setAttribute('href',active?'#pause':'#play');
    $('archivePlay').querySelector('span').textContent=active?'Pause':'Play';
    $('archiveClock').textContent=clock(ms)+' / '+clock(this.duration);
    $('archiveSeek').value=ms;
    $('archiveCursor').style.left=Math.min(100,100*ms/this.duration)+'%';
    for (const {row,m,play} of this.messageRows??[]) {
      const on=active && this.turn===m.id;
      row.classList.toggle('playing',on || (active && this.turn==null && ms>=m.receivedMs &&
         ms<=m.lastReceivedMs+400));
      if (play) {
        play.setAttribute('aria-label',(on?'Stop ':'Play ')+roleName(m.role)+' at '+clock(m.receivedMs));
        play.querySelector('use').setAttribute('href',on?'#stop':'#play');
      }
    }
    cancelAnimationFrame(this.raf);
    if (active) this.raf=requestAnimationFrame(()=>this.controls());
  }
  async listen(mode,begin,end,turn=null) {
    if (!this.audio || $('archiveView').hidden) return;
    this.turn=turn;
    try {
      await this.player.play(this.audio,mode,$('archiveLevel').checked,begin,end);
    } catch {
      this.player.stop();
      $('trackHint').textContent='Playback unavailable. Check your browser’s audio settings.';
    }
  }
  renderMessages() {
    this.messageRows=[];
    const item=this.item, c=item.summary;
    $('reviewCount').textContent=this.messages.length+(this.messages.length===1?' message':' messages');
    const rows=this.messages.map(m=>{
      const row=element('li',null,m.role);
      const head=element('div',null,'who');
      const stamp=m.startMs!=null?clock(m.startMs)+'–'+clock(m.endMs):'Received '+clock(m.receivedMs);
      const time=element('time',stamp);
      time.title='First text received at '+clock(m.receivedMs,3);
      head.append(element('strong',roleName(m.role)),time);
      if (m.overlap) head.append(element('small','Overlap'));
      const cue=clipFor(m,this.duration,c);
      let play;
      if (this.audio && cue && (m.role==='user' || item.rendered_frames)) {
        play=element('button',null,'clipPlay');
        play.innerHTML='<svg><use href="#play"/></svg>';
        play.onclick=()=>{
          if (this.player.source && this.turn===m.id) this.player.stop();
          else this.listen(m.role,cue.begin,cue.end,m.id);
        };
        head.append(play);
      }
      const words=element('p',displayTranscript(m.text));
      words.dir='auto';
      row.append(head,words);
      this.messageRows.push({row,m,play});
      return row;
    });
    $('reviewMessages').replaceChildren(...rows);
    let note=rows.length?'Times show transcript intervals. Playback cues are approximate.':'No transcript was received.';
    if (c.dropped) note+=' Missing fragments · '+c.dropped;
    $('reviewTextNote').textContent=note;
  }
  details() {
    const {summary:c,rendered_frames}=this.item, media=c.media??{};
    const stats=$('reviewStats');
    stats.replaceChildren();
    const add=(key,value)=>stats.append(element('dt',key),element('dd',value));
    add('Call ended',ended[c.reason]??c.reason);
    add('Connected in',c.ready_ms>=0?c.ready_ms+' ms':'Didn’t connect');
    if (c.azimuth_deg>=0) add('Wake angle',c.azimuth_deg+'°');
    if (media.first_play_ms>=0) add('First output',media.first_play_ms+' ms');
    if (media.batch_ms) add('Buffered audio',media.batch_ms+' ms');
    if (media.batch_send_ms>=0) add('Sent in',media.batch_send_ms+' ms');
    if (media.jitter_ms>=0) add('Jitter',media.jitter_ms+' ms');
    if (media.lost>=0) add('Packets lost',media.lost);
    if (media.skipped_ms>=0) add('Audio skipped',media.skipped_ms+' ms');
    if (media.stalls>=0) add('Speaker retries',media.stalls);
    if (rendered_frames) add('Speaker captured',(rendered_frames/16000).toFixed(1)+' s');
    add('Transcript fragments',c.fragments);
    add('Other events',this.item.events.length);
  }
  display(item,demo) {
    this.item=item;
    const c=item.summary;
    const conversation=new Conversation(c);
    conversation.append({...conversation.key,deltas:item.deltas,count:c.fragments,next:c.fragments});
    this.messages=conversation.messages().slice().sort((a,b)=>(a.startMs??a.receivedMs)-(b.startMs??b.receivedMs));
    this.duration=Math.max(1,c.elapsed_ms,...this.messages.map(m=>m.endMs??m.lastReceivedMs));
    $('reviewDate').textContent=date(c.started_ms);
    $('reviewMeta').textContent=[c.azimuth_deg<0?'Action button':'Alexa · '+c.azimuth_deg+'°',
      clock(c.elapsed_ms),ended[c.reason]??c.reason].join('   ·   ');
    $('recordingKind').textContent=item.audio?(item.rendered_frames?'Mic + speaker':'Mic only'):'Text only';
    $('recordingKind').classList.toggle('recorded',item.audio);
    $('reviewNotice').hidden=true;
    $('reviewBody').hidden=false;
    $('reviewDetails').open=false;
    $('savedEvents').replaceChildren();
    this.toggleEvents(false);
    this.details();
    this.renderMessages();
    this.controls();
    drawWave(this);
    const hint={unconnected:'Call ended before connecting.',earlier:'This call predates audio recording.',
      interrupted:'Capture interrupted. The Dot discarded this recording.',
      quota:'Recording paused to keep space free on the Dot.',failed:'The Dot could not save this recording.',
      unavailable:'No recording available.'};
    $('trackHint').textContent=item.audio?'Loading the recording…':
      (hint[item.audio_status]??'Recording unavailable on this Mac.')+(this.messages.length?' Bars show transcript times.':'');
    this.demo=demo;
  }
  attach(buffer) {
    this.audio=tracks(buffer,this.item.audio_frames);
    this.duration=this.audio.frames/16;
    $('archiveSeek').max=this.duration;
    $('archiveMix').value=this.item.rendered_frames?'both':'user';
    $('archiveMix').disabled=!this.item.rendered_frames;
    $('archivePlay').disabled=false;
    $('player').hidden=$('archiveSeek').hidden=$('archiveCursor').hidden=false;
    $('trackHint').textContent=this.demo?'Synthetic example · Test tones only':
      this.item.audio_status==='partial'?'Partial recording recovered after an interrupted write.':
      'Select a point to seek. Playback uses this browser’s speakers or headphones.';
    this.renderMessages();
    drawWave(this);
    this.controls();
  }
  clear(message='Loading conversation…') {
    this.request?.abort();
    this.player.close();
    this.item=this.audio=null;
    this.messageRows=[];
    $('reviewBody').hidden=true;
    $('reviewNotice').hidden=false;
    $('reviewNotice').textContent=message;
    $('player').hidden=$('archiveSeek').hidden=$('archiveCursor').hidden=true;
    $('archivePlay').disabled=true;
    for (const id of ['reviewMessages','savedEvents','reviewStats']) $(id).replaceChildren();
  }
  async load(id,demo) {
    this.clear();
    const request=this.request=new AbortController();
    try {
      const item=await post('/entry',{id},request.signal);
      if (request.signal.aborted || item.id!==id) return;
      this.display(item,demo);
      if (item.audio) {
        const buffer=await post('/recording',{id},request.signal);
        if (!request.signal.aborted) this.attach(buffer);
      }
    } catch {
      if (request.signal.aborted) return;
      if (this.item && !$('reviewBody').hidden)
        $('trackHint').textContent='Recording unavailable or failed verification. Transcript times shown.';
      else this.clear('Couldn’t open this conversation. Try refreshing.');
    }
  }
}

export function mergeIndex(existing,page,total) {
  const rows=existing.length>total?[]:existing;
  return [...new Map([...rows,...page].map(row=>[row.id,row])).values()]
    .sort((a,b)=>b.started_ms-a.started_ms);
}

function bind() {
  const view=new Review();
  const saved=$('archiveView'), list=$('entryList');
  let selected='',rows=[],query,demo=false,stamp='';
  function select(id,scroll=false) {
    selected=id;
    for (const button of list.children) button.setAttribute('aria-pressed',String(button.dataset.key===id));
    view.load(id,demo);
    if (scroll && matchMedia('(max-width: 830px)').matches) saved.lastElementChild.scrollIntoView();
  }
  function refreshList() {
    const buttons=rows.map(row=>{
      const b=element('button',null,'archiveRow');
      b.dataset.key=row.id;
      b.setAttribute('aria-pressed',String(row.id===selected));
      b.onclick=()=>select(row.id,true);
      b.append(element('time',date(row.started_ms,true)),
        element('strong',displayTranscript(row.preview)||(row.fragments?'Conversation':'No transcript')),
        element('span',clock(row.elapsed_ms)+'   ·   '+(row.azimuth_deg<0?'Action':'Alexa')+
          '   ·   '+(row.audio?'Audio':'Text only')));
      return b;
    });
    list.replaceChildren(...buttons);
  }
  async function refresh(more=false,force=false) {
    if (query || saved.hidden) return;
    query=new AbortController();
    const guard=setTimeout(()=>query?.abort(),6000);
    try {
      const res=await post('/archive',{offset:more?rows.length:0},query.signal);
      if (saved.hidden) return;
      demo=res.status==='demo';
      const status={demo:'Sample calls · No USB',copying:'Verifying new calls…',ready:'Saved on this Mac',
        starting:'Loading saved calls…',attention:'Some calls need another sync',offline:'Mac archive · Dot offline',
        storage:'Check access to the Mac archive',busy:'Syncing in another window'};
      $('syncStatus').textContent=status[res.status]??'Checking archive…';
      $('syncStatus').dataset.state=res.status;
      $('entryTotal').textContent=res.total;
      const next=res.entries.map(row=>row.id).join('/');
      if (more || force || stamp!==next || res.total<rows.length) {
        rows=mergeIndex(rows,res.entries,res.total);
        if (!more) stamp=next;
        refreshList();
        const keep=rows.some(r=>r.id===selected);
        if (rows.length && (!keep || (force && !view.item))) select(keep?selected:rows[0].id);
      }
      $('moreEntries').hidden=rows.length>=res.total;
      if (!rows.length) view.clear('Completed calls will appear here after the Dot syncs over USB.');
    } catch {
      $('syncStatus').textContent='Can’t reach Dot Monitor';
      if (!rows.length) view.clear('Start the monitor on this Mac to read saved conversations.');
    } finally {
      clearTimeout(guard);
      query=null;
    }
  }
  function route() {
    const library=location.hash==='#conversations';
    const debug=location.hash==='#debug';
    const tab=library?'libraryTab':debug?'debugTab':'liveTab';
    for (const link of $('views').children) {
      if (link.id===tab) link.setAttribute('aria-current','page');
      else link.removeAttribute('aria-current');
    }
    if (library) window.dispatchEvent(new Event('dot:library'));
    saved.hidden=!library;
    $('liveView').hidden=library;
    if (library) {
      window.scrollTo(0,0);
      refresh(false,true);
    } else {
      view.clear();
      query?.abort();
      if (debug) {
        $('callDebug').open=true;
        if ($('callPanel').hidden) window.scrollTo(0,0);
        else $('callDebug').scrollIntoView({block:'start'});
      } else {
        $('callDebug').open=false;
        window.scrollTo(0,0);
      }
    }
  }
  $('debugTab').onclick=()=>{if (location.hash==='#debug') route()};
  $('moreEntries').onclick=()=>refresh(true);
  $('reloadLibrary').onclick=()=>refresh(false,true);
  window.addEventListener('hashchange',route);
  window.addEventListener('dot:call',event=>liveEvents(event.detail));
  window.addEventListener('dot:reset',resetEvents);
  window.addEventListener('pagehide',()=>{view.clear();query?.abort();liveRequest?.abort()});
  $('powerButton').addEventListener('click',()=>view.player.close());
  document.addEventListener('visibilitychange',()=>{
    if (document.hidden) view.player.stop();
    else refresh();
  });
  setInterval(()=>{if (!document.hidden) refresh()},6000);
  route();
}
if (typeof document!=='undefined') bind();
