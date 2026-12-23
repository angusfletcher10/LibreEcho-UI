// Live sends text deltas, without stable message IDs or turn boundaries.
// Keep the immutable rows as the source of truth. Group each side separately
// so late punctuation and two people talking at once survive replay.
export const callId = c => c ? [c.started_ms,c.capture_id,c.trigger_sample].join('/') : '';

// Live sometimes sends a separate " ." or " ?" delta. Clean up display
// spacing only. Keep the original words and timing for each replay position.
export function displayTranscript(text) {
  return text.trim().replace(/([\p{L}\p{N}”’"')\]])[ \t]+([,.!?…，。！？、])(?=\s|$)/gu,'$1$2');
}

// Use a single gain for a whole clip. A trailing pause must not make
// the next syllable louder. Bound both the boost and the peak so two
// simultaneous tracks still fit. The meter and capture stay unmodified.
export function voiceGain(samples,rate) {
  const step=Math.round(rate/10);
  let peak=0, loudest=0;
  for (let i=0;i<samples.length;i+=step) {
    let power=0;
    const end=Math.min(i+step,samples.length);
    for (let j=i;j<end;j++) {
      const v=samples[j];
      peak=Math.max(peak,Math.abs(v));
      power+=v*v;
    }
    loudest=Math.max(loudest,power/step);
  }
  return peak?Math.min(40,.45/peak,.10/Math.sqrt(loudest)):1;
}

function continues(previous, last, start, received, text) {
  if (!previous) return false;
  const timed=start>=0 && previous.endMs!==null && start>=previous.startMs;
  const gap=timed?start-previous.endMs:received-previous.lastReceivedMs;
  // A pause within a sentence is common. Once the other side starts,
  // join only adjacent fragments, overlapping speech or trailing punctuation.
  if (gap>1500) return false;
  if (last===previous || /^[\s\p{P}]+$/u.test(text)) return true;
  if (!timed || last.endMs===null) return false;
  // A complete reply in this gap makes the next phrase a new turn.
  // Joining the outer words would manufacture an apparent overlap.
  if (last.startMs>=previous.endMs && last.endMs<=start &&
      /[\p{L}\p{N}]/u.test(last.text)) return false;
  return gap<=700 && (start<=last.endMs || gap<=250);
}

function group(rows,count) {
  const messages=[], current={};
  let last;
  for (let i=0;i<count;i++) {
    const [speaker,start,end,received,text]=rows[i];
    const role=speaker==='U'?'user':'assistant';
    let m=current[role];
    if (!continues(m,last,start,received,text)) {
      m=current[role]={id:i,role,text:'',startMs:null,endMs:null,
        receivedMs:received,lastReceivedMs:received,overlap:false};
      messages.push(m);
    }
    last=m;
    m.text+=text;
    m.lastReceivedMs=received;
    if (start<0) continue;
    m.startMs=Math.min(m.startMs??start,start);
    m.endMs=Math.max(m.endMs??end,end);
    const other=current[role==='user'?'assistant':'user'];
    // A single shared 200 ms timestamp can just be trailing punctuation.
    // Mark overlapping transcript intervals, never infer a physical cutoff.
    if (other?.endMs!=null && Math.min(m.endMs,other.endMs)-Math.max(m.startMs,other.startMs)>=400)
      m.overlap=other.overlap=true;
  }
  return messages;
}

export class Conversation {
  constructor(summary) {
    this.id=callId(summary);
    this.summary=summary;
    this.rows=[];
    this.state='ready';
    this.request=null;
    this.count=summary.fragments;
    this.visible=-1;
  }
  get key() {
    const {started_ms,capture_id,trigger_sample}=this.summary;
    return {started_ms,capture_id,trigger_sample,cursor:this.rows.length};
  }
  update(summary) {
    if (callId(summary)!==this.id) throw Error('Different call');
    // A poll begun before hangup can finish after the archive read.
    if (summary.state==='ended' || (this.summary.state!=='ended' &&
        summary.elapsed_ms>=this.summary.elapsed_ms)) this.summary=summary;
    this.count=Math.max(this.count,summary.fragments);
  }
  append(page) {
    if (callId(page)!==this.id || page.cursor!==this.rows.length ||
        page.next!==page.cursor+page.deltas.length || page.next>page.count ||
        page.count>1536 || (!page.deltas.length && page.next<this.count))
      throw Error('Out-of-order transcript page');
    this.rows.push(...page.deltas);
    this.count=Math.max(this.count,page.count);
  }
  messages(elapsed=Infinity) {
    // Receipts are on the Dot's monotonic clock. Seeking backwards must
    // remove future words, even when they complete an existing sentence.
    let n=this.rows.length;
    while (n && this.rows[n-1][3]>elapsed) n--;
    if (this.visible!==n) {
      this.visible=n;
      this.view=group(this.rows,n);
    }
    return this.view;
  }
}

// Match a call with its observed range of capture samples, even if it
// ended before the first poll or the observer joined halfway through.
export function matchesCall(c, frame, first, last) {
  if (!c || !frame?.call || (c.capture_id && frame.capture_id &&
      c.capture_id!==frame.capture_id)) return false;
  const observed=frame.diagnostics??frame.segment?.identity;
  if (observed && callId(observed)!==callId(c)) return false;
  const anchor=c.emitted_sample??c.trigger_sample;
  if (anchor>last) return false;
  if (!c.capture_id || !frame.capture_id) return !!frame.diagnostics || c.state!=='ended';
  if (anchor<=frame.segment?.after) return false;
  const start=first+frame.callStart*256;
  return (frame.callStart===0 || Math.abs(start-anchor)<=8000) &&
    (c.state!=='ended' || !!observed || anchor+c.elapsed_ms*16>=start);
}
