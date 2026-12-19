"""Isolated real-daemon sockets/FIFO fixtures; no host device access."""
import contextlib,json,math,os,pathlib,random,socket,struct,subprocess,tempfile,threading,time,unittest,wave,io
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
BIN=os.environ.get('ESPHOMED_BIN',str(pathlib.Path(__file__).parents[1]/'build/libreecho-esphomed'))
def var(v):
 b=bytearray()
 while v>127:b.append((v&127)|128);v>>=7
 b.append(v);return bytes(b)
def num(f,v):return var(f<<3)+var(v)
def text(f,v):
 if isinstance(v,str):v=v.encode()
 return var((f<<3)|2)+var(len(v))+v
def frame(t,b=b''):return b'\0'+var(len(b))+var(t)+b
def recvvar(s):
 v=0
 for i in range(5):
  b=s.recv(1)
  if not b:raise EOFError()
  v|=(b[0]&127)<<(i*7)
  if b[0]<128:return v
 raise ValueError('varint')
def receive(s):
 if s.recv(1)!=b'\0':raise EOFError()
 n=recvvar(s);t=recvvar(s);b=bytearray()
 while len(b)<n:
  z=s.recv(n-len(b))
  if not z:raise EOFError()
  b+=z
 return t,bytes(b)
class Adapter:
 def __init__(self,path,kind):
  self.kind=kind;self.calls=[];self.streams={};self.stop=False;self.clients=[];self.muted=False;self.fail=False;self.reply=None
  self.sock=socket.socket(socket.AF_UNIX);self.sock.bind(str(path));self.sock.listen();self.sock.settimeout(.1)
  self.thread=threading.Thread(target=self.run);self.thread.start()
 def run(self):
  while not self.stop:
   try:c,_=self.sock.accept()
   except TimeoutError:continue
   self.clients.append(c);threading.Thread(target=self.handle,args=(c,),daemon=True).start()
 def handle(self,c):
  c.settimeout(2);b=bytearray()
  try:
   while b'\n' not in b:
    z=c.recv(4096)
    if not z:return
    b+=z
   req=json.loads(b.split(b'\n')[0]);self.calls.append(req);cmd=req['cmd']
   if self.kind=='wake' and cmd=='set_word':time.sleep(getattr(self,'set_word_delay',0))
   if self.kind=='wake' and cmd in ('subscribe','stream_audio'):
    data={'subscribed':True} if cmd=='subscribe' else {'streaming':True,'format':'pcm_s16_le','sample_rate':16000,'channels':1,'frame_header_bytes':24,'sample_indexed':True}
    # Publishing permits the test thread to write PCM/events immediately. Finish
    # the JSON ack first, or those writes can precede it and break the handshake.
    c.sendall((json.dumps({'v':1,'id':req['id'],'ok':True,'data':data})+'\n').encode());self.streams[cmd]=c;return
   if getattr(self,'track',False):
    # Opt-in (#396): daemon state follows the setters so read-back tests see the change.
    if cmd=='set_volume':self.volume=req['args']['volume']
    if cmd=='set_brightness' and getattr(self,'status',None) is not None:self.status['brightness']=req['args']['brightness']
    if cmd=='set_sensitivity' and getattr(self,'status',None) is not None:self.status['sensitivity']=req['args']['sensitivity']
   if cmd=='set_mute' and not self.fail:self.muted=req['args']['muted']
   if cmd=='set_reply_volume' and not self.fail:self.reply=req['args'].get('volume')
   data={'muted':self.muted,'volume':getattr(self,'volume',66),'output_available':True,**({'reply_volume':self.reply,'reply_volume_custom':True} if self.reply is not None else {})} if self.kind=='audio' else {'playing':False,'paused':False,'url':'','title':'','station':''}
   if cmd=='status' and getattr(self,'status',None) is not None:data=self.status
   # Voice-history generation (#398): tests set .generation to model a history clear.
   if cmd=='voice_history_generation' and getattr(self,'generation',None) is not None:data={'history_generation':self.generation}
   c.sendall((json.dumps({'v':1,'id':req['id'],'ok':not self.fail,'data':data})+'\n').encode())
  except (OSError,ValueError):pass
  finally:
   if c not in self.streams.values():c.close()
 def wait_streams(self):
  end=time.monotonic()+3
  while len(self.streams)<2 and time.monotonic()<end:time.sleep(.01)
  assert len(self.streams)==2,self.calls
 def samples(self,first,count=320):
  self.streams['stream_audio'].sendall(struct.pack('<IHHQII',0x3153564c,1,0,first,count,0)+struct.pack('<'+'h'*count,*[(first+i)%30000 for i in range(count)]))
 def pcm(self,first,values):
  self.streams['stream_audio'].sendall(struct.pack('<IHHQII',0x3153564c,1,0,first,len(values),0)+struct.pack('<'+'h'*len(values),*values))
 def wake(self,sample):self.streams['subscribe'].sendall((json.dumps({'v':1,'event':'wake_detected','data':{'detection_sample':sample,'score':1,'model':'Alexa'}})+'\n').encode())
 def close(self):
  self.stop=True;self.thread.join(2);self.sock.close()
  for c in self.clients:
   with contextlib.suppress(OSError):c.close()
class AdapterStreamHandshake(unittest.TestCase):
 def test_streams_are_published_only_after_the_ack_is_sent(self):
  from unittest.mock import patch
  original=socket.socket.sendall
  for cmd in ('subscribe','stream_audio'):
   with self.subTest(cmd=cmd),tempfile.TemporaryDirectory(prefix='esphomed-ack-',dir=os.environ.get('TMPDIR')) as directory:
    adapter=Adapter(pathlib.Path(directory)/'wake.sock','wake');client=socket.socket(socket.AF_UNIX);client.settimeout(2)
    entered=threading.Event();release=threading.Event();sent=threading.Event()
    def gated(sock,data,*args,**kwargs):
     if b'"ok": true' in data:
      entered.set()
      if not release.wait(2):raise TimeoutError('ack gate was not released')
      try:return original(sock,data,*args,**kwargs)
      finally:sent.set()
     return original(sock,data,*args,**kwargs)
    try:
     with patch.object(socket.socket,'sendall',gated):
      client.connect(str(pathlib.Path(directory)/'wake.sock'));client.sendall((json.dumps({'v':1,'id':1,'cmd':cmd,'args':{}})+'\n').encode())
      try:
       self.assertTrue(entered.wait(1),'adapter did not reach the ack')
       self.assertNotIn(cmd,adapter.streams,'a published socket lets PCM/events overtake the JSON ack')
      finally:release.set();sent.wait(2)
      ack=bytearray()
      while b'\n' not in ack:
       chunk=client.recv(4096);self.assertTrue(chunk,'closed before the ack');ack+=chunk
      self.assertTrue(json.loads(ack)['ok']);end=time.monotonic()+1
      while cmd not in adapter.streams and time.monotonic()<end:time.sleep(.01)
      self.assertIn(cmd,adapter.streams)
      if cmd=='stream_audio':
       adapter.samples(0,count=1);self.assertEqual(client.recv(26,socket.MSG_WAITALL),struct.pack('<IHHQIIh',0x3153564c,1,0,0,1,0,0))
      else:
       adapter.wake(100);event=bytearray()
       while b'\n' not in event:
        chunk=client.recv(4096);self.assertTrue(chunk,'closed before the wake event');event+=chunk
       self.assertEqual(json.loads(event)['event'],'wake_detected')
    finally:release.set();client.close();adapter.close()
