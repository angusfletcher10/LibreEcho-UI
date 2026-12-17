"""MIT. Portable CPU-only native fixtures; never accesses a real audio device."""
from pathlib import Path
if not __debug__: raise RuntimeError("assertions required")
import json,os,shlex,subprocess,tempfile

ROOT=Path(__file__).resolve().parents[1]
report={'scope':__doc__,'commands':[],'device_access':False,'acoustic_acceptance':False}
compiler=shlex.split(os.environ.get('CC','cc'))
def call(args,stdin=None):
 r=subprocess.run(args,input=stdin,capture_output=True,text=True,cwd=ROOT)
 report['commands'].append({'args':[str(x) for x in args],'exit':r.returncode,'stdout':r.stdout,'stderr':r.stderr})
 if r.returncode: raise RuntimeError(r.stderr)
 return r.stdout
with tempfile.TemporaryDirectory(prefix='libreecho-public-radar-fixture-') as temporary:
 build=Path(temporary).resolve()
 assert build.is_dir() and not build.is_symlink()
 wire=None
 for case in ['readback','backend','json']:
  binary=build/case
  args=compiler+['-std=c99','-O0','-ffunction-sections','-fdata-sections','-I'+str(ROOT/'src'),'-I'+str(ROOT/'src/adapter'),
                 str(ROOT/('tests/test_gain_'+case+'_v3.c'))]
  if case=='backend':args.append(str(ROOT/'src/json.c'))
  call(args+['-Wl,--gc-sections','-lm','-o',str(binary)])
  out=call([str(binary)],stdin=wire if case=='backend' else None)
  if case=='readback':
   value=next(x[len('NATIVE_STATUS_JSON='):] for x in out.splitlines() if x.startswith('NATIVE_STATUS_JSON='))
   native=json.loads(value)
   assert native['ok'] and native['data']['muted'] and native['data']['microphone_gain']==81
   assert [native['data']['dif1_'+str(i)] for i in range(8)]==[i%2 for i in range(8)]
   wire=value[value.index('"data":')+7:-1]+'\n';assert json.loads(wire)==native['data']
  if case=='json':
   actual=[json.loads(x) for x in out.splitlines()]
   assert actual[-1]['consistent'] is False and actual[-2]['consistent'] is True
   assert actual[0]=={'available':False}
   assert actual[1]['raw_stereo_values']==[[0,1]]*4 and actual[1]['raw_maximum']==1
   assert actual[2]['raw_stereo_values']==[[64,64]]*4 and actual[2]['raw_maximum']==80
 for mode,flags in [('observation',[])]:
  binary=build/mode
  call(compiler+['-std=c99','-O0','-Werror=implicit-function-declaration','-ffunction-sections','-fdata-sections',*flags,
                 '-I'+str(ROOT/'src'),'-I'+str(ROOT/'src/adapter'),str(ROOT/'tests/test_radar_observation_build.c'),
                 '-Wl,--gc-sections','-lm','-o',str(binary)])
  call([str(binary)])
 report['source_build_modes_verified']=True
 report['native_to_backend_wire_verified']=wire is not None
 report['independent_API_formatter_decode']=True
print("Radar gain: native status, legacy setter, backend and API formatter passed (mock hardware)")
