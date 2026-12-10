"""Standalone 30.72-MSPS PAL-B/G and NTSC-M color CVBS test encoder.

No receiver RTL, private simulation model or receiver coefficients are used.
Volts: sync=-0.3, blank/black=0, white=0.7; zero-setup NTSC test source.
Y=.299R+.587G+.114B, U=.492(B-Y), V=.877(R-Y). PAL switches V each H.
The carrier runs on absolute sample time, including blanking and frame edges.
Loop only complete color sequences: PAL eight fields, NTSC four fields.
This is a deterministic diagnostic source, not a certified broadcast encoder;
audio, RF pre-emphasis and the NTSC 7.5-IRE setup option are not modeled.
"""
import hashlib
import io
import math
from pathlib import Path

import numpy as np
from PIL import Image, ImageOps

FS = 30_720_000
LANCZOS = getattr(Image, 'Resampling', Image).LANCZOS
PATTERNS = ('bars', 'gray', 'red', 'green', 'blue', 'rows')
TIMING = {
    'pal': (1228800, 625, 576, 5, 22, 335, 10.4e-6, 709379, 4915200, 4),
    'ntsc': (1025024, 525, 480, 6, 20, 283, 10.5e-6, 2625, 22528, 2),
}


def load_image(path, standard):
    """Prepare a JPEG/PNG photo without stretching or clipping its colors."""
    if standard not in TIMING:
        raise ValueError('unknown color standard')
    path = Path(path)
    if path.stat().st_size > 32 * 1024 * 1024:
        raise ValueError('image file must not exceed 32 MiB')
    data = path.read_bytes()
    try:
        source = Image.open(io.BytesIO(data))
    except Image.DecompressionBombError as error:
        raise ValueError('image must not exceed 40 megapixels') from error
    with source:
        if source.format not in ('JPEG', 'PNG'):
            raise ValueError('choose a JPEG or PNG image')
        if source.width * source.height > 40_000_000:
            raise ValueError('image must not exceed 40 megapixels')
        oriented = ImageOps.exif_transpose(source).convert('RGBA')
        rgb = Image.new('RGBA', oriented.size, (0, 0, 0, 255))
        rgb.alpha_composite(oriented)
        rgb = rgb.convert('RGB')
    height = TIMING[standard][2]
    fitted = ImageOps.contain(rgb, (720, height), LANCZOS)
    canvas = Image.new('RGB', (720, height), 'black')
    canvas.paste(fitted, ((720 - fitted.width) // 2, (height - fitted.height) // 2))
    return canvas, dict(name=path.name, sha256=hashlib.sha256(data).hexdigest(),
                       original_width=rgb.width, original_height=rgb.height, fit='contain-black')


def test_card(standard, pattern='bars'):
    if standard not in TIMING or pattern not in PATTERNS:
        raise ValueError('unknown color standard/pattern')
    height = TIMING[standard][2]
    bars = np.array(((191,191,191), (191,191,0), (0,191,191), (0,191,0),
                     (191,0,191), (191,0,0), (0,0,191), (0,0,0)), dtype=np.uint8)
    pixels = np.tile(np.repeat(bars, 90, axis=0)[None, :, :], (height, 1, 1))
    if pattern == 'gray':
        gray = np.repeat(np.rint(np.linspace(191, 0, 8)).astype(np.uint8), 90)
        pixels[:] = gray[None, :, None]
    elif pattern in ('red', 'green', 'blue'):
        pixels[:] = 0
        pixels[:, :, ('red', 'green', 'blue').index(pattern)] = 191
    elif pattern == 'rows':
        level = .35 + .65 * (np.arange(height) % 16) / 15
        pixels = np.rint(pixels * level[:, None, None]).astype(np.uint8)
    return Image.fromarray(pixels, 'RGB')


def video_frame(image, standard, frame_index, filtered=True):
    if standard not in TIMING:
        raise ValueError('unknown color standard')
    if type(frame_index) is not int or frame_index < 0:
        raise ValueError('frame_index must be a nonnegative integer')
    count, lines, height, pulses, first, second, start, num, den, _ = TIMING[standard]
    pixels = np.asarray(image, dtype=np.float64)
    if pixels.shape != (height, 720, 3) or not np.isfinite(pixels).all() or \
            np.min(pixels) < 0 or np.max(pixels) > 255:
        raise ValueError('color image must be height x 720 x RGB, in 0..255')
    # Halo uses the previous/next physical frame, not a repeated one-frame
    # carrier. It makes FIR filtering continuous across replay boundaries.
    halo = 64 if filtered else 0
    absolute = np.arange(-halo, count + halo, dtype=np.int64) + frame_index * count
    n = absolute % count
    line = n * lines // count
    lt = (n * lines % count) / (FS * lines)
    half = (n * 2 % count) * lines // count
    ht = (n * 2 * lines % count) / (2 * FS * lines)
    vertical = half < 3 * pulses
    broad = (half >= pulses) & (half < 2 * pulses)
    signal = np.zeros(len(n), dtype=np.float64)
    signal[lt < 4.7e-6] = -.3
    signal[vertical] = 0
    signal[vertical & (ht < np.where(broad, count / (2 * lines * FS) - 4.7e-6, 2.35e-6))] = -.3
    row = np.full(len(n), -1, dtype=np.int32)
    for origin, parity in ((first, 0), (second, 1)):
        mask = (line >= origin) & (line < origin + height // 2)
        row[mask] = 2 * (line[mask] - origin) + parity
    active = (row >= 0) & (lt >= start) & (lt < start + 52e-6)
    xpos = np.clip((lt[active] - start) / 52e-6 * 720, 0, 719)
    x = xpos.astype(int)
    fraction = (xpos - x)[:, None]
    rgb = (pixels[row[active], x] * (1 - fraction) +
           pixels[row[active], np.minimum(x + 1, 719)] * fraction) * (.7 / 255)
    y = rgb @ np.array((.299, .587, .114))
    u, v = .492 * (rgb[:, 2] - y), .877 * (rgb[:, 0] - y)
    # Integer reduced carrier fractions avoid floating-point phase drift.
    phase = (2 * math.pi / den) * ((absolute % den) * num % den)
    sine, cosine = np.sin(phase), np.cos(phase)
    sign = 1 - 2 * ((absolute * lines // count) % 2) if standard == 'pal' else np.ones(len(n))
    signal[active] = y + u * sine[active] + sign[active] * v * cosine[active]
    burst = (~vertical) & (lt >= 5.6e-6) & (lt < 8e-6)
    if standard == 'pal':
        signal[burst] = .15 / math.sqrt(2) * (-sine[burst] + sign[burst] * cosine[burst])
    else:
        signal[burst] = -.15 * sine[burst]
    if not filtered:
        return signal
    taps = np.arange(129) - 64
    h = 2 * 6e6 / FS * np.sinc(2 * 6e6 / FS * taps) * np.hamming(129)
    h /= h.sum()
    return np.convolve(signal, h, mode='valid')
