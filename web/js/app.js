'use strict';
const $=(s,r=document)=>r.querySelector(s), $$=(s,r=document)=>[...r.querySelectorAll(s)];
const state={page:'Overview',csrf:'',token:sessionStorage.getItem('libreecho-token')||'',username:sessionStorage.getItem('libreecho-username')||'',authMode:'development-disabled',timer:null,data:{},busy:false,features:{simulation:false},renderGeneration:0,timerViewReady:false};
const items=[['Overview','home'],['Device','device'],['Users','shield'],['Audio','audio'],['Timers','info'],['Nursery','mic'],['Wake Word','mic'],['Simulation','mic'],['LED & Buttons','sun'],['Network','wifi'],['Bluetooth','bluetooth'],['Privacy','shield'],['Integrations','puzzle'],['System','gear'],['Logs','log'],['About','info']];
const descriptions={Timers:'View and manage timers and alarms',Overview:'Your LibreEcho at a glance',Device:'Identity, hardware and power controls',Users:'Manage local accounts and access',Audio:'Playback, microphone and volume controls',Nursery:'Listen in on the room and play settling sounds','Wake Word':'Configure local wake-word detection',Simulation:'Speak test phrases into the microphone path','LED & Buttons':'Customise light-ring behaviour and controls',Network:'Wi-Fi, addressing and connectivity',Bluetooth:'Scan, pair and manage nearby devices',Privacy:'Local processing and data retention controls',Integrations:'Connect services and home automation',System:'Updates, backup and advanced settings',Logs:'Diagnostics and troubleshooting',About:'Project, licences and version information'};
const nav=$('#nav'),content=$('#content');
/* Translated label with the English name as fallback (see i18n.js). */
function tr(key,fallback){const v=window.LeI18n?window.LeI18n.t(key):key;return v===key?fallback:v}
document.body.classList.add('auth-pending');
function esc(v){return String(v??'').replace(/[&<>'"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;',"'":'&#39;','"':'&quot;'}[c]))}
async function api(path,opt={}){const {allowUnavailable=false,...fetchOpt}=opt;const method=(fetchOpt.method||'GET').toUpperCase();const headers={'Accept':'application/json',...(state.token?{'Authorization':'Bearer '+state.token}:{}),...(fetchOpt.body?{'Content-Type':'application/json'}:{}),...(method!=='GET'&&method!=='HEAD'?{'X-LibreEcho-CSRF':state.csrf}:{}),...(fetchOpt.headers||{})};const res=await fetch('/api/v1'+path,{...fetchOpt,headers});let body;try{body=await res.json()}catch(_){throw new Error('The device returned an unreadable response')}if(!res.ok||!body.ok||(body.data?.unavailable===true&&!allowUnavailable))throw new Error(body.error?.message||body.data?.message||`Request failed (${res.status})`);return body.data}
function toast(message,error=false){const t=$('#toast');t.textContent=message;t.classList.toggle('error',error);t.classList.add('show');setTimeout(()=>t.classList.remove('show'),2600)}
function panel(title,body,extra=''){return `<section class="panel setting-panel ${extra}"><h3>${title}</h3>${body}</section>`}
function collapsiblePanel(title,body,extra='',open=false){return `<details class="panel setting-panel integration-section ${extra}"${open?' open':''}><summary><h3>${title}</h3><span class="integration-toggle" aria-hidden="true">Show details</span></summary><div class="integration-section-body">${body}</div></details>`}
function field(label,value,id,type='text',extra=''){return `<label class="field"><span>${label}</span><input id="${id}" type="${type}" value="${esc(value)}" ${extra}></label>`}
function range(label,value,id){return `<label class="field range-field"><span>${label}: <output>${value}%</output></span><input id="${id}" type="range" min="0" max="100" value="${value}"></label>`}
function toggle(label,on,id,disabled=false){return `<label class="switch-row"><span>${label}</span><input class="toggle-input" id="${id}" type="checkbox" ${on?'checked':''} ${disabled?'disabled':''}><span class="switch" aria-hidden="true"></span></label>`}
function select(label,value,id,values){return `<label class="field"><span>${label}</span><select id="${id}">${values.map(v=>`<option ${v===value?'selected':''}>${esc(v)}</option>`).join('')}</select></label>`}
function action(label,id,kind='secondary-btn'){return `<button class="${kind}" id="${id}">${label}</button>`}
function linkAction(label,href,kind='secondary-btn'){return `<a class="${kind} action-link" href="${href}">${label}</a>`}
function saveButton(id){return `<button class="save-btn save-changes" id="${id}" disabled>Save changes</button>`}
function unsupported(msg){return `<div class="notice unsupported"><strong>Not supported</strong><span>${esc(msg)}</span></div>`}
function applyCssVars(root){const r=root||content;r.querySelectorAll('[data-level]').forEach(el=>{el.style.setProperty('--level',el.dataset.level+'%');el.style.setProperty('--band',el.dataset.band)});r.querySelectorAll('[data-led]').forEach(el=>el.style.setProperty('--led',el.dataset.led))}
function errorView(e){content.innerHTML=panel('Unable to load this section',`<div class="empty-state"><p>${esc(e.message)}</p>${action('Try again','retry','primary-btn')}</div>`);$('#retry').onclick=()=>render()}
/* The connection widget lives in the shell, not in a page, so it is written by
   whichever /status response arrives first: the startup fetch, the Overview
   render, or the Overview background refresh. */
/* Device name in the menu, the mobile header and the tab title (#410), so several
   LibreEcho tabs can be told apart. Hostname plus the room when one is set; a
   response without a field keeps the last known value. */
function setDeviceName(d){if(!d)return;const host=d.hostname||(!state.deviceHost&&d.name)||'';if(typeof host==='string'&&host)state.deviceHost=host;if(typeof d.room==='string')state.deviceRoom=d.room;const label=state.deviceHost?(state.deviceRoom?`${state.deviceHost} · ${state.deviceRoom}`:state.deviceHost):'';for(const id of ['#sidebar-device','#header-device']){const el=$(id);if(el){el.textContent=label;el.title=label;el.hidden=!label}}setDocumentTitle()}
function setDocumentTitle(){const name=state.page||'Overview';document.title=[tr('nav.'+name,name),state.deviceHost,'LibreEcho'].filter(Boolean).join(' · ')}
function renderSidebarStatus(s){const online=$('#device-online');if(online){online.title=s.device_state||'';online.classList.remove('unavailable');online.classList.remove('connecting')}const uptimeEl=$('#sidebar-uptime');if(uptimeEl)uptimeEl.textContent=tr('status.uptime','Uptime')+': '+uptime(s.uptime_seconds);const heroUptime=$('#hero-uptime');if(heroUptime)heroUptime.textContent=uptime(s.uptime_seconds)}
function markStartupUnavailable(){const online=$('#device-online');if(online){online.title='Unavailable';online.classList.add('unavailable');online.classList.remove('connecting')}const uptime=$('#sidebar-uptime');if(uptime)uptime.textContent='Uptime: unavailable'}
function storageDisplay(value){const text=String(value??''),match=text.match(/^(null|\d+) \/ (null|\d+) MB$/);if(!match)return text==='undefined'||text==='null'||text==='NaN'?'Unavailable':text;const used=match[1]==='null'?null:Number(match[1]),total=match[2]==='null'?null:Number(match[2]);if(total===null||total<=0)return'Unavailable';return used===null?`${total} MB capacity · usage unavailable`:`${used} / ${total} MB`}
/*
 * Binary units, because the upload cap is 33554432 bytes -- a "32 MB" that is
 * really 32 MiB. Rounding it the decimal way would print 33.6 MB and make a
 * file that fits look like one that does not.
 */
function mib(bytes){const n=Number(bytes);return Number.isFinite(n)&&n>=0?(n/1048576).toFixed(1)+' MiB':'—'}
/* Drive sizes span kilobytes to hundreds of gigabytes, so scale the unit
   rather than printing six-figure MiB. Binary units throughout, matching mib(). */
function bytes(v){const n=Number(v);if(!Number.isFinite(n)||n<0)return '—';
 const u=['B','KiB','MiB','GiB','TiB'];let i=0,x=n;
 while(x>=1024&&i<u.length-1){x/=1024;i++}
 return (i===0?x:x.toFixed(x<10?1:0))+' '+u[i]}
function storageValue(s){const total=Number(s?.storage_total_mb);if(!Number.isFinite(total)||total<=0)return'Unavailable';if(s.storage_available&&Number.isFinite(Number(s.storage_used_mb)))return`${Number(s.storage_used_mb)} / ${total} MB`;return`${total} MB capacity · usage unavailable`}
function metric(icon,label,value,percent,connected=false,powerLed=false){if(label==='Storage')value=storageDisplay(value);const numericPercent=Number(percent),hasPercent=percent!==null&&percent!==undefined&&percent!==''&&Number.isFinite(numericPercent);return `<div class="metric ${powerLed?'binary-metric':''}"><svg class="${powerLed?'state-icon '+(connected?'on':'off'):''}"${powerLed?` role="img" aria-label="${connected?'Available':'Unavailable'}"`:''}><use href="#${icon}"></use></svg><span>${label}</span><span class="value ${connected?'connected':''}">${esc(value)}</span>${powerLed?'':hasPercent?`<progress class="bar" max="100" value="${Math.max(0,Math.min(100,numericPercent))}" aria-label="${esc(label)}: ${esc(value)}"></progress>`:''}</div>`}
function cpuDashboard(s){const cores=Array.isArray(s.cpus)?s.cpus:(Array.isArray(s.cpus?.cores)?s.cpus.cores:[]);return `<div class="cpu-block" id="cpu-dashboard"><div class="cpu-heading"><h4>CPU cores</h4><span>${cores.filter(c=>c.online).length}/${cores.length} online</span></div><div class="cpu-rows">${cores.map(c=>`<div class="cpu-row ${c.online?'online':'offline'}"><strong class="cpu-num" title="CPU${esc(c.id)}">${Number.isFinite(Number(c.id))?Number(c.id)+1:esc(c.id)}</strong><small>${c.online?(c.frequency_khz?Math.round(c.frequency_khz/1000)+' MHz':'—'):'Off'}</small><progress class="bar" max="100" value="${c.online?Math.max(0,Math.min(100,Number(c.utilization_percent??c.utilization??0))):0}" aria-label="CPU${c.id} utilization"></progress><b>${c.online?Number(c.utilization_percent??c.utilization??0)+'%':'—'}</b></div>`).join('')}</div></div>`}
function playbackSource(source){return ({airplay2:'AirPlay 2',bluetooth:'Bluetooth',radio:'Internet radio',noise:'Sleep audio',media:'Media',system:'System',announcement:'Announcement',alarm:'Alarm'})[source]||source||'LibreEcho'}
/*
 * What is playing, and what can be done about it.
 *
 * A track title is shown only when the source actually sent one. AirPlay and
 * Bluetooth senders push metadata; an internet radio station does so only when
 * it interleaves ICY StreamTitle blocks, and plenty do not. When the stream
 * said nothing the station name stands in and the card says which of the two
 * happened, rather than dressing "media audio is playing" up as a track.
 */
function nowPlayingCopy(p){
 const m=p.metadata||{},source=playbackSource(p.source);
 if(p.state==='playing'){
  if(m.title)return{source,title:m.title,detail:[m.artist,m.album].filter(Boolean).join(' · ')||(m.station?'on '+m.station:'Playing now')};
  if(m.station)return{source,title:m.station,detail:'The station is not sending a track title'};
  return{source,title:`${source} audio`,detail:'This source is not sending track information'};}
 if(p.state==='announcing')return{source:'Announcement',title:'Announcement in progress',detail:'Voice and notification audio has priority'};
 if(p.state==='alarm')return{source:'Alarm',title:'Alarm active',detail:'Alarm audio has priority'};
 if(p.state==='system')return{source:'System',title:'System audio',detail:'LibreEcho is playing a system sound'};
 return{source:'Idle',title:'Nothing playing',detail:'Your audio sources will appear here'};}
/*
 * The transport is whatever the device reported in `transport`, never a guess.
 * A live stream can be stopped and started again but not paused -- there is no
 * buffered position to resume from -- and AirPlay and Bluetooth are driven by
 * the phone that started them, so the button is disabled and carries the
 * device's own reason instead of failing when pressed.
 */
function nowPlayingTransport(p,l){
 const t=p.transport||{},reason=t.reason||'LibreEcho cannot start or stop this source.';
 const act=t.stop?{action:'stop',label:'Stop'}:t.play?{action:'play',label:'Play'}:null;
 /* The light-ring toggle lives here because this is where the music is. It is
    the same setting as "Music visualizer" on the LED & Buttons page and the
    same endpoint, so the two always agree. */
 const lights=l&&!l.unsupported&&l.visualizer_enabled!==undefined?
  toggle('Lights with music',l.visualizer_enabled!==false,'now-playing-visualizer'):'';
 return `<div class="now-playing-transport"><button class="secondary-btn" id="playback-transport" type="button" data-action="${act?act.action:'play'}" title="${esc(reason)}"${act?'':' disabled'}>${act?act.label:'Play'}</button>${lights}${act?'':`<small>${esc(reason)}</small>`}</div>`;}
/*
 * Ambient light, from the board's TSL2540.
 *
 * The backend reports -1 when there is no usable sensor, which is not the same
 * as a dark room: 0 lux is a real reading. A board without a sensor shows no
 * row at all rather than a permanent "0 lux".
 *
 * The bar is logarithmic because lux is. A lit room is around 100 and daylight
 * is tens of thousands, so a linear bar would sit pinned at zero indoors and
 * tell you nothing.
 */
/*
 * The ambient light sensor in full. ch0 is the visible channel and ch1 the
 * infrared one; the driver derives lux from the pair, so showing both makes it
 * obvious when a reading is dominated by IR -- incandescent light or sunlight
 * through glass -- rather than by anything the eye would call brightness.
 *
 * Gain and integration time are what the reading was taken with. They matter
 * because this driver ships in manual gain, which saturates outdoors: a lux
 * figure that stops climbing is a clipped one, and the gain row is where that
 * shows.
 */
function lightPanel(x){
 if(!x)return '';
 if(!x.available)return panel('Ambient light sensor',
   '<p class="muted">No ambient light sensor is present on this board.</p>','light-panel');
 const rows=[
   ['Illuminance', x.lux>=0?`${x.lux} lux`:'—'],
   ['Calibrated', x.calibrated_lux>=0?`${x.calibrated_lux} lux`:'—'],
   ['Visible channel', x.visible],
   ['Infrared channel', x.infrared],
   ['Gain', `${x.gain}\u00d7 ${x.auto_gain?'(auto)':'(manual)'}`],
   ['Integration time', x.integration_us?`${Math.round(x.integration_us/1000)} ms`:'—'],
   ['Powered', x.powered?'yes':'no'],
   ['Device', `${x.driver} on ${x.bus}`]
 ];
 return panel('Ambient light sensor',
  `<dl class="facts">${rows.map(([k,v])=>`<dt>${esc(k)}</dt><dd>${esc(String(v))}</dd>`).join('')}</dl>`+
  (x.auto_gain?'':'<p class="muted">Gain is fixed rather than automatic, so the reading saturates in bright daylight.</p>'),
  'light-panel');
}
function ambientLightParts(lux){
 const pct=Math.max(0,Math.min(100,Math.round(Math.log10(Math.max(lux,1)+1)/Math.log10(10001)*100)));
 const label=lux<10?'Dark':lux<50?'Dim':lux<300?'Indoors':lux<1000?'Bright':'Daylight';
 return {value:`${lux} lux · ${label}`,percent:pct};
}
function lightMetric(s){
 const lux=s.light_lux;
 if(typeof lux!=='number'||lux<0)return '';
 const light=ambientLightParts(lux);
 return metric('sun','Ambient light',light.value,null);
}
function nowPlaying(p={},l={}){const active=p.state&&p.state!=='idle',copy=nowPlayingCopy(p),levels=Array.isArray(l.visualizer_levels)&&l.visualizer_levels.length===12?l.visualizer_levels:Array(12).fill(0);return `<section class="panel now-playing ${active?'active':'idle'}" id="now-playing"><div class="now-playing-mark" aria-hidden="true"><svg viewBox="0 0 100 100"><circle cx="50" cy="50" r="36"></circle><circle cx="50" cy="50" r="8"></circle></svg></div><div class="now-playing-copy"><span class="source-pill">${esc(copy.source)}</span><h3>${esc(copy.title)}</h3><p>${esc(copy.detail)}</p></div>${nowPlayingTransport(p,l)}<div class="spectrum-mini" aria-label="${l.visualizer_active?'Live 12-band music spectrum':'Audio spectrum inactive'}">${levels.map((v,i)=>`<i data-level="${Math.max(4,Math.min(100,Math.round(Number(v)||0)))}" data-band="${i}"></i>`).join('')}</div><div class="now-playing-state"><span class="status-dot ${active?'ok':''}"></span>${esc(p.state||'idle')}</div></section>`}
/*
 * The card is replaced wholesale on every poll, so its handlers are bound
 * after every render rather than once. A refresh landing while a request is in
 * flight would also throw away what the user just did, which is why the poll
 * leaves the card alone while state.busy is set.
 */
function renderNowPlaying(){const card=$('#now-playing');if(!card)return;card.outerHTML=nowPlaying(state.data.playback||{},state.data.led||{});applyCssVars(content);bindNowPlaying()}
function bindNowPlaying(){
 const b=$('#playback-transport');
 if(b&&!b.disabled)b.onclick=()=>playbackTransport(b.dataset.action);
 const v=$('#now-playing-visualizer');
 if(v)v.onchange=()=>setMusicLights(v.checked);}
async function playbackTransport(action){
 if(state.busy)return;
 setBusy(true);
 try{state.data.playback=await api('/playback/transport',{method:'POST',body:JSON.stringify({action})});
  toast(action==='stop'?'Playback stopped':'Playback started')}
 catch(e){toast(e.message,true)}
 finally{setBusy(false);renderNowPlaying()}}
async function setMusicLights(enabled){
 if(state.busy)return;
 setBusy(true);
 try{state.data.led=await api('/led',{method:'PUT',body:JSON.stringify({visualizer_enabled:enabled})});
  toast(enabled?'The light ring follows music':'The light ring stays still during music')}
 catch(e){toast(e.message,true)}
 finally{setBusy(false);renderNowPlaying()}}

function uptime(s){s=Math.max(0,Number(s)||0);const d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return `${d?d+'d ':''}${h}h ${m}m`}
function logTime(t,boot){const seconds=Number(t),relative=Number(boot);if(relative>0)return `Boot +${relative}s`;return seconds>=1577836800?new Date(seconds*1000).toLocaleTimeString():'Clock unset'}
function rgb(c){return `rgb(${c.r}, ${c.g}, ${c.b})`}
function networkLabel(n){return n.ssid?`${n.state} · ${n.ssid}`:n.state}
/*
 * Optional features are off by default and the menu follows them: Simulation
 * plays audio into the microphone path, which is a testing capability rather
 * than something a live device should offer, so its entry is absent until the
 * feature is switched on. The endpoint is gated server-side as well, so this
 * is presentation -- but a menu entry that leads to a 403 is still wrong.
 *
 * The nav used to be built once from the constant `items`; it is rebuilt from
 * a filtered view of that array instead, so the entry can come and go without
 * a reload.
 */
function navItems(){return items.filter(([name])=>name!=='Simulation'||state.features.simulation)}
function renderNav(){nav.innerHTML='';navItems().forEach(([name,icon])=>{const b=document.createElement('button');b.className='nav-item'+(name===state.page?' active':'');b.dataset.page=name;b.innerHTML=`<svg><use href="#${icon}"></use></svg><span>${tr('nav.'+name,name)}</span>`;b.onclick=()=>showPage(name);nav.appendChild(b)})}
function applyFeatures(f){state.features={simulation:!!(f&&f.simulation),https:!!(f&&f.https),https_active:!!(f&&f.https_active),https_port:f&&f.https_port,https_expires:f&&f.https_expires,https_fingerprint:f&&f.https_fingerprint};renderNav();if(!navItems().some(([n])=>n===state.page))showPage('Overview');return state.features}
function pageSlug(name){return name.toLowerCase().replace(/ & /g,'-').replace(/ /g,'-')}
/* Renamed pages keep their old address working: 0.14.1 folded Baby Monitor and the Audio page's nursery sounds into Nursery (issue LibreEcho-Platform#253). */
const pageAliases={'baby-monitor':'Nursery'};
function pageFromLocation(){const slug=decodeURIComponent(location.pathname.slice(1));const alias=pageAliases[slug];if(alias){history.replaceState(null,'','/'+pageSlug(alias));return alias}return items.find(([name])=>pageSlug(name)===slug)?.[0]||'Overview'}
function updateVersionDisplay(d,ota=state.data.ota){const full=String(d.os_version||'LibreEcho OS'),version=full.replace(/^LibreEcho OS\s*/,'')||full,badge=$('#backend-badge'),available=ota?.check_status==='update-available'&&!ota.pending_reboot;if($('#sidebar-version'))$('#sidebar-version').textContent=full;if($('#hero-version'))$('#hero-version').textContent=full;badge.dataset.version=version;badge.title=full;badge.setAttribute('aria-label',full);$('#update-available').hidden=!available;state.data.ota=ota;state.data.otaCheckedAt=Date.now()}
function provenanceDisplay(value,fallback='Unavailable'){return value===null||value===undefined||value===''||value==='unavailable'?'Unavailable':String(value)}
function provenanceStatusLabel(value){return ({idle:'No recent transaction','installed':'Installed','commit-pending':'Commit pending','reboot-required':'Restart required',pending:'Pending','rolled-back':'Rolled back'})[value]||provenanceDisplay(value)}
function provenanceCapsuleDisplay(c){return c.runtime_capsule_sha256===null||c.runtime_capsule_sha256===undefined?(c.effective==='unavailable'?'Unavailable':'Not used'):provenanceDisplay(c.runtime_capsule_sha256)}
function provenanceCandidateDisplay(c){return c.candidate_kind==='unavailable'&&c.candidate_status==='missing'?' · No pending candidate':c.candidate_status&&c.candidate_status!=='unavailable'?` · Candidate ${provenanceDisplay(c.candidate_kind)} ${provenanceDisplay(c.candidate_status)}`:''}
function provenanceStatus(c,p){const running=c.running_daemon_status==='running'?'Running':c.running_daemon_status==='not-running'?'Not running':'Daemon unavailable',effective={present:'Installed',mismatch:'Payload mismatch',missing:'Payload missing',unavailable:'Payload unavailable'}[c.effective]||'Payload unavailable',activation=c.activation==='reboot'?'Restart required':'No restart pending',transaction=c.last_transaction_result||p.last_transaction_result,candidate=provenanceCandidateDisplay(c);return `${effective} · ${running}${candidate} · ${activation} · ${provenanceStatusLabel(transaction)}`}
function provenanceCopy(label,value){return `<button type="button" class="secondary-btn copy-provenance" data-copy-label="${esc(label)}" data-copy-value="${esc(value)}" aria-label="Copy ${esc(label)}">Copy</button>`}
function provenanceTechnicalDetails(c){const source=provenanceDisplay(c.source_commit),effective=provenanceDisplay(c.effective_payload_sha256),capsule=provenanceCapsuleDisplay(c),candidate=c.candidate_kind==='unavailable'&&c.candidate_status==='missing'?'No pending candidate':provenanceDisplay(c.candidate_payload_sha256),candidateStatus=c.candidate_kind==='unavailable'&&c.candidate_status==='missing'?'No pending candidate':provenanceDisplay(c.candidate_status),candidateLabel=c.candidate_kind==='unavailable'&&c.candidate_status==='missing'?'Candidate':c.candidate_kind&&c.candidate_kind!=='unavailable'?`Candidate (${c.candidate_kind}) SHA-256`:'Candidate SHA-256',running=provenanceDisplay(c.running_daemon_sha256);return `<details class="provenance-details"><summary>Technical details</summary><dl class="facts provenance-facts"><dt>Source commit</dt><dd><code>${esc(source)}</code>${provenanceCopy('source commit',source)}</dd><dt>Effective payload SHA-256</dt><dd><code>${esc(effective)}</code>${provenanceCopy('effective payload hash',effective)}</dd><dt>Runtime capsule SHA-256</dt><dd><code>${esc(capsule)}</code>${provenanceCopy('runtime capsule hash',capsule)}</dd><dt>${esc(candidateLabel)}</dt><dd><code>${esc(candidate)}</code>${provenanceCopy('candidate payload hash',candidate)}</dd><dt>Candidate status</dt><dd>${esc(candidateStatus)}</dd><dt>Running daemon SHA-256</dt><dd><code>${esc(running)}</code>${provenanceCopy('running daemon hash',running)}</dd></dl></details>`}
function provenanceIdentityDetails(p){const source=provenanceDisplay(p.source_commit),digest=provenanceDisplay(p.source_digest);return `<details class="provenance-identity"><summary>Build identity</summary><dl class="facts provenance-facts"><dt>OS version</dt><dd>${esc(provenanceDisplay(p.os_version))}</dd><dt>Source commit</dt><dd><code>${esc(source)}</code>${provenanceCopy('build source commit',source)}</dd><dt>Source digest</dt><dd><code>${esc(digest)}</code>${provenanceCopy('build source digest',digest)}</dd><dt>Transaction state</dt><dd>${esc(provenanceDisplay(p.transaction_state))}</dd><dt>Last transaction result</dt><dd>${esc(provenanceDisplay(p.last_transaction_result))}</dd></dl></details>`}
function bindProvenanceCopy(){ $$('.copy-provenance',content).forEach(button=>{button.onclick=async()=>{const label=button.dataset.copyLabel||'Value',original=button.textContent;button.disabled=true;try{await copyTextCompat(button.dataset.copyValue||'');button.textContent='Copied';toast(`${label} copied`)}catch(error){button.textContent='Copy failed';toast(`Copy failed: ${error.message||'clipboard access is unavailable'}`,true)}finally{setTimeout(()=>{button.disabled=false;button.textContent=original},1400)}}})}
function provenanceAuthorityV3(a){const rows=(Array.isArray(a.features)?a.features:[]).map(f=>`<tr><th scope="row">${esc(provenanceDisplay(f.feature_id))}</th><td><code>${esc(provenanceDisplay(f.payload_sha256))}</code></td></tr>`).join('');return `<details class="provenance-details provenance-authority"><summary>Signed authorizing authority</summary><p class="muted">Platform verified this signed OTA v3 generation and every feature payload against its target manifest.</p><dl class="facts provenance-facts"><dt>Release</dt><dd>${esc(provenanceDisplay(a.release))}</dd><dt>Version</dt><dd>${esc(provenanceDisplay(a.version))}</dd><dt>Generation</dt><dd><code>${esc(provenanceDisplay(a.generation))}</code></dd><dt>Target manifest SHA-256</dt><dd><code>${esc(provenanceDisplay(a.target_manifest_sha256))}</code></dd></dl>${rows?`<div class="provenance-table-wrap"><table class="data-table provenance-authority-table"><caption class="sr-only">Signed feature payload hashes</caption><thead><tr><th scope="col">Feature</th><th scope="col">Verified payload SHA-256</th></tr></thead><tbody>${rows}</tbody></table></div>`:''}</details>`}
function provenanceAuthorityDetails(p){const a=p.authority_provenance||{};if(a.available&&a.schema==='libreecho-feature-provenance-v3')return provenanceAuthorityV3(a);if(!a.available)return `<details class="provenance-details provenance-authority"><summary>Signed authorizing authority</summary><p class="muted">Unavailable. The UI does not infer signed release/source identity from mutable records.</p></details>`;const rows=(Array.isArray(a.features)?a.features:[]).map(f=>`<tr><th scope="row">${esc(provenanceDisplay(f.feature_id))}</th><td>${esc(provenanceDisplay(f.release))}</td><td>${esc(provenanceDisplay(f.source_commit))}</td><td>${esc(provenanceDisplay(f.kind))}</td></tr>`).join('');return `<details class="provenance-details provenance-authority"><summary>Signed authorizing authority</summary><p class="muted">This release/source identity authorizes the effective bytes observed by Platform. It may differ from the original build provenance above.</p><dl class="facts provenance-facts"><dt>Transaction</dt><dd><code>${esc(provenanceDisplay(a.transaction_id))}</code></dd><dt>Manifest SHA-256</dt><dd><code>${esc(provenanceDisplay(a.manifest_sha256))}</code></dd><dt>Manifest signature SHA-256</dt><dd><code>${esc(provenanceDisplay(a.manifest_sig_sha256))}</code></dd></dl>${rows?`<div class="provenance-table-wrap"><table class="data-table provenance-authority-table"><caption class="sr-only">Signed authorizing release and source</caption><thead><tr><th scope="col">Feature</th><th scope="col">Authorizing release</th><th scope="col">Authorizing source</th><th scope="col">Kind</th></tr></thead><tbody>${rows}</tbody></table></div>`:''}</details>`}
function provenancePanel(p={}){const components=Array.isArray(p.components)?p.components:[],rows=components.map(c=>`<tr><th scope="row">${esc(provenanceDisplay(c.feature_id))}</th><td>${esc(provenanceDisplay(c.release))}</td><td>${esc(provenanceStatus(c,p))}</td><td>${provenanceTechnicalDetails(c)}</td></tr>`).join('');return panel('Feature provenance',`<p class="muted">Observed component identity only; missing legacy identity is unavailable and releases are never inferred.</p>${provenanceAuthorityDetails(p)}${rows?`<div class="provenance-table-wrap"><table class="data-table provenance-table"><caption class="sr-only">Feature release and runtime status</caption><thead><tr><th scope="col">Component</th><th scope="col">Release</th><th scope="col">Status</th><th scope="col">Details</th></tr></thead><tbody>${rows}</tbody></table></div>`:'<p class="muted">No component identity is available.</p>'}${provenanceIdentityDetails(p)}`,'wide')}
function bindRange(){ $$('.range-field input').forEach(el=>el.oninput=()=>el.parentElement.querySelector('output').textContent=el.value+'%') }
function bindDirty(ids,button){const b=$(button);ids.map(id=>$(id)).filter(Boolean).forEach(el=>el.addEventListener('input',()=>b.disabled=false));}
/*
 * Disabling every control while a request is in flight is right, but
 * re-enabling every control afterwards was not: it cleared disabled state
 * the page had set deliberately.  Every Save button came back enabled with
 * nothing dirty, and controls marked unsupported (the notification volume
 * slider, the echo-cancellation toggle) became editable after any action.
 *
 * Mark only what this function disabled, and re-enable only that.  After a
 * re-render the fresh nodes carry no mark, so their state is left alone --
 * which is what the callers that re-render want.  The update-upload error
 * path does not re-render, and its original nodes are still marked, so it
 * still recovers.
 */
function setBusy(b){state.busy=b;if(b){$$('button,input,select',content).forEach(x=>{if(!x.disabled){x.disabled=true;x.dataset.busyDisabled='1'}})}else{$$('[data-busy-disabled]',content).forEach(x=>{x.disabled=false;delete x.dataset.busyDisabled})}}
async function mutate(path,data,message,headers={}){if(state.busy)return;setBusy(true);try{await api(path,{method:'PUT',body:JSON.stringify(data),headers});toast(message);await render()}catch(e){toast(e.message,true);await render()}finally{setBusy(false)}}
async function del(path,message='Action accepted',headers={}){if(state.busy)return;setBusy(true);try{await api(path,{method:'DELETE',headers:{'X-LibreEcho-CSRF':state.csrf,...headers}});toast(message);await render()}catch(e){toast(e.message,true);await render()}finally{setBusy(false)}}
async function post(path,data={},message='Action accepted',headers={}){if(state.busy)return;setBusy(true);try{const r=await api(path,{method:'POST',body:JSON.stringify(data),headers});toast(message);await render();return r}catch(e){toast(e.message,true);await render()}finally{setBusy(false)}}
/*
 * Reboot used to fire and forget: the toast said "Reboot requested", the
 * follow-up render hit a device that was already going down, and the user
 * was left with an error and no idea whether it worked or how long to wait.
 *
 * Wait for the device instead. No end-to-end restart measurement is available,
 * so progress is indeterminate: daemon-start uptime is not restart duration.
 */
async function waitForDevice(title){
 const dlg=document.createElement('dialog');
 dlg.className='auth-form reboot-dialog';
 dlg.innerHTML=`<h2>${esc(title)}</h2><p id="reboot-status">Sending the request…</p>`+
  `<progress id="reboot-progress" max="1000"></progress>`+
  `<p class="muted" id="reboot-hint">This page reconnects on its own once the device is back.</p>`;
 document.body.appendChild(dlg);
 dlg.showModal();
 const status=dlg.querySelector('#reboot-status'),bar=dlg.querySelector('#reboot-progress'),
       hint=dlg.querySelector('#reboot-hint');
 let wentDown=false,finished=false;
 /* Bound every probe. When the device drops off the network the request is
    not refused, it simply never answers, so an unbounded fetch parks the
    loop on its first poll: the modal appears and then sits on its opening
    message with the bar at zero for the whole reboot. Refused connections
    fail fast and hid this -- only a real device does the silent kind. */
 const alive=async()=>{
  const abort=new AbortController(),timer=setTimeout(()=>abort.abort(),2000);
  try{const r=await fetch('/healthz',{cache:'no-store',signal:abort.signal});return r.ok}
  catch(_){return false}
  finally{clearTimeout(timer)}};
 /* Keep waiting honestly, even when a restart takes longer than expected. */
 const paint=()=>{
  if(finished)return;
  if(!wentDown){status.textContent='Waiting for the device to go down…';return}
  status.textContent='Still restarting…';
  hint.textContent='Restart duration is unknown. It will reconnect as soon as the device answers.'};
 const ticker=setInterval(paint,500);
 paint();
 try{
  for(;;){
   const up=await alive();
   if(!up)wentDown=true;
   else if(wentDown){
    finished=true;status.textContent='Back online. Reloading…';bar.value=1000;
    await new Promise(r=>setTimeout(r,600));location.reload();return}
   paint();
   await new Promise(r=>setTimeout(r,1000));
  }
 }finally{clearInterval(ticker)}}
async function power(path,name,question){
 question=question||(path==='factory-reset'
  ?'Factory reset this LibreEcho device? This permanently removes accounts, Wi-Fi profiles and passwords, assistant credentials, timers and all device settings.'
  :path==='reboot-bootloader'
  ?'Restart this LibreEcho device into recovery / reflash mode (fastboot)?\n\nThe speaker restarts once into fastboot so the LibreEcho installer can reinstall or diagnose it over USB. Only a one-time start-in-fastboot flag is set; LibreEcho itself is not changed. To return to LibreEcho without installing, run "fastboot reboot" or unplug and replug the device.'
  :`${name} this LibreEcho device?`);
 if(!confirm(question))return;
 if(state.busy)return;
 if(path==='shutdown'||path==='reboot-bootloader'){
  try{await api(`/system/${path}`,{method:'POST',body:'{}',headers:{'X-LibreEcho-Confirm':'confirm-device-action'}});
      toast(path==='shutdown'?'Shutting down':'Restarting into recovery / reflash mode (fastboot)')}catch(e){toast(e.message,true)}
  return}
 /* Fire the reboot but do not wait on it. The device frequently goes down
    before it can answer, so awaiting the response hangs forever and the
    progress modal below is never reached -- the reboot happens and the user
    sees nothing, which is the behaviour this feature exists to fix. A
    dropped connection here is the expected case; only a real HTTP error
    means the request was refused. */
 let refused=null;
 const fired=api(`/system/${path}`,{method:'POST',body:'{}',headers:{'X-LibreEcho-Confirm':'confirm-device-action'}})
   .catch(e=>{if(/^Request failed \((4|5)\d\d\)$/.test(e.message)||/device action|refused|not permitted|confirm/i.test(e.message))refused=e});
 await Promise.race([fired,new Promise(r=>setTimeout(r,1500))]);
 if(refused){toast(refused.message,true);return}
 await waitForDevice('Restarting your LibreEcho');}
