"""Host integration checks with the real, pinned Alexa networks."""
import os
import subprocess
import unittest

import numpy as np

from .. import scene
from . import compare, rooms, wakes


class Listener(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build = compare.HERE.parent / 'build'
        cls.cmd = [build/'wake-replay', '--models', build/'oww', '--runtime', os.environ['ORT_LIB']]
        for name, sha in wakes.MODELS.items():
            if compare.digest((build/'oww'/name).read_bytes()) != sha:
                raise ValueError(f'unexpected model: {name}')
        cls.word = rooms.read(build/'alexa-voices/Samantha-wake.wav').astype('<i2')

    def setUp(self):
        self.length = 6*rooms.RATE
        self.pcm = np.zeros(self.length, '<i2')
        start = 2*rooms.RATE
        self.pcm[start:start+len(self.word)] = self.word
        self.data = np.zeros(self.length//rooms.HOP, compare.RESULT)
        self.raw = np.frombuffer(scene.pack(scene.project([(self.pcm/32768., 145)])),
                                 'u1').reshape(-1, 9, 3)

    def hybrid(self, wire=None):
        return wakes.replay(self.cmd, wire or wakes.wire(self.raw, self.data))

    def test_discovery_needs_no_id_and_adopts_a_unique_track(self):
        events, work = self.hybrid()
        event, = events
        self.assertIsNone(event['source_id'])
        self.assertEqual((event['path'], event['held']), ('spatial', False))
        self.assertLessEqual(compare.error(event['azimuth_deg'], 145), 20)
        self.assertGreaterEqual(event['emitted_sample'], event['sample'])
        self.assertEqual(work['extra'], 0)
        self.assertGreater(work['discovery'], 0)
        # One source cannot start the extra stream. Discovery takes its ID.
        self.data['tracks'][:, 0, 1] = (30, 145)
        self.data['audio'][:, 0, 0] = self.pcm.reshape(-1, rooms.HOP)
        events, work = self.hybrid()
        self.assertEqual([(e['source_id'], e['path']) for e in events], [(30, 'spatial')])
        self.assertEqual(work['extra'], 0)

    def test_hybrid_requires_competition_and_isolates_histories(self):
        # Only an isolated source hears Alexa. Neither growth nor the raw
        # channels supply evidence. A steady tone is the competing source.
        self.raw = np.zeros_like(self.raw)
        self.data['tracks'][:, 0, 1] = (10, 355)
        self.data['audio'][:, 0, 0] = self.pcm.reshape(-1, rooms.HOP)
        self.assertEqual(self.hybrid(), ([], dict(discovery=74, extra=0, starts=0)))
        self.data['tracks'][:, 0, 2] = (17, 5)
        tone = 700*np.sin(np.arange(self.length)*2*np.pi*420/rooms.RATE)
        self.data['audio'][:, 1, 0] = tone.reshape(-1, rooms.HOP)
        self.assertEqual(self.hybrid()[1]['extra'], 0)  # wrap around north
        self.data['tracks'][:, 0, 2, 1] = 120
        events, work = self.hybrid()
        self.assertEqual([(e['source_id'], e['path']) for e in events], [(10, 'source')])
        self.assertGreater(work['extra'], 0)
        self.assertLess(work['extra'], work['discovery']//2)
        self.assertEqual(work['starts'], 1)
        # Reordering slots must preserve history. Replacing the ID must not.
        self.data['tracks'][140:, 0, 1:3] = [(17, 120), (10, 355)]
        self.data['audio'][140:, :2, 0] = self.data['audio'][140:, 1::-1, 0].copy()
        self.assertEqual(self.hybrid()[0], events)
        self.data['tracks'][140:, 0, 2, 0] = 99
        self.assertFalse(self.hybrid()[0])

    def test_transport_fails_closed(self):
        block = wakes.wire(self.raw, self.data[:1])
        for bad in [block[:-1], block*2, block.replace(b'6912', b'6911'),
                    block.replace(b'"sources"', b'"growth_deg":[360],"sources"')]:
            with self.assertRaises(subprocess.CalledProcessError):
                self.hybrid(bad)

    def test_growth_steers_the_extra_stream_and_cannot_wake(self):
        self.raw = np.zeros_like(self.raw)
        self.data['tracks'][:, 0, 1:3] = [(10, 90), (17, 355)]

        def ranked(*growth):
            wire = wakes.wire(self.raw, self.data)
            header = '"growth_deg":[%s],"sources"' % ','.join(map(str, growth))
            wire = wire.replace(b'"sources"', header.encode())
            for angle in (90, 355):
                key = f'"azimuth_deg":{angle}'.encode()
                wire = wire.replace(key+b'}', key+b',"snr_db":7.3,"held":false}')
            return [(e['source_id'], e['growth_rank']) for e in self.hybrid(wire)[0]]

        self.assertFalse(ranked(0, 90))
        # Both isolated sources say the word. One extra stream can follow
        # only the direction that micd ranked as rising first.
        for slot in (0, 1):
            self.data['audio'][:, slot, 0] = self.pcm.reshape(-1, rooms.HOP)
        self.assertEqual(ranked(0, 90), [(17, 1)])
        self.assertEqual(ranked(90, 0), [(10, 1)])

    def test_causal_scoring(self):
        onset = 3*rooms.HOP
        event = dict(sample=onset, emitted_sample=onset+2*rooms.RATE,
                     source_id=1, azimuth_deg=145)
        self.assertFalse(wakes.score([event], onset, onset+512, 145, 0)['hit'])
        event['emitted_sample'] = onset+rooms.RATE
        self.assertTrue(wakes.score([event], onset, onset+512, 145, 0)['hit'])
