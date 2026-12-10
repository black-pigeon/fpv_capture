"""Photo oracle checks from a local asymmetric fixture; no SDR or network."""
import hashlib
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / 'tools/u220_fpv_tx'
sys.path.insert(0, str(TOOLS))


class PhotoOracleTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temporary.cleanup)
        root = Path(cls.temporary.name)
        y, x = np.indices((311, 473))
        pixels = np.stack(((3 * x + y) % 256, (x + 5 * y) % 256,
                           127 * ((x // 5 + y // 3) % 2) + (2 * x + y) % 128), axis=2)
        cls.image = root / 'asymmetric-gradient.png'
        Image.fromarray(pixels.astype(np.uint8), 'RGB').save(cls.image)
        cls.sources = {}
        for name in ('pal', 'ntsc'):
            out = root / name
            # Exercise both FM polarities, without importing any encoder to
            # calculate expected samples in the oracle or this test.
            result = subprocess.run([sys.executable, str(TOOLS / 'generate_fpv.py'),
                '--color', '--standard', name, '--image', str(cls.image),
                '--polarity', '-1' if name == 'ntsc' else '1', '--output-dir', str(out)],
                capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            meta = json.loads((out / 'signal.json').read_text())
            cls.sources[name] = (meta, (out / meta['iq_file']).read_bytes(),
                                 (out / 'test_card.png').read_bytes())

    def fixture(self, out, name):
        original, data, png = self.sources[name]
        meta = dict(original)
        (out / meta['iq_file']).write_bytes(data)
        (out / 'test_card.png').write_bytes(png)
        manifest = out / 'signal.json'
        manifest.write_text(json.dumps(meta))
        return manifest, meta

    def test_cli_photo_iq_matches_prepared_reference_samples(self):
        for name, (meta, _, png) in self.sources.items():
            with self.subTest(standard=name):
                self.assertEqual(meta['pattern'], 'image')
                self.assertEqual(meta['source_image']['name'], self.image.name)
                self.assertEqual(meta['source_image']['sha256'],
                                 hashlib.sha256(self.image.read_bytes()).hexdigest())
                self.assertEqual(meta['reference_sha256'], hashlib.sha256(png).hexdigest())
                manifest = Path(self.temporary.name) / name / 'signal.json'
                check = subprocess.run([sys.executable, str(TOOLS / 'verify_color.py'),
                    '--metadata', str(manifest)], capture_output=True, text=True)
                self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
                metrics = json.loads(check.stdout)
                self.assertLess(metrics['max_reference_fm_error_hz'], 1600)
                self.assertLess(metrics['max_reference_cvbs_error_v'], 1600 / 8e6)
                self.assertGreater(metrics['reference_samples_checked'], 100)
                self.assertLess(metrics['max_sync_fm_error_hz'], 1600)
                self.assertLess(metrics['max_frame_join_fm_error_hz'], 1600)
                self.assertIn('selected', metrics['scope'])

    def test_photo_reference_hash_is_required_and_verified(self):
        from verify_color import verify
        for name in self.sources:
            for fault in ('missing', 'changed-png'):
                with self.subTest(standard=name, fault=fault), tempfile.TemporaryDirectory() as temporary:
                    out = Path(temporary)
                    manifest, meta = self.fixture(out, name)
                    if fault == 'missing':
                        meta.pop('reference_sha256')
                        manifest.write_text(json.dumps(meta))
                    else:
                        path = out / 'test_card.png'
                        with Image.open(path) as image:
                            pixels = np.array(image)
                        pixels[0, 0] ^= 255
                        Image.fromarray(pixels, 'RGB').save(path)
                    with self.assertRaisesRegex(ValueError, 'reference.*SHA256|reference_sha256'):
                        verify(manifest)

    def test_rehashed_photo_texture_damage_is_rejected(self):
        from verify_color import verify
        for name in self.sources:
            with self.subTest(standard=name), tempfile.TemporaryDirectory() as temporary:
                out = Path(temporary)
                manifest, meta = self.fixture(out, name)
                raw = np.frombuffer(self.sources[name][1], dtype='<i2').reshape(-1, 2).copy()
                count, lines, second, active = ((1228800, 625, 335, 10.4e-6) if name == 'pal' else
                                                (1025024, 525, 283, 10.5e-6))
                line = second + 65 // 2
                begin = ((meta['frames'] - 1) * count +
                         math.ceil(line * count / lines + (active + 20e-6) * 30720000))
                raw[begin:begin + round(20e-6 * 30720000)] = (16384, 0)
                blob = raw.tobytes()
                (out / meta['iq_file']).write_bytes(blob)
                meta['sha256'] = hashlib.sha256(blob).hexdigest()
                manifest.write_text(json.dumps(meta))
                with self.assertRaises(ValueError) as caught:
                    verify(manifest)
                metrics = json.loads(str(caught.exception))
                self.assertIn('max_reference_fm_error_hz', metrics)
                self.assertGreaterEqual(metrics['max_reference_fm_error_hz'], 1600)
                self.assertLess(metrics['max_sync_fm_error_hz'], 1600)
                self.assertLess(metrics['max_frame_join_fm_error_hz'], 1600)


if __name__ == '__main__':
    unittest.main()