/* LibreEcho News (#121): loaded on its own so a news failure never stops the dashboard. Links must stay on the project's own HTTPS sites. */
const NEWS_TYPES={release:'Release',progress:'Progress',announcement:'Announcement',security:'Security'};
function newsLink(url){try{const u=new URL(url);return u.protocol==='https:'&&['github.com','libreecho.org','dl.libreecho.org'].includes(u.hostname)?u.href:''}catch(_){return ''}}
function newsDate(d){const t=Date.parse(d+'T00:00:00Z');return Number.isFinite(t)?new Date(t).toLocaleDateString(undefined,{dateStyle:'medium',timeZone:'UTC'}):esc(d)}
function newsItem(i){const href=newsLink(i.url),title=esc(i.title);return `<li class="news-item"><span class="source-pill">${esc(NEWS_TYPES[i.type]||i.type)}</span> <small class="muted">${newsDate(i.date)}</small><div>${href?`<a href="${esc(href)}" target="_blank" rel="noopener noreferrer">${title}</a>`:title}</div>${i.summary?`<p class="muted">${esc(i.summary)}</p>`:''}</li>`}
function newsHtml(n,all){if(!n)return panel('LibreEcho News','<p class="muted">News unavailable.</p>','wide');if(!n.enabled)return '';
 const items=n.items||[],shown=all?items:items.slice(0,3),updated=n.last_success_epoch?new Date(n.last_success_epoch*1000).toLocaleDateString():'';
 const note=n.state==='refreshing'&&!items.length?'Fetching news…':n.state==='stale'?`Updated ${esc(updated)} · couldn't refresh`:n.state==='never'?'No news yet.':n.state==='unsupported'?'This image cannot fetch news.':'';
 return panel('LibreEcho News',`${note?`<p class="muted">${note}</p>`:''}<ul class="news-list">${shown.map(newsItem).join('')}</ul><div class="button-row">${items.length>3&&!all?action('Show all','news-more'):''}${linkAction('All releases →','https://github.com/aslater3/LibreEcho/releases')}${action('Refresh','news-refresh')}${action('Turn off','news-off')}</div>`,'wide')}
async function loadNews(generation,page,all=false){const box=$('#news-panel');if(!box)return;let n=null;try{n=await api('/news')}catch(_){n=null}if(generation!==state.renderGeneration||page!==state.page)return;box.innerHTML=newsHtml(n,all);
 if($('#news-off'))$('#news-off').onclick=async()=>{try{await api('/news',{method:'PUT',body:JSON.stringify({enabled:false})});toast('News hidden; turn it back on in System')}catch(e){toast(e.message,true)}loadNews(generation,page)};
 if($('#news-more'))$('#news-more').onclick=()=>loadNews(generation,page,true);
 if($('#news-refresh'))$('#news-refresh').onclick=async()=>{try{await api('/news/refresh',{method:'POST',body:'{}'});toast('Refreshing news')}catch(e){toast(e.message,true)}};
 if(n&&n.enabled&&n.state==='refreshing')setTimeout(()=>loadNews(generation,page,all),3000)}