class Daemon(unittest.TestCase):
 def setUp(self):
  self.assertTrue(os.access(BIN,os.X_OK), 'daemon executable is missing')
  self.tmp=tempfile.TemporaryDirectory(prefix='esphomed-',dir=os.environ.get('TMPDIR'));self.p=pathlib.Path(self.tmp.name)
  self.config=self.p/'config.json';self.config.write_text(json.dumps(getattr(self,'config_fields',{'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''})))
  self.privacy=self.p/'privacy';self.privacy.write_text('0\n');self.bus=self.p/'system.pcm';os.mkfifo(self.bus);self.busfd=os.open(self.bus,os.O_RDONLY|os.O_NONBLOCK);self.busbytes=bytearray()
  self.adapters={k:Adapter(self.p/(k+'.sock'),k) for k in ('audio','wake','radio','timer','led','agent')}
  s=socket.socket();s.bind(('127.0.0.1',0));self.port=s.getsockname()[1];s.close();self.clients=[]
  cmd=[BIN,'--port',str(self.port),'--bind','127.0.0.1']+(['--plaintext'] if getattr(self,'plaintext',True) else [])+['--config',str(self.config),'--status-file',str(self.p/'status.json'),'--privacy-state',str(self.privacy),'--audio-bus',str(self.bus),'--mdns-socket',str(self.p/'missing-mdns'),'--idme-root',str(self.p/'missing-idme')]
  for k in self.adapters:cmd+=['--'+k+'-socket',str(self.p/(k+'.sock'))]
  cmd+=self.daemon_args()+getattr(self,'extra_args',[]);self.proc=subprocess.Popen(cmd,env=dict(os.environ,**self.daemon_env()),stdout=subprocess.PIPE,stderr=subprocess.PIPE);end=time.monotonic()+3
  while time.monotonic()<end:
   try:self.s=self.connect();break
   except ConnectionRefusedError:time.sleep(.01)
  else:self.fail(self.proc.communicate(timeout=1))
 def daemon_args(self):return []
 def daemon_env(self):return {}
 def connect(self):
  s=socket.create_connection(('127.0.0.1',self.port),1);s.settimeout(3);self.clients.append(s);return s
 def sound(self):
  # A FIFO bus also gets paced silence that keeps the engine's output powered
  # (fetch, stalls); the reply is every stereo frame that is not all zero.
  b=bytes(self.busbytes[:len(self.busbytes)//4*4]);return b''.join(b[i:i+4] for i in range(0,len(b),4) if b[i:i+4]!=b'\0\0\0\0')
 def tearDown(self):
  for s in self.clients:s.close()
  self.proc.terminate();out,err=self.proc.communicate(timeout=3)
  for a in self.adapters.values():a.close()
  os.close(self.busfd);self.tmp.cleanup();self.assertIn(self.proc.returncode,(0,-15),err.decode())
 def hello(self):
  for b in frame(1,num(2,1)+num(3,14)):self.s.sendall(bytes([b]))
  self.assertEqual(receive(self.s)[0],2)
class Fixture(Daemon):
 def test_hello_auth_device_list_ping_disconnect(self):
  self.hello();self.s.sendall(frame(3)+frame(9));t,b=receive(self.s);self.assertEqual(t,10);self.assertIn(b'fixture-satellite',b);self.assertIn(num(17,61),b)
  self.assertNotIn(var((16<<3)|2),b,'no room configured: DeviceInfo has no suggested_area')
  self.s.sendall(frame(11));listed=[receive(self.s) for _ in range(21)];self.assertEqual([t for t,_ in listed],[63,17,61,49,17,49,49,49,107,107,107,107,107,107,107,15,18,41,41,41,19])
  button=listed[2][1];self.assertIn(b'\x15'+struct.pack('<I',404),button);self.assertIn(text(3,'Cancel request'),button)
  self.s.sendall(frame(7));self.assertEqual(receive(self.s),(8,b''));self.s.sendall(frame(5));self.assertEqual(receive(self.s),(6,b''))
 def test_oversize_malformed_and_client_limit(self):
  self.hello();s2=self.connect();s3=self.connect();self.assertEqual(s3.recv(1),b'');s2.sendall(b'\0'+var(65537)+var(1));self.assertEqual(s2.recv(1),b'')
  time.sleep(.05);s4=self.connect();s4.sendall(frame(9,b'\x08'+b'\xff'*10));self.assertEqual(s4.recv(1),b'')
 def test_voice_preroll_vad_wav_bus_completion(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  time.sleep(.1);a.wake(4000);t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(1,1),b);self.s.settimeout(.1)
  with self.assertRaises(TimeoutError):receive(self.s)
  self.s.settimeout(3);self.s.sendall(frame(91));t,b=receive(self.s);self.assertEqual(t,106);self.assertIn(struct.pack('<h',800),b[:10]);self.s.sendall(frame(92,num(1,12)))
  while True:
   t,b=receive(self.s)
   if t==106 and num(2,1) in b:break
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1200)*4800)
  data=wav.getvalue()
  class HTTP(BaseHTTPRequestHandler):
   def do_GET(self):self.send_response(200);self.send_header('Content-Length',str(len(data)));self.end_headers();self.wfile.write(data)
   def log_message(self,*a):pass
  server=ThreadingHTTPServer(('127.0.0.1',0),HTTP);thread=threading.Thread(target=server.serve_forever);thread.start()
  try:
   url=f'http://127.0.0.1:{server.server_port}/tts.wav';event=num(1,8)+text(2,text(1,'url')+text(2,url));self.s.sendall(frame(92,event)+frame(92,num(1,2)));end=time.monotonic()+4
   while time.monotonic()<end:
    with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
    self.s.settimeout(.05)
    try:t,b=receive(self.s)
    except TimeoutError:continue
    if t==120:break
   else:self.fail('no drained completion')
   self.assertEqual(b,num(1,1));self.assertGreater(len(self.sound()),16000);self.assertEqual(self.sound()[:40],struct.pack('<h',1200)*20)
   status=json.loads((self.p/'status.json').read_text());self.assertFalse(status['in_progress']);self.assertEqual(status['last_result'],'success')
  finally:server.shutdown();thread.join(2);server.server_close()
 def wait_call(self,kind,cmd,after=0):
  end=time.monotonic()+2
  while time.monotonic()<end:
   matching=[req for req in self.adapters[kind].calls if req['cmd']==cmd]
   if len(matching)>after:return matching[after]
   time.sleep(.01)
  self.fail('missing actual adapter transaction: '+kind+'/'+cmd)
 def test_media_mute_timer_config_transactions_and_latch(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));time.sleep(.1)
  self.s.sendall(frame(65,b'\x0d'+struct.pack('<I',1)+num(6,1)+text(7,'http://example.invalid/radio.mp3')))
  self.assertEqual(self.wait_call('radio','play')['args'],{'url':'http://example.invalid/radio.mp3'})
  for value,command in [(1,'pause'),(0,'resume'),(2,'stop')]:
   self.s.sendall(frame(65,b'\x0d'+struct.pack('<I',1)+num(2,1)+num(3,value)));self.assertEqual(self.wait_call('radio',command)['args'],{})
  self.s.sendall(frame(65,b'\x0d'+struct.pack('<I',1)+num(4,1)+b'\x2d'+struct.pack('<f',.42)))
  self.assertEqual(self.wait_call('audio','set_volume')['args'],{'volume':42})
  self.s.sendall(frame(33,b'\x0d'+struct.pack('<I',2)+num(2,1)));self.assertEqual(self.wait_call('audio','set_mute')['args'],{'muted':True})
  before=len([r for r in self.adapters['audio'].calls if r['cmd']=='set_mute']);self.privacy.write_text('1\n');time.sleep(.3)
  self.s.sendall(frame(33,b'\x0d'+struct.pack('<I',2)));time.sleep(.2)
  self.assertEqual(len([r for r in self.adapters['audio'].calls if r['cmd']=='set_mute']),before)
  self.s.sendall(frame(115,num(1,0)+text(2,'fixture-timer')+text(3,'tea')+num(4,60)+num(5,45)+num(6,1)))
  self.assertEqual(self.wait_call('timer','remote_event')['args'],{'event_type':0,'timer_id':'fixture-timer','name':'tea','total_seconds':60,'seconds_left':45,'is_active':True})
  self.s.sendall(frame(121));self.assertEqual(receive(self.s)[0],122);self.s.sendall(frame(123,text(1,'alexa_v0.1')));self.assertEqual(receive(self.s)[0],122)
  self.assertEqual(self.wait_call('wake','set_word')['args'],{'word':'Alexa'});self.assertEqual(json.loads(self.config.read_text())['esphome_active_wake_word'],'alexa_v0.1')
 def test_owner_overlap_error_cleanup_and_negative_announcement(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));time.sleep(.05)
  other=self.connect();other.sendall(frame(1));self.assertEqual(receive(other)[0],2);other.sendall(frame(89,num(1,1)+num(2,4)));self.assertEqual(other.recv(1),b'')
  self.s.sendall(frame(119,text(1,'file:///etc/passwd')));self.assertEqual(receive(self.s),(120,num(1,0)));self.assertEqual(json.loads((self.p/'status.json').read_text())['last_result'],'playback_error')
  clears=len([r for r in self.adapters['timer'].calls if r['cmd']=='remote_clear'])
  a=self.adapters['wake'];a.wait_streams();a.samples(0);time.sleep(.1);a.wake(100);self.assertEqual(receive(self.s)[0],90);a.wake(200);self.s.settimeout(.1)
  with self.assertRaises(TimeoutError):receive(self.s)
  self.s.settimeout(3);self.s.sendall(frame(92,num(1,0)));self.assertEqual(receive(self.s),(90,num(1,0)));time.sleep(.1);self.assertEqual(len([r for r in self.adapters['timer'].calls if r['cmd']=='remote_clear']),clears,'ordinary pipeline errors must preserve HA timers')
  self.s.sendall(frame(89));self.wait_call('timer','remote_clear',after=clears)
 def http_audio(self,data):
  class HTTP(BaseHTTPRequestHandler):
   def do_GET(self):self.send_response(200);self.send_header('Content-Length',str(len(data)));self.end_headers();self.wfile.write(data)
   def log_message(self,format,*args):pass
  server=ThreadingHTTPServer(('127.0.0.1',0),HTTP);thread=threading.Thread(target=server.serve_forever);thread.start()
  self.addCleanup(server.server_close);self.addCleanup(thread.join,2);self.addCleanup(server.shutdown)
  return f'http://127.0.0.1:{server.server_port}/audio'
 def wait_completion(self,expected=True):
  end=time.monotonic()+5
  while time.monotonic()<end:
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   self.s.settimeout(.05)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t==120:self.assertEqual(b,num(1,int(expected)));self.s.settimeout(3);return
  self.fail('missing bounded playback completion')
 def test_mp3_finite_decode_bus_and_continuation(self):
  import shutil
  ffmpeg=shutil.which('ffmpeg')
  self.assertIsNotNone(ffmpeg,'existing ffmpeg needed to make actual MP3 fixture')
  mp3=self.p/'fixture.mp3';subprocess.run([ffmpeg,'-v','error','-f','lavfi','-i','sine=frequency=440:sample_rate=24000:duration=0.15','-ac','1','-codec:a','libmp3lame','-b:a','48k',str(mp3)],check=True,timeout=10)
  url=self.http_audio(mp3.read_bytes());self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));time.sleep(.1)
  self.s.sendall(frame(119,text(1,url)+num(4,1)));self.wait_completion();self.assertGreater(len(self.busbytes),24000);self.assertTrue(any(self.busbytes));self.assertEqual(len(self.busbytes)%4,0)
  t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(1,1),b)
 def test_wav_waits_until_fifo_consumed_not_run_end(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',2200)*1000)
  url=self.http_audio(wav.getvalue());self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));time.sleep(.1);self.s.sendall(frame(119,text(1,url)))
  time.sleep(.3);self.s.sendall(frame(7));self.assertEqual(receive(self.s),(8,b''));self.assertTrue(json.loads((self.p/'status.json').read_text())['in_progress'])
  self.wait_completion();self.assertEqual(self.sound(),struct.pack('<h',2200)*2000)
 def test_intent_metadata_retained_through_early_tts_drain(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1400)*1000)
  url=self.http_audio(wav.getvalue());self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams();a.samples(0);time.sleep(.1);a.wake(100);self.assertEqual(receive(self.s)[0],90);self.s.sendall(frame(91));self.s.sendall(frame(92,num(1,12)))
  while receive(self.s)[0]!=106:pass
  self.s.sendall(frame(92,num(1,1)+text(2,text(1,'url')+text(2,url))))
  self.s.sendall(frame(92,num(1,6)+text(2,text(1,'conversation_id')+text(2,'fixture-conversation'))+text(2,text(1,'continue_conversation')+text(2,'1'))))
  self.s.sendall(frame(92,num(1,100)+text(2,text(1,'tts_start_streaming')+text(2,'1')))+frame(92,num(1,2)))
  time.sleep(.25);self.assertTrue(json.loads((self.p/'status.json').read_text())['in_progress']);self.wait_completion();t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(text(2,'fixture-conversation'),b)
 def test_preannounce_precedes_main_and_finishes_once(self):
  urls=[]
  for sample,count in [(900,1000),(1800,1200)]:
   wav=io.BytesIO()
   with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',sample)*count)
   urls.append(self.http_audio(wav.getvalue()))
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));self.s.sendall(frame(119,text(1,urls[1])+text(3,urls[0])));self.wait_completion();self.assertEqual(self.sound(),struct.pack('<h',900)*2000+struct.pack('<h',1800)*2400)
 def test_failed_preannounce_still_plays_announcement(self):
  # Field 3 is HA's chime (an ffmpeg_proxy WAV), field 1 the announcement: a chime that cannot start, that HA's proxy
  # answers with an empty 200 (its ffmpeg failed), or whose stream breaks before the terminator is skipped; the
  # announcement still plays and succeeds.
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1800)*1200)
  data=wav.getvalue();main=self.http_audio(data)
  class Broken(BaseHTTPRequestHandler):
   protocol_version='HTTP/1.1'
   def do_GET(self):
    chunk=b'' if self.path=='/empty.wav' else data[:44]+struct.pack('<h',900)*100;self.send_response(200);self.send_header('Transfer-Encoding','chunked');self.send_header('Connection','close');self.end_headers()
    self.wfile.write(f'{len(chunk):x}\r\n'.encode()+chunk+b'\r\n' if chunk else b'0\r\n\r\n');self.wfile.flush()
   def log_message(self,*args):pass
  server=ThreadingHTTPServer(('127.0.0.1',0),Broken);thread=threading.Thread(target=server.serve_forever);thread.start();self.addCleanup(server.server_close);self.addCleanup(thread.join,2);self.addCleanup(server.shutdown)
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)))
  for chime in ['file:///invalid.wav',f'http://127.0.0.1:{server.server_port}/empty.wav',f'http://127.0.0.1:{server.server_port}/broken.wav']:
   self.busbytes=bytearray();self.s.sendall(frame(119,text(1,main)+text(3,chime)));self.wait_completion();self.assertEqual(self.sound(),struct.pack('<h',1800)*2400,chime)
   self.assertEqual(json.loads((self.p/'status.json').read_text())['last_result'],'success',chime)
 def time_zone_exchange(self,source,*zones):
  """Subscribe states, answer the device's GetTimeRequest (36) like HA does (GetTimeResponse 37), return the stored config."""
  cfg=json.loads(self.config.read_text())
  if source is not None:cfg['timezone_source']=source
  cfg['timezone']='UTC';self.config.write_text(json.dumps(cfg))
  self.hello();self.s.sendall(frame(20));end=time.monotonic()+3
  while time.monotonic()<end:
   t,_=receive(self.s)
   if t==36:break
  else:self.fail('no GetTimeRequest after subscribing states')
  for zone in zones:
   self.s.sendall(frame(37,b'\x0d'+struct.pack('<I',int(time.time()))+text(2,zone)));time.sleep(.15)
   self.s.sendall(frame(7));end=time.monotonic()+3
   while time.monotonic()<end:
    if receive(self.s)[0]==8:break
   else:self.fail('client did not stay connected after GetTimeResponse')
  return json.loads(self.config.read_text())
 def test_time_zone_from_home_assistant_when_followed(self):
  cfg=self.time_zone_exchange('home_assistant','CST6CDT,M3.2.0,M11.1.0')
  self.assertEqual(cfg['timezone'],'CST6CDT,M3.2.0,M11.1.0');self.assertEqual(cfg['timezone_name'],'');self.assertEqual(cfg['hostname'],'fixture-satellite')
 def test_time_zone_from_home_assistant_rewrites_angle_bracket_names(self):
  self.assertEqual(self.time_zone_exchange('home_assistant','<+04>-4')['timezone'],'LST-4')
 def test_time_zone_from_home_assistant_ignored_without_source(self):
  self.assertEqual(self.time_zone_exchange(None,'CST6CDT,M3.2.0,M11.1.0')['timezone'],'UTC')
 def test_time_zone_from_home_assistant_ignored_when_manual(self):
  self.assertEqual(self.time_zone_exchange('manual','CST6CDT,M3.2.0,M11.1.0')['timezone'],'UTC')
 def test_time_zone_from_home_assistant_rejects_unusable_zone(self):
  self.assertEqual(self.time_zone_exchange('home_assistant','UTC;reboot','A'*90,'','<+04')['timezone'],'UTC')
 def test_adapter_failure_does_not_claim_unmute_or_volume(self):
  self.hello();self.adapters['audio'].fail=True;self.adapters['audio'].muted=True
  self.s.sendall(frame(33,b'\x0d'+struct.pack('<I',2)+num(2,1)));self.wait_call('audio','set_mute')
  self.s.sendall(frame(33,b'\x0d'+struct.pack('<I',2)));time.sleep(.1);self.s.sendall(frame(20));seen=[]
  for _ in range(2):seen.append(receive(self.s))
  switch=[b for t,b in seen if t==26];self.assertTrue(switch);self.assertIn(num(2,1),switch[-1])
  self.s.sendall(frame(65,b'\x0d'+struct.pack('<I',1)+num(4,1)+b'\x2d'+struct.pack('<f',float('nan'))))
  for _ in range(16):
   try:t,b=receive(self.s)
   except EOFError:break
   self.assertIn(t,(26,27,36,50,64)) # A state broadcast (or the GetTimeRequest sent on subscribe) already queued before rejection may drain.
  else:self.fail('malformed volume did not close the client')
 def test_announcement_error_reports_failure_and_resets_playback(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1300)*1000)
  url=self.http_audio(wav.getvalue());self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4))+frame(119,text(1,url)));time.sleep(.2);clears=len([r for r in self.adapters['timer'].calls if r['cmd']=='remote_clear']);self.s.sendall(frame(92,num(1,0)))
  messages=[];self.s.settimeout(.5)
  try:
   for _ in range(4):
    messages.append(receive(self.s))
    if messages[-1][0]==120:break
  except TimeoutError:pass
  self.assertIn((120,num(1,0)),messages,'cancelled announcement must return a negative completion');self.assertFalse(json.loads((self.p/'status.json').read_text())['in_progress']);self.assertEqual(len([r for r in self.adapters['timer'].calls if r['cmd']=='remote_clear']),clears)
  self.s.settimeout(3);self.s.sendall(frame(119,text(1,'file:///invalid')));self.assertEqual(receive(self.s),(120,num(1,0)))
 def test_wake_start_requests_stt_not_ha_wake_word(self):
  # The wake word is detected on the device; asking HA to run its own wake
  # engine (USE_WAKE_WORD, bit 1) makes HA fail the run with wake-engine-missing.
  # Field 4 carries VoiceAssistantAudioSettings with volume_multiplier = 1.0f.
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams();a.samples(0);time.sleep(.1);a.wake(100)
  t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(3,1),b);self.assertNotIn(num(3,3),b);self.assertIn(text(4,b'\x1d'+struct.pack('<f',1.0)),b);self.assertIn(text(5,'Alexa'),b)
 def test_no_tts_run_end_continues_and_preserves_timers(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams();a.samples(0);time.sleep(.1);a.wake(100);self.assertEqual(receive(self.s)[0],90);self.s.sendall(frame(91))
  clears=len([r for r in self.adapters['timer'].calls if r['cmd']=='remote_clear'])
  self.s.sendall(frame(92,num(1,6)+text(2,text(1,'conversation_id')+text(2,'no-tts-conversation'))+text(2,text(1,'continue_conversation')+text(2,'1')))+frame(92,num(1,2)))
  messages=[]
  for _ in range(8):
   messages.append(receive(self.s))
   if messages[-1][0]==90:break
  ended=next(i for i,(t,b) in enumerate(messages) if t==106 and b==num(2,1));done=next(i for i,(t,b) in enumerate(messages) if t==120);self.assertLess(ended,done);self.assertEqual(messages[-1][0],90);self.assertIn(text(2,'no-tts-conversation'),messages[-1][1]);self.assertEqual(len([r for r in self.adapters['timer'].calls if r['cmd']=='remote_clear']),clears)
 def test_empty_wake_selection_survives_reload_without_local_config_loss(self):
  import signal
  saved=json.loads(self.config.read_text());saved['wake_word']='Local saved word';self.config.write_text(json.dumps(saved));self.hello();self.s.sendall(frame(123));self.assertEqual(receive(self.s)[0],122)
  saved=json.loads(self.config.read_text());self.assertEqual(saved.get('esphome_active_wake_word'),'');self.assertEqual(saved['wake_word'],'Local saved word');self.proc.send_signal(signal.SIGHUP);time.sleep(.1)
  self.s=self.connect();self.hello();self.s.sendall(frame(121));t,b=receive(self.s);self.assertEqual(t,122);self.assertNotIn(text(2,'alexa_v0.1'),b)
  a=self.adapters['wake'];a.wait_streams();a.samples(0);a.wake(100);self.s.sendall(frame(7));self.assertEqual(receive(self.s),(8,b''))
  self.s.sendall(frame(123,text(1,'alexa_v0.1')));self.assertEqual(receive(self.s)[0],122);self.assertEqual(self.wait_call('wake','set_word')['args'],{'word':'Alexa'});self.assertEqual(json.loads(self.config.read_text())['esphome_active_wake_word'],'alexa_v0.1');self.assertEqual(json.loads(self.config.read_text())['wake_word'],'Local saved word')
 def test_finite_chunked_wav_decodes_before_completion(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1700)*1000)
  data=wav.getvalue()
  class HTTP(BaseHTTPRequestHandler):
   protocol_version='HTTP/1.1'
   def do_GET(self):
    self.send_response(200);self.send_header('Transfer-Encoding','chunked');self.send_header('Connection','close');self.end_headers()
    for i in range(0,len(data),113):
     chunk=data[i:i+113];self.wfile.write(f'{len(chunk):x}\r\n'.encode()+chunk+b'\r\n');self.wfile.flush()
    self.wfile.write(b'0\r\n\r\n')
   def log_message(self,*args):pass
  server=ThreadingHTTPServer(('127.0.0.1',0),HTTP);thread=threading.Thread(target=server.serve_forever);thread.start();self.addCleanup(server.server_close);self.addCleanup(thread.join,2);self.addCleanup(server.shutdown)
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4))+frame(119,text(1,f'http://127.0.0.1:{server.server_port}/chunked.wav')));self.wait_completion();self.assertEqual(self.sound(),struct.pack('<h',1700)*2000)
# The web API persists HA ownership as integrations bit 1 plus
# voice_pipeline_mode; it never writes voice_assistant_mode. These fixtures use
# exactly that saved shape so the daemon is tested against the real contract.
API_HA_CONFIG={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','esphome_noise_key':'','integrations':21,'voice_pipeline_mode':'home-assistant','voice_pipeline_previous_mode':'local'}
class ApiSavedHomeAssistant(Daemon):
 config_fields=API_HA_CONFIG
 def test_api_saved_ha_selection_starts_wake_turn(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  time.sleep(.1);a.wake(4000);t,b=receive(self.s);self.assertEqual(t,90,'API-saved HA mode must let a wake word start a satellite run');self.assertIn(num(1,1),b)
class ApiSavedLocalMode(Daemon):
 config_fields=dict(API_HA_CONFIG,integrations=20,voice_pipeline_mode='local')
 def test_api_saved_local_mode_never_starts_turn(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  time.sleep(.1);a.wake(4000);self.s.settimeout(.3)
  with self.assertRaises(TimeoutError):receive(self.s)
ROOM_BASE={'hostname':'fixture-satellite','wifi_mac':'02:00:00:00:00:01','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}
class RoomSuggestedArea(Daemon):
 # #64: the web UI's room is offered to Home Assistant as DeviceInfo.suggested_area (field 16).
 config_fields=dict(ROOM_BASE,room='Living room')
 def test_room_is_suggested_area(self):
  self.hello();self.s.sendall(frame(3)+frame(9));t,b=receive(self.s);self.assertEqual(t,10);self.assertIn(text(16,'Living room'),b)
class RoomUnsafeNotSent(Daemon):
 config_fields=dict(ROOM_BASE,room='Hall\nsecond line')
 def test_unsafe_room_is_not_sent(self):
  self.hello();self.s.sendall(frame(3)+frame(9));t,b=receive(self.s);self.assertEqual(t,10);self.assertNotIn(var((16<<3)|2),b);self.assertIn(b'fixture-satellite',b)
CANCELLED=(90,num(1,0))
class CancelRequest(Daemon):
 # #404: the Action button, Home Assistant's "Cancel request" button and a
 # second wake word end a request quietly; nothing of the stopped run plays.
 def setUp(self):
  self.ctl_dir=tempfile.mkdtemp(prefix='esc-',dir='/tmp');self.ctl=os.path.join(self.ctl_dir,'c.sock');self.extra_args=['--control-socket',self.ctl];super().setUp()
 def tearDown(self):
  super().tearDown();self.assertFalse(os.path.exists(self.ctl),'control socket is removed on exit');os.rmdir(self.ctl_dir)
 def start(self,thinking):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  time.sleep(.1);a.wake(4000);t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(1,1),b);self.s.sendall(frame(91))
  if thinking:self.s.sendall(frame(92,num(1,12)))
  end=time.monotonic()+2
  while time.monotonic()<end:
   t,b=receive(self.s)
   if not thinking or (t==106 and num(2,1) in b):break
  self.assertTrue(json.loads((self.p/'status.json').read_text())['in_progress']);return a
 def cancelled(self):
  end=time.monotonic()+2
  while time.monotonic()<end:
   if receive(self.s)==CANCELLED:break
  else:self.fail('no pipeline stop sent to Home Assistant')
  status=json.loads((self.p/'status.json').read_text());self.assertFalse(status['in_progress']);self.assertEqual(status['last_result'],'cancelled')
  time.sleep(.1);led=[r['args'] for r in self.adapters['led'].calls if r['cmd']=='pattern'];self.assertEqual(led[-1].get('name'),'stop','ring returns to idle');self.assertNotIn('flash',[x.get('name') for x in led],'a cancel is not an error')
 def no_reply(self,url):
  # Late events from the stopped run start no playback and no new turn. Silence
  # that warmed the output while thinking is discarded first: after the cancel
  # nothing at all reaches the bus.
  with contextlib.suppress(BlockingIOError):os.read(self.busfd,1<<20)
  self.busbytes=bytearray()
  self.s.sendall(frame(92,num(1,8)+text(2,text(1,'url')+text(2,url)))+frame(92,num(1,2)));self.s.settimeout(.4)
  with self.assertRaises(TimeoutError):receive(self.s)
  self.s.settimeout(3);time.sleep(.2)
  with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
  self.assertFalse(self.busbytes,'no reply audio after a cancel');self.assertFalse(json.loads((self.p/'status.json').read_text())['in_progress'])
 def wav_url(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1200)*4800)
  data=wav.getvalue()
  class HTTP(BaseHTTPRequestHandler):
   def do_GET(self):self.send_response(200);self.send_header('Content-Length',str(len(data)));self.end_headers();self.wfile.write(data)
   def log_message(self,*a):pass
  server=ThreadingHTTPServer(('127.0.0.1',0),HTTP);thread=threading.Thread(target=server.serve_forever);thread.start()
  self.addCleanup(server.server_close);self.addCleanup(thread.join,2);self.addCleanup(server.shutdown);return f'http://127.0.0.1:{server.server_port}/tts.wav'
 def control(self,message=b'cancel'):
  c=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM);c.sendto(message,self.ctl);c.close()
 def test_thinking_warms_the_output_until_the_run_ends(self):
  self.start(True);end=time.monotonic()+.5
  while time.monotonic()<end: # drain like the engine; an undrained FIFO only gets a bounded queue
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,1<<20)
   time.sleep(.01)
  self.assertGreaterEqual(len(self.busbytes),48000*4*3//10,'silence powers the output up while thinking');self.assertFalse(self.sound(),'nothing but silence before a reply')
  self.s.sendall(frame(92,num(1,2)));time.sleep(.2)
  with contextlib.suppress(BlockingIOError):os.read(self.busfd,1<<20)
  time.sleep(.3);self.busbytes=bytearray()
  with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,1<<20)
  self.assertFalse(self.busbytes,'the warm-up ends with a run that has no reply')
 def test_ha_button_cancels_while_thinking(self):
  self.start(True);self.s.sendall(frame(62,b'\x0d'+struct.pack('<I',404)));self.cancelled();self.no_reply(self.wav_url())
 def test_ha_button_with_wrong_key_is_rejected(self):
  self.start(True);self.s.sendall(frame(62,b'\x0d'+struct.pack('<I',405)))
  for _ in range(16):
   try:t,b=receive(self.s)
   except EOFError:break
   self.assertIn(t,(24,25,26,27,36,50,64,106,108)) # Only state broadcasts, the GetTimeRequest sent on subscribe, or microphone audio (106) of the open turn already queued before rejection may drain.
  else:self.fail('the connection was not closed after a button press with an unknown key')
 def test_action_button_cancels_while_listening(self):
  a=self.start(False);self.control(b'other');time.sleep(.1);self.assertTrue(json.loads((self.p/'status.json').read_text())['in_progress'],'only "cancel" is a command')
  self.control();self.cancelled()
  a.samples(6400);a.wake(6600);self.s.settimeout(.4)
  with self.assertRaises(TimeoutError):receive(self.s)
  self.s.settimeout(3);time.sleep(1.4);a.wake(30000);t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(1,1),b,'after the guard a wake starts a fresh request')
 def test_action_button_cancels_while_replying(self):
  self.start(True);url=self.wav_url();self.s.sendall(frame(92,num(1,8)+text(2,text(1,'url')+text(2,url))));end=time.monotonic()+2
  while time.monotonic()<end and not self.sound():
   with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
   time.sleep(.01)
  self.assertTrue(self.sound(),'the reply was playing');self.control();self.cancelled()
  with contextlib.suppress(BlockingIOError):os.read(self.busfd,1<<20)
  self.busbytes=bytearray();self.s.sendall(frame(92,num(1,2)));time.sleep(.3)
  with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,65536)
  self.assertFalse(self.busbytes,'playback stops at the cancel')
 def test_wake_word_cancels_while_thinking(self):
  a=self.start(True);a.samples(6400);a.wake(6600);self.cancelled();self.no_reply(self.wav_url())
 def test_wake_word_while_listening_does_not_cancel(self):
  a=self.start(False);a.samples(6400);a.wake(6600);time.sleep(.3);self.assertTrue(json.loads((self.p/'status.json').read_text())['in_progress'])
 def test_cancel_when_idle_is_ignored(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));time.sleep(.1);self.control();self.s.sendall(frame(62,b'\x0d'+struct.pack('<I',404)));self.s.settimeout(.3)
  with self.assertRaises(TimeoutError):receive(self.s)
  self.assertNotEqual(json.loads((self.p/'status.json').read_text())['last_result'],'cancelled')
