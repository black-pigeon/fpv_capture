"""Independent color-carrier and quantized-IQ checks; never opens an SDR."""
import hashlib
import importlib.util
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
spec = importlib.util.spec_from_file_location('color_test_generator', TOOLS / 'generate_fpv.py')
generator = importlib.util.module_from_spec(spec)
spec.loader.exec_module(generator)


class ColorWaveformTest(unittest.TestCase):
    def color_api(self):
        self.assertTrue((TOOLS / 'color_video.py').is_file(), 'color encoder is not implemented')
        import color_video
        return color_video

    def test_color_carrier_and_switching_are_encoded_in_real_cvbs(self):
        color = self.color_api()
        # Independent voltage/carrier oracle, not the encoder's constants.
        for name, count, lines, height, first, fsc in (
            ('pal', 1228800, 625, 576, 22, 4433618.75),
            ('ntsc', 1025024, 525, 480, 20, 315000000 / 88),
        ):
            with self.subTest(standard=name):
                image = np.zeros((height, 720, 3), dtype=np.uint8)
                image[:, :, 0] = 191  # Uniform red, independent of test-card generator.
                video = color.video_frame(image, name, 0, filtered=False)
                self.assertEqual(len(video), count)
                for line in (first, first + 1):
                    n = np.arange(round((line * count / lines) + 20e-6 * 30720000),
                                  round((line * count / lines) + 55e-6 * 30720000))
                    angle = 2 * np.pi * fsc * n / 30720000
                    a = np.column_stack((np.ones(len(n)), np.sin(angle), np.cos(angle)))
                    y, u, v = np.linalg.lstsq(a, video[n], rcond=None)[0]
                    expected_y = .7 * .299 * 191 / 255
                    self.assertAlmostEqual(y, expected_y, places=8)
                    self.assertAlmostEqual(u, -.492 * expected_y, places=8)
                    sign = -1 if name == 'pal' and line % 2 else 1
                    self.assertAlmostEqual(v, sign * .877 * (.7 * 191 / 255 - expected_y), places=8)
                    n = np.arange(round(line * count / lines + 5.8e-6 * 30720000),
                                  round(line * count / lines + 7.8e-6 * 30720000))
                    angle = 2 * np.pi * fsc * n / 30720000
                    a = np.column_stack((np.sin(angle), np.cos(angle)))
                    burst = np.linalg.lstsq(a, video[n], rcond=None)[0]
                    expected = (-.15 / np.sqrt(2), sign * .15 / np.sqrt(2)) if name == 'pal' else (-.15, 0)
                    np.testing.assert_allclose(burst, expected, atol=1e-8)
                # Vertical sync must not contain a burst, regardless of color.
                self.assertAlmostEqual(video[round(6e-6 * 30720000)], 0)

    def test_color_sequence_closes_without_resetting_carrier_at_frame_boundary(self):
        color = self.color_api()
        for name, period in (('pal', 4), ('ntsc', 2)):
            with self.subTest(standard=name):
                image = color.test_card(name, 'bars')
                first = color.video_frame(image, name, 0)
                next_frame = color.video_frame(image, name, 1)
                repeated = color.video_frame(image, name, period)
                np.testing.assert_allclose(first, repeated, atol=1e-10)
                self.assertGreater(float(np.max(np.abs(first - next_frame))), .1)

    def test_cli_color_iq_roundtrip_and_manifest(self):
        for name, frames, height, fsc in (('pal', 4, 576, 4433618.75),
                                          ('ntsc', 2, 480, 315000000 / 88)):
            with self.subTest(standard=name), tempfile.TemporaryDirectory() as temporary:
                out = Path(temporary)
                result = subprocess.run([sys.executable, str(TOOLS / 'generate_fpv.py'),
                    '--color', '--standard', name, '--frames', str(frames), '--output-dir', str(out)],
                    capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                meta = json.loads((out / 'signal.json').read_text())
                self.assertEqual(meta['video_encoding'], 'color-cvbs')
                self.assertEqual(meta['color_subcarrier_hz'], fsc)
                self.assertEqual(meta['color_sequence_frames'], frames)
                self.assertGreater(meta['video_lpf_hz'], 5e6)
                with Image.open(out / 'test_card.png') as image:
                    self.assertEqual(image.size, (720, height))
                data = (out / meta['iq_file']).read_bytes()
                self.assertEqual(meta['sha256'], hashlib.sha256(data).hexdigest())
                iq = np.frombuffer(data, dtype='<i2').reshape(-1, 2)
                z = iq[:, 0].astype(float) + 1j * iq[:, 1]
                fm = np.angle(z * np.conj(np.roll(z, 1))) * 30720000 / (2 * np.pi)
                from color_video import video_frame, test_card
                expected = 8e6 * (video_frame(test_card(name, 'bars'), name, 0) - .2)
                expected += meta['loop_frequency_correction_hz']
                self.assertLess(float(np.max(np.abs(fm[:len(expected)] - expected))), 1600)
                self.assertLess(abs(meta['final_phase_error_rad']), 1e-5)
                check = subprocess.run([sys.executable, str(TOOLS / 'verify_color.py'),
                    '--metadata', str(out / 'signal.json')], capture_output=True, text=True)
                self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
                metrics = json.loads(check.stdout)
                self.assertLess(metrics['max_patch_rgb_error'], 4)
                self.assertLess(metrics['loop_fm_error_hz'], 1600)
                self.assertLess(metrics['max_sync_fm_error_hz'], 1600)
                self.assertLess(metrics['max_frame_join_fm_error_hz'], 1600)
                self.assertEqual(metrics['frame_joins_checked'], frames)
                # Integrity-only success must not certify a corrupted stream.
                damaged = bytearray(data)
                damaged[0] ^= 0x7f
                (out / meta['iq_file']).write_bytes(damaged)
                check = subprocess.run([sys.executable, str(TOOLS / 'verify_color.py'),
                    '--metadata', str(out / 'signal.json')], capture_output=True)
                self.assertNotEqual(check.returncode, 0)

    def test_incomplete_color_sequences_are_rejected_before_writing(self):
        for name, frames in (('pal', 2), ('pal', 5), ('ntsc', 3)):
            with self.subTest(standard=name, frames=frames), tempfile.TemporaryDirectory() as temporary:
                out = Path(temporary) / 'not-created'
                result = subprocess.run([sys.executable, str(TOOLS / 'generate_fpv.py'), '--color',
                    '--standard', name, '--frames', str(frames), '--output-dir', str(out)], capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b'color sequence', result.stderr)
                self.assertFalse(out.exists())


class ColorVerifierRegressionTest(unittest.TestCase):
    """Rehashed semantic faults must fail the real file-based oracle, not SHA256."""

    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.sources = {}
        for name, count, lines, height, pulses, first, second, active, fsc in (
            ('pal', 1228800, 625, 576, 5, 22, 335, 10.4e-6, 4433618.75),
            ('ntsc', 1025024, 525, 480, 6, 20, 283, 10.5e-6, 315000000 / 88),
        ):
            out = Path(cls.temporary.name) / name
            result = subprocess.run([sys.executable, str(TOOLS / 'generate_fpv.py'),
                '--color', '--standard', name, '--output-dir', str(out)],
                capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            meta = json.loads((out / 'signal.json').read_text())
            cls.sources[name] = (meta, (out / meta['iq_file']).read_bytes(),
                (out / 'test_card.png').read_bytes(),
                (count, lines, height, pulses, first, second, active, fsc))

    def reject_mutation(self, name, mutate):
        from verify_color import verify
        original, data, png, timing = self.sources[name]
        raw = np.frombuffer(data, dtype='<i2').reshape(-1, 2).copy()
        mutate(raw, original, timing)
        changed = raw.tobytes()
        self.assertNotEqual(data, changed, 'mutation must actually alter IQ')
        meta = {**original, 'sha256': hashlib.sha256(changed).hexdigest()}
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary)
            (out / meta['iq_file']).write_bytes(changed)
            (out / 'test_card.png').write_bytes(png)
            manifest = out / 'signal.json'
            manifest.write_text(json.dumps(meta))
            with self.assertRaises(ValueError) as caught:
                verify(manifest)
            self.assertNotIn('SHA256', str(caught.exception))
            return json.loads(str(caught.exception))

    def test_rehashed_negative_rgb_channels_are_not_clipped_away(self):
        for name in self.sources:
            with self.subTest(standard=name):
                def mutate(raw, meta, timing):
                    count, lines, _, _, _, second, active, fsc = timing
                    frame, row, bar = meta['frames'] - 1, 65, 5
                    line = second + row // 2
                    center = active + (bar + .5) * 52e-6 / 8
                    n = np.arange(math.ceil(line * count / lines + (center - 1.5e-6) * 30720000),
                                  math.floor(line * count / lines + (center + 1.5e-6) * 30720000))
                    indices = frame * count + n
                    # Red remains 191, but physically wrong G/B=-64 used to
                    # disappear when the verifier clipped them back to zero.
                    rgb = np.array((191., -64., -64.)) * .7 / 255
                    y = rgb @ np.array((.299, .587, .114))
                    u, v = .492 * (rgb[2] - y), .877 * (rgb[0] - y)
                    phase = 2 * np.pi * fsc * indices / 30720000
                    sign = -1 if name == 'pal' and (frame * lines + line) % 2 else 1
                    volts = y + u * np.sin(phase) + sign * v * np.cos(phase)
                    hz = meta['polarity'] * meta['fm_sensitivity_hz_per_v'] * (volts - .2)
                    hz += meta['loop_frequency_correction_hz']
                    previous = complex(*raw[indices[0] - 1])
                    angles = np.angle(previous) + np.cumsum(hz) * (2 * np.pi / 30720000)
                    raw[indices, 0] = np.rint(16383.5 * np.cos(angles))
                    raw[indices, 1] = np.rint(16383.5 * np.sin(angles))
                metrics = self.reject_mutation(name, mutate)
                self.assertGreaterEqual(metrics['max_patch_rgb_error'], 4)
                self.assertLess(metrics['max_sync_fm_error_hz'], 1600)
                self.assertLess(metrics['max_frame_join_fm_error_hz'], 1600)

    def test_rehashed_vertical_sync_erasure_in_every_field_and_frame(self):
        for name, (meta, _, _, timing) in self.sources.items():
            count, lines, _, pulses, *_ = timing
            for frame in range(meta['frames']):
                for field in range(2):
                    with self.subTest(standard=name, frame=frame, field=field):
                        def mutate(raw, _, timing):
                            begin = frame * count + field * (count // 2)
                            end = begin + math.ceil(3 * pulses * count / (2 * lines))
                            # Preserve sample zero and the replay predecessor:
                            # failure must come from sync, not the old loop check.
                            raw[max(1, begin):end] = (16384, 0)
                        metrics = self.reject_mutation(name, mutate)
                        self.assertGreaterEqual(metrics['max_sync_fm_error_hz'], 1600)

    def test_rehashed_horizontal_sync_erasure_in_both_fields_and_all_frames(self):
        for name, (meta, _, _, timing) in self.sources.items():
            count, lines, _, _, first, second, *_ = timing
            for frame in range(meta['frames']):
                for origin in (first, second):
                    with self.subTest(standard=name, frame=frame, field_origin=origin):
                        def mutate(raw, _, timing):
                            begin = frame * count + math.ceil((origin + 120) * count / lines)
                            raw[begin:begin + 145] = (16384, 0)
                        metrics = self.reject_mutation(name, mutate)
                        self.assertGreaterEqual(metrics['max_sync_fm_error_hz'], 1600)

    def test_rehashed_equalizing_and_broad_pulse_width_faults(self):
        for name, (meta, _, _, timing) in self.sources.items():
            count, lines, _, pulses, *_ = timing
            for field in range(2):
                for pulse in (0, pulses, 2 * pulses):
                    with self.subTest(standard=name, field=field, pulse=pulse):
                        def mutate(raw, _, timing):
                            begin = ((meta['frames'] - 1) * count + field * (count // 2) +
                                     math.ceil(pulse * count / (2 * lines)))
                            # Remove the pulse's first microsecond (including
                            # its leading edge), without touching patch centers.
                            raw[begin:begin + 32] = (16384, 0)
                        metrics = self.reject_mutation(name, mutate)
                        self.assertGreaterEqual(metrics['max_sync_fm_error_hz'], 1600)

    def test_rehashed_rf_phase_jumps_at_every_frame_join(self):
        for name, (meta, _, _, timing) in self.sources.items():
            count = timing[0]
            for frame in range(meta['frames']):
                # +1 at frame zero also proves the replay-neighborhood check
                # goes beyond the existing single-sample boundary assertion.
                for offset in ((1,) if frame == 0 else (0, 1)):
                    with self.subTest(standard=name, frame=frame, offset=offset):
                        def mutate(raw, _, timing):
                            raw[frame * count + offset] = (0, 16384)
                        metrics = self.reject_mutation(name, mutate)
                        self.assertGreaterEqual(metrics['max_frame_join_fm_error_hz'], 1600)


if __name__ == '__main__':
    unittest.main()