// Both boards use MT8163. Only show specific artwork for an identifiable model.
function deviceProduct(d={}){
  const model=String(d.product||d.model||'');
  if(/\bbiscuit\b|\becho dot\s*\(?2nd gen/i.test(model))return {label:'Echo Dot 2nd gen',image:'/assets/devices/biscuit.png',known:true};
  if(/\bradar(?:_puffin)?\b|\becho\s*\(?2nd gen/i.test(model))return {label:'Echo 2nd gen',image:'/assets/devices/radar.png',known:true};
  return {label:'Amazon Echo',image:'/assets/device.png',known:false};
}
async function overview(){const generation=state.renderGeneration,page=state.page;const [s,n,a,l,d,p,ota]=await Promise.all([api('/status'),api('/network'),api('/audio').catch(e=>({unsupported:e.message})),api('/led').catch(e=>({unsupported:e.message})),api('/device'),api('/playback').catch(()=>({state:'idle',source:null,metadata:{available:false}})),api('/system/update').catch(()=>({supported:false,check_status:'not-checked'}))]);if(generation!==state.renderGeneration||page!==state.page)return;state.data.status=s;state.data.playback=p;state.data.led=l;$('#backend-badge').textContent=s.backend+(s.simulated?' · simulated':'');$('#backend-badge').className='backend-badge '+s.backend;renderSidebarStatus(s);updateVersionDisplay(d,ota);setDeviceName(d);content.innerHTML=`<div class="grid-top"><div class="panel hero">${(()=>{const prod=deviceProduct(d);return `<div class="hero-left"><img class="device-img ${prod.known?'product-img':''}" src="${prod.image}" alt="${esc(prod.label)}"><div class="hero-actions">${action('Device details','device-details','primary-btn')}${linkAction('API','/api/v1')}${linkAction('Swagger','/swagger.html')}</div></div><div class="hero-right"><div class="hero-text"><h2 class="hero-name" id="hero-device-label">${esc(d.hostname||d.name||'LibreEcho')}</h2><p class="hero-model">${esc(prod.label)}</p></div>`})()}<div class="hero-status">${metric('clock','Uptime',uptime(s.uptime_seconds),null).replace('class="value ','id="hero-uptime" class="value ')}${metric('wifi','Wi-Fi',networkLabel(n),n.signal,n.state==='connected',true)}${metric('info','Internet',n.internet?'Reachable':'Unavailable',0,n.internet,true)+(a.unsupported?'':metric('mic','Microphone',a.microphone_muted?'Muted':'Live',0,!a.microphone_muted,true))}${metric('sun','Temperature',s.temperature_c+' °C',null)}${lightMetric(s)}</div></div></div><div class="panel status-panel"><h3>Hardware monitor</h3>${metric('device','Storage',storageValue(s),s.storage_available?s.storage_percent:null)}${metric('device','Memory',`${s.memory_used_mb} / ${s.memory_total_mb} MB`,s.memory_percent)}${metric('device','CPU Load',s.cpu_percent+'%',s.cpu_percent)}${cpuDashboard(s)}</div></div>${nowPlaying(p,l)}<div class="cards">${items.slice(2,10).map(([name,icon],i)=>`<button class="panel shortcut" data-page="${name}"><svg class="${['green','purple','blue','sky','green','orange','grey','orange'][i]}"><use href="#${icon}"></use></svg><span><strong>${name}</strong><small>${descriptions[name]}</small></span><span class="arrow">›</span></button>`).join('')}</div><div id="news-panel"></div><div class="panel community"><img src="/assets/mark.svg" alt="" class="community-mark"><div><h3>Open Source. Community Driven.</h3><p>Configuration stays on your device. ${s.simulated?'This development session uses deterministic mock-capable hardware state.':'Values shown come from the Linux backend.'}</p></div></div>`;$$('[data-page]').forEach(b=>b.onclick=()=>showPage(b.dataset.page));$('#device-details').onclick=()=>showPage('Device');bindNowPlaying();loadNews(generation,page)}
function updateOverviewMetric(label,value,percent,connected){const row=$$('.grid-top .metric').find(x=>x.querySelector('span')?.textContent===label);if(!row)return;if(label==='Storage')value=storageDisplay(value);const output=row.querySelector('.value');output.textContent=value;if(connected!==undefined)output.classList.toggle('connected',connected);const bar=row.querySelector('progress');if(bar)bar.value=Math.max(0,Math.min(100,percent));const led=row.querySelector('svg.state-icon');if(led){led.classList.toggle('on',!!connected);led.classList.toggle('off',!connected);led.setAttribute('aria-label',connected?'Available':'Unavailable')}}
function updateOverviewAmbientLight(s){
 const panel=$('.hero-status');
 if(!panel)return;
 const row=$$('.metric',panel).find(x=>x.querySelector('span')?.textContent==='Ambient light');
 const lux=s.light_lux;
 if(typeof lux!=='number'||lux<0){if(row)row.remove();return;}
 const light=ambientLightParts(lux);
 if(row){
  const output=row.querySelector('.value');
  if(output)output.textContent=light.value;
  return;
 }
 const temperature=$$('.metric',panel).find(x=>x.querySelector('span')?.textContent==='Temperature');
 if(temperature)temperature.insertAdjacentHTML('afterend',lightMetric(s));
}
async function refreshOverview(){if(state.page!=='Overview')return;let delay=5000;try{const [s,n,d,p,l]=await Promise.all([api('/status'),api('/network'),api('/device'),api('/playback'),api('/led').catch(()=>({}))]);if(state.page!=='Overview')return;state.data.status=s;$('#backend-badge').textContent=s.backend+(s.simulated?' · simulated':'');$('#backend-badge').className='backend-badge '+s.backend;renderSidebarStatus(s);if($('#sidebar-version'))$('#sidebar-version').textContent=d.os_version;if(Date.now()-(state.data.otaCheckedAt||0)>=60000)updateVersionDisplay(d,await api('/system/update').catch(()=>state.data.ota));const deviceLabel=$('#hero-device-label');if(deviceLabel)deviceLabel.textContent=d.hostname||d.name||'LibreEcho';setDeviceName(d);updateOverviewMetric('CPU Load',s.cpu_percent+'%',s.cpu_percent);updateOverviewMetric('Memory',`${s.memory_used_mb} / ${s.memory_total_mb} MB`,s.memory_percent);updateOverviewMetric('Storage',storageValue(s),s.storage_available?s.storage_percent:null);updateOverviewMetric('Temperature',s.temperature_c+' °C',s.temperature_c);updateOverviewAmbientLight(s);updateOverviewMetric('Wi-Fi',networkLabel(n),0,n.state==='connected');updateOverviewMetric('Internet',n.internet?'Reachable':'Unavailable',0,n.internet);state.data.playback=p;state.data.led=l;
 /* A poll landing mid-interaction would throw away the click that is still in
    flight, so the card keeps whatever the user just did until it settles. */
 if(!state.busy)renderNowPlaying();const cpu=$('#cpu-dashboard');if(cpu)cpu.outerHTML=cpuDashboard(s);applyCssVars(content);if(p.state!=='idle'||l.visualizer_active)delay=1000}catch(_){/* Preserve the last good telemetry when a background refresh fails. */}finally{if(state.page==='Overview')state.timer=setTimeout(refreshOverview,delay)}}
async function usersPage(){const generation=state.renderGeneration,page=state.page;const u=await api('/auth/users');const rows=u.users.map(x=>`<div class="status-line"><span class="status-dot ok"></span><span>${esc(x.username)}${x.username===state.username?' <small>(current session)</small>':''}</span>${u.users.length>1&&x.username!==state.username?action('Remove','remove-user-'+esc(x.username),'danger-btn'):''}</div>`).join('');if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Local accounts',`<p class="muted">These accounts can sign in to the LibreEcho control centre. Passwords are stored as salted hashes and are never displayed.</p><div class="user-list">${rows||'<p class="muted">No users configured.</p>'}</div>`)}${panel('Add user',field('Username','','new-user-name','text','autocomplete="username" maxlength="31" pattern="[A-Za-z0-9._-]+"')+field('Password','','new-user-password','password','autocomplete="new-password" minlength="8" maxlength="128"')+field('Confirm password','','new-user-confirm','password','autocomplete="new-password" minlength="8" maxlength="128"')+`<div class="button-row">${action('Add user','add-user','primary-btn')}</div>`)} </div>`;u.users.filter(x=>x.username!==state.username).forEach(x=>{const b=$('#remove-user-'+x.username);if(b)b.onclick=async()=>{if(!confirm(`Remove user ${x.username}?`))return;try{await api('/auth/users/'+encodeURIComponent(x.username),{method:'DELETE'});toast('User removed');await usersPage()}catch(e){toast(e.message,true)}}});$('#add-user').onclick=async()=>{const username=$('#new-user-name').value.trim(),password=$('#new-user-password').value,confirmPassword=$('#new-user-confirm').value;if(password!==confirmPassword){toast('Passwords do not match',true);return}try{await api('/auth/users',{method:'POST',body:JSON.stringify({username,password,password_confirm:confirmPassword})});toast('User added');await usersPage()}catch(e){toast(e.message,true)}}}
/*
 * Hardware and audio capability, shown on the Device page as reference
 * information rather than settings -- none of it is adjustable from here.
 *
 * Every field is optional: an older daemon returns no `audio` object at all
 * and the mock backend does not fill one in either, so each row is dropped
 * when its value is missing rather than rendered as "undefined".
 */
function factList(pairs){
 const rows=pairs.filter(([,v])=>v!==undefined&&v!==null&&v!==''&&!(Array.isArray(v)&&!v.length))
  .map(([k,v])=>`<dt>${esc(k)}</dt><dd>${esc(Array.isArray(v)?v.join(', '):v)}</dd>`).join('');
 return rows?`<dl class="facts">${rows}</dl>`:'';}
function rateText(v){const n=Number(v);return Number.isFinite(n)&&n>0?(n%1000?n+' Hz':(n/1000)+' kHz'):null}
function captureChannelText(c){
 const raw=Number(c.raw_channels),mics=Number(c.microphones),transport=Number(c.transport_channels);
 if(!Number.isFinite(raw))return Number.isFinite(mics)?mics+' microphones':null;
 const parts=[];
 if(Number.isFinite(mics))parts.push(mics+' microphone'+(mics===1?'':'s'));
 if(Number.isFinite(transport))parts.push(transport+' transport');
 return raw+' raw channels'+(parts.length?' — '+parts.join(' + '):'');}
function formatText(c){
 const f=c.format,bits=Number(c.valid_bits);
 if(!f)return null;
 return Number.isFinite(bits)?`${f} (${bits} valid bits)`:f;}
const AUDIO_TRANSPORTS={'airplay2':'AirPlay 2','bluetooth-a2dp':'Bluetooth A2DP','bluetooth':'Bluetooth'};
function transportName(id){return AUDIO_TRANSPORTS[id]||id}
/*
 * "Can it play a stream URL?" is a question people actually ask, so answer it
 * in a sentence instead of printing an empty `decoders` array at them.
 */
function streamingText(st){
 const decoders=Array.isArray(st.decoders)?st.decoders:null;
 const available=(Array.isArray(st.available)?st.available:[]).map(transportName);
 if(!decoders&&!available.length)return '';
 const inputs=available.length?`Audio reaches it already decoded, over ${available.join(' and ')}.`:'';
 if(decoders&&!decoders.length)
  return `<p class="muted">This image carries no compressed-audio decoder, so the device cannot play a stream URL by itself. ${inputs}</p>`;
 if(decoders&&decoders.length)
  return `<p class="muted">Decodes ${decoders.join(', ')} on the device. ${inputs}</p>`;
 return `<p class="muted">${inputs}</p>`;}
function hardwareCard(d){
 const audio=d.audio||{},capture=audio.capture||{},output=audio.output||{},streaming=audio.streaming||{};
 const hardware=factList([['Model',d.model],['System on chip',d.hardware_revision],['Kernel',d.kernel],['Serial',d.serial]]);
 const captureFacts=factList([
  ['Sample rate',rateText(capture.rate_hz)],['Channels',captureChannelText(capture)],
  ['Format',formatText(capture)],['Beamforming',capture.beamforming],
  ['High-pass filter',Number.isFinite(Number(capture.high_pass_hz))?capture.high_pass_hz+' Hz':null],
  ['Digital gain',capture.digital_gain],['Frequency response',capture.response],
  ['Noise floor',Number.isFinite(Number(capture.noise_floor_dbfs))?capture.noise_floor_dbfs+' dBFS':null],
  ['THD+N',Number.isFinite(Number(capture.thd_n_percent_max))?'up to '+capture.thd_n_percent_max+' %':null],
  ['Clips above',Number.isFinite(Number(capture.clipping_from_input_amplitude))?'input amplitude '+capture.clipping_from_input_amplitude:null]]);
 const outputFacts=factList([
  ['Sample rate',rateText(output.rate_hz)],['Channels',output.channels],['Format',output.format],
  ['Mixer volume',output.mixer_volume_range],['Mixing buses',output.buses]]);
 const streamingFacts=factList([
  ['Decoders',Array.isArray(streaming.decoders)?(streaming.decoders.length?streaming.decoders:'None on this image'):undefined],
  ['Inputs',(Array.isArray(streaming.available)?streaming.available:[]).map(transportName)]]);
 const groups=[
  captureFacts?`<div><h4>Capture</h4>${captureFacts}</div>`:'',
  outputFacts?`<div><h4>Output</h4>${outputFacts}</div>`:'',
  (streamingFacts||streamingText(streaming))?`<div><h4>Streaming</h4>${streamingText(streaming)}${streamingFacts}</div>`:''
 ].filter(Boolean).join('');
 return panel('Hardware and audio capability',
  `<p class="muted">Reported by the device. Reference information, not settings.</p>`+
  (hardware?`<h4>Hardware</h4>${hardware}`:'')+
  (groups?`<h4>Audio capability</h4><div class="hardware-groups">${groups}</div>`
         :`<p class="muted">This daemon does not report audio capability.</p>`),
  'wide hardware-card');}
/* Recovery / reflash (#27): the existing one-shot restart into the installer's fastboot, with what it does and how to get back. A software drop into the
   SoC boot ROM is deliberately not offered: on this boot chain it can only be reached by corrupting the preloader, which bricks the device. */
function recoveryModePanel(){return panel('Recovery and reflash',`<p class="muted">Restart once into the installer (fastboot) so LibreEcho can be reinstalled or diagnosed over USB, without opening the case. Only a one-time &ldquo;start in fastboot&rdquo; flag is set; LibreEcho itself is not changed, and the next normal start, or <code>fastboot reboot</code>, returns to LibreEcho.</p><p class="muted">If the device will not start far enough to reach this page, hold the mute button while plugging it in to enter recovery.</p><div class="button-row">${action('Restart into recovery / reflash mode','power-bootloader','outline-btn')}</div>`)}
/* Time zone (#371): a picker of IANA names (timezones.js maps them to the POSIX string the device stores) or follow Home Assistant over ESPHome. */
function timezoneText(posix,name,source){const T=window.LETimezone,shown=T?T.nameFor(posix,name):'';return (shown?`${T.label(shown)} (${posix})`:posix||'UTC')+(source==='home_assistant'?' · from Home Assistant':'')}
function timezonePanel(tz){const T=window.LETimezone;if(!tz||!T)return panel('Time zone',unsupported('The time zone setting is not available.'));const ha=tz.source==='home_assistant',name=T.nameFor(tz.timezone,tz.name),browser=T.browserName(),offer=!ha&&browser&&browser!==name&&T.posixFor(browser);
  return panel('Time zone',`<label class="field"><span>Time zone</span><select id="timezone-name"${ha?' disabled':''}>${T.options(name,tz.timezone)}</select></label>${offer?`<p class="muted" id="timezone-browser-hint">This browser is set to ${esc(T.label(browser))}. ${action('Use it','timezone-browser','outline-btn')}</p>`:''}${toggle('Use the time zone from Home Assistant',ha,'timezone-ha')}<p class="muted">Used for night mode, the spoken clock and timestamps, and applied straight away. With the Home Assistant option on, the zone set in Home Assistant (Settings &rsaquo; System &rsaquo; General) is taken over whenever it connects through ESPHome; until then the zone above stays in use.</p><p class="muted">In use now: <strong id="timezone-current">${esc(timezoneText(tz.timezone,tz.name,tz.source))}</strong></p>`+saveButton('save-timezone'))}
/* Time servers (#369): up to four NTP servers replace the public defaults; empty restores them. */
function ntpPanel(n){if(!n)return panel('Time servers',unsupported('The time server setting is not available.'));return panel('Time servers',`<label class="field"><span>Time servers</span><input id="ntp-servers" type="text" value="${esc((n.servers||'').split(',').join(', '))}" maxlength="1100" placeholder="${esc((n.defaults||'').split(',').join(', '))}" spellcheck="false" autocapitalize="off"></label><p class="muted">Up to four NTP servers, separated by commas, for example a router or time server on your network. Leave empty to use the LibreEcho defaults${n.defaults?` (${esc(n.defaults.split(',').join(', '))})`:''}. The clock synchronizes again straight away.</p><p class="muted">In use now: <strong id="ntp-current">${esc((n.active||'').split(',').join(', ')||'Not synchronizing yet')}</strong></p>`+saveButton('save-ntp'))}
function bindNtp(n){const input=$('#ntp-servers'),save=$('#save-ntp');if(!n||!input||!save)return;bindDirty(['#ntp-servers'],'#save-ntp');save.onclick=()=>{const servers=input.value.trim();return mutate('/system/ntp',{servers},servers?'Time servers saved':'Default time servers restored')}}
function bindTimezone(tz){const select=$('#timezone-name'),follow=$('#timezone-ha'),save=$('#save-timezone');if(!tz||!select||!follow||!save||!window.LETimezone)return;const dirty=()=>{save.disabled=false};select.onchange=dirty;follow.onchange=()=>{select.disabled=follow.checked;dirty()};const browser=$('#timezone-browser');if(browser)browser.onclick=()=>{select.value=window.LETimezone.browserName();dirty()};
  save.onclick=()=>{if(follow.checked)return mutate('/system/timezone',{source:'home_assistant'},'Time zone now follows Home Assistant');const name=select.value,posix=window.LETimezone.posixFor(name);if(!posix){toast('Choose a time zone from the list.',true);return}return mutate('/system/timezone',{timezone:posix,name,source:'manual'},'Time zone saved')}}
async function devicePage(){const generation=state.renderGeneration,page=state.page;const d=await api('/device');setDeviceName(d);const light=await api('/light').catch(()=>null);const tz=await api('/system/timezone').catch(()=>null);const ntp=await api('/system/ntp').catch(()=>null);if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Device identity',field('Device name',d.name,'device-name','text','disabled')+field('Hostname',d.hostname,'hostname')+field('Model',d.model,'model','text','disabled')+field('Serial / development ID',d.serial,'serial','text','disabled')+saveButton('save-device'))}${panel('Room',field('Room (optional)',d.room||'','room','text','maxlength="48" placeholder="e.g. Kitchen"')+`<p class="muted">Lets the assistant answer &ldquo;what room am I in?&rdquo;. In Home Assistant mode it is offered as this device&rsquo;s area when Home Assistant adds it. Leave blank if you have one speaker.</p>`+saveButton('save-room'))}${timezonePanel(tz)}${ntpPanel(ntp)}${panel('Platform',`<dl class="facts"><dt>OS version</dt><dd>${esc(d.os_version)}</dd><dt>Kernel</dt><dd>${esc(d.kernel)}</dd><dt>Hardware revision</dt><dd>${esc(d.hardware_revision)}</dd><dt>Backend</dt><dd>${esc(d.backend)}</dd></dl>`)}${hardwareCard(d)}${panel('Power controls',`<p class="muted">These actions require a confirmation token and are rate limited.</p><div class="button-row">${action('Reboot','power-reboot','outline-btn')}${action('Shut down','power-shutdown','danger-btn')}${action('Factory reset','power-reset','danger-btn')}</div>`,'wide')}${recoveryModePanel()}${lightPanel(light)}</div>`;bindDirty(['#hostname'],'#save-device');bindDirty(['#room'],'#save-room');bindTimezone(tz);bindNtp(ntp);$('#save-room').onclick=()=>{const room=$('#room').value.trim();if(new TextEncoder().encode(room).length>48||/[\u0000-\u001f\u007f"\\]/.test(room)){toast('Room must be at most 48 characters on one line, without quotes or backslashes.',true);return}return mutate('/device',{room},room?'Room saved':'Room cleared')};$('#save-device').onclick=()=>mutate('/network',{hostname:$('#hostname').value},'Device changes saved');$('#power-reboot').onclick=()=>power('reboot','Reboot');$('#power-bootloader').onclick=()=>power('reboot-bootloader','Restart to installer');$('#power-shutdown').onclick=()=>power('shutdown','Shut down');$('#power-reset').onclick=()=>power('factory-reset','Factory reset')}
const NOISE_COLOURS=[['white','White'],['pink','Pink'],['brown','Brown']];
const NOISE_TIMERS=[[0,'No timer'],[15,'15 minutes'],[30,'30 minutes'],[45,'45 minutes'],[60,'1 hour'],[90,'1.5 hours'],[120,'2 hours'],[480,'8 hours']];
/* Nursery sounds (Sleep sounds on the Nursery page) live in the feature-batch block near the end of this file. */
/*
 * The mute button's lamp is wired to the kernel's hardware privacy latch. An
 * image whose kernel also exposes the mute_lamp control lets software light it
 * directly; one without it lights the ring from a software mute and leaves the
 * lamp dark -- which is exactly how a muted device gets mistaken for a working
 * one. Say which of the two is in force rather than letting either state imply
 * the other. `lamp_control` says whether software can light the lamp at all, and
 * `privacy_latch` is null when the daemon has no fresh reading: absence of a
 * reading is not evidence that the latch is released.
 */
function muteLampNote(a,b){
 /* Whether software can light the lamp at all decides how to describe it: an
    image with the kernel's mute_lamp control lights it from a software mute, and
    one without it can only follow the button. */
 const soft=!!(b&&b.lamp_control===true),off=!!(b&&b.lamp_control===false),muted=!!(a&&a.microphone_muted);
 const text=(()=>{
  /*
   * The latch comes first and outranks the software mute: while it is engaged
   * the button owns the lamp and software cannot put it out, so promising that
   * unmuting lights or puts out the lamp would give the wrong instruction for
   * the one path the user cannot drive from the page.
   */
  if(b&&b.privacy_latch===true)return 'The mute button\'s lamp is lit: its hardware privacy latch is engaged and the microphones are cut in hardware. Press the button to release it — software cannot.';
  if(soft&&muted)return 'Muted: the ring is red and the mute button\'s lamp is lit — this image lights that lamp from the software mute. The lamp is an indication, not the button\'s hardware privacy latch: software cannot assert or release that latch, so press the button for it. Unmuting puts this lamp out unless the button\'s latch has taken it over.';
  if(!b||b.privacy_latch===undefined||b.privacy_latch===null){
   if(!muted)return '';
   /* The latch has not been read. An absent control still means the lamp follows
      the button; an unreported one means neither fact is known, so neither is
      claimed -- null is not "software cannot", it is "not answered". */
   return off?'Software mute: the microphones are muted and the ring is red. The lamp in the mute button is not part of this path — software cannot light it here, so it follows the button\'s hardware privacy latch, which has no fresh reading right now.':'Software mute: the microphones are muted and the ring is red. This image has not reported whether software can light the mute button\'s lamp, so neither is claimed; the ring shows the mute either way.';
  }
  if(!muted)return '';
  return off?'Software mute only: the ring is red and the mute button\'s lamp stays dark, because that lamp is wired to the button\'s privacy latch. Use the button if you want the hardware cut.':'Software mute: the ring is red and the microphones are muted. This image has not reported whether software can light the mute button\'s lamp, so neither is claimed; the ring shows the mute either way.';
 })();
 /* Always rendered, empty when there is nothing to say: the button is on the
    device, so the note is re-read in place while either of these pages is open,
    and an element that was never drawn could not come back. */
 return `<p class="muted" id="mute-lamp-note">${esc(text)}</p>`;
}
/*
 * The LED & Buttons page's standing copy about the lamp, which has to make the
 * same distinction the note does: with the kernel's mute-lamp control a software
 * mute does switch the lamp, and saying software cannot switch it would be the
 * same silent mismatch in the other direction.
 */
function muteLampHardwareNote(b){
 if(b&&b.lamp_control===true)return 'Mute brightness sets the red ring only: the lamp in the mute button is a plain on/off line with no dimming behind it, and a software mute does light it — this image has the kernel control for it. That lamp is an indication: the button\'s hardware privacy latch is a separate mechanism that software cannot assert or release, and muting from this page does not engage it.';
 if(b&&b.lamp_control===false)return 'Mute brightness sets the red ring only: the lamp in the mute button is a plain on/off line with no dimming behind it, and software cannot switch it — it is wired to the button\'s privacy latch, so muting from this page lights the ring and leaves the lamp dark.';
 /* Neither is known yet, so neither is claimed: /buttons reports null until a
    write has tested the control, and telling the user software cannot switch the
    lamp would be a fact the daemon has not learned. */
 return 'Mute brightness sets the red ring only: the lamp in the mute button is a plain on/off line with no dimming behind it. This image has not reported whether software can switch that lamp, so neither is claimed here: muting from this page lights the red ring, and whether the lamp in the mute button follows it has not been reported.';
}
/*
 * The lamp changes under the page when someone presses the mute button, and the
 * pages otherwise read it once, so the note alone is re-read on the same timer
 * the Overview uses. render() clears state.timer and re-arms it on every
 * navigation, so this stops polling as soon as the page is left. The render
 * generation is checked as well as the page: saving Audio settings re-renders
 * the same page, and a poll from before that render must not overwrite the new
 * note or take over the timer the new render armed.
 */
async function refreshMuteLamp(){
 const page=state.page,generation=state.renderGeneration;
 const note=$('#mute-lamp-note');if(!note)return;
 /* Both pages that draw the note need the software mute state as well as the
    lamp capabilities: the buttons record alone cannot say which mute path is in
    force. */
 const needsAudio=page==='Audio'||page==='LED & Buttons';
 let buttons=null,audio=null;
 try{
  buttons=await api('/buttons');
  if(needsAudio)audio=await api('/audio');
 }catch(e){}
 /*
  * render() clears state.timer and re-arms it for whatever page is showing, so
  * a poll that finishes after a navigation must neither touch the note nor take
  * the timer back over -- that would leave two loops polling and the new page's
  * refresh untracked.
  */
 if(state.page!==page||state.renderGeneration!==generation)return;
 /* Every response the note needs has to have arrived: a failed /audio must not
    replace a real warning with an empty note. */
 if(buttons&&(!needsAudio||audio)){
  const current=$('#mute-lamp-note');
  if(current)current.outerHTML=muteLampNote(audio,buttons);
 }
 state.lampTimer=setTimeout(refreshMuteLamp,5000);
}
/* Direction-of-arrival preview (Audio > Microphones). Polls
 * GET /microphones/beams, which carries micd's twelve beam powers, and draws
 * them as a polar plot viewed from above with the front of the device at the
 * bottom, so the plot matches the room for someone standing in front of it:
 * Mute on the left, Action on the right. Angles in the API run clockwise from
 * the front viewed from above, so 90 deg (Mute) lands on the left here.
 * Beam power only, never audio. */
const DOA_POLL_MS=250,DOA_RANGE_DB=15,DOA_SNR_RANGE_DB=12,DOA_TRAIL=40,DOA_MIN_CONTRAST_DB=2;
const doaView={mode:'level',trail:[]};
function doaPoint(deg,r){const a=deg*Math.PI/180;return [100-r*Math.sin(a),100+r*Math.cos(a)]}
function doaWedge(deg,r,half=15){const [x1,y1]=doaPoint(deg-half,r),[x2,y2]=doaPoint(deg+half,r);
 /* Turning the plot to put the front at the bottom keeps clockwise clockwise,
    so the arc sweeps in SVG's positive (clockwise) direction. */
 return `M100 100L${x1.toFixed(1)} ${y1.toFixed(1)}A${r.toFixed(1)} ${r.toFixed(1)} 0 0 1 ${x2.toFixed(1)} ${y2.toFixed(1)}Z`}
function doaPanel(){const label=(deg,text,anchor)=>{const [x,y]=doaPoint(deg,94);return `<text x="${x.toFixed(1)}" y="${(y+4).toFixed(1)}" text-anchor="${anchor}" class="doa-label">${text}</text>`};
 return panel('Direction of arrival',`<p class="muted">Live beam powers from the beamformer, viewed from above with the front of the device at the bottom. Talk or clap from different sides: the brightest wedge and the arrow should follow you.</p>`+
 `<div class="doa-plot"><svg id="doa-svg" viewBox="-40 -14 280 228" role="img" aria-labelledby="doa-summary"><circle cx="100" cy="100" r="80" class="doa-ring"/><circle cx="100" cy="100" r="53" class="doa-ring"/><circle cx="100" cy="100" r="27" class="doa-ring"/><g id="doa-wedges"></g><g id="doa-trail"></g><circle cx="100" cy="100" r="13" class="doa-device"/><line id="doa-arrow" x1="100" y1="100" x2="100" y2="100" class="doa-arrow"/><circle id="doa-selected" cx="100" cy="100" r="0" class="doa-selected"/>`+
 label(0,'Front (vol −)','middle')+label(180,'Rear (vol +)','middle')+label(90,'Mute','end')+label(270,'Action','start')+`</svg></div>`+
 `<div class="doa-modes" role="radiogroup" aria-label="Wedge length"><label><input type="radio" name="doa-mode" value="level" ${doaView.mode==='level'?'checked':''}> Level</label><label><input type="radio" name="doa-mode" value="snr" ${doaView.mode==='snr'?'checked':''}> Above noise floor</label></div>`+
 `<dl class="facts"><dt>Status</dt><dd id="doa-status">Connecting…</dd><dt>Direction</dt><dd id="doa-direction">—</dd><dt>Directionality</dt><dd id="doa-contrast">—</dd><dt>Beam in use</dt><dd id="doa-beam">—</dd></dl>`+
 `<p class="muted" id="doa-summary">Wedges are drawn relative to the loudest beam (Level, ${DOA_RANGE_DB} dB range) or to each beam's own noise floor (Above noise floor), which hides steady sounds such as music. The arrow is drawn only when one direction stands out by ${DOA_MIN_CONTRAST_DB} dB or more; dots show the last ten seconds. The ring marks the beam the voice pipeline is using.</p>`,'doa-panel')}
function doaDirectionName(deg){const names=['front','front-left','left (Mute)','rear-left','rear','rear-right','right (Action)','front-right'];return names[Math.round(((deg%360)+360)%360/45)%8]}
function drawDoa(d){const status=$('#doa-status');if(!status)return false;
 const wedges=$('#doa-wedges'),trail=$('#doa-trail'),arrow=$('#doa-arrow'),sel=$('#doa-selected');
 if(!d||!d.running||!Array.isArray(d.beams)||!d.beams.length){status.textContent=d&&d.reason?'Idle: '+d.reason:'Idle';wedges.innerHTML='';trail.innerHTML='';doaView.trail=[];arrow.setAttribute('x2','100');arrow.setAttribute('y2','100');sel.setAttribute('r','0');['#doa-direction','#doa-contrast','#doa-beam'].forEach(id=>{$(id).textContent='—'});return true}
 const snr=doaView.mode==='snr',peak=Math.max(...d.beams.map(b=>Number(b.power_db)||-200)),half=180/d.beams.length;
 wedges.innerHTML=d.beams.map(b=>{const v=snr?(Number(b.snr_db)||0)/DOA_SNR_RANGE_DB:1-(peak-(Number(b.power_db)||-200))/DOA_RANGE_DB,f=Math.max(.06,Math.min(1,v));
  return `<path d="${doaWedge(Number(b.deg)||0,80*f,half)}" class="doa-wedge" opacity="${(.25+.75*f).toFixed(2)}"/>`}).join('');
 const contrast=Number(d.contrast_db)||0,directional=contrast>=DOA_MIN_CONTRAST_DB,doa=Number(d.doa_deg)||0;
 if(directional){const [x,y]=doaPoint(doa,86);arrow.setAttribute('x2',x.toFixed(1));arrow.setAttribute('y2',y.toFixed(1));doaView.trail.push(doa)}else{arrow.setAttribute('x2','100');arrow.setAttribute('y2','100')}
 if(doaView.trail.length>DOA_TRAIL)doaView.trail.splice(0,doaView.trail.length-DOA_TRAIL);
 trail.innerHTML=doaView.trail.map((deg,i)=>{const [x,y]=doaPoint(deg,70);return `<circle cx="${x.toFixed(1)}" cy="${y.toFixed(1)}" r="2.6" class="doa-dot" opacity="${((i+1)/doaView.trail.length*.8).toFixed(2)}"/>`}).join('');
 const [sx,sy]=doaPoint(Number(d.selected_deg)||0,80);sel.setAttribute('cx',sx.toFixed(1));sel.setAttribute('cy',sy.toFixed(1));sel.setAttribute('r','6');
 status.textContent=(d.simulated?'Simulated (mock backend)':'Live')+(d.age_ms>1000?', stale by '+Math.round(d.age_ms/1000)+' s':'');
 $('#doa-direction').textContent=directional?Math.round(doa)+'° — '+doaDirectionName(doa):'No clear direction';
 $('#doa-contrast').textContent=contrast.toFixed(1)+' dB above the average beam';
 $('#doa-beam').textContent=Math.round(Number(d.selected_deg)||0)+'° '+(d.locked?'(pinned)':'(automatic)');
 return true}
async function refreshDoa(generation,page){if(state.page!==page||state.renderGeneration!==generation)return;let d=null,failed=null;
 if(typeof document==='undefined'||!document.hidden){try{d=await api('/microphones/beams')}catch(e){failed=e}
  if(state.page!==page||state.renderGeneration!==generation)return;
  if(failed){const status=$('#doa-status');if(status)status.textContent='Unavailable: '+failed.message}else if(!drawDoa(d))return}
 state.doaTimer=setTimeout(()=>refreshDoa(generation,page),failed?2000:DOA_POLL_MS)}
function startDoa(generation,page){doaView.trail=[];document.querySelectorAll('input[name="doa-mode"]').forEach(input=>{input.onchange=()=>{if(input.checked)doaView.mode=input.value}});clearTimeout(state.doaTimer);refreshDoa(generation,page)}
/* Maps the mixing select to the API: lane:N is single mode on array microphone N; single is automatic. */
function micMixPayload(v){if(v.startsWith('lane:'))return{microphone_mix:'single',microphone_lane:+v.slice(5)};if(v==='single')return{microphone_mix:'single',microphone_lane:-1};return{microphone_mix:v}}
/* Separate reply volume (#409): assistant replies, announcements and chimes at
   their own level, or following the master volume (the default). */
function replyVolumeControls(a){const custom=a.reply_volume_custom===true,level=Number.isInteger(a.reply_volume)?a.reply_volume:a.volume;return toggle('Separate reply volume',custom,'reply-volume-custom')+range('Reply volume',level,'reply-volume').replace('id="reply-volume"','id="reply-volume"'+(custom?'':' disabled'))+`<p class="muted">Sets how loud spoken replies, announcements and chimes are, apart from music. Off: they follow the master volume. Alarms always use the master volume, and master volume 0 silences everything.</p>`}
function bindReplyVolume(){const t=$('#reply-volume-custom'),r=$('#reply-volume');if(t&&r)t.onchange=()=>{r.disabled=!t.checked}}
/* Only what changed is sent, so an older audio service without the setting
   still saves the other output controls. */
function replyVolumeBody(a){const custom=$('#reply-volume-custom').checked,level=+$('#reply-volume').value,was=a.reply_volume_custom===true;if(custom&&(!was||level!==a.reply_volume))return {reply_volume:level};if(!custom&&was)return {reply_volume_custom:false};return {}}
/* Media duck level: how loud music stays under a voice turn or announcement,
   as a percentage of its level. Off: the audio engine's own default applies. */
function duckPercentControls(a){const custom=a.duck_percent_custom===true,level=Number.isInteger(a.duck_percent)?a.duck_percent:25;return toggle('Custom media duck level',custom,'duck-percent-custom')+`<label class="field range-field"><span>Media level while ducked: <output>${level}%</output></span><input id="duck-percent" type="range" min="0" max="100" value="${level}"${custom?'':' disabled'}></label>`+`<p class="muted">How loud music stays while the device listens, thinks or speaks. 0% mutes it completely. On: music also stays ducked for a whole Home Assistant voice request, from the wake word to the end of the reply. Off: the audio engine's own default applies.</p>`}
function bindDuck(){const t=$('#duck-percent-custom'),r=$('#duck-percent');if(t&&r)t.onchange=()=>{r.disabled=!t.checked}}
function duckPercentBody(a){const custom=$('#duck-percent-custom').checked,level=+$('#duck-percent').value,was=a.duck_percent_custom===true;if(custom&&(!was||level!==a.duck_percent))return {duck_percent:level};if(!custom&&was)return {duck_percent_custom:false};return {}}
/* Owner four-band equaliser and speaker boost. Choosing a preset moves the
   sliders to its values; moving a slider makes it Custom. Changes apply live:
   sliders after 250 ms without movement, the selects at once. Requests go out
   one at a time and only the newest pending change is sent, so a slow device
   never applies an older value last. */
const EQ_PRESETS=[['flat','Flat',[0,0,0,0]],['bass_boost','Bass boost',[5,1,0,0]],['treble_boost','Treble boost',[0,0,2,5]],['vocal','Vocal',[-2,1,4,1]],['loudness','Loudness',[4,-1,1,4]],['late_night','Late night',[-4,0,2,0]],['warm','Warm',[3,1,-1,-3]]];
const EQ_BANDS=[['bass','Bass','120 Hz'],['low_mid','Low mid','400 Hz'],['high_mid','High mid','2.5 kHz'],['treble','Treble','6 kHz']];
function eqDb(v){const n=Number(v)||0;return (n>0?'+':n<0?'−':'')+(Math.abs(n)%1?Math.abs(n).toFixed(1):String(Math.abs(n)))+' dB'}
function eqPanel(a){const eq=a&&a.eq&&typeof a.eq==='object'?a.eq:null;if(!eq)return '';const preset=EQ_PRESETS.some(p=>p[0]===eq.preset)?eq.preset:'custom',boost=[0,3,6].includes(a.boost_db)?a.boost_db:0;const presets=[...EQ_PRESETS.map(([id,name])=>[id,name]),['custom','Custom']].map(([id,name])=>`<option value="${id}" ${id===preset?'selected':''}>${esc(tr('audio.eq.preset.'+id,name))}</option>`).join(''),bands=EQ_BANDS.map(([id,name,freq])=>{const v=Number.isFinite(eq[id])?Math.max(-6,Math.min(6,eq[id])):0;return `<label class="field eq-band"><span><span class="eq-band-name">${esc(tr('audio.eq.'+id,name))}</span> <small class="muted">${freq}</small> <output id="eq-${id}-out">${eqDb(v)}</output></span><input id="eq-${id}" class="eq-slider" type="range" min="-6" max="6" step="0.5" value="${v}" aria-valuetext="${eqDb(v)}"></label>`}).join(''),boosts=[[0,tr('audio.boost.off','Off')],[3,'+3 dB'],[6,'+6 dB']].map(([v,name])=>`<option value="${v}" ${v===boost?'selected':''}>${esc(name)}</option>`).join('');return panel(esc(tr('audio.eq.title','Equaliser')),`<label class="field"><span>${esc(tr('audio.eq.preset','Preset'))}</span><select id="eq-preset">${presets}</select></label><div class="eq-bands">${bands}</div><p class="muted">${esc(tr('audio.eq.help','Shapes music and other sound from the speaker. A preset moves the sliders; moving a slider makes it Custom. Changes apply as you make them.'))}</p><label class="field"><span>${esc(tr('audio.boost.title','Speaker boost'))}</span><select id="eq-boost">${boosts}</select></label><p class="muted">${esc(tr('audio.boost.note','Makes the speaker louder. The speaker protection still limits loud passages.'))}</p>`,'eq-panel')}
function bindEq(){const sel=$('#eq-preset'),boost=$('#eq-boost');if(!sel||!boost)return;let timer=0,pending=null,sending=false;const slider=id=>$('#eq-'+id);const body=()=>{const eq={preset:sel.value};EQ_BANDS.forEach(([id])=>{eq[id]=Number(slider(id).value)});return {eq}};const show=()=>EQ_BANDS.forEach(([id])=>{const el=slider(id),text=eqDb(el.value),out=$('#eq-'+id+'-out');if(out)out.textContent=text;el.setAttribute('aria-valuetext',text)});const flush=async()=>{if(sending)return;sending=true;try{while(pending){const next=pending;pending=null;try{await api('/audio',{method:'PUT',body:JSON.stringify(next)})}catch(e){toast(e.message,true)}}}finally{sending=false}};const push=change=>{pending=Object.assign(pending||{},change);flush()};
 sel.onchange=()=>{const p=EQ_PRESETS.find(x=>x[0]===sel.value);if(p){EQ_BANDS.forEach(([id],i)=>{slider(id).value=String(p[2][i])});show()}clearTimeout(timer);push(body())};
 EQ_BANDS.forEach(([id])=>{slider(id).addEventListener('input',()=>{sel.value='custom';show();clearTimeout(timer);timer=setTimeout(()=>push(body()),250)})});
 boost.onchange=()=>push({boost_db:Number(boost.value)})}
/* Only the on-device engine uses the local voice picker. Over a Wyoming server or Home Assistant the voice is set elsewhere, so show the voice that really speaks and where to change it (#63). */
function announcementVoice(a,voiceOptions){const engine=a.tts_engine||'sherpa';if(engine==='wyoming')return `<dl class="facts"><dt>Voice</dt><dd>${esc(a.tts_voice||'Not set')}</dd><dt>Engine</dt><dd>Wyoming server</dd></dl><p class="muted">Announcements use the voice configured for your Wyoming speech server.</p><div class="button-row"><button class="secondary-btn" data-voice-page="Integrations">Change on Integrations</button></div>`;if(engine==='home-assistant')return `<dl class="facts"><dt>Engine</dt><dd>Home Assistant</dd></dl><p class="muted">The voice is chosen in your Home Assistant Assist pipeline.</p>`;return `<label class="field"><span>Voice</span><select id="tts-voice">${voiceOptions}</select></label><p class="muted">The selected voice stays loaded for low-latency streamed announcements. Changing voice restarts the speech service.</p>${saveButton('save-voice')}`}
async function audioPage(){const generation=state.renderGeneration,page=state.page;const [a,buttons,sounds,vp]=await Promise.all([api('/audio'),api('/buttons').catch(()=>({})),api('/sounds').catch(()=>null),api('/voice-pipeline').catch(()=>null)]),noiseSuppression=vp&&vp.listening&&typeof vp.listening.noise_suppression==='boolean'?vp.listening.noise_suppression:null,voices=a.tts_voices||[{id:'southern-female',name:'Southern English — female'},{id:'northern-male',name:'Northern English — male'}],voiceOptions=voices.map(v=>`<option value="${esc(v.id)}" ${v.id===a.tts_voice?'selected':''}>${esc(v.name)}</option>`).join(''),mixChoice=a.microphone_mix==='single'&&a.microphone_lane>=0?'lane:'+a.microphone_lane:(a.microphone_mix||'beamformer'),mixOptions=[['beamformer','Beamformer (follows the talker)'],['average','Average of the four microphones'],['single','Single microphone (automatic)'],...[0,1,2,3,4,5,6].map(n=>['lane:'+n,'Single: array microphone '+(n+1)])].map(([id,name])=>`<option value="${id}" ${id===mixChoice?'selected':''}>${name}</option>`).join('');if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Output',range('Master volume',a.volume,'volume')+replyVolumeControls(a)+duckPercentControls(a)+toggle('Startup sound',a.startup_sound,'startup-sound',true)+toggle('Volume leveling (experimental)',a.volume_leveling===true,'volume-leveling')+`<p class="muted">Evens out quiet and loud music like the stock Echo, lifting quiet passages at low and medium volume. Experimental: it can make loudness surge on some music. Music only; announcements and alarms are unaffected.</p>`+`<dl class="facts"><dt>Output</dt><dd class="${a.output_available?'connected':''}">${a.output_available?'Available':'Unavailable'}</dd><dt>Amplifier</dt><dd>${a.amplifier_on?'On':'Off'}</dd></dl><div class="button-row">${saveButton('save-output')}${action('Play test tone','test-tone')}</div>`)}${eqPanel(a)}${panel('Announcements',announcementVoice(a,voiceOptions))}${panel('Microphones',range('Microphone gain',a.microphone_gain,'mic-gain')+toggle('Microphone muted',a.microphone_muted,'mic-muted')+`<label class="field"><span>Microphone mixing</span><select id="mic-mix">${mixOptions}</select></label><p class="muted">How the four speech microphones are combined for voice and wake word. Beamformer follows the talker across fixed beams. Average is the mean of the four. Single uses one microphone: automatic picks the lowest selected array microphone, or choose one of the seven. Applies at once.</p>`+toggle('Acoustic echo cancellation',true,'aec',true)+`<p class="muted">Echo cancellation is reported by the future audio adapter and cannot yet be changed.</p>`+muteLampNote(a,buttons)+saveButton('save-microphones'))}${ownSoundsPanel(sounds)}${noiseSuppression===null?'':panel('Voice requests',toggle('Noise suppression (experimental)',noiseSuppression,'voice-ns')+`<p class="muted">Takes steady background noise, such as a fan or hum, out of the speech sent to the assistant (Home Assistant or the on-device assistant). The wake word hears the microphones as before. Saving restarts the voice assistant.</p>`+saveButton('save-voice-ns'))}${doaPanel()}</div>`;bindRange();bindOwnSounds(sounds);bindDirty(['#volume','#volume-leveling','#reply-volume','#reply-volume-custom','#duck-percent','#duck-percent-custom'],'#save-output');bindReplyVolume();bindDuck();bindEq();bindDirty(['#tts-voice'],'#save-voice');bindDirty(['#mic-gain','#mic-muted','#mic-mix'],'#save-microphones');$('#save-output').onclick=()=>mutate('/audio',Object.assign({volume:+$('#volume').value,volume_leveling:$('#volume-leveling').checked},replyVolumeBody(a),duckPercentBody(a)),'Output changes saved');if($('#save-voice'))$('#save-voice').onclick=()=>mutate('/audio',{tts_voice:$('#tts-voice').value},'Announcement voice changed');document.querySelectorAll('[data-voice-page]').forEach(b=>b.onclick=()=>showPage(b.dataset.voicePage));$('#save-microphones').onclick=()=>mutate('/audio',{microphone_gain:+$('#mic-gain').value,microphone_muted:$('#mic-muted').checked,...micMixPayload($('#mic-mix').value)},'Microphone changes saved');if(noiseSuppression!==null){bindDirty(['#voice-ns'],'#save-voice-ns');$('#save-voice-ns').onclick=()=>mutate('/voice-pipeline',{noise_suppression:$('#voice-ns').checked},'Noise suppression saved')}$('#test-tone').onclick=()=>post('/audio/test',{},'Test tone playing');startDoa(generation,page)}
/*
 * Owner sounds (#410): the owner's own listening chime, finished-listening
 * chime and timer ring. The device stores 48 kHz mono and its API takes WAV,
 * so the browser does the decoding: anything it can play (WAV, Opus, Ogg,
 * MP3...) is decoded, mixed to mono, resampled to 48 kHz and re-encoded as a
 * 16-bit WAV before upload. The device still validates what arrives.
 */
const OWN_SOUND_RATE=48000;
const OWN_SOUND_HINTS={wake:'Plays when the on-device assistant starts listening. Home Assistant voice stays silent, as before.',end:'Plays when the on-device assistant stops listening. There is no built-in sound, so nothing plays until you add one.',timer:'Plays while a timer or alarm rings, repeating until it is dismissed.'};
function soundPcmToWav(samples,rate=OWN_SOUND_RATE){const n=samples.length,bytes=new Uint8Array(44+n*2),view=new DataView(bytes.buffer);const text=(at,s)=>{for(let i=0;i<s.length;i++)bytes[at+i]=s.charCodeAt(i)};text(0,'RIFF');view.setUint32(4,36+n*2,true);text(8,'WAVE');text(12,'fmt ');view.setUint32(16,16,true);view.setUint16(20,1,true);view.setUint16(22,1,true);view.setUint32(24,rate,true);view.setUint32(28,rate*2,true);view.setUint16(32,2,true);view.setUint16(34,16,true);text(36,'data');view.setUint32(40,n*2,true);for(let i=0;i<n;i++){const v=Math.max(-1,Math.min(1,Number(samples[i])||0));view.setInt16(44+i*2,v<0?Math.round(v*32768):Math.round(v*32767),true)}return bytes}
async function soundFileToWav(file,maxMs){const Offline=window.OfflineAudioContext||window.webkitOfflineAudioContext;if(!Offline)throw new Error('This browser cannot convert sounds; upload a 16-bit WAV file instead');const data=await file.arrayBuffer();let decoded;try{decoded=await new Offline(1,1,OWN_SOUND_RATE).decodeAudioData(data)}catch(_){throw new Error('This file could not be read as audio')}if(!decoded||!decoded.length)throw new Error('This file holds no audio');const ms=decoded.duration*1000;if(ms>maxMs)throw new Error(`This sound is ${(ms/1000).toFixed(1)} s; this event allows at most ${(maxMs/1000).toFixed(1)} s`);const frames=Math.max(1,Math.min(Math.round(maxMs*OWN_SOUND_RATE/1000),Math.ceil(decoded.duration*OWN_SOUND_RATE))),mix=new Offline(1,frames,OWN_SOUND_RATE),source=mix.createBufferSource();source.buffer=decoded;source.connect(mix.destination);source.start(0);const rendered=await mix.startRendering();return new Blob([soundPcmToWav(rendered.getChannelData(0))],{type:'audio/wav'})}
function ownSoundsPanel(s){if(!s||!Array.isArray(s.sounds))return '';const rows=s.sounds.map(x=>{const id=esc(x.id),mine=x.selected==='custom',secs=v=>(Number(v||0)/1000).toFixed(1)+' s',builtin=x.default==='none'?'No sound':'Built-in sound',status=mine?`Your sound (${secs(x.duration_ms)})`:x.uploaded?`${builtin} · your sound (${secs(x.duration_ms)}) is kept`:builtin;return `<div class="own-sound" data-own-sound="${id}"><div class="status-line"><strong>${esc(x.name)}</strong><span class="muted" data-own-sound-status="${id}">${esc(status)}</span></div><p class="muted">${esc(OWN_SOUND_HINTS[x.id]||'')} At most ${secs(x.max_ms)}.</p><label class="field"><span>Sound file</span><input type="file" accept="audio/*,.wav,.opus,.ogg,.oga,.mp3" data-own-sound-file="${id}"></label><div class="button-row"><button class="secondary-btn" data-own-sound-listen="${id}" disabled>Listen here</button><button class="primary-btn" data-own-sound-upload="${id}" disabled>Upload</button>${x.uploaded?`<button class="secondary-btn" data-own-sound-preview="${id}">Play on device</button><button class="secondary-btn" data-own-sound-select="${id}" data-selected="${mine?'default':'custom'}">${mine?'Use built-in':'Use mine'}</button><button class="secondary-btn" data-own-sound-remove="${id}">Remove</button>`:''}</div></div>`}).join('');return panel('Your own sounds',`<p class="muted">Replace the listening chimes and the timer ring with your own sound. Choose a WAV, Opus, Ogg or MP3 file; it is converted to the device's format before upload. Nothing changes until you upload one.</p>${rows}`,'own-sounds-panel')}
function bindOwnSounds(s){if(!s||!Array.isArray(s.sounds))return;const limits={};s.sounds.forEach(x=>limits[x.id]=Number(x.max_ms)||1000);const picked=id=>{const input=$$('#content input[data-own-sound-file]').find(x=>x.dataset.ownSoundFile===id);return input&&input.files&&input.files[0]};const run=async(work,message)=>{if(state.busy)return;setBusy(true);try{await work();toast(message);await render()}catch(e){toast(e.message,true)}finally{setBusy(false)}};
 $$('#content input[data-own-sound-file]').forEach(x=>x.onchange=()=>{const id=x.dataset.ownSoundFile,has=!!(x.files&&x.files[0]);$$('#content [data-own-sound-upload],#content [data-own-sound-listen]').forEach(b=>{if(b.dataset.ownSoundUpload===id||b.dataset.ownSoundListen===id)b.disabled=!has})});
 $$('#content [data-own-sound-listen]').forEach(b=>b.onclick=e=>{e.preventDefault();const file=picked(b.dataset.ownSoundListen);if(!file)return;const url=URL.createObjectURL(file),player=new Audio(url);player.onended=()=>URL.revokeObjectURL(url);player.play().catch(()=>toast('This browser cannot play that file',true))});
 $$('#content [data-own-sound-upload]').forEach(b=>b.onclick=e=>{e.preventDefault();const id=b.dataset.ownSoundUpload,file=picked(id);if(!file)return;run(async()=>{const wav=await soundFileToWav(file,limits[id]);await api('/sounds/'+encodeURIComponent(id),{method:'PUT',body:wav,headers:{'Content-Type':'audio/wav'}})},'Sound uploaded and selected')});
 $$('#content [data-own-sound-preview]').forEach(b=>b.onclick=e=>{e.preventDefault();if(state.busy)return;setBusy(true);api('/sounds/'+encodeURIComponent(b.dataset.ownSoundPreview)+'/preview',{method:'POST'}).then(()=>toast('Playing on the device'),err=>toast(err.message,true)).finally(()=>setBusy(false))});
 $$('#content [data-own-sound-select]').forEach(b=>b.onclick=e=>{e.preventDefault();run(()=>api('/sounds/'+encodeURIComponent(b.dataset.ownSoundSelect)+'/select',{method:'POST',body:JSON.stringify({selected:b.dataset.selected})}),b.dataset.selected==='custom'?'Your sound is in use':'Built-in sound is in use')});
 $$('#content [data-own-sound-remove]').forEach(b=>b.onclick=e=>{e.preventDefault();if(!confirm('Remove your sound? The built-in sound will be used again.'))return;run(()=>api('/sounds/'+encodeURIComponent(b.dataset.ownSoundRemove),{method:'DELETE'}),'Your sound was removed')});
}
const BABY_START_LEAD=0.05,BABY_RESYNC_OFFSET=0.02,BABY_SCHEDULE_LEAD=0.75,BABY_RESUME_DEADLINE=800,BABY_RESUME_POLL=100,BABY_DRAIN_GRACE=120,BABY_DRAIN_POLL=25,BABY_DRAIN_LIMIT=5000,BABY_MAX_NODES=256;
/* iOS Safari opens its media session more reliably when the gesture starts a
   real media element as well as a Web Audio source. Keep this finite silent WAV
   alive only for the current stream; it carries no microphone data. */
const BABY_SILENCE_WAV='data:audio/wav;base64,UklGRiYAAABXQVZFZm10IBAAAAABAAEAgD4AAAB9AAACABAAZGF0YQIAAAAAAA==';
const babyStream={controller:null,context:null,gain:null,media:null,nextTime:0,generation:0,nodes:new Set(),diagnostics:{context:'idle',http:'—',received:0,frames:0,scheduled:0,playback:'idle',error:'none'}};
const babyDiagnosticFields=[['#baby-diag-context','context'],['#baby-diag-http','http'],['#baby-diag-received','received'],['#baby-diag-frames','frames'],['#baby-diag-scheduled','scheduled'],['#baby-diag-playback','playback'],['#baby-diag-error','error']];
function babyDiag(update={}){const d=Object.assign(babyStream.diagnostics,update),text=key=>key==='received'?d.received+' bytes':key==='frames'?d.frames+' frames':key==='scheduled'?d.scheduled.toFixed(3)+' s':String(d[key]);babyDiagnosticFields.forEach(([selector,key])=>{const el=$(selector);if(el)el.textContent=text(key)});return d}
function babyContextState(context){babyDiag({context:context&&context.state?context.state:'unavailable'})}
function babySilentUnlock(context,gain){const source=context.createBufferSource();source.buffer=context.createBuffer(1,1,context.sampleRate||16000);source.connect(gain);source.onended=()=>babyStream.nodes.delete(source);babyStream.nodes.add(source);source.start(0);return source}
function babyMediaUnlock(){const media=document.createElement('audio');if(!media||typeof media.play!=='function')return null;media.src=BABY_SILENCE_WAV;media.loop=true;media.autoplay=true;media.playsInline=true;media.muted=false;media.volume=0;media.setAttribute('aria-hidden','true');media.style.display='none';if(document.body)document.body.appendChild(media);const playing=media.play();if(playing&&typeof playing.catch==='function')playing.catch(()=>{});return media}
/* Safari can leave resume() pending indefinitely, so one attempt must never
   outlive the deadline: race each attempt against the remaining budget so the
   page always reaches the actionable blocked-playback error instead of sitting
   on "Connecting…" for good. */
function babyWithinDeadline(promise,ms){return new Promise(resolve=>{let settled=false;const finish=()=>{if(settled)return;settled=true;clearTimeout(timer);resolve()};const timer=setTimeout(finish,Math.max(0,ms));Promise.resolve(promise).then(finish,finish)})}
async function babyEnsureRunning(context,generation){const deadline=Date.now()+BABY_RESUME_DEADLINE;for(;;){if(generation!==babyStream.generation)return false;babyContextState(context);if(context.state==='running')return true;const budget=deadline-Date.now();if(budget<=0)return false;try{await babyWithinDeadline(context.resume(),budget)}catch(_){}if(generation!==babyStream.generation)return false;babyContextState(context);if(context.state==='running')return true;const wait=Math.min(BABY_RESUME_POLL,deadline-Date.now());if(wait<=0)return false;await new Promise(resolve=>setTimeout(resolve,wait))}}
/* Playback has run past the look-ahead window, so the sources still queued for the
   future are dropped and the cursor restarts where the buffer that is actually
   playing ends. Moving the timestamp alone would leave the dropped-for-latency
   sources queued on top of the audio that follows, and would leave the retained
   backlog unbounded. */
function babyResyncQueue(current){babyStream.nodes.forEach(node=>{if(node.babyStart===undefined||node.babyStart<=current)return;node.onended=null;try{node.stop()}catch(_){}babyStream.nodes.delete(node)})}
/* The look-ahead bound is a duration, so a stream fragmented into very small
   chunks could still create thousands of sources inside the window. Keep a hard
   ceiling on retained sources by skipping the oldest queued ones, so neither the
   node set nor the buffer count can grow with the fragment count. */
function babyEnforceNodeLimit(current){while(babyStream.nodes.size>=BABY_MAX_NODES){let oldest=null;babyStream.nodes.forEach(node=>{if(node.babyStart===undefined||node.babyStart<=current)return;if(!oldest||node.babyStart<oldest.babyStart)oldest=node});if(!oldest)break;oldest.onended=null;try{oldest.stop()}catch(_){}babyStream.nodes.delete(oldest)}}
function babyScheduleStart(context){const current=context.currentTime;if(babyStream.nextTime-current<=BABY_SCHEDULE_LEAD)return Math.max(babyStream.nextTime,current+BABY_RESYNC_OFFSET);let start=current+BABY_RESYNC_OFFSET;babyStream.nodes.forEach(node=>{if(node.babyStart!==undefined&&node.babyStart<=current&&node.babyEnd>start)start=node.babyEnd});babyResyncQueue(current);return start}
/* A coalesced chunk can carry far more audio than the look-ahead window, so each
   quantum waits for playback to catch up before it is queued instead of being
   pushed into the future. The wait is bounded by the excess itself, so a clock
   that does not advance (blocked or interrupted context) falls through to the
   resync/drop policy rather than hanging. */
async function babyPaceToHorizon(context,generation,start){
  if(context.state!=='running'||start-context.currentTime<=BABY_SCHEDULE_LEAD)return false;
  const deadline=Date.now()+(start-context.currentTime-BABY_SCHEDULE_LEAD)*1000;
  for(;;){
    if(generation!==babyStream.generation||context.state!=='running')return false;
    if(start-context.currentTime<=BABY_SCHEDULE_LEAD)return true;
    const remaining=deadline-Date.now();
    if(remaining<=0)return false;
    await new Promise(resolve=>setTimeout(resolve,Math.min(BABY_DRAIN_POLL,remaining)))
  }
}
/* The final chunk is scheduled slightly ahead of the clock, so a stream that ends
   cleanly still has audio queued: closing the graph immediately would discard it.
   Wait for the retained sources to end using their real scheduled end time (a
   coalesced chunk can hold far more than the look-ahead window), bounded by a hard
   safety limit so teardown can never hang. Manual stops and errors still release
   immediately. */
async function babyDrainScheduled(context,generation){babyDiag({playback:'draining'});let end=context.currentTime;babyStream.nodes.forEach(node=>{if(node.babyEnd!==undefined&&node.babyEnd>end)end=node.babyEnd});if(babyStream.nextTime>end)end=babyStream.nextTime;const deadline=Date.now()+Math.min(Math.max(0,(end-context.currentTime)*1000),BABY_DRAIN_LIMIT)+BABY_DRAIN_GRACE;while(generation===babyStream.generation&&babyStream.nodes.size&&Date.now()<deadline)await new Promise(resolve=>setTimeout(resolve,BABY_DRAIN_POLL))}
function stopBabyStream(reason='stopped'){const controller=babyStream.controller,context=babyStream.context,media=babyStream.media;babyStream.generation++;babyStream.controller=null;babyStream.context=null;babyStream.gain=null;babyStream.media=null;babyStream.nextTime=0;babyStream.nodes.clear();if(controller)controller.abort();if(media){media.pause();media.removeAttribute('src');media.load();if(media.parentNode)media.parentNode.removeChild(media)}if(context&&context.state!=='closed')context.close().catch(()=>{});const status=$('#baby-status');if(status)status.textContent='Stopped';babyDiag({playback:reason})}
function babyAudioContract(response,source,channel){const header=response.headers.get('X-LibreEcho-Audio')||'',fields=header.split(';'),format=fields[0]||'',value=key=>{const field=fields.find(x=>x.startsWith(key+'='));return field?field.slice(key.length+1):''},bits=format==='pcm_s24_3le'?24:format==='pcm_s16_le'?16:Number(source.bits)||16,validBits=Math.max(2,Math.min(bits,Number(value('valid-bits'))||Number(source.valid_bits)||bits)),channels=Math.max(1,Number(value('channels'))||Number(source.channels)||1),rate=Number(value('rate'))||Number(source.rate)||16000,selected=Number(value('selected-channel')),selectedChannel=Number.isFinite(selected)?selected:channels===1?0:channel;return{bits,validBits,channels,rate,channel:Math.max(0,Math.min(channels-1,selectedChannel))}}
async function nurseryPage(){const generation=state.renderGeneration,page=state.page;
  /* Sleep sounds ride along: a failed /audio read costs that panel only, never the monitor. */
  const [d,a]=await Promise.all([api('/baby-monitor'),api('/audio').catch(e=>({noise_error:e.message}))]);
  const sounds=a.noise_error?panel('Sleep sounds',`<p class="error-text">${esc(a.noise_error)}</p>`,'nursery-sounds'):noisePanel(a.noise||{});
  if(!d.sources.length){
    if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML='<div class="settings-grid">'+panel('Listen in',unsupported('No Echo microphone array is currently available.'))+
      panel('Privacy','<p class="muted">Audio is streamed directly from this browser and is not recorded by LibreEcho.</p>')+sounds+'</div>';
    if(!a.noise_error)bindNoise(a.noise||{});
    return;
  }
  const options=d.sources.map(x=>'<option value="'+esc(x.id)+'">'+esc(x.name)+' · card '+x.card+', device '+x.device+'</option>').join('');
  const first=d.sources[0];
  const microphoneOptions=source=> (source.microphones||[{channel:0,name:'Microphone 1'}])
    .map(x=>'<option value="'+x.channel+'">'+esc(x.name)+'</option>').join('');
  if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML='<div class="settings-grid">'+
    panel('Microphone source','<label class="field"><span>Capture endpoint</span><select id="baby-source">'+options+
      '</select></label><label class="field"><span>Microphone</span><select id="baby-channel">'+microphoneOptions(first)+
      '</select></label><p class="muted">The Echo array transports nine packed 24-bit lanes at 16 kHz. Hardware testing confirms that lanes 1–7 carry the seven microphones; lanes 8–9 are inactive or reserved.</p>'+
      '<div class="notice unsupported"><strong>Stock calibration</strong><span>'+(d.calibration&&d.calibration.complete?'Seven logical mic gains were found in '+esc(d.calibration.source)+'. Raw monitoring remains uncalibrated until the microphones’ logical geometry order is verified.':'No complete seven-entry miccal set is available; using the stock fallback value 16384 for metadata only.')+'</span></div>'+
      (d.simulated?'<div class="notice unsupported"><strong>Preview only</strong><span>The mock backend exposes a source list but cannot produce live microphone audio.</span></div>':''))+
    panel('Listen in',range('Browser playback volume',35,'baby-volume')+
      '<div class="status-line"><span class="status-dot" id="baby-dot"></span><span id="baby-status" aria-live="polite">Stopped</span></div>'+
      '<div class="button-row">'+action('Start listening','baby-start','primary-btn')+action('Stop','baby-stop')+'</div>'+
      '<details class="baby-diagnostics"><summary>Playback diagnostics</summary><dl class="facts">'+
      '<dt>Audio context</dt><dd id="baby-diag-context">idle</dd>'+
      '<dt>Stream</dt><dd id="baby-diag-http">—</dd>'+
      '<dt>Received</dt><dd id="baby-diag-received">0 bytes</dd>'+
      '<dt>Frames</dt><dd id="baby-diag-frames">0 frames</dd>'+
      '<dt>Scheduled</dt><dd id="baby-diag-scheduled">0.000 s</dd>'+
      '<dt>Playback</dt><dd id="baby-diag-playback">idle</dd>'+
      '<dt>Last error</dt><dd id="baby-diag-error">none</dd>'+
      '</dl><p class="muted">State and counters only; microphone samples are never displayed or logged.</p></details>'+
      '<p class="muted">Listening starts only when you press the button. Closing this page stops capture.</p>')+
    sounds+'</div>';
  bindRange();
  if(!a.noise_error)bindNoise(a.noise||{});
  const sourceSelect=$('#baby-source');
  const channelSelect=$('#baby-channel');
  const updateChannels=()=>{
    const source=d.sources.find(x=>x.id===sourceSelect.value)||first;
    channelSelect.innerHTML=microphoneOptions(source);
  };
  sourceSelect.onchange=updateChannels;
  $('#baby-volume').oninput=()=>{
    const value=Number($('#baby-volume').value)/100;
    $('#baby-volume').parentElement.querySelector('output').textContent=$('#baby-volume').value+'%';
    if(babyStream.gain)babyStream.gain.gain.value=value;
  };
  $('#baby-start').onclick=async()=>{
    stopBabyStream();
    if(d.simulated){toast('Live microphone streaming is unavailable in the mock backend',true);return}
    const source=d.sources.find(x=>x.id===sourceSelect.value)||first;
    const channel=Number(channelSelect.value)||0;
    const context=new(window.AudioContext||window.webkitAudioContext)();
    const controller=new AbortController();
    const generation=babyStream.generation;
    babyStream.context=context;
    babyStream.controller=controller;
    babyStream.nextTime=context.currentTime+BABY_START_LEAD;
    const gain=context.createGain();
    gain.gain.value=Number($('#baby-volume').value)/100;
    gain.connect(context.destination);
    babyStream.gain=gain;
    babyDiag({context:context.state||'unknown',http:'—',received:0,frames:0,scheduled:0,playback:'unlocking',error:'none'});
    $('#baby-status').textContent='Connecting…';
    $('#baby-dot').classList.add('ok');
    try{
      /* Safari only unlocks Web Audio output when a source is started inside the
         synchronous user gesture, so emit one silent frame before any await and
         wait for a running context only afterwards. */
      babyStream.media=babyMediaUnlock();
      babySilentUnlock(context,gain);
      context.onstatechange=()=>{
        if(generation!==babyStream.generation)return;
        babyContextState(context);
        if(context.state==='running'||context.state==='closed')return;
        Promise.resolve(context.resume()).then(()=>{if(generation===babyStream.generation)babyContextState(context)}).catch(()=>{});
      };
      const running=await babyEnsureRunning(context,generation);
      if(generation!==babyStream.generation)return;
      if(!running)throw new Error('Audio playback is blocked ('+(context.state||'unknown')+'); tap Start listening again');
      const response=await fetch('/api/v1/baby-monitor/stream?source='+encodeURIComponent(source.id)+'&channel='+channel,{
        headers:{Accept:'application/octet-stream',...(state.token?{Authorization:'Bearer '+state.token}:{})},
        signal:controller.signal
      });
      if(!response.ok){babyDiag({http:'HTTP '+response.status});throw new Error('Microphone stream failed ('+response.status+')')}
      if(generation!==babyStream.generation)return;
      babyDiag({http:'HTTP '+response.status});
      if(!response.body)throw new Error('Microphone stream returned no audio body');
      const contract=babyAudioContract(response,source,channel);
      const bytesPerSample=contract.bits===24?3:2;
      const frameBytes=contract.channels*bytesPerSample;
      const sampleScale=2**(contract.validBits-1);
      let received=0,decoded=0,scheduled=0;
      $('#baby-status').textContent='Listening';
      const reader=response.body.getReader();
      let carry=new Uint8Array(0);
      while(true){
        const chunk=await reader.read();
        if(generation!==babyStream.generation)return;
        if(chunk.done)break;
        received+=chunk.value.length;
        const bytes=new Uint8Array(carry.length+chunk.value.length);
        bytes.set(carry);
        bytes.set(chunk.value,carry.length);
        const frames=Math.floor(bytes.length/frameBytes);
        const used=frames*frameBytes;
        if(!frames){carry=bytes;babyDiag({received});continue}
        carry=bytes.slice(used);
        /* Fetch chunk boundaries are not the server's write boundaries, so one
           chunk can carry far more than the look-ahead window. Enforce the
           horizon for every quantum, not only the first one of a chunk: each
           quantum is paced to the clock and the excess falls through to the
           resync/drop policy, so neither the queued audio nor the retained node
           set grows with the chunk size. */
        const quantum=Math.max(1,Math.floor(contract.rate*BABY_SCHEDULE_LEAD));
        let start=babyStream.nextTime;
        for(let from=0;from<frames;from+=quantum){
          await babyPaceToHorizon(context,generation,start);
          if(generation!==babyStream.generation)return;
          start=babyScheduleStart(context);
          babyEnforceNodeLimit(context.currentTime);
          if(babyStream.nodes.size>=BABY_MAX_NODES)continue;
          const count=Math.min(quantum,frames-from);
          const audio=context.createBuffer(1,count,contract.rate);
          const samples=audio.getChannelData(0);
          for(let i=0;i<count;i++){
            const offset=(from+i)*frameBytes+contract.channel*bytesPerSample;
            let value;
            if(contract.bits===24){
              value=bytes[offset]|(bytes[offset+1]<<8)|(bytes[offset+2]<<16);
              if(value&0x800000)value|=-16777216;
              samples[i]=Math.max(-1,Math.min(1,value/sampleScale));
            }else{
              value=bytes[offset]|(bytes[offset+1]<<8);
              if(value&0x8000)value|=-65536;
              samples[i]=Math.max(-1,Math.min(1,value/sampleScale));
            }
          }
          const node=context.createBufferSource();
          node.buffer=audio;
          node.connect(gain);
          node.onended=()=>babyStream.nodes.delete(node);
          babyStream.nodes.add(node);
          node.babyStart=start;
          node.babyEnd=start+audio.duration;
          node.start(start);
          babyStream.nextTime=start+audio.duration;
          start=babyStream.nextTime;
          scheduled+=audio.duration;
        }
        decoded+=frames;
        babyDiag({received,frames:decoded,scheduled,playback:'playing'});
      }
      if(generation===babyStream.generation){
        await babyDrainScheduled(context,generation);
        if(generation===babyStream.generation)stopBabyStream('ended');
      }
    }catch(e){
      if(generation===babyStream.generation){
        if(e.name!=='AbortError'){console.error(e);toast(e.message,true);babyDiag({error:e.message})}
        stopBabyStream();
      }
    }
  };
  $('#baby-stop').onclick=()=>stopBabyStream();
}

/*
 * Simulation: render a phrase with the device's own TTS and play it into the
 * capture path, so wake, STT and the assistant see it exactly as if it had
 * been spoken in the room. The capture mux substitutes it for the microphones
 * without interrupting the stream, so nothing has to be restarted and the wake
 * daemon -- which connects to the mic stream once and never reconnects --
 * keeps running throughout.
 */
const SIM_PHRASES=[
 ['Weather now','Alexa, what is the weather?'],
 ['Weather forecast','Alexa, what is the forecast for tomorrow?'],
 ['Current time','Alexa, what time is it?'],
 ['Current date','Alexa, what is the date today?'],
 ['Set a timer','Alexa, set a timer for five minutes'],
 ['Cancel a timer','Alexa, cancel the timer'],
 ['Set an alarm','Alexa, set an alarm for seven in the morning'],
 ['Play music','Alexa, play some music'],
 ['Pause playback','Alexa, pause'],
 ['Set volume','Alexa, set the volume to four'],
 ['Factual question','Alexa, how tall is the Eiffel Tower?'],
 ['Stop','Alexa, stop'],
 ['No wake word','What time is it?'],
 ['Wake word only','Alexa'],
 ['False start','Alexa, uh, set a timer'],
 ['Self-correction','Alexa, set a five, no, ten minute timer'],
 /* Three ways to ask for one named station. The device matches a station by
    its configured word, so these vary where that word sits in the sentence:
    buried mid-phrase, alone, and trailing. Each cleans up after itself, so
    they are safe to run ahead of the ordered pair below. */
 ['Play a named station','Alexa, play classical radio',simRadioSay('classical')],
 ['Named station alone','Alexa, classical',simRadioSay('classical')],
 ['Play a named station, short','Alexa, play classical',simRadioSay('classical')],
 /* An ordered pair, and last on purpose: the first half leaves a station
    playing and the second half is the only thing that stops it. See the
    block below simRun for what the two halves actually measure. */
 ['Play the radio','Alexa, play the radio',simRadioStart],
 ['Stop the radio while it plays','Alexa, stop',simRadioStop]];
/*
 * The response-time goal: under one second from the end of the user's speech
 * to the first audio out of the speaker.
 *
 * The device does not report that quantity, and this page does not pretend it
 * does. What it records is derived from log lines, and api_log stamps
 * boot_seconds as whole seconds -- so every log-derived duration here lands on
 * a 1000 ms boundary and cannot resolve a sub-second target at all. On top of
 * that, "request to first audio" starts when the simulate request is accepted,
 * which means it also contains the phrase playing into the microphone in real
 * time; a person speaking in the room never pays that. It is an upper bound,
 * not the goal's number.
 *
 * processing_ms is different: agentd measures speech-to-text plus the model
 * itself and reports it in milliseconds. It is a genuine component of the
 * goal's interval and, at 2.8-3.1 s on this hardware, the dominant one. That
 * makes it the closest honest proxy, so it is shown and marked alongside.
 */
const SIM_RESPONSE_GOAL_MS=1000;
/* The prose form of the same number; ms() would render it as "1.00 s". */
const SIM_RESPONSE_GOAL_TEXT='1 s';
function simGoalClass(v){const n=Number(v);return Number.isFinite(n)?(n<SIM_RESPONSE_GOAL_MS?'connected':'error-text'):''}
const SIM_HISTORY_KEY='libreecho-simulation-history';
const SIM_DEVICE_KEY='libreecho-simulation-device-history';
const SIM_DEVICE_GENERATION_KEY='libreecho-simulation-device-history-generation';
const SIM_HISTORY_MAX=100;
let simDeviceTurns=[];
/*
 * Two sources, deliberately not merged.
 *
 * Runs this browser performed know the phrase and whether the wake word fired;
 * nothing on the device records either, so those rows stay in localStorage.
 * But localStorage is scoped per origin and this device takes a new DHCP lease
 * on most boots -- the Wi-Fi driver generates a fresh MAC each time -- so every
 * reboot moved the UI to a new origin and the panel came up empty. agentd keeps
 * the last 12 turns it measured itself for the current device generation.
 *
 * The two cannot be joined: a local row's timings are parsed from log lines
 * stamped in whole seconds, the device's are milliseconds off its own clock, so
 * the same turn appears with different numbers and there is no key to match on.
 * Rather than double-count it in the summary, local rows win when this origin
 * has any and the device's are the fallback that makes a fresh origin useful.
 */
function simLocalHistory(){
 try{const raw=localStorage.getItem(SIM_HISTORY_KEY);const v=raw?JSON.parse(raw):[];
     return Array.isArray(v)?v:[]}catch(_){return []}}
function simLocalSave(list){
 try{localStorage.setItem(SIM_HISTORY_KEY,JSON.stringify(list.slice(0,SIM_HISTORY_MAX)))}catch(_){/* private mode, quota */}}
function simHistory(){const local=simLocalHistory();return local.length?local:simDeviceTurns}
function simShowingDevice(){return !simLocalHistory().length&&simDeviceTurns.length>0}
/*
 * A device turn carries timings only. The field names have to be the ones
 * simParseLogs produces or every column renders blank and simStat finds nothing
 * to summarise; the columns the device cannot fill are left undefined, which ms
 * and simRow render as an em dash.
 */
function simDeviceRow(t){
 if(!Number.isFinite(Number(t.first_pcm_ms))||Number(t.first_pcm_ms)<=0)return null;
 return {at:t.at_ms,source:'device',follow_up:!!t.follow_up,
  audio_ms:t.stt_audio_ms,processing_ms:t.stt_processing_ms,
  queue_to_first_audio_ms:t.first_pcm_ms};}
async function simHistoryLoad(){
 try{
  const h=await api('/assistant/latency');
  const turns=Array.isArray(h&&h.turns)?h.turns:[];
  const generation=Number(h&&h.history_generation);
  const previousGeneration=Number(localStorage.getItem(SIM_DEVICE_GENERATION_KEY)||0);
  const remotelyCleared=Number.isFinite(generation)&&generation>0&&previousGeneration>0&&generation!==previousGeneration;
  simDeviceTurns=turns.map(simDeviceRow).filter(Boolean);
  if(Number.isFinite(generation)&&generation>0){try{localStorage.setItem(SIM_DEVICE_GENERATION_KEY,String(generation))}catch(_){/* private mode, quota */}}
  if(remotelyCleared){try{localStorage.removeItem(SIM_DEVICE_KEY)}catch(_){/* private mode, quota */}}
  else if(simDeviceTurns.length){try{localStorage.setItem(SIM_DEVICE_KEY,JSON.stringify(simDeviceTurns))}catch(_){/* private mode, quota */}}
  else {try{const raw=localStorage.getItem(SIM_DEVICE_KEY);const v=raw?JSON.parse(raw):[];if(Array.isArray(v))simDeviceTurns=v}catch(_){} }
 }catch(_){
  /* Unreachable, or an image whose agentd predates /assistant/history: show the
     last copy fetched rather than nothing. */
  try{const raw=localStorage.getItem(SIM_DEVICE_KEY);const v=raw?JSON.parse(raw):[];
      if(Array.isArray(v))simDeviceTurns=v}catch(_){}
 }
 return simHistory();}
async function simHistoryClear(){
 await api('/assistant/history/clear',{method:'POST',body:'{}'});
 simDeviceTurns=[];
 try{localStorage.removeItem(SIM_HISTORY_KEY);localStorage.removeItem(SIM_DEVICE_KEY);localStorage.removeItem('libreecho-simulation-device-history-cleared-at')}catch(_){} }
function ms(v){return (v===null||v===undefined)?'—':(v>=1000?(v/1000).toFixed(2)+' s':Math.round(v)+' ms')}
/*
 * Pull the turn's real timings out of the device log rather than inferring
 * them from poll intervals. agentd reports audio_ms, processing_ms and
 * total_ms for the turn, and ttsd marks when the first PCM chunk reaches the
 * bus -- which is the moment a person actually hears an answer. Correlated by
 * boot_seconds, taking only lines newer than the mark taken before the run.
 */
function simParseLogs(entries,since){
 const out={};
 /*
  * Every marker below must come from the turn being measured, so nothing is
  * read until this turn's queue line has gone by. boot_seconds is stamped in
  * whole seconds, so `since` alone does not separate turns: when the previous
  * reply was still being spoken in the same second the request went out, its
  * "streaming first PCM chunk" line passed the filter and was paired with this
  * turn's queue line, reporting first audio several seconds before the request
  * that supposedly caused it. Anchoring on the queue line is the best split
  * available at this resolution; a turn whose queue line never arrives reports
  * nothing rather than a number attributed to the wrong turn.
  */
 let started=false;
 for(const e of entries){
  if(e.boot_seconds<since)continue;
  const m=e.message||'';
  let g;
  if(/Simulated audio queued/.test(m)&&out.queued_at===undefined){
   out.queued_at=e.boot_seconds;started=true;continue;
  }
  if(!started)continue;
  if((g=m.match(/audio_ms=(\d+)\s+processing_ms=(\d+)\s+total_ms=(\d+)/))){
   out.audio_ms=+g[1]; out.processing_ms=+g[2]; out.total_ms=+g[3];
   out.transcript_at=e.boot_seconds;
   const chars=m.match(/text_chars=(\d+)/); if(chars)out.text_chars=+chars[1];
  }
  if(/speak requested/.test(m)&&out.speak_at===undefined)out.speak_at=e.boot_seconds;
  if(/streaming first PCM chunk/.test(m)&&out.first_audio_at===undefined)out.first_audio_at=e.boot_seconds;
 }
 /* Time does not run backwards. A negative span means the markers were not
    both from this turn after all, so drop it rather than render it. */
 const span=(a,b)=>(a===undefined||b===undefined||b<a)?undefined:(b-a)*1000;
 out.queue_to_transcript_ms=span(out.queued_at,out.transcript_at);
 out.transcript_to_audio_ms=span(out.transcript_at,out.first_audio_at);
 out.queue_to_first_audio_ms=span(out.queued_at,out.first_audio_at);
 return out;
}
function simRow(r){
 const cap=r.audio_ms&&r.max_utterance_ms&&r.audio_ms>=r.max_utterance_ms-100;
 /* A device row records no phrase and no wake result. Those columns say so
    rather than reading as an empty phrase that failed to wake the device. */
 const text=r.text||(r.source==='device'?(r.follow_up?'spoken turn (follow-up)':'spoken turn'):'');
 return `<tr><td>${esc(new Date(r.at).toLocaleTimeString())}</td>`+
  `<td class="${r.wake===true?'connected':''}">${r.wake===undefined||r.wake===null?'—':(r.wake?'yes':'no')}</td>`+
  `<td>${esc(text.length>34?text.slice(0,34)+'…':text)}`+
   /* The radio pair is the only row kind with a verdict the columns cannot
      hold, so it is written under the phrase rather than given a column that
      is empty on every other row. */
   (r.radio_status?`<small class="${r.voice_stopped===false?'error-text':''}">${esc(r.radio_status)}${r.radio_stop_ms!=null?' in '+ms(r.radio_stop_ms):''}</small>`:'')+`</td>`+
  `<td>${ms(r.wake_latency_ms)}</td>`+
  `<td class="${cap?'error-text':''}">${ms(r.audio_ms)}${cap?' (cap)':''}</td>`+
  `<td class="${simGoalClass(r.processing_ms)}">${ms(r.processing_ms)}</td>`+
  `<td class="${simGoalClass(r.queue_to_first_audio_ms)}">${ms(r.queue_to_first_audio_ms)}</td></tr>`;
}
/* Best and median rather than a mean: one run that hit the utterance cap or
   lost the network would drag an average somewhere no run actually was. */
function simStat(list,key){
 const v=list.map(r=>Number(r[key])).filter(n=>Number.isFinite(n)).sort((a,b)=>a-b);
 if(!v.length)return null;
 const mid=v.length>>1;
 return {best:v[0],median:v.length%2?v[mid]:Math.round((v[mid-1]+v[mid])/2),count:v.length};}
function simStatRow(label,stat){
 if(!stat)return '';
 return `<dt>${esc(label)}</dt><dd>best <span class="${simGoalClass(stat.best)}">${ms(stat.best)}</span>`+
  ` · median <span class="${simGoalClass(stat.median)}">${ms(stat.median)}</span>`+
  ` <small>over ${stat.count} run${stat.count===1?'':'s'}</small></dd>`;}
function simSummaryHtml(h){
 const rows=simStatRow('STT + model',simStat(h,'processing_ms'))+
   simStatRow('Request → first audio',simStat(h,'queue_to_first_audio_ms'));
 if(!rows)return '';
 return `<dl class="facts sim-summary">${rows}</dl>`+
  `<p class="muted">Measured against the goal of under ${SIM_RESPONSE_GOAL_TEXT}. The largest cost today is speech-to-text plus the model.</p>`;}
function simRender(){
 const h=simHistory();
 const el=$('#sim-history'); if(!el)return;
 if(!h.length){el.innerHTML='<p class="muted">No runs yet.</p>';return}
 const note=simShowingDevice()
  ? '<p class="muted">Showing the last '+h.length+(h.length===1?' turn':' turns')+' the device measured itself for this device generation. It does not record the phrase or the wake result &mdash; run a simulation to fill those columns.</p>'
  : '';
 el.innerHTML=note+simSummaryHtml(h)+'<div class="table-scroll"><table class="sim-table"><thead><tr>'+
  '<th>time</th><th>wake</th><th>phrase</th><th>wake latency</th>'+
  '<th>turn audio</th><th>stt + model</th><th>request → first audio</th></tr></thead><tbody>'+
  h.map(simRow).join('')+'</tbody></table></div>';
 /* The device keeps its own, shorter ring, so the ceiling shown has to follow
    whichever source is on screen. */
 const c=$('#sim-count-runs');
 if(c)c.textContent=simShowingDevice()?h.length+' from the device':h.length+' of '+SIM_HISTORY_MAX;
}
/*
 * One simulated utterance, start to finish. Shared by the single-phrase button
 * and the run-all sweep so both record exactly the same fields -- a history
 * where some rows were measured differently is worse than no history.
 *
 * onSent fires the instant the device accepted the phrase. A caller that wants
 * to time the device's reaction to the utterance needs that anchor: simRun's
 * own t0 is one request earlier, and everything after it is inside this
 * function's poll loop.
 */
async function simRun(phrase,cap,onStatus,onSent){
 const pre=await api('/logs').catch(()=>({entries:[]}));
 const mark=(pre.entries||[]).reduce((m,e)=>Math.max(m,e.boot_seconds||0),0);
 const before=(await api('/wake-word').catch(()=>({}))).detected_count??0;
 const t0=performance.now();
 await api('/audio/simulate',{method:'POST',body:JSON.stringify({text:phrase})});
 if(onSent)onSent();
 let wake=false,wakeLatency=null;
 for(let i=0;i<40&&!wake;i++){
  await new Promise(r=>setTimeout(r,250));
  const st=await api('/wake-word').catch(()=>null);
  if(st&&(st.detected_count??before)>before){wake=true;wakeLatency=performance.now()-t0}
 }
 if(onStatus)onStatus(wake?'Wake detected, waiting for the answer…':'No wake yet…');
 await new Promise(r=>setTimeout(r,7000));
 const post=await api('/logs').catch(()=>({entries:[]}));
 const entry={at:new Date().toISOString(),text:phrase,wake,
   wake_latency_ms:wakeLatency?Math.round(wakeLatency):null,
   max_utterance_ms:cap,...simParseLogs(post.entries||[],mark)};
 simLocalSave([entry,...simLocalHistory()]);
 simRender();
 return entry;
}
/*
 * Internet radio, as an ordered pair.
 *
 * "Play the radio" and the "Alexa, stop" that follows it are one test in two
 * halves and only mean anything run in that order: the first leaves a station
 * playing, the second says stop into that music and checks that the music
 * actually stopped. Having sent the phrase proves nothing on its own -- the
 * failure worth catching is a turn that is woken, transcribed and answered
 * while the stream carries straight on -- so the verdict comes from radiod's
 * own playing flag over the API, not from a log line.
 *
 * agentd has no radio path: nothing in it refers to radio at all, and it ships
 * inside a squashfs payload that OTA cannot replace, so a spoken "play the
 * radio" cannot reach radiod on this image. The first half therefore speaks
 * the phrase, looks to see whether that started anything, falls back to the
 * API when it did not, and records which of the two actually did it. Read the
 * pair as a measurement of the stop path over music, not as evidence that
 * voice can start playback.
 */
const SIM_RADIO_POLL_MS=250;
/* 40 ticks is 10 s, the same window simRun already watches for a wake. */
const SIM_RADIO_TICKS=40;
/*
 * Two independent witnesses that the stream really stopped: radiod's playing
 * flag, and the amplifier, which powers up only when PCM is actually flowing.
 * They are allowed to disagree, and it is worth knowing when they do -- the
 * amplifier also stays up while the device speaks its own reply, so it lags
 * the stream rather than contradicting it. Both are recorded; only the playing
 * flag decides the verdict.
 */
async function simRadioWitness(){
 const [r,a]=await Promise.all([api('/integrations/radio').catch(()=>null),
                               api('/audio').catch(()=>null)]);
 return {playing:r?r.playing===true:null,supported:r?r.playback_supported!==false:null,
         url:r?(r.playing_url||''):'',amplifier_on:a?a.amplifier_on===true:null};}
/* Bounded by tick count rather than by a deadline, so the loop still ends on a
   device that never changes its mind. */
async function simRadioAwait(want,ticks){
 let w=await simRadioWitness();
 for(let i=0;i<ticks&&!want(w);i++){
  await new Promise(r=>setTimeout(r,SIM_RADIO_POLL_MS));
  w=await simRadioWitness();}
 return w;}
/* The default station is the first enabled one in the device's own list --
   the one the shortest "play <word>" would reach for. */
function simRadioDefault(r){
 const s=Array.isArray(r&&r.stations)?r.stations:[];
 return s.find(x=>x.enabled!==false)||null;}
/* simRun has already stored the row by the time the radio verdict is known, so
   the stored copy is rewritten in place rather than appended a second time. */
function simHistoryAmend(entry){
 const h=simLocalHistory();
 if(h.length&&h[0].at===entry.at)h[0]=entry;
 simLocalSave(h); simRender();}
/*
 * Unconditional, pass or fail: a stop against a stream that already stopped is
 * harmless, and skipping it on the strength of the last poll would leave the
 * radio playing whenever that poll was wrong. Every later phrase in the sweep
 * would then be measured over music.
 */
async function simRadioCleanup(){
 await api('/integrations/radio/stop',{method:'POST',body:'{}'}).catch(()=>null);
 return simRadioAwait(w=>w.playing!==true,8);}
/*
 * "Play <station>" by name. Unlike simRadioStart this never falls back to the
 * API: the question is whether speech alone reaches the player, and a fallback
 * would record the same "playing" for a device that ignored the phrase
 * entirely. It also checks which stream came up -- "play classical" that
 * starts FIP is a failure, and matching on playing alone would call it a pass.
 */
function simRadioSay(word){
 return async function(phrase,cap,onStatus){
  const r=await api('/integrations/radio').catch(()=>null);
  const stations=Array.isArray(r&&r.stations)?r.stations:[];
  const station=stations.find(x=>String(x.word||'').toLowerCase()===word)||null;
  const before=await simRadioWitness();
  const entry=await simRun(phrase,cap,onStatus);
  entry.radio_station=word; entry.radio_started_by=null; entry.radio_playing=false;
  if(!r||r.playback_supported===false||!station){
   entry.radio_status=!r?'radio unavailable':r.playback_supported===false?
     'no stream player on this image':'no \u201c'+word+'\u201d station configured';
   simHistoryAmend(entry); return entry;}
  if(before.playing===true){
   /* Something was already streaming, so nothing this turn does can be told
      apart from it. Say so rather than crediting the phrase. */
   entry.radio_status='inconclusive \u2014 a stream was already playing';
   const left=await simRadioCleanup();
   state.simRadio={playing:left.playing===true};
   simHistoryAmend(entry); return entry;}
  const w=await simRadioAwait(x=>x.playing===true,SIM_RADIO_TICKS);
  entry.radio_playing=w.playing===true; entry.radio_url=w.url; entry.amplifier_on=w.amplifier_on;
  if(!entry.radio_playing)entry.radio_status='did not start';
  else{entry.radio_started_by='voice';
       entry.radio_status=station.url&&w.url&&w.url!==station.url?
         'started, but not \u201c'+word+'\u201d':'playing (voice)';}
  /* Left playing, it would put music under every later phrase in the sweep. */
  const after=await simRadioCleanup();
  entry.radio_playing_after=after.playing;
  state.simRadio={playing:after.playing===true};
  simHistoryAmend(entry); return entry;};}
async function simRadioStart(phrase,cap,onStatus){
 const r=await api('/integrations/radio').catch(()=>null);
 const station=simRadioDefault(r);
 /* Whether a stream was already running before the phrase. Without this, a
    radio someone had left on would be recorded as one the turn started, which
    is the one result here worth being careful not to invent. */
 const already=!!(r&&r.playing);
 const entry=await simRun(phrase,cap,onStatus);
 entry.radio_station=station?station.word:null;
 entry.radio_started_by=null; entry.radio_playing=false;
 if(!r||r.playback_supported===false||!station){
  entry.radio_status=!r?'radio unavailable':r.playback_supported===false?
    'no stream player on this image':'no station configured';
  state.simRadio={playing:false};
  simHistoryAmend(entry); return entry;}
 let w=await simRadioWitness();
 if(w.playing)entry.radio_started_by=already?'already playing':'voice';
 else{
  if(onStatus)onStatus('The turn started nothing; starting “'+station.word+'” over the API…');
  try{ await api('/integrations/radio/play',{method:'POST',body:JSON.stringify({word:station.word})});
       entry.radio_started_by='api'; }
  catch(e){ entry.radio_status='could not start: '+e.message;
            state.simRadio={playing:false};
            simHistoryAmend(entry); return entry; }
  w=await simRadioAwait(x=>x.playing===true,SIM_RADIO_TICKS);}
 entry.radio_playing=w.playing===true;
 entry.radio_url=w.url; entry.amplifier_on=w.amplifier_on;
 entry.radio_status=entry.radio_playing?'playing ('+entry.radio_started_by+')':'did not start';
 state.simRadio={playing:entry.radio_playing,station:station.word};
 simHistoryAmend(entry); return entry;}
/*
 * "Alexa, stop" spoken into a playing stream. The clock starts when the device
 * accepts the phrase, so the recorded duration also covers the phrase playing
 * into the microphone in real time, the wake, the transcript and the model --
 * the same upper-bound caveat as request → first audio. It is polled at
 * SIM_RADIO_POLL_MS, so it is no finer than a quarter second either; unlike
 * the log-derived rows it is at least not quantised to whole seconds.
 *
 * It measures a coincidence, not a cause: a stream that died of its own accord
 * during the turn would read the same way. What it can do reliably is fail --
 * a stream still playing at the end of the turn did not stop.
 */
async function simRadioStop(phrase,cap,onStatus){
 const before=await simRadioWitness();
 let entry=null,t0=null,stoppedAt=null,ampAt=null,watching=true;
 if(before.playing!==true){
  /* Nothing was playing, so nothing here would be barge-in. Say that, rather
     than speaking into silence and recording it as a pass. */
  entry=await simRun(phrase,cap,onStatus);
  entry.radio_status='skipped — no stream was playing';
  entry.voice_stopped=null; entry.radio_stop_ms=null; entry.amplifier_off_ms=null;
  state.simRadio={playing:false};
  simHistoryAmend(entry); return entry;}
 try{
  const turn=simRun(phrase,cap,onStatus,()=>{t0=performance.now()});
  /* Watched while the turn is still in flight. Waiting for simRun to return
     would put its whole answer window between the stop and the measurement. */
  const watch=(async()=>{
   for(let i=0;i<SIM_RADIO_TICKS&&watching&&(stoppedAt===null||ampAt===null);i++){
    await new Promise(r=>setTimeout(r,SIM_RADIO_POLL_MS));
    if(t0===null)continue;   /* the phrase has not been accepted yet */
    const w=await simRadioWitness();
    if(stoppedAt===null&&w.playing===false)stoppedAt=performance.now();
    if(ampAt===null&&w.amplifier_on===false)ampAt=performance.now();}})();
  entry=await turn; await watch;
  entry.voice_stopped=stoppedAt!==null;
  entry.radio_stop_ms=stoppedAt!==null&&t0!==null?Math.round(stoppedAt-t0):null;
  entry.amplifier_off_ms=ampAt!==null&&t0!==null?Math.round(ampAt-t0):null;
  entry.radio_status=entry.voice_stopped?'stopped by voice':'still playing after the turn';
 }finally{
  /* A turn that threw leaves the watcher polling; stop it before the
     cleanup rather than letting it outlive the run. */
  watching=false;
  const after=await simRadioCleanup();
  if(entry){
   entry.radio_stopped_by=entry.voice_stopped?'voice':after.playing!==true?'API cleanup':'not stopped';
   entry.radio_playing_after=after.playing;
   simHistoryAmend(entry);}
  state.simRadio={playing:after.playing===true};}
 return entry;}
function simRadioTimingHtml(e){
 if(!e||e.radio_status===undefined)return '';
 const good=e.voice_stopped===true||e.radio_playing===true;
 return '<dt>Radio</dt><dd class="'+(e.voice_stopped===null?'':good?'connected':'error-text')+'">'+esc(e.radio_status)+'</dd>'+
  (e.radio_station?'<dt>Station</dt><dd>'+esc(e.radio_station)+'</dd>':'')+
  (e.radio_started_by?'<dt>Started by</dt><dd class="'+(e.radio_started_by==='voice'?'connected':'')+'">'+esc(e.radio_started_by)+'</dd>':'')+
  (e.radio_stopped_by?'<dt>Stopped by</dt><dd class="'+(e.voice_stopped?'connected':'error-text')+'">'+esc(e.radio_stopped_by)+'</dd>':'')+
  (e.radio_stop_ms!==undefined?'<dt>Stop → playback ceased</dt><dd>'+ms(e.radio_stop_ms)+'</dd>':'')+
  (e.amplifier_off_ms!==undefined?'<dt>Stop → amplifier off</dt><dd>'+ms(e.amplifier_off_ms)+'</dd>':'');}
function simTimingHtml(entry,cap){
 const capped=entry.audio_ms&&cap&&entry.audio_ms>=cap-100;
 return '<dt>Wake</dt><dd class="'+(entry.wake?'connected':'')+'">'+(entry.wake?'detected':'not detected')+'</dd>'+
  '<dt>Wake latency</dt><dd>'+ms(entry.wake_latency_ms)+'</dd>'+
  '<dt>Turn audio</dt><dd class="'+(capped?'error-text':'')+'">'+ms(entry.audio_ms)+
    (capped?' — hit the utterance cap, endpointing did not fire':'')+'</dd>'+
  '<dt>STT + model</dt><dd class="'+simGoalClass(entry.processing_ms)+'">'+ms(entry.processing_ms)+'</dd>'+
  '<dt>Request → transcript</dt><dd>'+ms(entry.queue_to_transcript_ms)+'</dd>'+
  '<dt>Transcript → first audio</dt><dd>'+ms(entry.transcript_to_audio_ms)+'</dd>'+
  '<dt>Request → first audio</dt><dd class="'+simGoalClass(entry.queue_to_first_audio_ms)+'">'+ms(entry.queue_to_first_audio_ms)+'</dd>'+
  simRadioTimingHtml(entry);
}
/*
 * The hardware specification, collapsed. This is the map that the wake and
 * button work was done against, and every row of it was read off the running
 * device rather than inferred from the device tree -- where the two disagree,
 * the device wins. It lives on this page because Simulation is where someone
 * goes when the pipeline misbehaves, and the first question is always which
 * pin or codec is involved.
 *
 * Deliberately static. Reading it live would mean shipping an endpoint that
 * dumps gpio, i2c and USB descriptor state, and the USB gadget serial is the
 * device's real IDME serial -- see the note in the USB table.
 */
/* mono=true only where the first column is an identifier (GPIO number, I2C
   address, PCM node); prose like "Volume Down" reads badly in monospace. */
function specTable(head,rows,mono){return `<div class="table-scroll"><table class="sim-table spec-table${mono?' spec-mono':''}"><thead><tr>${head.map(h=>`<th>${esc(h)}</th>`).join('')}</tr></thead><tbody>${rows.map(r=>`<tr>${r.map(c=>`<td>${esc(c)}</td>`).join('')}</tr>`).join('')}</tbody></table></div>`}
const SPEC_GPIO=[
 ['392','35','KPROW2','aic3101_enable','out hi — mic-array codec enable'],
 ['393','36','KPCOL0','Action Key','in, IRQ, active-low'],
 ['394','37','KPCOL1','Volume Down','in, IRQ, active-low'],
 ['400','43','EINT11','spi0.0','out hi — audio FPGA'],
 ['407','50','EINT18','Volume Up','in, IRQ, active-low'],
 ['408','51','EINT19','tlv320aic32x4 rstn','out hi — speaker codec reset'],
 ['444','87','MSDC2_DAT0','amz_privacy','out, active-low — mute lamp + privacy cut'],
 ['445','88','MSDC2_DAT1','amz-bright-state','out, active-low — inverse of privacy'],
 ['390','33','KPROW0','— unclaimed','floats; fires spurious presses'],
 ['391','34','KPROW1','— unclaimed','floats; fires spurious presses']];
const SPEC_I2C=[
 ['0-0018…1b','tlv320aic3101 ×4','bound','mic-array codecs'],
 ['0-0029','tsl2584tsv','—','ambient light'],
 ['0-002c','lp855x-led','—','backlight controller'],
 ['0-0039','tsl2540','bound','ambient light'],
 ['0-003f','is31fl3236','is31fl32xx','light ring, 12 RGB, all 36 channels used'],
 ['0-0032','lp55231','absent','probe returns ENXIO — not populated'],
 ['1-0060','sym827-regulator','—','regulator'],
 ['2-0018','tlv320aic32x4','bound','speaker codec']];
const SPEC_BUTTONS=[
 ['Mute','PMIC, mt6323keys','113 KEY_MUTE','toggles the privacy latch; lamp on GPIO 444'],
 ['Action','KPCOL0, gpio-keys','138 KEY_HELP','input only — there is no lamp on this button'],
 ['Volume Up','pin 50, gpio-keys','115 KEY_VOLUMEUP',''],
 ['Volume Down','pin 37, gpio-keys','114 KEY_VOLUMEDOWN','']];
const SPEC_USB=[
 ['Controller','musb-mtk @ 11200000.usb','UDC musb-hdrc.1.auto, high-speed'],
 ['Role switch','11200000.usb-role-switch','device by default; host needs the vendor session-edge restart'],
 ['Gadget','configfs usb_gadget/libreecho','function ffs.adb, FunctionFS at /dev/usb-ffs/adb'],
 ['VID:PID','18d1:d001','Google / Nexus-4 fastboot ID'],
 ['Strings','LibreEcho / MT8163-ARM32-ADB','the serial string is the real IDME serial — a leak vector if USB descriptors are ever captured'],
 ['VBUS','none','the port never sources power, so a drive must be self-powered'],
 ['Exclusivity','one port, one use','a drive takes the gadget at t+60 s; ADB and storage cannot coexist']];
const SPEC_AUDIO=[
 ['pcm23p / pcm25p','playback',''],
 ['pcm24c','capture','9 ch, 24-bit, 16 kHz — ch0–6 live, ch7/8 silent'],
 ['Bus format','mono S16LE 48 kHz','/run/libreecho-audio/{system,media}.pcm'],
 ['Other','auxadc, thermal, storage','16 ADC channels, 4 thermal zones, eMMC mmcblk0 ≈3.8 GB'],
 ['wlan0','MAC','randomised on every boot']];
function specSection(){return collapsiblePanel('Hardware specification',
  `<p class="muted">Read off the running device, not taken from the device tree. GPIO numbering starts at 357, so <strong>DTS pin = GPIO &minus; 357</strong>.</p>`+
  `<h4>GPIO</h4>`+specTable(['GPIO','Pin','SoC name','Claimed by','State'],SPEC_GPIO,1)+
  `<p class="muted">The buttons are discrete GPIOs, not a scan matrix — the vendor <code>keypad@10010000</code> node is inherited SoC boilerplate with no driver behind it, and its matrix index does not give you the pin. Identify a pin by counting presses over a window, never from one event: KPCOL0 reported 18 times across deliberate presses while KPROW0 and KPROW1 each fired once at boot and never again. Those two float, and trusting a single boot fire wired the wrong pin twice.</p>`+
  `<h4>Buttons</h4>`+specTable(['Button','Source','Keycode','Notes'],SPEC_BUTTONS)+
  `<h4>I²C</h4>`+specTable(['Address','Device','Driver','Role'],SPEC_I2C,1)+
  `<h4>USB and ADB</h4>`+specTable(['Item','Value','Notes'],SPEC_USB)+
  `<h4>Audio</h4>`+specTable(['Interface','Role','Notes'],SPEC_AUDIO,1),
  'sim-spec')}

async function simulationPage(){const generation=state.renderGeneration,page=state.page;
 await simHistoryLoad();   /* device-side history for the current generation */
 const w=await api('/wake-word').catch(()=>({}));
 const vp=await api('/voice-pipeline').catch(()=>({}));
 const cap=vp?.listening?.max_utterance_ms;
 if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Speak a phrase',
   `<label class="field"><span>Phrase</span><select id="sim-preset">`+
   SIM_PHRASES.map(([l],i)=>`<option value="${i}">${esc(l)}</option>`).join('')+
   `<option value="custom">Custom…</option></select></label>`+
   field('Text','Alexa, what time is it?','sim-text')+
   `<p class="muted">Rendered by the device's own text-to-speech and played into the microphone path. Nothing is recorded and nothing leaves the device.</p>`+
   `<p class="muted">The last two presets are one test in two halves and are meant to run in that order: the first leaves a station playing, the second says stop into that music and checks with radiod that playback really ceased. The radio is stopped again afterwards either way.</p>`+
   `<div class="button-row">${action('Speak into the microphone','sim-send','primary-btn')}${action('Run all '+SIM_PHRASES.length+' phrases','sim-run-all')}<button class="secondary-btn" id="sim-stop-all" hidden>Stop</button></div>`+
   `<dl class="facts"><dt>Wake word</dt><dd>${esc(w.wake_word||'—')}</dd><dt>Sensitivity</dt><dd>${w.sensitivity??'—'}</dd><dt>Utterance cap</dt><dd>${ms(cap)}</dd></dl>`)}
   ${panel('Last run',`<p class="muted sim-goal">Goal: under ${SIM_RESPONSE_GOAL_TEXT} from the end of speech to the first audio out of the speaker.</p><dl class="facts" id="sim-timing"><dt>Status</dt><dd>Nothing sent yet</dd></dl><p class="muted">The device does not report end-of-speech to first audio, so it is not shown. The log-derived rows here are stamped in whole seconds, and <em>request → first audio</em> also covers the phrase playing into the microphone in real time, which a person speaking in the room would not pay — read it as an upper bound. <em>STT + model</em> is measured by agentd in milliseconds and is the closest honest proxy, and the dominant cost.</p>`)}
   </div>
   ${panel('History',`<div class="button-row"><span class="muted" id="sim-count-runs">0 of ${SIM_HISTORY_MAX}</span>`+
     action('Download JSON','sim-download')+action('Clear','sim-clear')+`</div><div id="sim-history"></div>`,'sim-history-panel')}
   ${voiceHistoryPanel()}
   ${specSection()}`;
 const preset=$('#sim-preset'),text=$('#sim-text');
 preset.onchange=()=>{ if(preset.value!=='custom') text.value=SIM_PHRASES[+preset.value][1]; };
 text.oninput=()=>{ preset.value='custom'; };
 simRender();
 bindVoiceHistory();
 $('#sim-download').onclick=()=>{
  const blob=new Blob([JSON.stringify({exported:new Date().toISOString(),
    device:location.host,max_utterance_ms:cap,runs:simHistory()},null,2)],
    {type:'application/json'});
  const a=document.createElement('a');
  a.href=URL.createObjectURL(blob);
  a.download='libreecho-simulation-'+new Date().toISOString().replace(/[:.]/g,'-')+'.json';
  document.body.appendChild(a); a.click(); a.remove();
  setTimeout(()=>URL.revokeObjectURL(a.href),2000);
 };
 $('#sim-clear').onclick=async()=>{try{await simHistoryClear();simRender();toast('History cleared')}catch(e){toast(e.message,true)}};
 $('#sim-send').onclick=async()=>{
  const phrase=text.value.trim();
  if(!phrase){toast('Enter a phrase first',true);return}
  if(state.simBusy)return;
  const timing=$('#sim-timing');
  state.simBusy=true;
  timing.innerHTML='<dt>Status</dt><dd>Rendering and playing…</dd>';
  /* A preset with its own runner keeps it only while its text is unedited: an
     edited phrase is a custom phrase and gets the plain run. */
  const run=(preset.value!=='custom'&&SIM_PHRASES[+preset.value][1]===phrase&&SIM_PHRASES[+preset.value][2])||simRun;
  try{
   const entry=await run(phrase,cap,t=>{timing.innerHTML='<dt>Status</dt><dd>'+esc(t)+'</dd>'});
   timing.innerHTML=simTimingHtml(entry,cap);
   toast(entry.wake?'Wake detected':'No wake detected',!entry.wake);
  }catch(e){ const busy=/already playing/i.test(e.message);
    timing.innerHTML='<dt>Status</dt><dd>'+esc(e.message)+'</dd>';
    toast(busy?'Still playing the previous phrase — try again in a moment':e.message,true); }
  finally{ state.simBusy=false; }
 };
 /*
  * Run every preset in turn. Each utterance makes the device answer out loud,
  * so leave a gap between them: starting the next phrase while the speaker is
  * still going would be testing barge-in, not the phrase.
  *
  * The radio pair at the end is the exception -- it is barge-in on purpose --
  * and it carries its own runner, so the sweep dispatches to the third element
  * of the preset when there is one. It runs last and stops the radio when it
  * finishes, so nothing after it is measured over music.
  */
 $('#sim-run-all').onclick=async()=>{
  if(state.simBusy)return;
  state.simBusy=true; state.simStop=false;
  const timing=$('#sim-timing'),btn=$('#sim-run-all'),stop=$('#sim-stop-all');
  btn.disabled=true; if(stop)stop.hidden=false;
  let done=0,woke=0,barge='';
  try{
   for(const [label,phrase,runner] of SIM_PHRASES){
    if(state.simStop){toast('Stopped after '+done+' phrases');break}
    timing.innerHTML='<dt>Running</dt><dd>'+esc(label)+' ('+(done+1)+' of '+SIM_PHRASES.length+')</dd>';
    const run=runner||simRun;
    const note=e=>{ if(!e)return; if(e.wake)woke++;
      if(run===simRadioStop)barge=e.voice_stopped===null?'; the stop half was skipped, nothing was playing'
        :'; the radio '+(e.voice_stopped?'stopped':'did not stop')+' on voice'; };
    try{ note(await run(phrase,cap)); }
    catch(err){ if(/already playing/i.test(err.message||'')){
        /* The device was still speaking. Wait it out and retry once,
           rather than recording a failure that is really contention. */
        await new Promise(r=>setTimeout(r,6000));
        try{ note(await run(phrase,cap)); }catch(_){}
      } }
    done++;
    if(!state.simStop&&done<SIM_PHRASES.length)await new Promise(r=>setTimeout(r,3000));
   }
   timing.innerHTML='<dt>Sweep complete</dt><dd>'+woke+' of '+done+' phrases woke the device'+esc(barge)+'</dd>';
   toast(woke+' of '+done+' woke the device');
  } finally {
   /* A sweep stopped part-way through can be stopped between the two halves
      of the radio pair, which would leave the stream running. */
   if(state.simRadio&&state.simRadio.playing)await simRadioCleanup().catch(()=>null);
   state.simBusy=false; btn.disabled=false; if(stop)stop.hidden=true;
  }
 };
 if($('#sim-stop-all'))$('#sim-stop-all').onclick=()=>{state.simStop=true};

}
async function wakePage(){const generation=state.renderGeneration,page=state.page;let w;try{w=await api('/wake-word')}catch(e){if(/not available|not supported/i.test(e.message)){if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Wake-word engine',unsupported('The wake-word adapter is not installed in this image. No microphone processing is running.'))}</div>`;return}throw e}const current=String(w.wake_word||'');if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Wake-word engine',`<dl class="facts"><dt>Detection</dt><dd class="${w.enabled?'connected':''}">${w.enabled?'Enabled':'Disabled'}</dd></dl><p class="muted">Detection enablement is reported by the live wake-word adapter and is not configurable through this API.</p>`+`<dl class="facts"><dt>Adapter-reported wake word</dt><dd>${esc(current||'Unavailable')}</dd></dl><p class="muted">The installed on-device model determines the wake phrase. This image ships the Alexa model. An owner-staged model reports its own name here; manage staged models in Wake-word models below. Custom voice mode changes speech recognition and synthesis, not the wake model. In Home Assistant mode, select or disable the installed wake model in Home Assistant; that selection is stored separately from Local/Custom settings.</p>`+range('Detection sensitivity',w.sensitivity,'sensitivity')+`<dl class="facts"><dt>Detection cooldown</dt><dd>${w.cooldown_ms} ms</dd></dl>`+`<div class="button-row">${saveButton('save-wake')}${action('Simulate detection','wake-test')}</div>`)}${panel('Wake-word models','<div id="wake-models"><p class="muted">Loading installed models…</p></div>')}${panel('Local processing',`<div class="privacy-callout">✓ Audio remains on this device</div><dl class="facts"><dt>Model status</dt><dd class="connected">${esc(w.model_status)}</dd><dt>Detections</dt><dd>${w.detected_count}</dd><dt>Estimated CPU cost</dt><dd>${w.cpu_cost_percent}%</dd><dt>Estimated memory cost</dt><dd>${w.memory_cost_mb} MB</dd></dl>`)}</div>`;bindRange();bindDirty(['#sensitivity'],'#save-wake');$('#save-wake').onclick=()=>mutate('/wake-word',{sensitivity:+$('#sensitivity').value},'Wake sensitivity saved');$('#wake-test').onclick=()=>post('/wake-word/test',{},'Wake word detected');loadWakeModels()}
/* Owner-staged wake models. Listing is read-only. A model is uploaded in 8 KiB
   pieces because a request body is capped at 16 KiB, then committed, and the
   device validates it before it is installed. Selection applies at the next
   wake service start. */
function wakeBase64(bytes){let text='';for(let i=0;i<bytes.length;i+=0x4000)text+=String.fromCharCode.apply(null,bytes.subarray(i,i+0x4000));return btoa(text)}
function wakePick(name,on,valid,phrase){return on?`<span class="wake-check on" role="img" aria-label="Active model" title="Active model"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="m5 12.5 4.5 4.5L19 7.5"/></svg></span>`:`<button class="wake-check" type="button" data-wake-select="${esc(name)}" aria-label="Use ${esc(phrase)}" title="${valid?'Use this model':'This model did not pass the check'}" ${valid?'':'disabled'}></button>`}
function wakeModelsHtml(d){const rows=(d.models||[]).map(m=>`<tr${m.selected?' class="is-active"':''}><td>${wakePick(m.name,m.selected,m.valid,m.name)}</td><td>${esc(m.name)}</td><td class="${m.valid?'connected':''}">${m.valid?'Valid':esc(m.reason||'Rejected')}</td><td>${Math.round((m.bytes||0)/1024)} KiB</td><td>${m.selected?'':`<button class="icon-action danger" type="button" data-wake-delete="${esc(m.name)}" aria-label="Delete ${esc(m.name)}" title="Delete"><svg viewBox="0 0 24 24" aria-hidden="true"><path d="M4 7h16M9.5 7V4.5h5V7M6.5 7l1 13h9l1-13M10 11v6M14 11v6"/></svg></button>`}</td></tr>`).join('');const stockRow=`<tr${d.selected?'':' class="is-active"'}><td>${wakePick('',!d.selected,true,d.stock?.name||'alexa_v0.1')}</td><td>${esc(d.stock?.name||'alexa_v0.1')}</td><td class="connected">Stock</td><td>built in</td><td></td></tr>`;const limit=d.limits?.file_bytes_max?Math.round(d.limits.file_bytes_max/1048576):8;return `<p class="muted">Each staged model is a folder of three files: melspectrogram.onnx, embedding_model.onnx and the classifier alexa_v0.1.onnx. Each file is at most ${limit} MiB.</p>${d.selection_error?'<p class="muted">The saved selection is not valid, so the stock model is in use.</p>':''}<table class="data-table wake-table"><thead><tr><th aria-label="Active"></th><th>Model</th><th>Check</th><th>Size</th><th aria-label="Delete"></th></tr></thead><tbody>${stockRow}${rows}</tbody></table>${d.truncated?'<p class="muted">The list is shortened.</p>':''}<h4>Upload a model</h4><label class="field"><span>Name</span><input id="wake-upload-name" type="text" maxlength="63" placeholder="my-word"></label><label class="field"><span>melspectrogram.onnx</span><input id="wake-file-melspectrogram" type="file" accept=".onnx"></label><label class="field"><span>embedding_model.onnx</span><input id="wake-file-embedding_model" type="file" accept=".onnx"></label><label class="field"><span>alexa_v0.1.onnx (classifier)</span><input id="wake-file-classifier" type="file" accept=".onnx"></label><div class="button-row"><button class="secondary-btn" id="wake-upload">Upload and check</button></div>`}
async function loadWakeModels(){const box=$('#wake-models');if(!box)return;try{const d=await api('/wake-word/models');box.innerHTML=wakeModelsHtml(d);box.querySelectorAll('[data-wake-select]').forEach(b=>b.onclick=()=>mutate('/wake-word/model',{model:b.dataset.wakeSelect||'alexa_v0.1'},'Wake model selected; it applies when the wake service restarts'));box.querySelectorAll('[data-wake-delete]').forEach(b=>b.onclick=()=>del('/wake-word/models/'+encodeURIComponent(b.dataset.wakeDelete),'Wake model removed'));const upload=$('#wake-upload');if(upload)upload.onclick=uploadWakeModel}catch(e){box.innerHTML=`<p class="muted">${esc(e.message)}</p>`}}
async function uploadWakeModel(){if(state.busy)return;const name=($('#wake-upload-name')?.value||'').trim();const pieces=[['melspectrogram.onnx','wake-file-melspectrogram'],['embedding_model.onnx','wake-file-embedding_model'],['alexa_v0.1.onnx','wake-file-classifier']].map(([f,id])=>[f,$('#'+id)?.files?.[0]]);if(!name){toast('Enter a name for the model',true);return}if(pieces.some(([,file])=>!file)){toast('Choose all three model files',true);return}setBusy(true);try{const base='/wake-word/models/'+encodeURIComponent(name);for(const [file,blob] of pieces){const bytes=new Uint8Array(await blob.arrayBuffer());for(let offset=0;offset<bytes.length;offset+=8192){await api(`${base}/files/${file}`,{method:'POST',body:JSON.stringify({offset,data:wakeBase64(bytes.subarray(offset,offset+8192))})})}}await api(base+'/commit',{method:'POST',body:'{}'});toast('Model checked and installed; select it to use it')}catch(e){toast(e.message,true)}finally{setBusy(false);await render()}}
function ledRing(l){const physical=Array.isArray(l.pixels)&&l.pixels.length===12,colours=physical?l.pixels:Array.from({length:24},()=>l.colour),count=colours.length,opacity=physical?1:Math.max(0,Math.min(1,Number(l.brightness??0)/100));const dots=colours.map((colour,i)=>{const angle=(i/count)*Math.PI*2-Math.PI/2,x=50+38*Math.cos(angle),y=50+38*Math.sin(angle);return `<circle class="led-pixel" cx="${x.toFixed(2)}" cy="${y.toFixed(2)}" r="${physical?'6.4':'5.5'}" fill="${rgb(colour)}" opacity="${opacity.toFixed(2)}"></circle>`}).join('');const label=l.pattern_active?`Pattern · ${esc(l.pattern||'pattern')}`:l.visualizer_active?`Music visualizer · ${esc(l.visualizer_mood||'balanced')}`:l.animation_active?`Animating · ${esc(l.animation_profile||'profile')}`:'Steady',moving=l.animation_active||l.pattern_active;return `<div class="led-ring-view${moving?' animating':''}${l.visualizer_active?' reactive':''}" role="img" aria-label="${esc(label)} LED ring"><svg viewBox="0 0 100 100" aria-hidden="true"><circle class="led-ring-track" cx="50" cy="50" r="38"></circle>${dots}<circle class="led-ring-centre" cx="50" cy="50" r="24"></circle></svg><span>${esc(label)}</span></div>`}
function updateLedVisual(l){const ring=$('.led-ring-view');if(ring)ring.outerHTML=ledRing(l);const preview=$('.led-preview');if(preview)preview.style.setProperty('--led',rgb(l.colour))}
async function refreshLed(){if(state.page!=='LED & Buttons')return;let delay=1000;try{const l=await api('/led');updateLedVisual(l);if(l.visualizer_active)delay=200}catch(_){/* Preserve the last good LED state during a transient adapter failure. */}finally{if(state.page==='LED & Buttons')state.timer=setTimeout(refreshLed,delay)}}
/*
 * The action button is a sound machine: one curated list, and each press plays
 * the next entry. The list is stored as a comma-separated string of sound
 * names in play order -- the order the rows appear is the order they rotate --
 * because buttond re-reads it from the config file on every tick, and a flat
 * string is the cheapest thing for it to parse.
 *
 * Sounds come from whatever is present in the device's sound directory rather
 * than a hard-coded list, so dropping a new .raw in makes it selectable here
 * without a UI change.
 */
function actionSoundPanel(b){
 const available=Array.isArray(b.available_sounds)?b.available_sounds:[];
 const enabled=(b.action_sounds||'').split(',').map(x=>x.trim()).filter(Boolean);
 /* Enabled first, in rotation order, then the rest: the list IS the running
    order, so showing it in any other order would misdescribe it. */
 const ordered=enabled.filter(n=>available.includes(n))
   .concat(available.filter(n=>!enabled.includes(n)));
 const rows=ordered.length?ordered.map(name=>{
   const on=enabled.includes(name);
   const pos=on?enabled.indexOf(name)+1:0;
   return `<label class="sound-row${on?' on':''}"><input type="checkbox" data-sound="${esc(name)}"${on?' checked':''}>`+
     `<span class="sound-name">${esc(name)}</span>`+
     `<span class="sound-pos">${pos?'#'+pos:'off'}</span>`+
     `<button class="secondary-btn sound-try" data-try="${esc(name)}">Play</button></label>`;
 }).join(''):'<p class="muted">No sounds are installed on this device.</p>';
 return panel('Action button sounds',
   `<p class="muted">Each press plays the next sound that is switched on, then starts again. Switch them all off and the button just flashes the ring.</p>`+
   `<div class="sound-list">${rows}</div>`+
   `<p class="muted" id="ab-count"></p>`,'action-sound-panel');
}
function bindActionSounds(){
 const boxes=()=>$$('#content input[data-sound]');
 const countLine=()=>{
  const n=boxes().filter(x=>x.checked).length;
  const out=$('#ab-count');
  if(out)out.textContent=n?`${n} sound${n===1?'':'s'} in the rotation.`
    :'No sounds selected — the button will flash the ring and stay silent.';
 };
 const positions=()=>{
  let i=0;
  boxes().forEach(x=>{
   const row=x.closest('.sound-row'),tag=row&&row.querySelector('.sound-pos');
   if(row)row.classList.toggle('on',x.checked);
   if(tag)tag.textContent=x.checked?'#'+(++i):'off';
  });
 };
 boxes().forEach(x=>x.onchange=()=>{positions();countLine();const b=$('#save-buttons');if(b)b.disabled=false});
 $$('#content .sound-try').forEach(x=>x.onclick=async e=>{
  /* Preview is deliberately not a generic post(): post() re-renders the
     current page after success, which would replace the form with the last
     saved values and discard unsaved sound choices. */
  e.preventDefault();
  e.stopPropagation();
  if(state.busy)return;
  setBusy(true);
  try{
   await api('/audio/sample',{method:'POST',body:JSON.stringify({name:x.dataset.try})});
   toast('Playing '+x.dataset.try);
  }catch(err){toast(err.message,true)}
  finally{setBusy(false)}
 });
 countLine();
}
function actionSoundSelection(){
 return $$('#content input[data-sound]').filter(x=>x.checked).map(x=>x.dataset.sound).join(',');
}
async function ledPage(){const generation=state.renderGeneration,page=state.page;const [l,b,a,dnd]=await Promise.all([api('/led'),api('/buttons'),api('/audio').catch(()=>({})),api('/dnd').catch(()=>({enabled:false}))]);const hex='#'+[l.colour.r,l.colour.g,l.colour.b].map(n=>n.toString(16).padStart(2,'0')).join('');const names={listening:'Listening',thinking:'Thinking',error:'Error',dnd:'Do not disturb',night:'Night'};const n=l.night||{enabled:false,active:false,start_minute:1320,end_minute:420};const hhmm=m=>String(Math.floor(m/60)).padStart(2,'0')+':'+String(m%60).padStart(2,'0');const mins=t=>{const p=String(t||'').split(':');return p.length===2?(+p[0])*60+(+p[1]):NaN};const profiles=Object.entries(l.profiles||{}).map(([k,v])=>{const colour=typeof v==='string'?v:'#'+[v.r,v.g,v.b].map(n=>Number(n).toString(16).padStart(2,'0')).join('');const brightness=typeof v==='object'&&v?Number(v.brightness??l.brightness):l.brightness;return `<div class="led-profile"><label class="field"><span>${names[k]||k}</span><input id="led-profile-${k}" data-profile="${k}" type="color" value="${colour}"></label><div class="swatch-row"><code id="led-profile-hex-${k}">${esc(colour)}</code></div>${range('Brightness',brightness,`led-profile-brightness-${k}`)}<button class="secondary-btn profile-save" data-profile="${k}">Save ${names[k]||k}</button></div>`}).join('');if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Light ring',`<label class="field"><span>Current colour</span><input id="led-colour" type="color" value="${hex}"></label>`+range('Brightness',l.brightness,'led-brightness')+toggle('Music visualizer',l.visualizer_enabled!==false,'led-visualizer')+`<p class="muted">Show reactive equalizer animations on the ring while music is playing.</p>`+(l.listening_direction===undefined?'':toggle(esc(tr('led.direction.title','Point the listening ring at the speaker')),l.listening_direction===true,'led-direction')+`<p class="muted">${esc(tr('led.direction.help','When the wake word is heard, show the ring in the Listening colour with a brighter segment pointing at whoever is speaking, instead of the red pulse.'))}</p>`)+ledRing(l)+`<div class="led-preview" data-led="${rgb(l.colour)}"><i></i><span>Live preview</span></div><div class="button-row">${saveButton('save-led')}${action('Run LED test','led-test')}</div>`)}${panel('State themes',`<p class="muted">Choose the ring colour and brightness used while LibreEcho is listening, thinking, reporting an error, or in do-not-disturb mode.</p><div class="led-profiles">${profiles}</div>`)}${panel('Do not disturb',toggle('Silence sounds',dnd.enabled===true,'dnd-enabled')+`<p class="muted">While this is on, chimes, press tones, action sounds and Home Assistant announcements are silenced. Timers still ring, and the ring shows the do-not-disturb theme.</p>`+saveButton('save-dnd'))}${panel('Night mode',`<p class="muted">Between these times the ring is capped to the night brightness. Colours are kept, so the device still shows what it is doing -- just dimly. Times are the device's local time.</p>${toggle('Enable night mode',n.enabled,'night-enabled')}<div class="settings-grid">${field('Starts','','night-start','time')}${field('Ends','','night-end','time')}</div><div class="status-line"><span class="status-dot ${n.active?'ok':''}"></span><span>${n.active?'Night mode is active now':'Not active right now'}</span></div>${saveButton('save-night')}`)}${panel('Buttons',toggle('Hardware mute button present',b.hardware_mute,'hw-mute',true)+select('Action button',{sound:'Play a sound',noise:'Sleep sound on/off',listen:'Start listening',playpause:'Play / pause',disabled:'Do nothing'}[b.action||'sound'],'action-behaviour',['Play a sound','Sleep sound on/off','Start listening','Play / pause','Do nothing'])+select('Action button long press',{same:'Same as a short press',sound:'Play a sound',noise:'Sleep sound on/off',listen:'Start listening',playpause:'Play / pause',disabled:'Do nothing'}[b.action_long||'same'],'action-long',['Same as a short press','Play a sound','Sleep sound on/off','Start listening','Play / pause','Do nothing'])+range('Action flash brightness',b.action_brightness??70,'action-brightness')+range('Mute ring brightness',b.mute_brightness??60,'mute-brightness')+`<p class="muted"><strong>Sleep sound on/off</strong> starts white noise that plays until the next press; a press while any sleep sound is playing stops it. <strong>Play a sound</strong> plays the sounds chosen below. <strong>Start listening</strong> starts a voice request as if the wake word had been heard; it is refused with a low tone while the microphone is muted. <strong>Play / pause</strong> pauses and resumes internet radio, and stops and restarts a sleep sound; AirPlay and Bluetooth are controlled from the phone, so with only those playing the press is refused with a low tone. With a <strong>long press</strong> action set, holding the button for most of a second runs it, and a quick press runs the action above when the button is released; <strong>Same as a short press</strong> keeps the button acting the moment it is pressed. The flash is on the light ring &mdash; the action button has no lamp of its own. ${muteLampHardwareNote(b)}</p>`+muteLampNote(a,b)+toggle('Press tones',b.tones!==false,'button-tones')+`<p class="muted">A short rising or falling pair when a button is pressed. The buttons are on top of the device where the ring cannot be seen, so the tone is how you know a press registered &mdash; rising for volume up and for leaving mute, falling for the opposite.</p>`+saveButton('save-buttons'),'wide')}${actionSoundPanel(b)}${ledBasePanels(l)}</div>`;bindRange();if($('#save-dnd')){bindDirty(['#dnd-enabled'],'#save-dnd');$('#save-dnd').onclick=()=>mutate('/dnd',{enabled:$('#dnd-enabled').checked},'Do not disturb saved')}if($('#night-start')){$('#night-start').value=hhmm(n.start_minute);$('#night-end').value=hhmm(n.end_minute);bindDirty(['#night-enabled','#night-start','#night-end'],'#save-night');$('#save-night').onclick=()=>{const s2=mins($('#night-start').value),e2=mins($('#night-end').value);if(!Number.isFinite(s2)||!Number.isFinite(e2)){toast('Enter both times as HH:MM',true);return}mutate('/led/night',{enabled:$('#night-enabled').checked,start_minute:s2,end_minute:e2},'Night mode saved')}}
bindActionSounds();bindDirty(['#led-colour','#led-brightness','#led-visualizer','#led-direction'],'#save-led');bindDirty(['#action-long','#button-tones','#action-behaviour','#action-brightness','#mute-brightness'],'#save-buttons');$('#save-led').onclick=()=>{const h=$('#led-colour').value;mutate('/led',{r:parseInt(h.slice(1,3),16),g:parseInt(h.slice(3,5),16),b:parseInt(h.slice(5,7),16),brightness:+$('#led-brightness').value,visualizer_enabled:$('#led-visualizer').checked,...($('#led-direction')?{listening_direction:$('#led-direction').checked}:{})},'LED changes saved')};$$('input[type=color][data-profile]').forEach(i=>{const out=$('#led-profile-hex-'+i.dataset.profile);if(out)i.oninput=()=>{out.textContent=i.value}});
$$('.profile-save').forEach(button=>button.onclick=()=>{const k=button.dataset.profile;const h=$(`#led-profile-${k}`).value;const brightnessInput=$(`#led-profile-brightness-${k}`);mutate('/led/profile',{name:k,r:parseInt(h.slice(1,3),16),g:parseInt(h.slice(3,5),16),b:parseInt(h.slice(5,7),16),brightness:+brightnessInput.value},`${names[k]||k} theme saved`)});$('#save-buttons').onclick=()=>mutate('/buttons',{tones:$('#button-tones').checked,action:{'Play a sound':'sound','Sleep sound on/off':'noise','Start listening':'listen','Play / pause':'playpause','Do nothing':'disabled'}[$('#action-behaviour').value]||'sound',action_long:{'Same as a short press':'same','Play a sound':'sound','Sleep sound on/off':'noise','Start listening':'listen','Play / pause':'playpause','Do nothing':'disabled'}[$('#action-long').value]||'same',action_sounds:actionSoundSelection(),action_brightness:parseInt($('#action-brightness').value,10),mute_brightness:parseInt($('#mute-brightness').value,10)},'Button changes saved');/* The ring test paints at the ring's own brightness, so with brightness at 0
     it runs invisibly and still reports success -- which reads as a dead
     button, and did. Gate it on the saved brightness rather than on the
     slider: the slider is not applied until Save, so enabling the button the
     moment it is dragged would promise a test the device still cannot show. */
  {const testBtn=$('#led-test');
   if(testBtn){
    if(!(l.brightness>0)){
     testBtn.disabled=true;
     testBtn.title='Ring brightness is 0%. The test would run with the ring dark \u2014 raise the brightness, save, then try again.';
    }else testBtn.title='Cycle the ring through red, green, blue and white';
   }}
  $('#led-test').onclick=()=>post('/led/test',{},'LED test started');bindLedBase();state.timer=setTimeout(refreshLed,1000)}
/* Board address beside the one in use, with the override that decides it.
   They differ when the driver has generated an address instead of taking the
   board's, which is worth being able to see rather than guess at. */
function macRow(label,id,live,factory,configured){
 const same=live&&factory&&live.toLowerCase()===factory.toLowerCase();
 return `<dl class="facts"><dt>${esc(label)} in use</dt><dd class="mono${same?' connected':''}">${esc(live||'unknown')}</dd>`
  +`<dt>On the board</dt><dd class="mono">${esc(factory||'not recorded')}</dd></dl>`
  +(id==='wifi'?`<p class="muted">This adapter's address cannot be changed: the driver rejects it (<code>SIOCSIFHWADDR: Not supported</code>), and it is not exposed through NVRAM or a module parameter. The address in use is generated by the driver and differs between boots, which is why the device does not keep a stable DHCP lease.</p>${configured?`<button id="clear-wifi-mac" class="secondary-btn">Clear saved Wi-Fi override</button>`:''}`:field(`${label} address override`,configured||'',`mac-${id}`));
}
function networkWifiDetails(network){return [network.band,network.frequency_mhz?`${network.frequency_mhz} MHz`:'',network.channel?`channel ${network.channel}`:'',Number.isFinite(Number(network.rssi_dbm))&&Number(network.rssi_dbm)!==0?`${network.rssi_dbm} dBm`:'',`${Number(network.signal)||0}%`].filter(Boolean).join(' · ')}
function networkWifiCard(network){const security=String(network.security||'unknown'),wpa3Only=security==='wpa3-only',capabilities=String(network.capabilities||'unknown'),fallback=!wpa3Only&&network.wpa2_attempt&&security==='wpa3-transition'?`<button class="secondary-btn wifi-wpa2" data-ssid="${esc(network.ssid)}" type="button">Try WPA2</button>`:'';return `<div class="wifi-network-card"><button class="wifi-network" data-ssid="${esc(network.ssid)}" data-security="${esc(security)}"><span><strong>${esc(network.ssid)}</strong><small>${esc(security)} · ${esc(capabilities)}</small><small>${esc(networkWifiDetails(network))}</small></span><span>${Number(network.signal)||0}%</span></button>${fallback}</div>`}
/* SSH (#24): the switch is what the owner asked for; ssh_state is what the supervisor is doing. Older daemons send neither, so say nothing extra. */
const SSH_STATES={'ready':'SSH is running. Sign in with a web account; SSH accounts are never root.','disabled':'SSH is off.','waiting-for-valid-webui-users':'SSH is on but waiting for a valid web account. Accounts named root, ".", ".." or libreecho-ssh stop SSH for everyone; remove them to use SSH.','stopped':'SSH is not running yet.'};
function sshNote(n){if(n.ssh_available===false)return 'SSH is not included in this build.';if(n.ssh_available!==true)return '';return esc(SSH_STATES[n.ssh_state]||('SSH state: '+(n.ssh_state||'unknown')))}
async function networkPage(){const generation=state.renderGeneration,page=state.page;const n=await api('/network'),lanEffective=n.api_lan_effective??n.api_lan,lanForced=!!n.api_lan_forced,healthy=n.connectivity==='healthy',healthDetail=n.recovery_stage&&n.recovery_stage!=='none'?`Recovery: ${n.recovery_stage}`:`Gateway: ${n.gateway_reachable===true?'reachable':n.gateway_reachable===false?'unreachable':'not yet verified'}`;setDeviceName({hostname:n.hostname});if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Wireless network',`<div class="status-line"><span class="status-dot ${healthy?'ok':''}"></span><div><strong>${esc(n.state)} · ${esc(n.connectivity||'unknown')}</strong><small>${esc(n.ssid||'No network')} · ${esc(healthDetail)}</small></div><span>${n.signal||0}%</span></div><div id="wifi-results" class="wifi-results"><p class="muted">Scan to discover nearby networks.</p></div><div class="button-row">${action('Scan Wi-Fi','wifi-scan','primary-btn')}${action('Disconnect','wifi-disconnect')}</div>${manualWifiForm()}`)}${panel('Addressing',field('Hostname',n.hostname,'net-hostname')+toggle('Use DHCP',n.dhcp,'dhcp',true)+`<dl class="facts"><dt>IP address</dt><dd>${esc(n.ip||'—')}</dd><dt>Gateway</dt><dd>${esc(n.gateway||'—')}</dd><dt>DNS</dt><dd>${esc(n.dns||'—')}</dd><dt>Internet</dt><dd class="${n.internet?'connected':''}">${n.internet?'Reachable':'Unavailable'}</dd></dl>`+saveButton('save-network'))}${panel('Wi-Fi address',macRow('Wi-Fi','wifi',n.wifi_mac,n.wifi_mac_factory,n.wifi_mac_configured)+`<p class="muted">Leave a field empty to use the address built into the board. A change is written now and applied on the next restart &mdash; changing the address of a connected interface would drop the connection making the change.</p>`+'')}${panel('Local access',toggle('LAN API access',lanEffective,'api-lan',lanForced)+toggle('SSH',n.ssh,'ssh',n.ssh_available===false)+`<p class="muted">${sshNote(n)}</p>`+`<p class="muted">${lanForced?'LAN API access is forced by the development image binding. Authentication is intentionally disabled for this development build.':'Enabling LAN access exposes the API beyond loopback. Configure authentication before using this on an untrusted network.'}</p>`+saveButton('save-access'),'wide')}${recoveryPanel(n)}${peersPanel(n)}</div>`;bindDirty(['#net-hostname'],'#save-network');bindPeers();bindDirty(['#api-lan','#ssh'],'#save-access');$('#save-network').onclick=()=>mutate('/network',{hostname:$('#net-hostname').value},'Network changes saved');$('#save-access').onclick=()=>mutate('/network',{api_lan:$('#api-lan').checked,ssh:$('#ssh').checked},'Local access changes saved');$('#wifi-scan').onclick=async()=>{const box=$('#wifi-results');box.innerHTML='<p class="muted">Scanning…</p>';try{const s=await api('/network/wifi/scan');box.innerHTML=s.networks.length?s.networks.map(networkWifiCard).join(''):'<p class="muted">No networks found.</p>';$$('.wifi-network').forEach(b=>b.onclick=()=>{if(b.dataset.security==='open'||b.dataset.security==='wpa2')connectWifi(b.dataset.ssid,b.dataset.security)});$$('.wifi-wpa2').forEach(b=>b.onclick=()=>connectWifi(b.dataset.ssid,'wpa2'))}catch(e){box.innerHTML=unsupported(e.message)}};$('#wifi-disconnect').onclick=()=>post('/network/wifi/disconnect',{},'Wi-Fi disconnected');if($('#clear-wifi-mac'))$('#clear-wifi-mac').onclick=()=>mutate('/network',{wifi_mac:''},'Saved Wi-Fi override cleared');bindRecovery();bindManualWifi()}
/* Device list (#413): other LibreEcho devices that advertise their control centre on this network. */
function peersPanel(n){return panel('Other LibreEcho devices',`<div id="peer-results" class="wifi-results"><p class="muted">Search to list the other LibreEcho devices on this network.</p></div><div class="button-row">${action('Find devices','peer-scan','primary-btn')}</div>`+toggle('Let other LibreEcho devices list this one',n.discoverable!==false,'discoverable')+`<p class="muted">Advertises this control centre on the local network with its hostname, room and LibreEcho version. Nothing leaves the local network.</p>`+saveButton('save-discoverable')+`<h3>Pairing</h3><div id="pairing-box"><p class="muted">Loading pairing…</p></div>`+`<h3>Nearest device answers</h3>`+toggle('Only the nearest device answers',n.nearest_answers===true,'nearest-answers')+`<p class="muted">When several paired devices hear the wake word, the one that heard it loudest answers and the others stay quiet. Needs pairing; turn it on on each paired device. The devices settle it over the local network with signed messages, which adds about half a second before listening starts.</p>`+saveButton('save-nearest-answers'),'wide')}
/* Device pairing (#450): paired devices share a house key and sign what they send each other. */
const PEER_TRUST={paired:'Paired',unpaired:'Not paired',failed:'Could not verify'};
function keyId(id){return id&&id.length===8?`${id.slice(0,4)}-${id.slice(4)}`:''}
function pairingBox(p,code){if(!p.supported)return '<p class="muted">Pairing needs a saved configuration on this device.</p>';if(!p.paired)return `<p class="muted">Pair your LibreEcho devices so they can check each other and sign what they send each other. Create a code on one device and enter it on the others. Until then this device trusts no other device.</p><div class="button-row">${action('Create pairing code','pair-create','primary-btn')}</div>`+field('Pairing code from another device','','pair-code')+`<div class="button-row">${action('Join','pair-join')}</div>`;return `<p><strong>Paired</strong> · key fingerprint <code>${esc(keyId(p.key_id))}</code></p><p class="muted">Paired devices show the same fingerprint.</p>`+(code?`<p><code id="pair-code-shown">${esc(code)}</code></p><p class="muted">Enter this code on your other LibreEcho devices. Anyone who has it can pose as one of your devices, so keep it private.</p>`:'')+`<div class="button-row">${code?'':action('Show pairing code','pair-show')}${action('Unpair this device','pair-remove','danger-btn')}</div>`}
async function loadPairing(code){const box=$('#pairing-box');if(!box)return;try{const p=await api('/network/pairing');box.innerHTML=pairingBox(p,code);bindPairing()}catch(e){box.innerHTML=unsupported(e.message)}}
async function pairingCall(opt,message){if(state.busy)return;setBusy(true);try{const p=await api('/network/pairing',opt);toast(message);await loadPairing(p.code)}catch(e){toast(e.message,true)}finally{setBusy(false)}}
function bindPairing(){const on=(id,fn)=>{const el=$(id);if(el)el.onclick=fn};on('#pair-create',()=>pairingCall({method:'POST',body:JSON.stringify({action:'create'})},'Pairing code created'));on('#pair-join',()=>{const code=$('#pair-code').value.trim();if(!code){toast('Enter the pairing code from another device',true);return}pairingCall({method:'POST',body:JSON.stringify({action:'join',code})},'Device paired')});on('#pair-show',()=>pairingCall({method:'POST',body:JSON.stringify({action:'show'})},'Pairing code shown'));on('#pair-remove',()=>{if(confirm('Unpair this device? It will stop trusting your other devices until you pair it again.'))pairingCall({method:'DELETE'},'Device unpaired')})}
function peerRow(d){const where=[d.room,d.version?`LibreEcho ${d.version}`:''].filter(Boolean).join(' · ');return `<div class="status-line"><span class="status-dot ok"></span><div><strong>${esc(d.name)}${d.self?' <small>(this device)</small>':''}</strong><small>${esc(where||d.address)}${PEER_TRUST[d.trust]?` · ${PEER_TRUST[d.trust]}`:''}</small></div>${d.self?'':`<a class="secondary-btn" href="${esc(d.url)}" target="_blank" rel="noopener noreferrer">Open</a>`}</div>`}
function bindPeers(){loadPairing();bindDirty(['#discoverable'],'#save-discoverable');$('#save-discoverable').onclick=()=>mutate('/network',{discoverable:$('#discoverable').checked},'Discovery setting saved');bindDirty(['#nearest-answers'],'#save-nearest-answers');$('#save-nearest-answers').onclick=()=>mutate('/network',{nearest_answers:$('#nearest-answers').checked},'Nearest-device setting saved');$('#peer-scan').onclick=async()=>{const box=$('#peer-results');box.innerHTML='<p class="muted">Searching…</p>';try{const p=await api('/network/peers'),others=p.devices.filter(d=>!d.self);box.innerHTML=(others.length?p.devices.map(peerRow).join(''):'<p class="muted">No other LibreEcho devices answered. They need to be switched on, on this network, and set to be listed.</p>')+(p.truncated?'<p class="muted">More devices answered than can be shown.</p>':'')}catch(e){box.innerHTML=unsupported(e.message)}}}
async function connectWifi(ssid,security){let password='';if(security!=='open'){password=prompt(`Password for ${ssid}`)||'';if(!password)return}await post('/network/wifi/connect',{ssid,password,security},`Connecting to ${ssid}`)}
function manualWifiForm(){return `<details><summary>Connect to a hidden network</summary><form id="wifi-manual-form">`+
 field('Network name (SSID)','','wifi-manual-ssid','text','maxlength="63" autocomplete="off" required')+
 `<label class="field"><span>Security</span><select id="wifi-manual-security"><option value="wpa2">WPA2</option><option value="open">Open</option></select></label>`+
 `<div id="wifi-manual-password-field">${field('Password','','wifi-manual-password','password','minlength="8" maxlength="63" autocomplete="new-password" required')}</div>`+
 `<div class="button-row"><button class="primary-btn" id="wifi-manual-connect" type="submit">Connect</button></div></form></details>`}
function bindManualWifi(){
 const form=$('#wifi-manual-form'),security=$('#wifi-manual-security'),password=$('#wifi-manual-password');
 security.onchange=()=>{const open=security.value==='open';$('#wifi-manual-password-field').hidden=open;password.disabled=open;password.required=!open;if(open)password.value=''};
 form.onsubmit=e=>{e.preventDefault();const ssid=$('#wifi-manual-ssid').value;return post('/network/wifi/connect',{ssid,password:security.value==='open'?'':password.value,security:security.value},`Connecting to ${ssid}`)};
}
async function privacyPage(){const generation=state.renderGeneration,page=state.page;const p=await api('/privacy');if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('Processing',toggle('Local speech recognition only',p.local_only,'local-only')+toggle('Retain microphone audio',p.audio_retention!=='none','audio-retention')+toggle('Diagnostic telemetry',p.diagnostic_telemetry,'telemetry')+toggle('Crash reports',p.crash_reports,'crash-reports')+saveButton('save-privacy'))}${panel('Retention',select('Log retention',String(p.log_retention_hours)+' hours','retention',['24 hours','168 hours','720 hours'])+`<div class="privacy-callout">A weekly anonymous active-device count is always on; see the Active-device count panel.</div><div class="button-row">${saveButton('save-retention')}${action('Reset privacy settings','privacy-reset','danger-btn')}</div>`)}</div>`;bindDirty(['#local-only','#audio-retention','#telemetry','#crash-reports'],'#save-privacy');bindDirty(['#retention'],'#save-retention');$('#save-privacy').onclick=()=>mutate('/privacy',{local_only:$('#local-only').checked,audio_retention:$('#audio-retention').checked?'24h':'none',diagnostic_telemetry:$('#telemetry').checked,crash_reports:$('#crash-reports').checked},'Privacy changes saved');$('#save-retention').onclick=()=>mutate('/privacy',{log_retention_hours:parseInt($('#retention').value,10)},'Retention changes saved');$('#privacy-reset').onclick=()=>confirm('Reset privacy settings?')&&toast('Privacy defaults restored')}
async function assistantAction(path,message){if(state.busy)return;setBusy(true);try{await api(path,{method:'POST',body:'{}'});toast(message);await integrationsPage()}catch(e){toast(e.message,true);await integrationsPage()}finally{setBusy(false)}}
const WX_PROVIDERS=[['open-meteo','Open-Meteo'],['ukmo','Met Office UK'],['met-no','MET Norway'],['off','Off']];
function wxLabel(id){const m=WX_PROVIDERS.find(p=>p[0]===id);return m?m[1]:'Open-Meteo'}
function wxId(label){const m=WX_PROVIDERS.find(p=>p[1]===label);return m?m[0]:'open-meteo'}
/*
 * Home location.
 *
 * This card used to be titled "Weather" with a field called "Location name",
 * so anyone looking for where their home address goes did not find it: they
 * were hunting for an address and reading a weather-provider setting. The
 * location is not a weather setting -- it feeds weather, local time and, later,
 * directions -- so the title says location first and the field asks for an
 * address. The panel stays expanded; a collapsed panel is another place for it
 * to hide.
 */
function weatherCard(a){if(a.unsupported)return '';
return collapsiblePanel('Home location &amp; weather',`<p class="muted">Where this device is. The assistant uses it for weather, local time and, in future, directions.</p><p class="muted">The place name below is what the assistant says back; the coordinates are what the weather providers actually use. Every provider here is free and needs no account, so nothing is sent until a location is set; Met Office UK is the UKMO model, served through Open-Meteo.</p><div class="settings-grid">${field('Home address or place','','wx-location','text','placeholder="Town or postcode"')}${select('Weather provider',wxLabel(a.weather_provider),'wx-provider',WX_PROVIDERS.map(p=>p[1]))}${field('Latitude','','wx-lat','text','placeholder="53.7630"')}${field('Longitude','','wx-lon','text','placeholder="-2.7030"')}</div><div class="button-row">${action('Look up coordinates','wx-lookup')}<span class="muted" id="wx-lookup-note"></span></div><p class="muted" id="wx-warn"></p><div class="settings-grid">${saveButton('save-wx')}</div>`,'weather-provider')}
/*
 * Look up coordinates from the place name.
 *
 * Two renderers draw this card -- app.js on every page but Integrations, and
 * integrations-ui.js on Integrations -- and each binds it separately. That
 * split is what left the button on screen with no handler at all: app.js bound
 * its own copy, the Integrations renderer replaced it and bound only the save
 * button, and nothing attached the lookup. The lookup and the advisory text
 * therefore live here, and both renderers call this one function, so a
 * renderer change cannot drop the controls again.
 */
/*
 * True while a lookup is in flight. The coordinates on screen may still belong
 * to the previous place, and bindDirty re-enables Save as soon as anything is
 * typed, so both save handlers check this instead of the button's state.
 */
function lookupPending(){const save=$('#save-wx');return !!(save&&save.dataset.lookupPending)}
/* Shared by every binding of the card, so a re-render supersedes a request that
   was already in flight rather than letting it write into the new card. */
let lookupSequence=0;
function bindWeatherLookup(a){
 if(!$('#wx-location')||!$('#wx-lookup'))return;
 /*
  * Coordinates are what the weather provider actually queries; the place name
  * is only what the assistant says back. They can therefore disagree
  * silently, and the device will confidently report the wrong town's weather
  * under the right town's name.
  *
  * agentd makes that worse: it applies each field with json_get_string and
  * ignores the return, so an empty value leaves the previous one in place.
  * Clearing a coordinate does nothing at all. Since it cannot be cleared, it
  * has to be replaced -- hence a lookup rather than a "clear and let the
  * device work it out".
  */
 const startLoc=(a.home_location||'').trim();
 const note=$('#wx-lookup-note');
 const warn=()=>{
  const el=$('#wx-warn'); if(!el)return;
  const loc=$('#wx-location').value.trim();
  const lat=$('#wx-lat').value.trim(), lon=$('#wx-lon').value.trim();
  if(loc&&(!lat||!lon)){
   el.textContent='This place has no coordinates yet. Look them up before saving — an empty coordinate is ignored by the device, so the previous location would stay in use.';
   el.className='muted error-text';
  }else if(loc&&startLoc&&loc!==startLoc&&lat===(a.latitude||'')&&lon===(a.longitude||'')){
   el.textContent='The place changed but the coordinates did not. Weather would still come from the old location.';
   el.className='muted error-text';
  }else{ el.textContent=''; el.className='muted'; }
 };
 ['#wx-location'].forEach(sel=>{const el=$(sel);if(el)el.oninput=()=>{
  /* A place edit supersedes the request that used the old text immediately.
     Keep pending: the coordinates still belong to whatever was resolved before,
     and remove an offered list because it describes the old place. */
  lookupSequence++;
  /* Any place edit makes the current coordinate pair stale, including after a
     successful but unsaved lookup: those coordinates describe the result that
     was just renamed, not the new text. Keep Save pending until another lookup
     fills the pair or both coordinates are entered explicitly. */
  note.textContent='Place changed — look it up again before saving.';
  setPending(true);
  warn();
 }});
 /*
  * Typing coordinates takes over from an offered list, but only once both are
  * the user's: clearing after one edit would leave the other half of the pair
  * from the earlier lookup. Either edit supersedes a lookup still in flight and
  * removes the offered list, so a visible candidate can never silently stop
  * working after its generation was invalidated.
  */
 let filled=false,touchedLat=false,touchedLon=false;
 ['#wx-lat','#wx-lon'].forEach(sel=>{const el=$(sel);if(el)el.oninput=()=>{
  lookupSequence++;
  if(lookupPending())note.textContent='Manual coordinates in progress — enter both before saving.';
  if(sel==='#wx-lat')touchedLat=true;else touchedLon=true;
  if(touchedLat&&touchedLon)setPending(false);
  warn();
 }});
 warn();
 const fill=(latitude,longitude,place,message,id)=>{
  if(id!==lookupSequence)return;
  filled=true;touchedLat=false;touchedLon=false;
  $('#wx-lat').value=(+latitude).toFixed(4);
  $('#wx-lon').value=(+longitude).toFixed(4);
  if(place)$('#wx-location').value=place;
  /* These coordinates are this place's, so the pending state is over. */
  setPending(false);
  note.textContent=message;
  warn();
 };
 const describe=h=>[h.name,h.admin1,h.admin2,h.country_code].filter(Boolean).join(', ');
 /*
  * An ambiguous answer is never filled in silently. Taking hits[0] is how the
  * device ended up reporting one town's weather under another town's name, and
  * a qualifier this geocoder cannot use leaves the whole world to choose from:
  * "Carnforth, Lancashire" matches nothing because a county is not a country or
  * a first-level area, and the bare name matches the English town and an Iowa
  * one. Show what matched, with the country, and let the user pick. Two places
  * can still share a name, a first-level area and a country, so a label that
  * would repeat falls back to its coordinates rather than showing two identical
  * buttons for different locations.
  */
 const offer=(hits,prefix,id)=>{
  if(id!==lookupSequence)return false;
  const labels=hits.map(describe),repeated=labels.map(l=>labels.filter(x=>x===l).length>1);
  note.innerHTML=esc(prefix)+' <strong>Choose the place:</strong> '+hits.map((h,i)=>
   `<button class="secondary-btn wx-candidate" data-index="${i}">${esc(repeated[i]
     ? labels[i]+` ${(+h.latitude).toFixed(2)}, ${(+h.longitude).toFixed(2)}` : labels[i])}</button>`).join(' ');
  /*
   * A choice is still pending: the coordinates on screen belong to whatever was
   * looked up before, so Save stays shut until one of these is picked -- and
   * stays shut through an edit, because bindDirty would otherwise re-enable it
   * and the name could be stored against those coordinates.
   */
  setPending(true);
  $$('.wx-candidate').forEach(button=>button.onclick=()=>{
   const hit=hits[+button.dataset.index]; if(!hit)return;
   fill(hit.latitude,hit.longitude,
        [hit.name,hit.admin1].filter(Boolean).join(', '),'Found '+describe(hit),id);
  });
  return true;
 };
 /*
  * A UK postcode is the input this geocoder cannot answer: it resolves place
  * names worldwide and US ZIP codes, and returns nothing at all for "PR1 2AB"
  * or "SW1A 1AA". The most natural thing to type for a UK home therefore
  * looked like a dead button while "78701" worked. postcodes.io is free,
  * needs no account, and answers a postcode directly.
  */
 const UK_POSTCODE=/^[A-Z]{1,2}[0-9][A-Z0-9]?\s?[0-9][A-Z]{2}$/i;
 /* A lookup in flight means the coordinates on screen may still belong to the
    previous place, so Save stays shut -- and the flag is what holds it shut:
    bindDirty re-enables the button on any edit, so the save handlers check this
    as well as the button's state. */
 const save=$('#save-wx');
 /*
  * Pending means "the coordinates on screen are not this place's yet". Save is
  * shut while it holds, and opened again when it clears -- the fields are filled
  * programmatically, so nothing else would re-enable the button.
  */
 const setPending=pending=>{if(!save)return;if(pending){save.dataset.lookupPending='1';save.disabled=true}else{delete save.dataset.lookupPending;save.disabled=false}};
 /*
  * Only the newest lookup may write anything, and the counter lives outside this
  * binding: a re-render binds the card again, and a response still in flight
  * from the previous binding must not land in the new one.
  */
 lookupSequence++;
 /* Not mid-lookup, and a request from an earlier binding is superseded -- but
    the button keeps the state the render gave it, so a fresh card still needs
    an edit (or a lookup) before it can be saved. */
 if(save)delete save.dataset.lookupPending;
 $('#wx-lookup').onclick=async()=>{
  const place=$('#wx-location').value.trim();
  if(!place){note.textContent='Enter a place first';return}
  /* This request's number: anything older must not write, and a re-bind bumps
     the sequence so a request from before the re-render cannot either. */
  const mine=++lookupSequence;
  filled=false;touchedLat=false;touchedLon=false;
  setPending(true);
  note.textContent='Looking up…';
  try{
   let postcodeMissed=false;
   if(UK_POSTCODE.test(place)){
    const pr=await fetch('https://api.postcodes.io/postcodes/'
                         +encodeURIComponent(place),{cache:'no-store'});
    if(pr.ok){
     const p=(await pr.json()).result||{};
     if(Number.isFinite(+p.latitude)&&Number.isFinite(+p.longitude)){
      fill(p.latitude,p.longitude,
           [p.postcode,p.admin_district||p.region||p.country].filter(Boolean).join(', '),
           `Found ${[p.postcode,p.admin_district||p.country||''].filter(Boolean).join(', ')}`,mine);
      return;
     }
    }
    postcodeMissed=pr.status===404;
   }
   /* Queried from this browser rather than the device: the daemon is a
      single bounded poll() loop with no threads, and a blocking lookup
      inside it would stall every other request. Explicit button, so no
      request leaves the browser unless it is asked for. */
   const search=async name=>{
    const r=await fetch('https://geocoding-api.open-meteo.com/v1/search?count=5&language=en&format=json&name='
                        +encodeURIComponent(name),{cache:'no-store'});
    return (await r.json()).results||[];
   };
   let used=place,dropped=false,hits=await search(place);
   /* The geocoder's qualifier has to be an exact country or first-level area,
      so "Carnforth, Lancashire" (a county, admin2) matches nothing while
      "Carnforth" and "Carnforth, England" do. Retry without the qualifier
      rather than reporting no match for a place that exists -- but the retry
      is offered, never accepted on the user's behalf, because the bare name can
      match a different region or country. */
   if(!hits.length&&place.includes(',')){
    used=place.split(',')[0].trim();
    if(used&&used!==place){hits=await search(used);if(hits.length)dropped=true;}
   }
   if(!hits.length){
    note.textContent=postcodeMissed
      ? 'That postcode was not found — a retired postcode is the usual reason. Check the spelling, or enter the town name.'
      : 'No match for that place. Check the spelling, or enter a town or city name (a UK postcode works too).';
    return;
   }
   if(dropped){offer(hits,`Nothing matched "${place}". Closest name matches:`,mine);return}
   if(hits.length>1){offer(hits,`${hits.length} places match "${place}".`,mine);return}
   const h=hits[0];
   fill(h.latitude,h.longitude,[h.name,h.admin1].filter(Boolean).join(', '),
        `Found ${describe(h)}`,mine);
  }catch(e){ if(mine===lookupSequence)note.textContent='Lookup failed: '+e.message; }
  /* Only a lookup that placed the coordinates ends the pending state: a miss, a
     failure or an offered list leaves them belonging to whatever was resolved
     before, so saving stays shut until the user resolves it. */
  finally{ if(mine===lookupSequence&&filled)setPending(false); }
 };
}
function bindWeather(a){
 if(a.unsupported||!$('#wx-provider'))return;
 /* The saved place, for the stale-coordinate guard below: bindWeatherLookup
    keeps its own copy, and this handler cannot see it. */
 const startLoc=(a.home_location||'').trim();
 $('#wx-location').value=a.home_location||'';
 $('#wx-lat').value=a.latitude||'';
 $('#wx-lon').value=a.longitude||'';
 bindDirty(['#wx-provider','#wx-location','#wx-lat','#wx-lon'],'#save-wx');
 bindWeatherLookup(a);
 $('#save-wx').onclick=()=>{
  const loc=$('#wx-location').value.trim();
  const lat=$('#wx-lat').value.trim(), lon=$('#wx-lon').value.trim();
  if(loc&&(!lat||!lon)){toast('Look up the coordinates first — an empty coordinate is ignored by the device',true);return}
  if(lookupPending()){toast('Finish the lookup first — the coordinates on screen are not for that place yet.',true);return}
  /* The same rule the Integrations renderer applies: a renamed place that keeps
     the old coordinates would report the old town's weather under the new name. */
  if(loc&&startLoc&&loc!==startLoc&&lat===(a.latitude||'')&&lon===(a.longitude||'')){
   toast('The place changed but the coordinates did not. Look them up before saving.',true);return}
  mutate('/assistant',{weather_provider:wxId($('#wx-provider').value),home_location:loc,
                       latitude:lat,longitude:lon},'Home location saved');};}
/*
 * Internet radio stations.
 *
 * The write format is flat and numbered (station_count, station_0_word, ...)
 * rather than an array: the C daemon reads JSON scalars by key and has no
 * array parser, and adding one for client-supplied nested data is exactly the
 * kind of code that turns into a buffer bug. Reads come back as a proper
 * array. The validation below mirrors the daemon's rules so a mistake is
 * pointed at before a request is made -- the server still decides, and its
 * message is what the toast shows when it refuses.
 */
const RADIO_MAX_STATIONS=32;
const RADIO_EXAMPLE={word:'groove',name:'Groove Salad',url:'http://ice1.somafm.com/groovesalad-128-mp3',enabled:true};
/* The word and the URL are trimmed before they are validated or sent, which
   satisfies the daemon's no-leading-or-trailing-space rule without making
   anyone hunt for an invisible character. */
function radioWordError(word,index,words){
 if(!word)return 'Every station needs a word';
 if(word.length>31)return 'The word must be under 32 characters';
 if(!/^[a-z0-9 -]+$/.test(word))return 'Use lowercase letters, digits, spaces and hyphens only';
 if(words.indexOf(word)!==index)return `Another station already uses the word “${word}”`;
 return '';}
function radioUrlError(url){
 if(!url)return 'Every station needs a stream URL';
 if(!/^https?:\/\//.test(url))return 'The stream URL must start with http:// or https://';
 if(url.length>511)return 'The stream URL must be under 512 characters';
 if(!/^[\x21-\x7e]+$/.test(url))return 'The stream URL cannot contain spaces or non-ASCII characters';
 return '';}
function radioNameError(name){return name.length>63?'The name must be under 64 characters':''}
function radioRowHtml(st,i){
 return `<div class="radio-row" data-radio-row>`+
  `<label class="field"><span>Word</span><input class="radio-word" value="${esc(st.word||'')}" placeholder="groove" spellcheck="false" aria-label="Station ${i+1} word"></label>`+
  `<label class="field"><span>Name</span><input class="radio-name" value="${esc(st.name||'')}" placeholder="Groove Salad" aria-label="Station ${i+1} name"></label>`+
  `<label class="field"><span>Stream URL</span><input class="radio-url" value="${esc(st.url||'')}" placeholder="https://" spellcheck="false" aria-label="Station ${i+1} stream URL"></label>`+
  `<label class="switch-row"><span>Enabled</span><input class="toggle-input radio-enabled" type="checkbox" ${st.enabled===false?'':'checked'} aria-label="Station ${i+1} enabled"><span class="switch" aria-hidden="true"></span></label>`+
  `<button class="secondary-btn radio-play" type="button" aria-label="Play station ${i+1}">Play</button>`+
  `<button class="danger-btn radio-remove" type="button" aria-label="Remove station ${i+1}">Remove</button>`+
  `<p class="error-text radio-row-error" hidden></p>`+
  `</div>`;}
function radioPanelBody(r){
 if(r.unsupported)return `<p class="muted">Stations are stored on the device and asked for by word.</p>${unsupported(r.unsupported)}`;
 const max=Number(r.max_stations)||RADIO_MAX_STATIONS;
 const stations=Array.isArray(r.stations)?r.stations:[];
 const seeded=!stations.length;
 return `<p class="muted">Each station has a <strong>word</strong> you say to ask for it — “play groove” — plus a display name and a stream URL. Words must be unique; up to ${max} stations.</p>`+
  (r.playback_supported?'':unsupported('Stations are saved but cannot be played yet — stream playback is not on this image.'))+
  (seeded?`<div class="notice"><strong>Example station</strong><span>The list is empty, so one example is filled in below: SomaFM Groove Salad. Treat the URL as an example to verify rather than a guaranteed-live stream — save it once you have checked it, or replace it with your own.</span></div>`:'')+
  `<div class="radio-list" id="radio-list">${(seeded?[RADIO_EXAMPLE]:stations).map(radioRowHtml).join('')}</div>`+
  `<div class="button-row">${action('Add station','radio-add')}`+
  `${r.playback_supported?action('Stop','radio-stop'):''}<span class="muted" id="radio-count"></span></div>`+
  `<p class="muted" id="radio-now" aria-live="polite"></p>`+
  saveButton('save-radio');}
function bindRadio(r){
 const list=$('#radio-list'),save=$('#save-radio');
 if(!list||!save)return;
 const max=Number(r.max_stations)||RADIO_MAX_STATIONS,stations=Array.isArray(r.stations)?r.stations:[];
 const rows=()=>$$('[data-radio-row]',list);
 const read=row=>({word:$('.radio-word',row).value.trim(),name:$('.radio-name',row).value.trim(),url:$('.radio-url',row).value.trim(),enabled:$('.radio-enabled',row).checked});
 function validate(){
  const current=rows(),values=current.map(read),words=values.map(v=>v.word);
  let first='';
  current.forEach((row,i)=>{
   const v=values[i],message=radioWordError(v.word,i,words)||radioUrlError(v.url)||radioNameError(v.name),box=$('.radio-row-error',row);
   box.textContent=message;box.hidden=!message;row.classList.toggle('invalid',!!message);
   if(message&&!first)first=message;});
  $('#radio-count').textContent=`${current.length} of ${max} stations`;
  return first;}
 /* Rows are added and removed, so the dirty listener goes on the container:
    input events from the fields inside it bubble up to it. */
 bindDirty(['#radio-list'],'#save-radio');
 list.addEventListener('input',validate);
 list.addEventListener('click',e=>{const b=e.target.closest('.radio-remove');if(!b)return;b.closest('[data-radio-row]').remove();save.disabled=false;validate()});
 /*
  * Playback resolves a station by the word the device has stored, not by what
  * is typed in the row -- so an edited or newly added row cannot be played
  * until it is saved, and saying so beats a 404 the user has to interpret.
  */
 const persisted=new Map(stations.map(st=>[st.word,st]));
 const sameStation=(a,b)=>a&&b&&a.word===b.word&&a.name===b.name&&a.url===b.url&&(a.enabled!==false)===(b.enabled!==false);
 function showNow(data){
  const now=$('#radio-now'),stop=$('#radio-stop');
  if(!now)return;
  const playing=data&&data.playing,url=(data&&data.playing_url)||'';
  const match=stations.find(st=>st.url===url);
  now.textContent=playing?('Playing '+(match?match.name||match.word:url)):'';
  if(stop)stop.hidden=!playing;}
 if(r.playback_supported)showNow(r);
 list.addEventListener('click',async e=>{
  const b=e.target.closest('.radio-play');
  if(!b)return;
  const row=b.closest('[data-radio-row]'),v=read(row),stored=persisted.get(v.word);
  if(!stored||!sameStation(stored,v)){toast(stored&&sameStation(stored,v)?'That station is switched off':'Save the station before playing it',true);return}
  if(state.busy)return;
  setBusy(true);
  try{showNow(await api('/integrations/radio/play',{method:'POST',body:JSON.stringify({word:v.word})}))}
  catch(err){toast(err.message,true)}
  finally{setBusy(false)}});
 const stopButton=$('#radio-stop');
 if(stopButton)stopButton.onclick=async()=>{
  if(state.busy)return;
  setBusy(true);
  try{showNow(await api('/integrations/radio/stop',{method:'POST',body:'{}'}))}
  catch(err){toast(err.message,true)}
  finally{setBusy(false)}};
 $('#radio-add').onclick=()=>{
  if(rows().length>=max){toast(`At most ${max} stations`,true);return}
  list.insertAdjacentHTML('beforeend',radioRowHtml({enabled:true},rows().length));
  save.disabled=false;validate();
  const added=rows().pop();if(added)$('.radio-word',added).focus();};
 save.onclick=async()=>{
  const problem=validate();
  if(problem){toast(problem,true);return}
  const values=rows().map(read),body={station_count:values.length};
  values.forEach((v,i)=>{body['station_'+i+'_word']=v.word;body['station_'+i+'_name']=v.name;body['station_'+i+'_url']=v.url;body['station_'+i+'_enabled']=v.enabled});
  if(state.busy)return;
  setBusy(true);
  try{await api('/integrations/radio',{method:'PUT',body:JSON.stringify(body)});toast(values.length===1?'1 station saved':values.length+' stations saved');await integrationsPage()}
  catch(e){toast(e.message,true)}
  finally{setBusy(false)}};
 /* The seeded example is not on the device yet, so it is unsaved work and the
    save button starts enabled; a list that came from the device is not. */
 if(!stations.length)save.disabled=false;
 validate();}
async function radioPanel(host){
 if($('.radio-stations',host))return;
 const r=await api('/integrations/radio').catch(e=>({unsupported:e.message}));
 if(!host.isConnected)return;
 host.insertAdjacentHTML('beforeend',collapsiblePanel('Internet radio',radioPanelBody(r),'radio-stations wide'));
 bindRadio(r);}
/*
 * integrations-ui.js renders the live Integrations page and never draws the
 * home-location card, so on the shipped UI there is nowhere to set a home
 * address at all. Add it here, high on the page, when the renderer that ran
 * did not already produce one.
 */
async function homeLocationPanel(host){
 if($('.weather-provider',host))return;
 const a=await api('/assistant').catch(e=>({unsupported:e.message}));
 const card=weatherCard(a);
 if(!card||!host.isConnected)return;
 const anchor=$('.voice-assistants',host);
 if(anchor)anchor.insertAdjacentHTML('afterend',card);else host.insertAdjacentHTML('afterbegin',card);
 bindWeather(a);}
/*
 * Both panels fetch before they insert, and a re-render can start during that
 * fetch -- the sign-in poll on this page does exactly that. Two invocations
 * would then both see no panel and both append one. Claim the grid
 * synchronously, before the first await, and drop the result if the grid it
 * was meant for has since been replaced.
 */
async function integrationsExtras(){
 const grid=$('.integration-grid',content),host=grid||content;
 if(!host)return;
 if(grid){if(grid.dataset.extras)return;grid.dataset.extras='1'}
 await homeLocationPanel(host);
 await radioPanel(host);}
/*
 * The Integrations page is rendered by integrations-ui.js, which loads after
 * this file and defines integrationsPage. Its own handlers
 * re-render by calling integrationsPage() again, so appending these panels
 * once from render() would lose them on the next save. Wrap that renderer
 * on first use: the inner re-renders resolve the same
 * global and so come back through the wrapper.
 */
function installIntegrationsExtras(){
 if(integrationsPage.extrasWrapped)return;
 const inner=integrationsPage,wrapped=async function(){const out=await inner.apply(this,arguments);await integrationsExtras();return out};
 wrapped.extrasWrapped=true;
 globalThis.integrationsPage=wrapped;}
/*
 * Per-integration copy. Spotify Connect needs its own line because the thing
 * that usually goes wrong is not the toggle: it needs a Premium account, and
 * the device only appears in the Spotify app once the daemon is running and on
 * the same network.
 *
 * Tidal is named here deliberately. It has no open Connect protocol -- it is
 * licensed to partner hardware and there is no public SDK -- so there is no
 * honest toggle to offer. Saying that plainly, next to the two transports that
 * do work for it, is more useful than a switch that could never function.
 */
function integrationBlurb(x){
 if(x.id==='rest')return 'Versioned local device API.';
 if(x.id==='spotify')return 'Appear as a speaker in the Spotify app. Requires a Spotify Premium account; playback is handled on the device and audio never leaves your network.';
 if(x.id==='airplay2')return 'Appear as an AirPlay 2 speaker. This is also how Tidal, Apple Music and anything else without an open protocol can play here \u2014 cast from the app.';
 if(x.id==='bluetooth')return 'Pair a phone or laptop and play to this device directly. A second route for apps with no open casting protocol, including Tidal.';
 if(x.id==='sendspin')return 'Join Music Assistant as a Sendspin speaker for synchronized multiroom audio. Pair it once with its token; volume follows Music Assistant both ways, and a mute there silences music but not alarms or timers.';
 return 'Optional local integration; no cloud connection required.';
}
/* One line of player status for the Sendspin card; the server name is the
   connected server's own, so it is escaped. */
function sendspinStateText(s){
 const server=s.server?esc(s.server):'Music Assistant';
 if(s.state==='unavailable')return 'Not installed in this image';
 if(s.state==='disabled')return 'Not configured';
 if(s.state==='starting')return 'Starting the player\u2026';
 if(s.state==='waiting')return s.discoverable?'Waiting for Music Assistant. This speaker is discoverable on your network.':'Starting network discovery\u2026';
 if(s.state==='playing')return 'Playing from '+server;
 return 'Connected to '+server+(s.paired?'':' (not paired yet)');
}
function integrationStatus(x){
 if(x.installed===false)return 'Not installed in this image';
 return x.enabled?'Enabled':'Not configured';
}
async function copyTextCompat(text){
  if(navigator.clipboard&&window.isSecureContext){await navigator.clipboard.writeText(text);return;}
  const area=document.createElement('textarea');area.value=text;area.setAttribute('readonly','');area.style.position='fixed';area.style.opacity='0';document.body.appendChild(area);area.select();
  if(!document.execCommand('copy'))throw new Error('Clipboard access is unavailable');
  document.body.removeChild(area);
}
/*
 * The upload cap is the daemon's, read from max_upload_bytes rather than
 * repeated here: a hard-coded "32 MiB" would go quietly wrong the day the
 * daemon's limit moved. The size shown beside it is the file currently
 * selected for upload -- the device does not report the size of the image
 * already installed in a slot, so that is not what this row claims.
 */
function updateSizeText(file,ota){
 const cap=Number(ota&&ota.max_upload_bytes)||0;
 const ceiling=Number(ota&&ota.max_upload_ceiling_bytes)||0;
 /* When the two differ it is free space doing the limiting, not the ceiling,
    and saying which one is the difference between "this build is too big" and
    "this device needs clearing out first". */
 const why=cap&&ceiling&&cap<ceiling?' — free space on the device, under the '+mib(ceiling)+' ceiling':'';
 const limit=cap?' of '+mib(cap)+' limit'+why:'';
 return (file?mib(file.size):'No file selected')+limit;}
function updateSizeShow(file,ota){
 const el=$('#update-size'); if(!el)return;
 const cap=Number(ota&&ota.max_upload_bytes)||0;
 el.textContent=updateSizeText(file,ota);
 el.className=file&&cap&&file.size>cap?'error-text':'';}
/*
 * The identity of the candidate an available update would install: the
 * immutable release tag the check resolved and the OTA digest the device
 * verifies the download against. The check record carries them only when a
 * completed check actually resolved an immutable candidate, so each is
 * described only when it is present. An older device, a stable candidate, a
 * failed check or a check that has not run leaves the version-only message
 * standing rather than implying an identity the device never resolved.
 */
function updateIdentity(ota){
 const tag=String(ota&&ota.resolved_release_tag||'').trim();
 const digest=String(ota&&ota.ota_sha256||'').trim();
 return {tag,digest,text:[tag?'release '+tag:'',digest?'SHA-256 '+digest:''].filter(Boolean).join(' · ')};}
function bootSlotPanel(boot={}){if(!boot||!boot.available)return '';const slot=String(boot.running_slot||'-').toUpperCase();const tries=(typeof boot.running_slot_tries==='number'&&boot.running_slot_tries>=0)?String(boot.running_slot_tries):'Unknown';const count=Number.isFinite(boot.boot_count)?boot.boot_count:0;if(boot.confirmed)return panel('Boot slot',`<dl class="facts"><dt>Confirmed slot</dt><dd>${esc(slot)}</dd><dt>Boots recorded</dt><dd>${count}</dd><dt>Service graph at first boot</dt><dd class="${boot.strict_graph?'connected':''}">${boot.strict_graph?'Complete':'Degraded'}</dd></dl><p class="muted">This slot is confirmed, so the bootloader keeps starting it. Recorded every boot; the history travels in the diagnostic bundle.</p>`);return panel('Boot slot',`<dl class="facts"><dt>Slot</dt><dd>${esc(slot)}</dd><dt>Confirmed</dt><dd>No</dd><dt>Bootloader retries left</dt><dd>${esc(tries)}</dd><dt>Boots recorded</dt><dd>${count}</dd><dt>Last check</dt><dd>${esc(boot.last_check||'unknown')}</dd></dl><p class="muted"><strong>Action needed.</strong> This slot has not been confirmed, and every boot consumes one of the bootloader's remaining retries. Once they run out the device stops starting and cannot be reached over ADB. Download the diagnostic bundle below <em>before</em> reinstalling, and reinstall the image if the retries are running low.</p>`,'wide')}
/* Appearance (#188): the setup wizard's colour scheme for the control centre, saved on the device. */
function languagePicker(){if(!window.LeI18n)return '';const saved=window.LeI18n.saved(),options=window.LeI18n.languages().map(l=>`<option value="${esc(l.code)}" ${l.code===saved?'selected':''}>${esc(l.name)}</option>`).join('');return `<label class="field"><span>${tr('settings.language','Language')}</span><select id="ui-language"><option value="" ${saved?'':'selected'}>${tr('settings.language_follow','Follow browser')}</option>${options}</select></label><p class="muted">${tr('settings.language_help','')}</p>`}
/* News on Overview (#121): switched here; the Overview shows no news panel while it is off. */
function newsSettingsPanel(n){if(!n)return '';return panel('Overview',toggle('Show LibreEcho News on Overview',!!n.enabled,'news-enabled',n.state==='unsupported')+`<p class="muted">Release and project news for LibreEcho. When it is on, the device fetches a small public file from dl.libreecho.org (or GitHub) about twice a day while you use the Overview; nothing about this device is sent.</p>`)}
function bindNewsSetting(){const box=$('#news-enabled');if(!box)return;box.onchange=async()=>{const on=box.checked;try{await api('/news',{method:'PUT',body:JSON.stringify({enabled:on})});toast(on?'News shown on Overview':'News hidden from Overview')}catch(e){box.checked=!on;toast(e.message,true)}}}
function appearancePanel(p){if(!p)return '';return panel('Appearance',languagePicker()+toggle('Use the setup colour scheme',p.ui_theme==='setup','ui-theme-setup')+`<p class="muted">Uses the darker setup-wizard palette across the control centre. It applies in dark mode; light mode keeps the classic light theme. The ☼ button in the header switches light and dark, and both choices are remembered on this device.</p>`+saveButton('save-appearance'))}
function bindAppearance(p){const language=$('#ui-language');if(language)language.onchange=()=>{window.LeI18n.set(language.value);location.reload()};const save=$('#save-appearance');if(!p||!save)return;/* Each render reflects what the device saved, so a failed save never changes the look. */if(window.leApplyAppearance)window.leApplyAppearance({ui_theme:p.ui_theme});bindDirty(['#ui-theme-setup'],'#save-appearance');save.onclick=()=>mutate('/ui/preferences',{ui_theme:$('#ui-theme-setup').checked?'setup':'classic'},'Appearance saved')}
/* Persistent local services (#170): the owner's own services under /data/libreecho/local, run by the Platform supervisor. */
const LOCAL_STATES={running:'Running','disabled':'Off','not-running':'The supervisor is not running yet; it starts once LibreEcho has finished starting.','skipped:boot-loop-guard':'Skipped on this boot: three boots in a row did not stay up. Switch off and on to try again from the next boot.','skipped:path-unsafe':'Skipped: /data/libreecho/local is not a plain directory.','unavailable':'Not available in this build.'};
function localServicesPanel(l){if(!l)return '';const rows=(l.services||[]).map(x=>`<dt>${esc(x.name)}</dt><dd class="${x.state==='running'?'connected':''}">${esc(x.state||'')}</dd>`).join('');return panel('Local services',toggle('Run my services from /data/libreecho/local',!!l.enabled,'local-services',!l.available||!l.path_safe)+`<p class="muted">Your own programs in <code>/data/libreecho/local/services</code> survive updates and start after LibreEcho is up. They run as root; a service that keeps crashing is stopped automatically. ${esc(LOCAL_STATES[l.state]||('State: '+(l.state||'unknown')))}</p>`+(rows?`<dl class="facts">${rows}</dl>`:'')+saveButton('save-local-services'))}
function bindLocalServices(l){const save=$('#save-local-services');if(!l||!save)return;bindDirty(['#local-services'],'#save-local-services');save.onclick=()=>mutate('/local-services',{enabled:$('#local-services').checked},$('#local-services').checked?'Local services switched on':'Local services switched off')}
async function systemPage(){const generation=state.renderGeneration,page=state.page;
  const [s,d,ota,features,provenance,boot,prefs,local,news]=await Promise.all([api('/system'),api('/device'),api('/system/update'),api('/system/features').catch(e=>({unsupported:e.message})),api('/provenance'),api('/system/boot').catch(()=>({available:false})),api('/ui/preferences').catch(()=>null),api('/local-services').catch(()=>null),api('/news').catch(()=>null)]);
  if(generation!==state.renderGeneration||page!==state.page)return;updateVersionDisplay(d,ota);
  const syncTime=s.last_sync_epoch?new Date(s.last_sync_epoch*1000).toLocaleString():'Never';
  const checkTime=ota.last_check_epoch?new Date(ota.last_check_epoch*1000).toLocaleString():tr('update.unchecked','Not checked');
  const successTime=ota.last_success_epoch?new Date(ota.last_success_epoch*1000).toLocaleString():tr('update.never','Never');
  const checkLabels={'not-checked':tr('update.unchecked','Not checked'),checking:tr('update.checking','Checking'),downloading:tr('update.downloading','Downloading'),'up-to-date':tr('update.currentVersion','Up to date'),'update-available':tr('update.available','Update available'),'update-held-after-rollback':tr('update.held','Held after rollback'),'reboot-pending':tr('update.restartReady','Ready to restart'),error:tr('update.failed','Check failed')};
  const errorLabels={asset_missing:tr('update.missing','Asset missing'),asset_access_denied:tr('update.denied','Asset access denied'),download_transport:tr('update.network','Network error'),downloaded_package_invalid:tr('update.invalid','Invalid signature or package'),install_failed:tr('update.installFailed','Installation failed'),update_already_pending:tr('update.pending','Update installed — restart to finish')};
  const checkResult=ota.check_status==='error'?(errorLabels[ota.check_error]||ota.check_error||tr('update.failed','Check failed')):(checkLabels[ota.check_status]||ota.check_status);
  const sourceStatus=ota.source_reachable==='true'?tr('update.online','Reachable'):ota.source_reachable==='false'?tr('update.offline','Unreachable'):tr('update.unchecked','Not checked');
  const sourceName=ota.source==='github-releases'?'GitHub Releases':ota.source||tr('update.unconfigured','Not configured');
  const installedVersion=ota.installed_version||d.os_version;
  const identity=updateIdentity(ota);
  const updateControls=ota.supported?`<input id="update-file" type="file" accept="application/x-tar,.tar" hidden>${select(tr('update.channelLabel','Update channel'),ota.channel||'stable','update-channel',['stable','dev'])}${toggle(tr('update.autoLabel','Install new updates automatically'),ota.automatic_updates,'automatic-updates')}<p class="muted">${esc(tr('update.autoHelp','Automatic installation is disabled by default and never restarts the device.'))}</p>${saveButton('save-update-settings')}${ota.allow_unsigned?toggle(tr('update.unsigned','Allow unsigned image (side-load a locally-built package)'),false,'allow-unsigned')+`<p class="muted">${esc(tr('update.unsignedHelp','Only applies to a manually selected update file; fetched updates always verify signatures.'))}</p>`:''}<div class="button-row">${!ota.pending_reboot?action(tr('update.check','Check for updates'),'check-update'):''}${ota.check_status==='update-available'&&!ota.pending_reboot?action(tr('update.install','Install update'),'install-update','primary-btn'):''}${action(tr('update.select','Select update file'),'select-update')}${ota.pending_reboot?action(tr('update.restart','Restart into update'),'restart-update','primary-btn'):''}</div><p id="update-name" class="muted">${ota.pending_version?esc(tr('update.ready','Version {version} is ready to boot.').replace('{version}',()=>ota.pending_version)):ota.check_status==='update-available'?esc(tr('update.found','Version {version} is available from GitHub Releases').replace('{version}',()=>ota.latest_version))+(identity.text?': '+esc(identity.text)+'.':'.'):tr('update.none','No update selected.')}</p>`:unsupported(tr('update.unsupported','Signed updates are unavailable on this development image.'));
  const featuresPanel=panel('Features',features.unsupported?unsupported(features.unsupported):
    toggle('Simulation',!!features.simulation,'feature-simulation')+
    `<p class="muted">Simulation renders a phrase with the device's own text-to-speech and plays it into the <strong>microphone</strong> path, so wake word detection, speech-to-text and the assistant handle it exactly as though it had been spoken in the room. Nothing is recorded and nothing leaves the device.</p><p class="muted">It is off by default and is meant for testing. Switching it on adds the Simulation page to the menu; switching it off hides that page again and the device refuses simulated audio.</p>`+
    toggle('HTTPS',!!features.https,'feature-https')+
    `<p class="muted">Serves the interface over TLS on port ${features.https_port||8443} using a certificate the device generates for itself and keeps in its own configuration folder. Plain HTTP stays available on the usual port, so a certificate problem can never lock you out.</p>`+
    (features.https?(features.https_active?
      `<dl class="facts"><dt>Status</dt><dd class="connected">Serving on port ${features.https_port}</dd><dt>Certificate expires</dt><dd>${esc(features.https_expires||'unknown')}</dd><dt>SHA-256 fingerprint</dt><dd class="mono wrap">${esc(features.https_fingerprint||'unknown')}</dd></dl>
       <p class="muted">Because the certificate is self-signed, browsers will warn on first visit. Check the fingerprint above matches the one the browser shows before accepting it &mdash; that is what confirms you are talking to this device and not something in between.</p>`:
      `<p class="muted">Switched on, but not yet serving: HTTPS binds its port when the daemon starts, so this takes effect after the next restart.</p>`):'')+
    (features.usb_role_supported?toggle('USB storage mode (experimental)',!!features.usb_host,'feature-usb-host')+
    `<p class="muted"><strong>Experimental, but it no longer costs the microphone.</strong> The pin that puts the port in host mode is also the enable line for the microphone array, and an earlier kernel drove it low, which left the codecs disabled. This firmware never drives it low, so a mounted drive and the wake word work at the same time &mdash; measured on hardware, with a full spoken turn while a drive was mounted.</p><p class="muted">Host mode reads a drive; device mode serves ADB, the only way in if the network drops. The port cannot do both.</p>`+
    `<p class="muted">The setting is temporary and resets to device mode on the next boot, keeping ADB available as the recovery path. Applies immediately &mdash; the Save button below is for Simulation only.</p>`+
    `<p class="muted">A drive already plugged in when storage mode turns on cannot be woken: it is already powered and only re-announces itself on a power cycle, which this board cannot perform. Turn storage mode on first, then insert the drive.</p>`+
    `<div id="usb-storage" class="usb-storage"></div>`:'')+
    saveButton('save-features'));
  content.innerHTML=`<div class="settings-grid">${appearancePanel(prefs)}${newsSettingsPanel(news)}${localServicesPanel(local)}${panel('Software',`<dl class="facts"><dt>OS version</dt><dd>${esc(d.os_version)}</dd><dt>Kernel</dt><dd>${esc(d.kernel)}</dd><dt>Time zone</dt><dd>${esc(timezoneText(s.timezone,s.timezone_name,s.timezone_source))}</dd><dt>NTP</dt><dd class="${s.ntp?'connected':''}">${s.ntp?'Synchronized':esc(s.ntp_state||'Unavailable')}</dd><dt>Last synchronization</dt><dd>${esc(syncTime)}</dd><dt>Clock source</dt><dd class="${s.clock_source?'connected':''}">${esc(s.clock_source||'unknown')}</dd><dt>RTC</dt><dd class="${s.rtc_available?'connected':''}">${s.rtc_available?(s.rtc_persisted?'Available · synchronized':'Available'):'Unavailable'}</dd><dt>Time servers</dt><dd>${esc(s.ntp_servers||'Not configured')}</dd></dl>`)}${bootSlotPanel(boot)}${panel(tr('update.title','System update'),`<dl class="facts"><dt>${esc(tr('update.installed','Installed version'))}</dt><dd>${esc(installedVersion)}</dd><dt>${esc(tr('update.latest','Latest version'))}</dt><dd>${esc(ota.latest_version||tr('update.unknown','Unknown'))}</dd>${identity.tag?`<dt>${esc(tr('update.tag','Release tag'))}</dt><dd class="mono wrap">${esc(identity.tag)}</dd>`:''}${identity.digest?`<dt>OTA SHA-256</dt><dd class="mono wrap">${esc(identity.digest)}</dd>`:''}<dt>${esc(tr('update.channel','Channel'))}</dt><dd>${esc(ota.channel||s.update_channel)}</dd><dt>${esc(tr('update.source','Source'))}</dt><dd>${esc(sourceName)}</dd><dt>${esc(tr('update.sourceStatus','Source status'))}</dt><dd class="${ota.source_reachable==='true'?'connected':''}">${esc(sourceStatus)}</dd><dt>${esc(tr('update.result','Check result'))}</dt><dd>${esc(checkResult)}</dd><dt>${esc(tr('update.last','Last checked'))}</dt><dd>${esc(checkTime)}</dd><dt>${esc(tr('update.success','Last successful check'))}</dt><dd>${esc(successTime)}</dd><dt>${esc(tr('update.auto','Automatic updates'))}</dt><dd>${ota.automatic_updates?tr('update.enabled','Enabled'):tr('update.off','Off')}</dd><dt>${esc(tr('update.current','Current slot'))}</dt><dd>${esc(ota.current_slot.toUpperCase())}</dd><dt>${esc(tr('update.inactive','Inactive slot'))}</dt><dd>${esc(ota.inactive_slot.toUpperCase())}</dd><dt>${esc(tr('update.state','Install state'))}</dt><dd>${esc(ota.state)}</dd><dt>${esc(tr('update.image','Update image'))}</dt><dd id="update-size">${updateSizeText(null,ota)}</dd><dt>${esc(tr('update.rollback','Rollback'))}</dt><dd>${ota.rollback_available?tr('update.canRollback','Available'):tr('update.noRollback','Unavailable')}</dd>${ota.rollback_version?`<dt>${esc(tr('update.lastRollback','Last rollback'))}</dt><dd>${esc(ota.rollback_version)}</dd>`:''}</dl><progress class="progress" max="100" value="${ota.progress}" aria-label="${esc(tr('update.progress','Update progress'))}"></progress>${updateControls}`)}${featuresPanel}${provenancePanel(provenance)}${panel('Configuration and diagnostics',`<input id="restore-file" type="file" accept="application/json,.json" hidden><div class="button-row">${action('Download configuration','backup','primary-btn')}${action('Restore configuration','restore')}${action('Download diagnostic bundle','export-diag','primary-btn')}${action('Copy health summary','copy-diag')}</div><p class="muted">Configuration exports are versioned JSON and exclude Wi-Fi passwords, authentication tokens, logs and live telemetry. Diagnostic bundles are bounded JSON with release identity and health evidence; SSIDs, addresses, owner identifiers, tokens, private paths, media metadata and signing material are omitted or redacted.</p>`,'wide')}</div>`;bindAppearance(prefs);bindNewsSetting();bindLocalServices(local);
  bindProvenanceCopy();
  if($('#save-update-settings')){bindDirty(['#automatic-updates','#update-channel'],'#save-update-settings');$('#save-update-settings').onclick=async()=>{const channel=$('#update-channel').value,automatic=$('#automatic-updates').checked;if(state.busy)return;setBusy(true);try{if(channel!==(ota.channel||'stable'))await api('/system/update/channel',{method:'PUT',body:JSON.stringify({channel})});if(automatic!==ota.automatic_updates)await api('/system/update/automatic',{method:'PUT',body:JSON.stringify({enabled:automatic})});toast('Update settings saved');await render()}catch(e){toast(e.message,true);await render()}finally{setBusy(false)}}}
  if($('#save-features')){bindDirty(['#feature-simulation','#feature-https'],'#save-features');$('#save-features').onclick=async()=>{if(state.busy)return;setBusy(true);try{const body={simulation:$('#feature-simulation').checked};const h=$('#feature-https');const hadHttps=!!state.features.https;if(h)body.https=h.checked;const saved=await api('/system/features',{method:'PUT',body:JSON.stringify(body)});applyFeatures(saved);toast(h&&h.checked!==hadHttps?(h.checked?'HTTPS enabled \u2014 restart to start serving it':'HTTPS disabled \u2014 takes effect after restart'):(saved.simulation?'Simulation enabled':'Simulation disabled'));await render()}catch(e){toast(e.message,true);await render()}finally{setBusy(false)}}}
  /* The role is a live hardware switch, deliberately outside the Save flow.
     It resets to device mode on reboot so ADB remains the recovery path. */
  if($('#feature-usb-host'))$('#feature-usb-host').onchange=()=>{
   const el=$('#feature-usb-host');
   if(el.checked&&!confirm('Switch the USB port to storage mode? (experimental)\n\n'
     +'The microphone keeps working: this firmware never drives the shared pin low, '
     +'so a mounted drive and the wake word coexist.\n\n'
     +'ADB does stop while host mode is active, because the port cannot read a drive and serve ADB at once. '
     +'The setting is temporary and resets to device mode on the next boot.')){
    el.checked=false;return}
   mutate('/system/features',{usb_host:el.checked},el.checked?'USB port switched to host mode':'USB port switched to device mode');};
  /*
   * The drive panel. Rendered only while host mode is on, because in device
   * mode there is nothing to read and saying "no disk" would suggest a fault
   * rather than the port simply doing its other job.
   */
  async function usbStorageRender(rel){
   const host=$('#usb-storage');
   if(!host)return;
   if(!$('#feature-usb-host')||!$('#feature-usb-host').checked){host.innerHTML='';return}
   host.innerHTML='<p class="muted">Looking for a drive…</p>';
   let d;
   try{ d=await api('/storage/usb'+(rel?'?path='+encodeURIComponent(rel):'')) }
   catch(e){ host.innerHTML=`<p class="error-text">${esc(e.message)}</p>`; return }
   if(!host.isConnected)return;
   if(!d.present){host.innerHTML=`<p class="muted">${esc(d.message||'No drive detected.')}</p>`;return}
   if(!d.mounted){
    host.innerHTML=`<div class="status-line"><span class="status-dot warn"></span><span>${esc(d.device||'disk')} found, but no filesystem could be mounted.</span></div>`;
    return}
   const total=Number(d.size_bytes)||0,used=Number(d.used_bytes)||0;
   const pct=total?Math.min(100,Math.round(used/total*100)):0;
   const crumbs=[];const parts=(d.rel_path||'').split('/').filter(Boolean);
   crumbs.push(`<button class="link-btn usb-crumb" data-rel="">Drive</button>`);
   parts.forEach((seg,i)=>crumbs.push(`<span class="usb-sep">/</span><button class="link-btn usb-crumb" data-rel="${esc(parts.slice(0,i+1).join('/'))}">${esc(seg)}</button>`));
   /* radiod decodes Layer III, and Ogg Opus when the image ships the decoder,
      so a Play button appears for .mp3 and for .opus/.ogg when Opus is
      advertised; anything else audio-looking says why rather than failing
      silently. */
   const formats=Array.isArray(d.playable_formats)?d.playable_formats.map(v=>String(v).toLowerCase()):['mp3'];const canMp3=formats.includes('mp3'),canOpus=formats.includes('opus');
   const AUDIO=/\.(mp3|aac|m4a|flac|wav|ogg|opus|wma)$/i;
   const OPUSEXT=/\.(opus|ogg)$/i;
   const rows=(d.entries||[]).slice().sort((a,b)=>(b.directory-a.directory)||a.name.localeCompare(b.name)).map(e=>{
    const sz=e.directory?'':bytes(e.size_bytes);
    const rel=(d.rel_path?d.rel_path+'/':'')+e.name;
    const nm=e.directory
      ? `<button class="link-btn usb-open" data-rel="${esc(rel)}">${esc(e.name)}/</button>`
      : esc(e.name);
    let act='';
    const playable=!e.directory&&(/\.mp3$/i.test(e.name)?canMp3:OPUSEXT.test(e.name)?canOpus:false);
    if(playable)act=`<button class="secondary-btn usb-play" data-rel="${esc(rel)}">Play</button>`;
    else if(!e.directory&&AUDIO.test(e.name)){const why=OPUSEXT.test(e.name)?'Opus decode is not available on this image':'This image decodes '+(canOpus?'MP3 and Opus':'MP3')+' only';act=`<span class="muted" title="${why}">not playable</span>`}
    return `<tr><td>${nm}</td><td class="num">${sz}</td><td class="usb-act">${act}</td></tr>`}).join('');
   /* Keep the open/closed state across re-renders: browsing into a folder
      re-renders, and a panel that snapped shut each time would be unusable. */
   const wasOpen=host.dataset.open==='1'||!host.dataset.open;
   host.innerHTML=
    `<details class="panel setting-panel usb-drive"${wasOpen?' open':''}>`+
    `<summary><h3>${esc(d.device||'Drive')} · ${bytes(total)}</h3>`+
    `<span class="integration-toggle" aria-hidden="true">Show details</span></summary>`+
    `<div class="integration-section-body">`+
    `<dl class="facts"><dt>Device</dt><dd>${esc(d.device||'')} · ${esc(d.partition||'')} · ${esc(d.filesystem||'')}</dd>`+
    `<dt>Capacity</dt><dd>${bytes(total)} total · ${bytes(used)} used · ${bytes(d.free_bytes)} free</dd></dl>`+
    `<div class="usb-bar"><span style="width:${pct}%"></span></div>`+
    `<p class="muted">Playable formats: <strong>${formats.map(f=>esc(f.toUpperCase())).join(', ')||'none'}</strong>. ${canOpus?'This image advertises an Opus decoder, so .opus and .ogg files can be played; other audio files are listed but cannot be decoded yet.':(canMp3?'Other audio files are listed but cannot be decoded on this image yet.':'No decoder is available on this image; audio files are listed but cannot be played.')}</p>`+
    `<div class="usb-path">${crumbs.join('')}</div>`+
    (rows?`<table class="usb-list"><thead><tr><th>Name</th><th class="num">Size</th><th></th></tr></thead><tbody>${rows}</tbody></table>`
         :'<p class="muted">This folder is empty.</p>')+
    `</div></details>`;
   const det=$('details',host);
   if(det)det.ontoggle=()=>{host.dataset.open=det.open?'1':'0'};
   $$('.usb-open,.usb-crumb',host).forEach(b=>b.onclick=()=>usbStorageRender(b.dataset.rel));
   $$('.usb-play',host).forEach(b=>b.onclick=async()=>{
    if(state.busy)return;
    setBusy(true);
    try{ await api('/storage/usb/play',{method:'POST',body:JSON.stringify({path:b.dataset.rel})});
         toast('Playing '+b.dataset.rel.split('/').pop()); }
    catch(err){ toast(err.message,true) }
    finally{ setBusy(false) }});
  }
  if($('#feature-usb-host')){
   const prev=$('#feature-usb-host').onchange;
   $('#feature-usb-host').onchange=e=>{prev(e);setTimeout(()=>usbStorageRender(''),1200)};
   usbStorageRender('');
  }
  if($('#check-update'))$('#check-update').onclick=()=>post('/system/update/check',{},'Update check completed');
  if($('#install-update'))$('#install-update').onclick=()=>confirm(`Install signed update ${ota.latest_version} to slot ${ota.inactive_slot.toUpperCase()}?`)&&post('/system/update/apply',{},'Update verified and installed');
  if($('#select-update'))$('#select-update').onclick=()=>$('#update-file').click();
  if($('#update-file'))$('#update-file').onchange=async e=>{
    const file=e.target.files[0];
    if(!file)return;
    $('#update-name').textContent=file.name;
    updateSizeShow(file,ota);
    if(ota.max_upload_bytes&&file.size>ota.max_upload_bytes){
      toast('Update is '+mib(file.size)+', over the '+mib(ota.max_upload_bytes)+' limit',true);
      e.target.value='';return}
    const unsigned=$('#allow-unsigned')?.checked;
    if(!confirm(`${unsigned?'Install unsigned update':'Install signed update'} ${file.name} to slot ${ota.inactive_slot.toUpperCase()}?${unsigned?' This bypasses signature verification.':''}`)){e.target.value='';return}
    setBusy(true);
    try{
      const headers={'Content-Type':'application/x-tar','X-LibreEcho-CSRF':state.csrf,...(state.token?{'Authorization':'Bearer '+state.token}:{}),...(unsigned?{'X-LibreEcho-Allow-Unsigned':'1'}:{})};
      const response=await fetch('/api/v1/system/update/upload',{method:'POST',headers,body:file});
      const body=await response.json();
      if(!response.ok||!body.ok){const detail=body.error?.reason?`${body.error.message||'Update installation failed'} (reason: ${body.error.reason})`:body.error?.message||'Update installation failed';throw new Error(detail);}
      toast('Update verified and installed');
      await systemPage();
    }catch(error){toast(error.message,true)}
    finally{setBusy(false);e.target.value=''}
  };
  if($('#restart-update'))$('#restart-update').onclick=()=>power('reboot','Restart into the update','Restart this LibreEcho device into the update?');
  $('#backup').onclick=async()=>{try{const config=await api('/config/export'),blob=new Blob([JSON.stringify(config,null,2)+'\n'],{type:'application/json'}),url=URL.createObjectURL(blob),a=document.createElement('a');a.href=url;a.download='libreecho-config.json';a.click();setTimeout(()=>URL.revokeObjectURL(url),1000);toast(config.partial?'Partial configuration downloaded; unsupported fields were omitted':'Configuration downloaded')}catch(e){toast(e.message,true)}};
  $('#restore').onclick=()=>$('#restore-file').click();
  $('#restore-file').onchange=async e=>{const file=e.target.files[0];if(!file)return;try{const config=JSON.parse(await file.text());if(!confirm('Restore this configuration? Current settings will be replaced.'))return;await post('/config/import',config,'Configuration restored');showPage('System')}catch(error){toast(error.message||'Invalid configuration file',true)}finally{e.target.value=''}};
  $('#export-diag').onclick=async()=>{try{const bundle=await api('/diagnostics/export',{method:'POST',body:'{}'});state.data.diagnosticBundle=bundle;const blob=new Blob([JSON.stringify(bundle,null,2)+'\n'],{type:'application/json'}),url=URL.createObjectURL(blob),a=document.createElement('a');a.href=url;a.download='libreecho-diagnostic-bundle.json';a.click();setTimeout(()=>URL.revokeObjectURL(url),1000);toast('Redacted diagnostic bundle downloaded')}catch(e){toast(e.message,true)}};
  $('#copy-diag').onclick=async()=>{try{const bundle=state.data.diagnosticBundle||await api('/diagnostics/export',{method:'POST',body:'{}'});state.data.diagnosticBundle=bundle;await copyTextCompat(bundle.summary||'LibreEcho diagnostic summary unavailable');toast('Health summary copied')}catch(e){toast(e.message,true)}};
}
/*
 * A check is not simply ok or broken. The daemon reports "degraded" when an
 * adapter is running but unhealthy, "unavailable" when the hardware is absent
 * from this image, and "development" on the mock backend where the question
 * does not apply. Only "ok" ever set a class, so the other three rendered
 * identically in the default red -- which made a mock backend look like a
 * failing device. Grade them, and repeat the worst grade on the heading so the
 * panel reads at a glance instead of row by row.
 */
const DIAGNOSTIC_GRADES={ok:'ok',development:'idle',degraded:'warn',unavailable:'warn'};
function diagnosticGrade(status){const g=DIAGNOSTIC_GRADES[status];return g===undefined?'bad':g}
function diagnosticsPanel(d){
 const checks=Array.isArray(d&&d.checks)?d.checks:[];
 const count=g=>checks.filter(x=>diagnosticGrade(x.status)===g).length;
 const bad=count('bad'),warn=count('warn');
 const grade=bad?'bad':warn?'warn':checks.length?'ok':'idle';
 const summary=bad?`${bad} failing`:warn?`${warn} needs attention`:checks.length?'all healthy':'no checks reported';
 return panel(`<span class="status-dot ${grade}"></span>Diagnostic checks<small class="diag-summary">${esc(summary)}</small>`,
  checks.map(x=>`<div class="status-line"><span class="status-dot ${diagnosticGrade(x.status)}"></span><span>${esc(x.name)}</span><strong>${esc(x.status)}</strong></div>`).join('')
  ||'<p class="muted">The device reported no diagnostic checks.</p>');
}
async function logsPage(){const generation=state.renderGeneration,page=state.page;const [l,d]=await Promise.all([api('/logs'),api('/diagnostics')]);const clock=l.entries.some(x=>Number(x.timestamp)<1577836800)?'Device clock unset; relative boot time is shown where available':'Device clock available';if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`${panel('Service logs',`<div class="log-toolbar"><input id="log-filter" placeholder="Filter logs" aria-label="Filter logs">${action('Refresh','log-refresh')}${action('Download kernel log','kernel-log-download')}</div><div class="log-viewer" id="log-viewer">${l.entries.length?l.entries.map(x=>`<div data-log="${esc(x.message.toLowerCase())}"><time>${logTime(x.timestamp,x.boot_seconds)}</time><span class="level ${x.level}">${x.level}</span><span>${esc(x.message)}</span></div>`).join(''):'<p class="muted">No logs available.</p>'}</div><p class="muted">Source: ${esc(l.source||'web-memory')}; bounded to ${l.capacity} entries. ${clock}. Relative time is from boot; secrets are redacted before logging.</p>`)}<div class="settings-grid diagnostics">${diagnosticsPanel(d)}${panel('Mock fault injection',state.data.status?.simulated?`<p class="muted">Use <code>tools/mockctl.sh</code> with <code>--dev-controls</code> to inject deterministic faults.</p>${action('Fail next Wi-Fi scan','fail-wifi','danger-btn')}`:unsupported('Fault injection is only available in mock development builds.'))}</div>`;$('#log-filter').oninput=e=>$$('[data-log]').forEach(x=>x.hidden=!x.dataset.log.includes(e.target.value.toLowerCase()));$('#log-refresh').onclick=render;$('#kernel-log-download').onclick=async()=>{try{const res=await fetch('/api/v1/diagnostics/kernel.log',{headers:{...(state.token?{'Authorization':'Bearer '+state.token}:{})}});if(!res.ok)throw new Error('Kernel log unavailable ('+res.status+')');const text=await res.text();const blob=new Blob([text],{type:'text/plain'}),url=URL.createObjectURL(blob),a=document.createElement('a');a.href=url;a.download='libreecho-kernel-'+new Date().toISOString().replace(/[:.]/g,'-')+'.log';a.click();setTimeout(()=>URL.revokeObjectURL(url),1000);toast('Kernel log downloaded ('+(text?text.split(String.fromCharCode(10)).length-1:0)+' lines)')}catch(e){toast(e.message,true)}};if($('#fail-wifi'))$('#fail-wifi').onclick=()=>post('/dev/mock',{action:'fail-next',value:'wifi-scan'},'Next Wi-Fi scan will fail')}
async function aboutPage(){const generation=state.renderGeneration,page=state.page;const p=await api('/provenance').catch(()=>({os_version:'unavailable',source_commit:'unavailable',source_digest:'unavailable',transaction_state:'none',last_transaction_result:'unavailable',components:[]}));if(generation!==state.renderGeneration||page!==state.page)return;content.innerHTML=`<div class="settings-grid">${panel('LibreEcho',`<div class="about-intro"><div><img class="about-mark" src="/assets/mark.svg" alt="LibreEcho mark"><p>Open source voice-assistant software built for privacy, repairability and local control.</p></div><dl class="facts"><dt>OS version</dt><dd>${esc(p.os_version||'unavailable')}</dd><dt>Web API</dt><dd>v1</dd><dt>Frontend</dt><dd>Dependency-free HTML, CSS and JavaScript</dd><dt>Daemon</dt><dd>Portable C99</dd><dt>Licence</dt><dd>MIT</dd></dl></div>`,'wide')}${provenancePanel(p)}${panel('Hardware independence',`<p class="muted">The same frontend API works with both the realistic mock backend and the conservative Linux hardware adapter.</p><div class="privacy-callout">Open. Private. Yours.</div>`)}${panel('Supported devices',`<p class="muted">Confirmed models have been booted and used with LibreEcho on real hardware. Likely models share the MT8163 platform and the Amonet exploit path, but have not been tried — treat them as untested.</p>`+specTable(['Device','Codename','SoC','Status'],[ ['Echo (2nd generation)','radar_puffin','MT8163','Confirmed'],['Echo Dot (2nd generation)','biscuit_puffin','MT8163','Confirmed'],['Echo Plus (1st generation)','knight_puffin','MT8163','Likely, untested'],['Echo Show 5 (1st generation)','crown_puffin','MT8163','Likely, untested'],['Echo Spot','pumpkin_puffin','MT8163','Likely, untested'],['Echo Input','gemini_puffin','MT8163','Likely, untested']])+`<p class="muted">Nothing outside this list is supported. Other Echo generations use different SoCs and have no known install path, so LibreEcho cannot be put on them today.</p>`)}</div>`;bindProvenanceCopy()}
/*
 * Timers.
 *
 * Countdowns are shown as time remaining rather than a due time: the device
 * has no battery-backed clock, so a countdown started before NTP lands has a
 * due time that is decades wrong while its remaining time is always right.
 */
function sayLeft(s){if(s<=0)return'due';const h=Math.floor(s/3600),m=Math.floor((s%3600)/60),sec=s%60;if(h)return m?`${h}h ${m}m`:`${h}h`;if(m)return sec?`${m}m ${sec}s`:`${m}m`;return`${sec}s`}
const TIMER_FORM_IDS=['timer-minutes','timer-label','alarm-time','alarm-label'];
function timerFormDraft(){const minutes=$('#timer-minutes'),label=$('#timer-label');if(!minutes&&!label)return null;const active=document.activeElement;return{minutes:minutes?.value||'',label:label?.value||'',alarmTime:$('#alarm-time')?.value||'',alarmLabel:$('#alarm-label')?.value||'',focused:TIMER_FORM_IDS.includes(active?.id)?active.id:''}}
function restoreTimerForm(draft){if(!draft)return;const minutes=$('#timer-minutes'),label=$('#timer-label'),alarmTime=$('#alarm-time'),alarmLabel=$('#alarm-label');if(minutes)minutes.value=draft.minutes;if(label)label.value=draft.label;if(alarmTime&&draft.alarmTime)alarmTime.value=draft.alarmTime;if(alarmLabel)alarmLabel.value=draft.alarmLabel||'';if(draft.focused)$('#'+draft.focused)?.focus()}
function utf8Bytes(value){return new TextEncoder().encode(value).length}
function scheduleTimerRefresh(draft=null){const generation=state.renderGeneration;state.timer=setTimeout(()=>{if(state.page==='Timers'&&generation===state.renderGeneration)return timersPage(draft)},1000)}
async function timersPage(draft=null){
const generation=state.renderGeneration;
let t;
try{t=await api('/timers')}catch(error){if(state.page!=='Timers'||generation!==state.renderGeneration)return;if(!state.timerViewReady){content.innerHTML=panel('Timers','<div class="panel loading">Loading timer service…</div>');state.timerViewReady=true}scheduleTimerRefresh(timerFormDraft()||draft);return}
 if(state.page!=='Timers'||generation!==state.renderGeneration)return;
 const liveDraft=timerFormDraft()||draft;
 /* The native time picker and the repeat list close when their field is rebuilt, so the once-a-second refresh leaves the page alone while either has focus (#385). */
 if(['alarm-time','alarm-days'].includes(document.activeElement?.id)){scheduleTimerRefresh(liveDraft);return}
 if(!t.available){content.innerHTML=panel('Timers',`<div class="empty-state"><p>The timer service is not running on this device.</p></div>`);state.timerViewReady=true;scheduleTimerRefresh(liveDraft);return}
 /* Alarms have their own list with the clock time (the server supplies it in
    the device zone); the countdown table keeps countdowns only. */
 const alarms=(t.timers||[]).filter(x=>x.kind==='alarm');
 const reminders=(t.timers||[]).filter(x=>x.kind==='reminder');
 const countdowns=(t.timers||[]).filter(x=>x.kind!=='alarm'&&x.kind!=='reminder');
 const rows=countdowns.map(x=>`<tr><td>${esc(x.label||'Timer')}</td><td>${x.state==='ringing'?'<strong>ringing</strong>':esc(sayLeft(x.seconds_remaining))}</td><td class="right">${x.state==='pending'?`<button class="link-btn" data-cancel="${x.id}">Cancel</button>`:''}</td></tr>`).join('');
 const alarmDays=d=>({'':'Once','sun,mon,tue,wed,thu,fri,sat':'Every day','mon,tue,wed,thu,fri':'Weekdays','sat,sun':'Weekends'})[d]||esc(d);
 const alarmRows=alarms.map(a=>`<tr><td>${esc(a.time||'')}</td><td>${esc(a.label||'Alarm')}</td><td>${esc(alarmDays(a.days||''))}</td><td>${a.state==='ringing'?'<strong>ringing</strong>':'in '+esc(sayLeft(a.seconds_remaining))}</td><td class="right">${a.state==='pending'?`<button class="link-btn" data-cancel-alarm="${a.id}">Cancel</button>`:''}</td></tr>`).join('');
 const reminderRows=reminders.map(a=>`<tr><td>${esc(a.time||'')}</td><td>${esc(a.label||'Reminder')}</td><td>${esc(alarmDays(a.days||''))}</td><td class="right">${a.state==='pending'?`<button class="link-btn" data-cancel-reminder="${a.id}">Cancel</button>`:''}</td></tr>`).join('');
 state.timerViewReady=true;
 content.innerHTML=`<div class="settings-grid">${panel('Timers',
   (countdowns.length
     ?`<table class="data-table"><thead><tr><th>Name</th><th>Remaining</th><th></th></tr></thead><tbody>${rows}</tbody></table>`
     :`<div class="empty-state"><p>No timers set.</p></div>`)
   +(t.ringing>0?`<div class="button-row">${action('Stop ringing','dismiss-timers','primary-btn')}${alarms.some(a=>a.state==='ringing')?action('Snooze alarm','snooze-alarms'):''}</div>`:'')
   +(t.missed>0?`<p class="muted">${t.missed} timer${t.missed===1?'':'s'} came due while the device was off and ${t.missed===1?'was':'were'} not rung.</p>`:''))}
  ${panel('Reminders',
   (reminders.length
     ?`<table class="data-table"><thead><tr><th>Time</th><th>Reminder</th><th>Repeat</th><th></th></tr></thead><tbody>${reminderRows}</tbody></table>`
     :`<div class="empty-state"><p>No reminders set.</p></div>`)
   +`<label class="field"><span>Time (24-hour)</span><input id="reminder-time" type="time" value="08:00"></label><label class="field"><span>Repeat</span><select id="reminder-days"><option value="">Once</option><option value="daily">Every day</option><option value="weekdays">Weekdays</option><option value="weekends">Weekends</option></select></label><label class="field"><span>Reminder text</span><input id="reminder-label" type="text" placeholder="take the pills"></label><div class="button-row">${action('Set reminder','add-reminder','primary-btn')}</div><p class="muted">The device says the reminder aloud at its time, and it survives a restart. Reminders can also be set by voice: “remind me to take the pills at 6pm”.</p>`)}
  ${panel('New timer',`<label class="field"><span>Minutes</span><input id="timer-minutes" type="number" min="1" max="1440" value="10"></label><label class="field"><span>Name (optional)</span><input id="timer-label" type="text" placeholder="pasta"></label><div class="button-row">${action('Start timer','add-timer','primary-btn')}</div><p class="muted">Optional name: up to 47 UTF-8 bytes. Timers can also be set by voice: “set a timer for ten minutes”.</p>`)}
  ${panel('Alarms',
   (alarms.length
     ?`<table class="data-table"><thead><tr><th>Time</th><th>Name</th><th>Repeat</th><th>Status</th><th></th></tr></thead><tbody>${alarmRows}</tbody></table>`
     :`<div class="empty-state"><p>No alarms set.</p></div>`)
   +`<label class="field"><span>Time (24-hour)</span><input id="alarm-time" type="time" value="07:00"></label><label class="field"><span>Repeat</span><select id="alarm-days"><option value="">Once</option><option value="daily">Every day</option><option value="weekdays">Weekdays</option><option value="weekends">Weekends</option></select></label><label class="field"><span>Name (optional)</span><input id="alarm-label" type="text" placeholder="wake up"></label><div class="button-row">${action('Set alarm','add-alarm','primary-btn')}</div><p class="muted">An alarm rings at the next time that clock reading comes round, in the device time zone, and survives a restart. A repeating alarm keeps its days after it rings. Snooze gives it another five minutes. Alarms can also be set by voice: “set an alarm for 7am”.</p>`)}</div>`;
 restoreTimerForm(liveDraft);
 $('#add-timer').onclick=()=>{
  const minutes=+$('#timer-minutes').value,label=$('#timer-label').value||'';
  if(!(minutes>=1)){toast('Enter a length of at least one minute',true);return}
  if(utf8Bytes(label)>47){toast('Timer name must be no longer than 47 UTF-8 bytes',true);return}
  post('/timers',{seconds:Math.round(minutes*60),label},'Timer started')};
 $('#add-reminder').onclick=()=>{
  const time=$('#reminder-time').value||'',label=$('#reminder-label').value||'';
  if(!/^\d{2}:\d{2}$/.test(time)){toast('Choose a time for the reminder',true);return}
  const days=$('#reminder-days')?.value||'';
  post('/reminders',days?{time,label,days}:{time,label},'Reminder set')};
$('#add-alarm').onclick=()=>{
  const time=$('#alarm-time').value||'',label=$('#alarm-label').value||'';
  if(!/^\d{2}:\d{2}$/.test(time)){toast('Choose a time for the alarm',true);return}
  if(utf8Bytes(label)>47){toast('Alarm name must be no longer than 47 UTF-8 bytes',true);return}
  const days=$('#alarm-days')?.value||'';
  post('/alarms',days?{time,label,days}:{time,label},'Alarm set')};
 const stop=$('#dismiss-timers');if(stop)stop.onclick=()=>post('/timers/dismiss',{},'Stopped');
 const snooze=$('#snooze-alarms');if(snooze)snooze.onclick=()=>post('/alarms/snooze',{},'Alarm snoozed for five minutes');
 content.querySelectorAll('[data-cancel]').forEach(b=>{b.onclick=()=>del('/timers/'+b.dataset.cancel,'Timer cancelled')});
 content.querySelectorAll('[data-cancel-alarm]').forEach(b=>{b.onclick=()=>del('/alarms/'+b.dataset.cancelAlarm,'Alarm cancelled')});
content.querySelectorAll('[data-cancel-reminder]').forEach(b=>{b.onclick=()=>del('/timers/'+b.dataset.cancelReminder,'Reminder cancelled')});
 scheduleTimerRefresh()}
async function render(){(state.renderGeneration=(state.renderGeneration||0)+1);const generation=state.renderGeneration,page=state.page;clearTimeout(state.timer);clearTimeout(state.lampTimer);clearTimeout(state.doaTimer);content.innerHTML='<div class="panel loading">'+tr('status.loading','Loading device state…')+'</div>';try{if(state.page==='Overview')await overview();else if(state.page==='Device')await devicePage();else if(state.page==='Users')await usersPage();else if(state.page==='Audio')await audioPage();else if(state.page==='Timers')await timersPage();else if(state.page==='Nursery')await nurseryPage();else if(state.page==='Wake Word')await wakePage();else if(state.page==='Simulation')await simulationPage();else if(state.page==='LED & Buttons')await ledPage();else if(state.page==='Network')await networkPage();else if(state.page==='Bluetooth')await bluetoothPage();else if(state.page==='Privacy')await privacyPage();else if(state.page==='Integrations'){installIntegrationsExtras();await integrationsPage()}else if(state.page==='System')await systemPage();else if(state.page==='Logs')await logsPage();else await aboutPage()}catch(e){if(generation!==state.renderGeneration||page!==state.page)return;if(document.body.classList.contains('auth-pending'))markStartupUnavailable();errorView(e)}if(generation!==state.renderGeneration||page!==state.page)return;applyCssVars(content);if(state.page==='Overview')state.timer=setTimeout(refreshOverview,5000);else if(state.page==='Audio'||state.page==='LED & Buttons')state.lampTimer=setTimeout(refreshMuteLamp,5000)}
function showPage(name,updateRoute=true){let corrected=false;if(!descriptions[name]||!navItems().some(([n])=>n===name)){name='Overview';corrected=true}if(state.page==='Nursery'&&name!=='Nursery')stopBabyStream();state.page=name;const path='/'+pageSlug(name);
 /* A route to a page that is not in the menu is not a route. Replace it, so a
    reload or a back button does not land on it again. */
 if(location.pathname!==path){if(corrected)history.replaceState(null,'',path);else if(updateRoute)history.pushState(null,'',path)}$$('.nav-item').forEach(x=>x.classList.toggle('active',x.dataset.page===name));$('#page-title').textContent=tr('nav.'+name,name);$('#page-subtitle').textContent=tr('desc.'+name,descriptions[name]);setDocumentTitle();document.body.classList.remove('nav-open');return render()}
renderNav();
$('#reboot').onclick=()=>power('reboot','Reboot');$('#theme').onclick=()=>{const light=document.body.classList.toggle('light');localStorage.setItem('libreecho-theme',light?'light':'dark');$('#theme').textContent=light?'☾':'☼';/* Remember the choice on the device too (#188), so it follows the owner across browsers and address changes. Best effort: signed out or offline keeps the browser choice. */if(state.csrf)api('/ui/preferences',{method:'PUT',body:JSON.stringify({color_mode:light?'light':'dark'})}).catch(()=>{})};$('#menu').onclick=()=>document.body.classList.toggle('nav-open');
$('#update-available').onclick=()=>showPage('System');
window.addEventListener('popstate',()=>showPage(pageFromLocation(),false));
if(localStorage.getItem('libreecho-theme')==='light'){document.body.classList.add('light');$('#theme').textContent='☾'}
function updateAuthControl(){const b=$('#auth-control');if(!b)return;if(state.authMode==='development-disabled'){b.textContent='Dev access';b.title='Authentication is disabled for this development image';b.disabled=true;return}b.disabled=false;b.title=state.token?'Sign out':'Sign in';b.textContent=state.token?`${state.username||'Signed in'} · Sign out`:'Sign in'}
function clearSession(){state.token='';state.username='';sessionStorage.removeItem('libreecho-token');sessionStorage.removeItem('libreecho-username');updateAuthControl()}
function redirectToLogin(){clearSession();if(location.pathname!=='/login')location.replace('/login')}
async function ensureAuth(c){state.authMode=c.authentication;updateAuthControl();if(c.authentication!=='users'&&c.authentication!=='bearer-token'){return}if(!state.token){redirectToLogin();throw new Error('Sign in is required')}try{const current=await api('/auth');state.username=current.username||state.username||'token';sessionStorage.setItem('libreecho-username',state.username);updateAuthControl()}catch(_){redirectToLogin();throw new Error('Your session is no longer valid')}}
async function signOut(){if(!state.token){redirectToLogin();return}try{await api('/auth/logout',{method:'POST',body:'{}'})}catch(_){/* The local session is cleared even if the server is unreachable. */}finally{redirectToLogin()}}
$('#auth-control').onclick=()=>state.token?signOut():redirectToLogin();
/* =========================================================================
 * 0.14 feature batch: LED idle/sleep, nursery sounds, USB Opus, recent voice,
 * network recovery. Every dynamic value is rendered through esc(); the
 * asynchronous history collection/detail/clear requests are generation-scoped
 * so a stale response can never overwrite a newer page.
 * ========================================================================= */
const IDLE_MODES=[['indicator','Green front light (default)'],['off','All off'],['always','Whole ring on'],['aurora','Aurora (slow colour cycle)']];
const SLEEP_MODES=[['off','Off'],['solid','Solid dim'],['pulse','Slow pulse']];
const NOISE_SOURCES=[['white','White noise'],['pink','Pink noise'],['brown','Brown noise'],['heartbeat','Heartbeat']];
const SLEEP_PERIODS=[[3000,'3 s'],[5000,'5 s'],[8000,'8 s'],[12000,'12 s'],[15000,'15 s']];
const SLEEP_TIMERS=[[0,'No timer'],[15,'15 min'],[30,'30 min'],[60,'1 hour'],[120,'2 hours'],[480,'8 hours'],[720,'12 hours']];
function opt(value,label,current){return `<option value="${esc(value)}" ${String(value)===String(current)?'selected':''}>${esc(label)}</option>`}
function sleepLightHtml(sl){
 const s=sl||{},mode=s.mode||'off';
 const activeLine=s.active?(Number(s.remaining_ms)>0?`Active · ${Math.ceil(Number(s.remaining_ms)/60000)} minute(s) left`:'Active'):'Not active';
 return panel('Sleep light',
  `<p class="muted">A very dim light while you sleep. The brightness ceiling is deliberately low so it never lights the room. This drives the light ring only — the master volume is untouched.</p>`+
  `<label class="field"><span>Sleep light</span><select id="led-sleep-mode">${SLEEP_MODES.map(([v,l])=>opt(v,l,mode)).join('')}</select></label>`+
  `<label class="field range-field"><span>Brightness: <output>${Number(s.brightness??6)}%</output></span><input id="led-sleep-brightness" type="range" min="0" max="20" value="${Number(s.brightness??6)}"></label>`+
  `<label class="field"><span>Pulse period</span><select id="led-sleep-period">${SLEEP_PERIODS.map(([v,l])=>opt(v,l,s.period_ms??6000)).join('')}</select></label>`+
  `<label class="field"><span>Sleep timer</span><select id="led-sleep-timer">${SLEEP_TIMERS.map(([v,l])=>opt(v,l,s.timer_minutes??0)).join('')}</select></label>`+
  toggle('Restore sleep light after a restart',!!s.restore_on_boot,'led-sleep-restore')+
  `<dl class="facts"><dt>Status</dt><dd class="${s.active?'connected':''}">${esc(activeLine)}</dd></dl>`+
  saveButton('save-led-sleep'),'wide');
}
function outputDiagHtml(o){
 o=o||{};
 const pct=Number(o.max_load)>0?Math.round(Number(o.frame_load||0)/Number(o.max_load)*100):null;
 return panel('Output limiting',
  `<p class="muted">The ring spends a bounded amount of power on each animation frame. When a scene would exceed that budget the output is limited rather than driving the ring harder.</p>`+
  `<dl class="facts"><dt>Effective brightness</dt><dd>${Number(o.effective_brightness??0)}%</dd>`+
  `<dt>Frame load</dt><dd>${Number(o.frame_load??0)}${pct===null?'':' of '+Number(o.max_load)+' ('+pct+'%)'}</dd>`+
  `<dt>Frame limited</dt><dd class="${o.limited?'warn':''}">${o.limited?'Yes — output reduced to fit the budget':'No'}</dd>`+
  `<dt>Slew limited</dt><dd class="${o.slew_limited?'warn':''}">${o.slew_limited?'Yes — bright transitions are ramped':'No'}</dd></dl>`);
}
function musicDiagHtml(m){
 m=m||{};
 return panel('Music visualiser',
  `<dl class="facts"><dt>Scene active</dt><dd class="${m.active?'connected':''}">${m.active?'Yes':'No'}</dd>`+
  `<dt>Grammar</dt><dd>${esc(m.grammar||'none')}</dd>`+
  `<dt>Effect</dt><dd>${esc(m.effect||'none')}</dd>`+
  `<dt>Producer session</dt><dd>${Number(m.session??0)}</dd></dl>`);
}
/* Idle auto-off (#323): minutes of inactivity before the idle light goes dark; 0 keeps it on. */
const IDLE_AUTO_OFF=[[0,'Never'],[5,'5 minutes'],[10,'10 minutes'],[30,'30 minutes'],[60,'1 hour']];
function ledBasePanels(l){
 const idle=l.idle_mode||'indicator';
 return panel('Idle behaviour',
  `<label class="field"><span>When the ring is idle</span><select id="led-idle-mode">${IDLE_MODES.map(([v,lab])=>opt(v,lab,idle)).join('')}</select></label>`+
  `<p class="muted">Green front light (the default) lights the two front LEDs dimly in green so you can see the device is on and listening for the wake word. All off keeps the ring dark until something happens. Whole ring on keeps the ring lit in the chosen colour. Aurora slowly cycles the whole ring through green, gold and amber at the chosen brightness, staying clear of the colours used for listening, mute and alerts. Wake word, volume and alerts light the ring in every mode.</p>`+
  `<label class="field"><span>Turn the idle light off after</span><select id="led-idle-auto-off">${IDLE_AUTO_OFF.map(([v,lab])=>opt(String(v),lab,String(l.idle_auto_off_minutes||0))).join('')}</select></label>`+
  `<p class="muted">After this long with nothing happening the idle light goes dark; a button press, the wake word, playback or a volume change brings it back. Mute, setup and errors always show.${idle==='off'?' Has no effect while the idle ring is All off.':''}${l.idle_asleep?' The idle light is off now.':''}</p>`+
  saveButton('save-led-idle'))+
  sleepLightHtml(l.sleep_light)+
  outputDiagHtml(l.output)+
  musicDiagHtml(l.music);
}
function bindLedBase(){
 const idle=$('#save-led-idle');
 if(idle){bindDirty(['#led-idle-mode','#led-idle-auto-off'],'#save-led-idle');idle.onclick=()=>{const body={mode:$('#led-idle-mode').value};if($('#led-idle-auto-off'))body.auto_off_minutes=Number($('#led-idle-auto-off').value);return mutate('/led/idle',body,'Idle behaviour saved')}}
 const sleep=$('#save-led-sleep');
 if(sleep){bindDirty(['#led-sleep-mode','#led-sleep-brightness','#led-sleep-period','#led-sleep-timer','#led-sleep-restore'],'#save-led-sleep');sleep.onclick=()=>{
  const brightness=Number($('#led-sleep-brightness').value);
  if(!Number.isFinite(brightness)||brightness<0||brightness>20){toast('Sleep brightness must be between 0 and 20',true);return}
  return mutate('/led/sleep',{mode:$('#led-sleep-mode').value,brightness,period_ms:Number($('#led-sleep-period').value),timer_minutes:Number($('#led-sleep-timer').value),restore_on_boot:$('#led-sleep-restore').checked},'Sleep light saved');
 }}
 bindRange();
}
/* Nursery sounds, shown as "Sleep sounds" on the Nursery page. Played through
   the normal audio output at the master volume, which this control never
   changes: the sleep level is a separate sound-effect level, not a volume
   setting. The API keeps its field names (source, bed, tempo); only the
   labels are user-facing. */
const NOISE_BEDS=[['none','None'],['pink','Soft whoosh (pink noise)'],['brown','Deep whoosh (brown noise)']];
function noiseSourceOf(n){const s=(n&&(n.source||n.colour))||'white';return NOISE_SOURCES.some(x=>x[0]===s)?s:'white'}
function noiseRemainingText(n){
 if(!n.active)return 'Not playing';
 const src=(NOISE_SOURCES.find(c=>c[0]===noiseSourceOf(n))||['','White noise'])[1];
 const heart=noiseSourceOf(n)==='heartbeat';
 const rate=heart&&Number(n.tempo)>0?` at ${Number(n.tempo)} bpm`:'';
 const bed=heart&&n.bed&&n.bed!=='none'?` with a ${n.bed==='brown'?'deep':'soft'} whoosh`:'';
 const what=`${src}${rate}${bed}, level ${n.level}%`;
 if(n.remaining_seconds<0)return `${what} — until stopped`;
 const m=Math.ceil(n.remaining_seconds/60);
 return `${what} — ${m} minute${m===1?'':'s'} left`;
}
function noisePanel(n){
 n=n||{};
 const source=noiseSourceOf(n),level=n.active?n.level:40,bed=n.bed||'none',tempo=Number(n.tempo??60),fade=Number(n.fade_seconds??0);
 return panel('Sleep sounds',
  `<p class="muted">Settling sounds played through the speaker. This is a comfort sound, not a medical device.</p>`+
  `<label class="field"><span>Sound</span><select id="noise-colour">${NOISE_SOURCES.map(([v,l])=>opt(v,l,source)).join('')}</select></label>`+
  `<div id="noise-heartbeat-options"${source==='heartbeat'?'':' hidden'}>`+
  `<label class="field"><span>Heart rate (beats per minute, 40&ndash;100)</span><input id="noise-tempo" type="number" min="40" max="100" value="${tempo}"></label>`+
  `<p class="muted">A resting adult heart beats about 60&ndash;80 times a minute. Slower rates are more restful.</p>`+
  `<label class="field"><span>Background whoosh</span><select id="noise-bed">${NOISE_BEDS.map(([v,l])=>opt(v,l,bed)).join('')}</select></label>`+
  `<p class="muted">Adds a quiet rushing sound under the heartbeat that swells with every beat, like the sound heard in the womb.</p>`+
  `</div>`+
  range('Sound level',level,'noise-level')+
  `<p class="muted">How loud the sleep sound is within the speaker&rsquo;s current volume. Your master volume is not changed.</p>`+
  `<label class="field"><span>Sleep timer</span><select id="noise-minutes">${NOISE_TIMERS.map(([v,l])=>opt(v,l,30)).join('')}</select></label>`+
  `<label class="field"><span>Fade out over the last (seconds)</span><input id="noise-fade" type="number" min="0" max="600" value="${fade}"></label>`+
  `<dl class="facts"><dt>Status</dt><dd class="${n.active?'connected':''}">${esc(noiseRemainingText(n))}</dd></dl>`+
  `<div class="button-row">${action(n.active?'Restart':'Start','noise-start','primary-btn')}${action('Stop','noise-stop')}</div>`,'nursery-sounds');
}
/* The Nursery page may be streaming the monitor, so a sleep-sound start or
   stop refreshes this panel alone; a full render() would drop the listening
   controls while the stream played on. */
async function refreshNoisePanel(){
 const generation=state.renderGeneration;let a;
 try{a=await api('/audio')}catch(e){toast(e.message,true);return}
 const box=$('.nursery-sounds');if(generation!==state.renderGeneration||!box)return;
 box.outerHTML=noisePanel(a.noise||{});bindNoise(a.noise||{});
}
async function noiseRequest(path,opt,message){
 if(state.busy)return;setBusy(true);
 try{await api(path,opt);toast(message)}catch(e){toast(e.message,true)}
 finally{setBusy(false)}
 await refreshNoisePanel();
}
function bindNoise(n){
 const colour=$('#noise-colour'),extra=$('#noise-heartbeat-options');
 if(colour&&extra)colour.onchange=()=>{extra.hidden=colour.value!=='heartbeat'};
 const level=$('#noise-level');if(level)level.oninput=()=>level.parentElement.querySelector('output').textContent=level.value+'%';
 const stop=$('#noise-stop');if(stop){stop.disabled=!n.active;stop.onclick=()=>noiseRequest('/audio/noise',{method:'DELETE'},'Sleep sounds stopped')}
 const start=$('#noise-start');if(start)start.onclick=()=>{
  const source=$('#noise-colour').value,heart=source==='heartbeat',minutes=Number($('#noise-minutes').value),tempo=Number($('#noise-tempo').value),fade=Number($('#noise-fade').value);
  if(heart&&(!Number.isFinite(tempo)||tempo<40||tempo>100)){toast('Heart rate must be between 40 and 100 beats per minute',true);return}
  if(!Number.isFinite(fade)||fade<0||fade>600){toast('Fade must be between 0 and 600 seconds',true);return}
  if(minutes>0&&fade>minutes*60){toast('The fade cannot be longer than the sleep timer',true);return}
  const body={colour:source,source,bed:heart?$('#noise-bed').value:'none',level:Math.max(1,+$('#noise-level').value),minutes,fade_seconds:fade};
  if(heart)body.tempo=tempo;
  return noiseRequest('/audio/noise',{method:'POST',body:JSON.stringify(body)},'Sleep sounds playing');
 };
}
/* Network recovery access point (issue #96). Automatic fallback is opt-in and
   off by default. The recovery password is only ever rendered after the owner
   explicitly asks for it, and is never written to localStorage, sessionStorage
   or the log. */
const RECOVERY_PHASES={client:'Client Wi-Fi',armed:'Armed — waiting for Wi-Fi to fail',starting:'Starting recovery access point', 'recovery-ap':'Recovery access point is active',handover:'Handover — rejoining your Wi-Fi',unavailable:'Recovery unavailable',stopping:'Stopping recovery access point',stopped:'Recovery access point stopped'};
function recoveryPanel(n){
 const r=n&&n.recovery;
 if(!r)return '';
 const mode=String(r.mode||'unavailable'),reason=r.error||r.reason||'';
 /* The dot means "the recovery access point is serving right now". Only the
    networkd mode recovery-ap is that state: client, armed, stopping, stopped
    and unavailable are not serving, and handover has already released the AP
    while the station reassociates, so it gets its own label instead of an
    active dot. */
 const active=mode==='recovery-ap';
 const phase=RECOVERY_PHASES[mode]||mode;
 const autoInfo=r.auto_pending?` · switching in ${Math.ceil(Number(r.auto_countdown_ms||0)/1000)} s`:'';
 const secret=r.secret_available?'A recovery password has already been prepared on the device.':'No recovery password has been prepared yet. Prepare one now so you have it before connectivity fails.';
 const timeout=Math.min(600,Math.max(30,Math.round(Number(r.auto_timeout_ms||120000)/1000)));
 return panel('Recovery access point',
  `<div class="status-line" data-recovery-mode="${esc(mode)}"><span class="status-dot ${active?'ok':'warn'}"></span><div><strong>${esc(phase)}</strong><small>${esc(reason||r.trigger||'—')}${esc(autoInfo)}</small></div></div>`+
  `<dl class="facts"><dt>Recovery SSID</dt><dd>${esc(r.ssid||'—')}</dd><dt>Automatic fallback</dt><dd>${r.auto_enabled?'On (opt-in)':'Off'}</dd><dt>Recovery enabled</dt><dd class="${r.enabled?'connected':''}">${r.enabled?'Yes':'No'}</dd></dl>`+
  `<p class="muted">If LibreEcho cannot reach Wi-Fi, a recovery access point lets you reconnect from a phone and set the network up again. Automatic fallback is opt-in and off by default. While the recovery access point is up your phone leaves your home Wi-Fi and joins the recovery network; when LibreEcho tries to switch to your Wi-Fi your phone briefly disconnects — if the handover fails, reconnect to the same recovery network and try again.</p>`+
  toggle('Allow recovery access point',!!r.enabled,'recovery-enabled')+
  toggle('Arm automatic fallback when Wi-Fi fails (opt-in)',!!r.auto_enabled,'recovery-auto')+
  `<label class="field"><span>Automatic fallback timeout (seconds)</span><input id="recovery-timeout" type="number" min="30" max="600" value="${timeout}"></label>`+
  `<div class="button-row">${saveButton('save-recovery')}${action('Prepare recovery password','recovery-prepare')}${action('Stop recovery access point','recovery-stop','danger-btn')}</div>`+
  `<div id="recovery-secret" hidden></div>`+
  `<p class="muted">${esc(secret)}</p>`);
}
function bindRecovery(){
 const save=$('#save-recovery');
 if(save){bindDirty(['#recovery-enabled','#recovery-auto','#recovery-timeout'],'#save-recovery');save.onclick=()=>{
  const timeout=Number($('#recovery-timeout').value);
  if(!Number.isFinite(timeout)||timeout<30||timeout>600){toast('Timeout must be between 30 and 600 seconds',true);return}
  return mutate('/network/recovery',{enabled:$('#recovery-enabled').checked,auto_enabled:$('#recovery-auto').checked,timeout_seconds:timeout},'Recovery settings saved');
 }}
 const prep=$('#recovery-prepare');
 if(prep)prep.onclick=async()=>{
  const box=$('#recovery-secret');if(!box)return;
  box.hidden=false;box.innerHTML='<p class="muted">Preparing…</p>';
  try{
   const s=await api('/network/recovery/prepare',{method:'POST',body:'{}'});
   /* Rendered once, only after the owner explicitly asked. Kept in this DOM
      until the page is left — never persisted in the browser or logged. */
   box.innerHTML=`<div class="notice unsupported"><strong>Save this now — it is shown only once</strong><span>Recovery network: ${esc(s.ssid||'—')}</span><code class="recovery-psk">${esc(s.psk||'')}</code><span>Write it down or store it somewhere safe before connectivity fails. The control centre does not keep this password and it is never written to logs.</span></div>`;
  }catch(e){box.innerHTML=`<p class="error-text">${esc(e.message)}</p>`}
 };
 const stop=$('#recovery-stop');
 if(stop)stop.onclick=()=>post('/network/recovery/stop',{},'Recovery access point stopped');
}
/* Recent voice: a short, private, newest-first ring kept on the device. The
   transcript and reply are fetched only when a turn is opened, and every
   collection/detail/clear request is generation-scoped so a late response can
   never overwrite a newer page or a cleared list. */
const VOICE_HISTORY_MAX=10;
let voiceHistorySeq=0;
/* The canonical ring (voice_history.c) serializes each turn's moment as an ISO
   8601 `timestamp` with a numeric offset, e.g. "2026-09-30T21:00:12+00:00";
   the pre-0.14 latency alias used `at_ms` (epoch milliseconds) and the local
   Simulation cache uses `at`. Resolve all three to epoch milliseconds, and
   return NaN for a missing or unparseable value so callers can fall back
   instead of printing "Invalid Date" or NaN. */
function voiceTurnStamp(t){
 if(!t)return NaN;
 let raw=t.timestamp;
 if(raw==null||raw==='')raw=t.at_ms!=null?t.at_ms:t.at;
 if(raw==null||raw==='')return NaN;
 if(typeof raw==='number')return Number.isFinite(raw)?raw:NaN;
 const text=String(raw).trim();
 if(/^-?\d+(\.\d+)?$/.test(text)){const n=Number(text);return Number.isFinite(n)?n:NaN}   /* legacy numeric or numeric string */
 const parsed=Date.parse(text);   /* canonical ISO 8601 timestamp */
 return Number.isFinite(parsed)?parsed:NaN;
}
function voiceTurnTime(t){const v=voiceTurnStamp(t);return Number.isFinite(v)&&v>0?new Date(v).toLocaleTimeString():'—'}
function voiceTurnPreview(t){return String(t.preview||t.transcript_preview||'').slice(0,80)}
function voiceTurnStatus(t){return String(t.status||'complete')}
/* Only the canonical terminal success status reads as success; every other
   status (stt_failed, assistant_failed, tts_failed, timed_out) is a failure and
   a cancelled turn is neutral -- an unrecognised status must never be styled
   green just because it does not match a failure regex. */
function voiceTurnStatusClass(status){return status==='completed'?'ok':(status==='cancelled'?'neutral':'error')}
function voiceHistoryRows(turns){
 const list=Array.isArray(turns)?turns.slice():[];
 list.sort((a,b)=>{const av=voiceTurnStamp(a),bv=voiceTurnStamp(b);return (Number.isFinite(bv)?bv:0)-(Number.isFinite(av)?av:0)});
 return list.slice(0,VOICE_HISTORY_MAX);
}
function voiceHistoryPanel(){
 return panel('Recent voice',
  `<p class="muted">Newest first. This is a short, private ring of the last ${VOICE_HISTORY_MAX} voice turns kept on the device; the transcript and reply are fetched only when you open a turn.</p>`+
  `<div class="button-row">${action('Refresh','voice-refresh')}${action('Clear','voice-clear','danger-btn')}</div>`+
  `<div id="voice-history" class="voice-history" role="list"><p class="muted">Loading recent voice turns…</p></div>`,'voice-history-panel');
}
async function voiceHistoryLoad(){
 const generation=++voiceHistorySeq,renderGen=state.renderGeneration;
 let h;
 try{h=await api('/assistant/history')}
 catch(e){if(generation!==voiceHistorySeq||state.renderGeneration!==renderGen)return;const b=$('#voice-history');if(b)b.innerHTML=`<p class="error-text">${esc(e.message)}</p>`;return}
 if(generation!==voiceHistorySeq||state.renderGeneration!==renderGen)return;
 const b=$('#voice-history');if(!b)return;
 const turns=voiceHistoryRows(h&&h.turns);
 b.innerHTML=turns.length?turns.map(t=>{const id=esc(t.id);return `<div class="voice-turn" role="listitem" data-id="${id}"><div class="voice-turn-head"><time>${esc(voiceTurnTime(t))}</time><span class="status ${voiceTurnStatusClass(voiceTurnStatus(t))}">${esc(voiceTurnStatus(t))}</span><button class="secondary-btn voice-detail" data-id="${id}">Details</button></div><p class="voice-preview">${esc(voiceTurnPreview(t))||'<span class="muted">No transcript</span>'}</p><div class="voice-detail-body" hidden></div></div>`}).join(''):'<p class="muted">No voice turns recorded yet.</p>';
 $$('.voice-detail',b).forEach(btn=>btn.onclick=()=>voiceHistoryDetail(btn.dataset.id,btn));
}
async function voiceHistoryDetail(id,btn){
 const box=btn&&btn.closest?btn.closest('.voice-turn'):null,body=box&&box.querySelector?box.querySelector('.voice-detail-body'):null;
 if(!body)return;
 const generation=voiceHistorySeq,renderGen=state.renderGeneration;
 body.hidden=false;body.innerHTML='<p class="muted">Loading…</p>';
 let d;
 try{d=await api('/assistant/history/'+encodeURIComponent(id))}
 catch(e){if(generation===voiceHistorySeq&&state.renderGeneration===renderGen&&body.isConnected!==false)body.innerHTML=`<p class="error-text">${esc(e.message)}</p>`;return}
 if(generation!==voiceHistorySeq||state.renderGeneration!==renderGen||body.isConnected===false)return;
 body.innerHTML=`<dl class="facts"><dt>Transcript</dt><dd>${esc(d.transcript||'—')}</dd><dt>Response</dt><dd>${esc(d.response||'—')}</dd><dt>Status</dt><dd>${esc(d.status||'complete')}</dd></dl>`;
}
async function voiceHistoryClear(){
 const renderGen=state.renderGeneration;voiceHistorySeq++;   /* invalidate in-flight loads and details */
 try{await api('/assistant/history',{method:'DELETE'})}
 catch(e){toast(e.message,true);return}
 if(state.renderGeneration!==renderGen)return;
 const b=$('#voice-history');if(b)b.innerHTML='<p class="muted">No voice turns recorded yet.</p>';
 toast('Recent voice cleared');
}
function bindVoiceHistory(){
 const refresh=$('#voice-refresh');if(refresh)refresh.onclick=()=>voiceHistoryLoad();
 const clear=$('#voice-clear');if(clear)clear.onclick=()=>voiceHistoryClear();
 voiceHistoryLoad();
}
if(location.hash.length>1){const legacy=decodeURIComponent(location.hash.slice(1));if(items.some(([n])=>pageSlug(n)===legacy)||pageAliases[legacy])history.replaceState(null,'','/'+legacy);}
api('/config').then(async c=>{state.csrf=c.csrf_token;await ensureAuth(c);return Promise.all([api('/status'),api('/device'),api('/system/update').catch(()=>({supported:false,check_status:'not-checked'})),api('/system/features').catch(()=>({simulation:false}))])}).then(async([s,d,ota,features])=>{applyFeatures(features);updateVersionDisplay(d,ota);setDeviceName(d);/* The widget is shell state, so a deep link gets it from this response rather than from a second request or from a later visit to Overview. */renderSidebarStatus(s);await showPage(pageFromLocation(),false);document.body.classList.remove('auth-pending')}).catch(error=>{if(state.authMode==='users'||state.authMode==='bearer-token')redirectToLogin();else{markStartupUnavailable();document.body.classList.remove('auth-pending');errorView(error)}});
