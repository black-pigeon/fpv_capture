"""Photo loading, metadata and early CLI rejection; no SDR access."""
import hashlib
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


class ImageInputTest(unittest.TestCase):
    def test_loader_preserves_rgb_aspect_and_black_padding(self):
        import color_video
        with tempfile.TemporaryDirectory() as temporary:
            source = Path(temporary) / 'wide.png'
            image = Image.new('RGB', (800, 200), (26, 117, 203))
            image.save(source)
            for standard, height in (('pal', 576), ('ntsc', 480)):
                with self.subTest(standard=standard):
                    fitted, meta = color_video.load_image(source, standard)
                    self.assertEqual(fitted.size, (720, height))
                    self.assertEqual(fitted.mode, 'RGB')
                    a = np.array(fitted)
                    self.assertEqual(tuple(a[height // 2, 360]), (26, 117, 203))
                    self.assertTrue(np.all(a[:(height - 180) // 2] == 0))
                    self.assertEqual(meta['sha256'], hashlib.sha256(source.read_bytes()).hexdigest())
                    self.assertEqual(meta['name'], 'wide.png')
                    self.assertEqual(meta['fit'], 'contain-black')

    def test_transparency_composites_onto_black(self):
        import color_video
        with tempfile.TemporaryDirectory() as temporary:
            source = Path(temporary) / 'alpha.png'
            Image.new('RGBA', (20, 20), (255, 0, 255, 0)).save(source)
            fitted, _ = color_video.load_image(source, 'pal')
            self.assertFalse(np.asarray(fitted).any())

    def test_bad_photo_parameters_do_not_create_output(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / 'photo.png'
            Image.new('RGB', (80, 60), (40, 120, 220)).save(source)
            broken = root / 'broken.jpg'
            broken.write_text('not an image')
            for extra in (['--image', str(source)],
                          ['--color', '--image', str(source), '--pattern', 'bars'],
                          ['--color', '--image', str(root / 'missing.png')],
                          ['--color', '--image', str(broken)]):
                with self.subTest(arguments=extra):
                    out = root / 'must-not-exist'
                    p = subprocess.run([sys.executable, str(TOOLS / 'generate_fpv.py'),
                        '--output-dir', str(out), *extra], capture_output=True)
                    self.assertNotEqual(p.returncode, 0)
                    self.assertFalse(out.exists(), p.stderr.decode())


if __name__ == '__main__':
    unittest.main()