# #401: steady room noise in, what Home Assistant receives out.
def steady_noise(count,seed=401):
 r=random.Random(seed);return [max(-32768,min(32767,int(r.gauss(0,800)))) for _ in range(count)]
def rms(values):return math.sqrt(sum(v*v for v in values)/len(values))
class NoiseSuppressionCase(Daemon):
 def streamed_audio(self):
  noise=steady_noise(48000);self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,40000,320):a.pcm(i,noise[i:i+320])
  time.sleep(.2);a.wake(38000);t,b=receive(self.s);self.assertEqual(t,90);self.s.sendall(frame(91))
  for i in range(40000,48000,320):a.pcm(i,noise[i:i+320])
  heard=[]
  while len(heard)<6400:
   t,b=receive(self.s)
   if t==106 and b[:1]==b'\x0a':
    n,k,shift=0,1,0
    while True:
     n|=(b[k]&0x7f)<<shift;k+=1;shift+=7
     if not b[k-1]&0x80:break
    heard+=struct.unpack('<'+'h'*(n//2),b[k:k+n])
  return noise,heard
class NoiseSuppressionOff(NoiseSuppressionCase):
 config_fields=dict(ROOM_BASE)
 def test_default_sends_microphone_audio_unchanged(self):
  noise,heard=self.streamed_audio();start=38000-3200
  self.assertEqual(heard[:6400],noise[start:start+6400],'with the setting absent the audio must be untouched')
class NoiseSuppressionOn(NoiseSuppressionCase):
 config_fields=dict(ROOM_BASE,voice_noise_suppression=True)
 def test_enabled_suppresses_steady_noise_sent_to_home_assistant(self):
  noise,heard=self.streamed_audio();before,after=rms(noise[34800:41200]),rms(heard[:6400])
  self.assertLess(after,before*0.5,'steady noise must be at least 6 dB quieter, got %.1f -> %.1f RMS'%(before,after))
  self.assertGreater(after,before*0.1,'noise must not be cut past the 15 dB floor')
# esphome_server_wake (off by default): Home Assistant runs wake detection on a
# continuous mic stream. The daemon opens a run with USE_VAD|USE_WAKE_WORD (3)
# and no phrase, streams without any device wake event, and stops on mute or
# unsubscribe. With the option absent, on-device wake remains the only starter.
SERVER_WAKE_CONFIG=dict(API_HA_CONFIG,esphome_server_wake=True)
def server_wake_status(p):return json.loads((p/'status.json').read_text())
class ServerWakeStreams(Daemon):
 config_fields=SERVER_WAKE_CONFIG
 def test_server_run_streams_without_device_wake_and_stops_on_unsubscribe(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(1,1),b);self.assertIn(num(3,3),b);self.assertIn(text(4,b'\x1d'+struct.pack('<f',1.0)),b);self.assertNotIn(b'Alexa',b)
  self.s.sendall(frame(91));t,b=receive(self.s);self.assertEqual(t,106)
  self.assertTrue(server_wake_status(self.p)['server_wake_streaming'])
  self.s.sendall(frame(89,num(1,0)))
  while True:
   t,b=receive(self.s)
   if t==90:break
  self.assertNotIn(num(1,1),b);self.assertFalse(server_wake_status(self.p)['server_wake_streaming'])
class ServerWakeIgnoresDeviceWake(Daemon):
 config_fields=SERVER_WAKE_CONFIG
 def test_device_wake_does_not_start_a_second_run_while_server_wake_is_on(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  t,b=receive(self.s);self.assertEqual(t,90)
  self.s.sendall(frame(91));self.s.sendall(frame(92,num(1,2)));time.sleep(.1);a.wake(4000)
  # The run restarts after the server-wake retry delay, never from the device wake.
  messages=[]
  while True:
   t,b=receive(self.s);messages.append((t,b))
   if t==90:break
  self.assertIn(num(3,3),messages[-1][1]);self.assertNotIn(b'Alexa',messages[-1][1])
class ServerWakeMuteStops(Daemon):
 config_fields=SERVER_WAKE_CONFIG
 def test_mute_stops_the_stream_and_unmute_resumes_it(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  t,b=receive(self.s);self.assertEqual(t,90);self.s.sendall(frame(91));t,b=receive(self.s);self.assertEqual(t,106)
  self.s.sendall(frame(33,num(1,2)+num(2,1)))
  while True:
   t,b=receive(self.s)
   if t==90:break
  self.assertNotIn(num(1,1),b)
  self.s.sendall(frame(33,num(1,2)))
  while True:
   t,b=receive(self.s)
   if t==90:break
  self.assertIn(num(1,1),b);self.assertIn(num(3,3),b)
# Some boards' idme carries only mac_addr = "0" and no usable MAC, so identity
# falls back to wlan0's factory address; a configured or idme MAC still takes
# precedence.
IDENTITY_BASE={'hostname':'fixture-satellite','ha_protocol':'esphome','voice_assistant_mode':1,'esphome_noise_key':''}
class WlanFactoryIdentity(Daemon):
 config_fields=IDENTITY_BASE
 def daemon_args(self):
  self.wlan=self.p/'wlan0-address';self.wlan.write_text('a4:5e:60:12:34:56\n')
  return ['--wlan-mac-path',str(self.wlan)]
 def test_fallback_mac_is_identity(self):
  self.hello();self.s.sendall(frame(9));t,b=receive(self.s);self.assertEqual(t,10);self.assertIn(text(3,'a4:5e:60:12:34:56'),b)
# A sysfs-shaped path makes the daemon ask the driver for the permanent
# address; when the driver has none (this fixture directory is not an
# interface) the current /sys address is the fallback.
class WlanDriverWithoutPermanent(Daemon):
 config_fields=IDENTITY_BASE
 def daemon_args(self):
  iface=self.p/'wlan0';iface.mkdir();self.wlan=iface/'address';self.wlan.write_text('a4:5e:60:12:34:56\n')
  return ['--wlan-mac-path',str(self.wlan)]
 def test_current_address_is_the_fallback(self):
  self.hello();self.s.sendall(frame(9));t,b=receive(self.s);self.assertEqual(t,10);self.assertIn(text(3,'a4:5e:60:12:34:56'),b)
class IdmeMacBeatsWlan(WlanFactoryIdentity):
 def daemon_args(self):
  d=self.p/'idme'/'wifi_mac_addr';d.mkdir(parents=True);(d/'value').write_text('00:11:22:33:44:55\n')
  return ['--idme-root',str(self.p/'idme')]+super().daemon_args()
 def test_fallback_mac_is_identity(self):
  self.hello();self.s.sendall(frame(9));t,b=receive(self.s);self.assertEqual(t,10);self.assertIn(text(3,'00:11:22:33:44:55'),b);self.assertNotIn(text(3,'a4:5e:60:12:34:56'),b)
class WlanFactoryRejected(unittest.TestCase):
 # A locally administered or group address is not a board identity.
 def setUp(self):
  self.assertTrue(os.access(BIN,os.X_OK), 'daemon executable is missing')
  self.tmp=tempfile.TemporaryDirectory(prefix='esphomed-mac-',dir=os.environ.get('TMPDIR'));self.p=pathlib.Path(self.tmp.name)
  self.config=self.p/'config.json';self.config.write_text(json.dumps(IDENTITY_BASE))
  self.wlan=self.p/'wlan0-address';(self.p/'privacy').write_text('0\n')
 def tearDown(self):self.tmp.cleanup()
 def test_local_group_and_malformed_addresses_are_refused(self):
  for mac in ('02:00:00:00:00:01','03:00:00:00:00:01','a4:5e:60:12:34:zz','01:00:00:00:00:00'):
   self.wlan.write_text(mac+'\n')
   proc=subprocess.run([BIN,'--port','60530','--config',str(self.config),'--privacy-state',str(self.p/'privacy'),'--idme-root',str(self.p/'missing-idme'),'--wlan-mac-path',str(self.wlan)],stdout=subprocess.DEVNULL,stderr=subprocess.PIPE,timeout=60)
   self.assertEqual(proc.returncode,1,(mac,proc.stderr))
   self.assertIn(b'invalid config or missing stable MAC',proc.stderr)
 def test_missing_wlan_address_is_refused(self):
  os.unlink(self.wlan) if self.wlan.exists() else None
  proc=subprocess.run([BIN,'--config',str(self.config),'--privacy-state',str(self.p/'privacy'),'--idme-root',str(self.p/'missing-idme'),'--wlan-mac-path',str(self.wlan)],stdout=subprocess.DEVNULL,stderr=subprocess.PIPE,timeout=60)
  self.assertEqual(proc.returncode,1,proc.stderr)
class ServerWakeDefaultOff(Daemon):
 config_fields=API_HA_CONFIG
 def test_default_off_never_streams_without_device_wake(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams()
  for i in range(0,6400,320):a.samples(i)
  time.sleep(.3);self.s.settimeout(.3)
  with self.assertRaises(TimeoutError):receive(self.s)
  a.wake(4000);self.s.settimeout(3);t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(1,1),b);self.assertNotIn(num(3,3),b)
# U541: a voice turn Home Assistant ends without a reply (TTS announced, no
# TTS_END audio, then RUN_END) must not leave the ring thinking until the
# 120 s turn timeout. Real playback is never cut: RUN_END while audio plays
# still waits for it, and a delayed TTS_END before RUN_END still plays.
class AbandonedTurn(Daemon):
 # Reuse the HTTP audio fixture plumbing, not Fixture's inherited tests.
 http_audio=Fixture.http_audio;wait_completion=Fixture.wait_completion
 def start(self):
  self.hello();self.s.sendall(frame(89,num(1,1)+num(2,4)));a=self.adapters['wake'];a.wait_streams();a.samples(0);time.sleep(.1);a.wake(100)
  self.assertEqual(receive(self.s)[0],90);self.s.sendall(frame(91));self.s.sendall(frame(92,num(1,12)))
  end=time.monotonic()+2
  while time.monotonic()<end:
   t,b=receive(self.s)
   if t==106 and b==num(2,1):break
  self.assertTrue(json.loads((self.p/'status.json').read_text())['in_progress']);return a
 def announce(self,url):self.s.sendall(frame(92,num(1,7)+text(2,text(1,'url')+text(2,url))))
 def ended(self):
  # The turn must end bounded after RUN_END, well inside the 120 s turn
  # timeout. No audio was ever played, so there is no 120 completion: the
  # daemon ends the run by sending HA the stop request (90) and going idle.
  end=time.monotonic()+4
  while time.monotonic()<end:
   self.s.settimeout(.1)
   try:t,b=receive(self.s)
   except TimeoutError:continue
   if t==90 and b==num(1,0):break
  else:self.fail('turn with announced TTS and no TTS_END stayed open until the turn timeout')
  self.s.settimeout(3);time.sleep(.2);status=json.loads((self.p/'status.json').read_text());self.assertFalse(status['in_progress']);self.assertEqual(status['last_result'],'success')
  stops=[r['args'] for r in self.adapters['led'].calls if r['cmd']=='pattern' and r['args'].get('name')=='stop' and r['args'].get('owner')=='esphome'];self.assertEqual(len(stops),1,'ring must go idle exactly once, not stay thinking')
 def test_run_end_after_announced_tts_without_tts_end_ends_the_turn(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1400)*1000)
  self.start();self.announce(self.http_audio(wav.getvalue()));self.s.sendall(frame(92,num(1,2)));self.ended()
  with contextlib.suppress(BlockingIOError):os.read(self.busfd,1<<20)
  time.sleep(.3)
  with contextlib.suppress(BlockingIOError):self.busbytes+=os.read(self.busfd,1<<20)
  self.assertFalse(self.busbytes,'a run that ended without TTS_END must not play anything')
  a=self.adapters['wake'];a.samples(6400);a.wake(6600);t,b=receive(self.s);self.assertEqual(t,90);self.assertIn(num(1,1),b,'next turn must be accepted after the abandoned one is cleared')
 def test_run_end_with_unplayable_announced_tts_is_not_a_playback_error(self):
  # The run ended before playback was attempted: that is a finished turn, not a playback failure.
  self.start();self.announce('http://127.0.0.1:1/never.wav');self.s.sendall(frame(92,num(1,2)));self.ended()
 def test_delayed_tts_before_run_end_still_plays(self):
  wav=io.BytesIO()
  with wave.open(wav,'wb') as w:w.setnchannels(1);w.setsampwidth(2);w.setframerate(48000);w.writeframes(struct.pack('<h',1400)*1000)
  data=wav.getvalue();pcm=struct.pack('<h',1400)*2000
  self.start();self.s.sendall(frame(92,num(1,100)+text(2,text(1,'tts_start_streaming')+text(2,'1'))))
  time.sleep(.4);self.s.sendall(frame(92,num(1,8)+text(2,text(1,'url')+text(2,self.http_audio(data)))));self.wait_completion();self.assertEqual(self.sound(),pcm)
  self.s.sendall(frame(92,num(1,2)));time.sleep(.2);self.assertFalse(json.loads((self.p/'status.json').read_text())['in_progress'])
if __name__=='__main__':unittest.main()
