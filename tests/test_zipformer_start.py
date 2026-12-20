"""Real local recognizer regression. Supply the Sherpa SDK and shipped STT model."""
import os
from pathlib import Path
import subprocess
import tempfile
import wave

sdk = Path(os.environ['SHERPA_HOST_PREFIX']).resolve()
model = Path(os.environ['LIBREECHO_STT_MODEL_DIR']).resolve()
with wave.open('tests/voice-e2e/fixtures/alexa-what-time.wav', 'rb') as wav:
    assert wav.getparams()[:3] == (1, 2, 16000)
    samples = wav.readframes(wav.getnframes())
with tempfile.TemporaryDirectory() as tmp:
    exe = str(Path(tmp) / 'zipformer-start')
    subprocess.run(['c++', '-std=c++17', '-O2', '-Isrc/adapter',
                    '-I' + str(sdk / 'include'), 'src/adapter/stt_engine_sherpa.cpp',
                    'tests/test_zipformer_start.cpp', '-L' + str(sdk / 'lib'),
                    '-Wl,-rpath,' + str(sdk / 'lib'), '-lsherpa-onnx-c-api',
                    '-o', exe], check=True, timeout=60)
    subprocess.run([exe, str(model)], input=samples, check=True, timeout=90)
