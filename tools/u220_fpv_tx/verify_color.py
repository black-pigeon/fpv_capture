#!/usr/bin/env python3
"""Offline color-IQ oracle using known timing/carrier, NOT an FPGA receiver.

Checks quantized CS16 sync and every frame/replay join. Fits unclipped Y/U/V
on flat patches, or compares selected photo samples to the prepared PNG using
literal timing, matrix, carrier and FIR equations (no encoder imports). This
known-clock diagnostic does not establish broadcast compliance, RF quality,
automatic acquisition or RTL correctness; photo samples are not a full decode.
"""
import argparse
import hashlib
import json
import math
from pathlib import Path

import numpy as np
from PIL import Image


FS = 30720000
# Deliberately independent of generator/receiver modules and metadata timing.
TIMING = {
    'pal': (1228800, 625, 576, 5, 22, 335, 10.4e-6, 4433618.75, 4),
    'ntsc': (1025024, 525, 480, 6, 20, 283, 10.5e-6, 315000000 / 88, 2),
}


def _reference_unfiltered(samples, reference, name):
    """Evaluate the diagnostic CVBS equations, not an encoder-generated oracle."""
    count, lines, height, pulses, first, second, active, fsc, _ = TIMING[name]
    local = samples % count
    line = local * lines // count
    horizontal = (local * lines - line * count) / (FS * lines)
    volts = np.where(horizontal < 4.7e-6, -.3, 0.)
    half_period = count / (2 * lines)
    vertical = np.zeros(samples.size, dtype=bool)
    # Explicit pulse intervals provide an independent check of the field/half-
    # line timing rather than reusing the encoder's field-half counter logic.
    for field_start in (0, count // 2):
        mask = (local >= field_start) & (local < field_start + 3 * pulses * half_period)
        vertical |= mask
        volts[mask] = 0
        for pulse in range(3 * pulses):
            start = field_start + pulse * half_period
            width = half_period - 4.7e-6 * FS if pulses <= pulse < 2 * pulses else 2.35e-6 * FS
            volts[(local >= start) & (local < start + width)] = -.3

    rows = np.full(samples.size, -1, dtype=np.int64)
    even = (line >= first) & (line < first + height // 2)
    odd = (line >= second) & (line < second + height // 2)
    rows[even] = 2 * (line[even] - first)
    rows[odd] = 2 * (line[odd] - second) + 1
    picture = (rows >= 0) & (horizontal >= active) & (horizontal < active + 52e-6)
    x = np.clip((horizontal[picture] - active) * 720 / 52e-6, 0, 719)
    left = x.astype(np.int64)
    fraction = (x - left)[:, None]
    rgb = ((1 - fraction) * reference[rows[picture], left] +
           fraction * reference[rows[picture], np.minimum(left + 1, 719)]) * (.7 / 255)
    y = .299 * rgb[:, 0] + .587 * rgb[:, 1] + .114 * rgb[:, 2]
    u, v = .492 * (rgb[:, 2] - y), .877 * (rgb[:, 0] - y)
    phase = 2 * np.pi * fsc * samples / FS
    sine, cosine = np.sin(phase), np.cos(phase)
    sign = 1 - 2 * ((samples * lines // count) % 2) if name == 'pal' else np.ones(samples.size)
    volts[picture] = y + u * sine[picture] + sign[picture] * v * cosine[picture]
    burst = ~vertical & (horizontal >= 5.6e-6) & (horizontal < 8e-6)
    volts[burst] = (.15 / math.sqrt(2) * (-sine[burst] + sign[burst] * cosine[burst])
                    if name == 'pal' else -.15 * sine[burst])
    return volts


def _reference_cvbs(indices, reference, name):
    """FIR reference at selected absolute samples, including physical neighbors."""
    k = np.arange(-64, 65)
    h = (12e6 / FS) * np.sinc((12e6 / FS) * k) * np.hamming(129)
    h /= h.sum()
    result = np.empty(len(indices))
    # Bound temporary memory for long color sequences and large probe sets.
    for begin in range(0, len(indices), 512):
        neighbors = indices[begin:begin + 512, None] + k
        volts = _reference_unfiltered(neighbors.ravel(), reference, name).reshape(neighbors.shape)
        result[begin:begin + 512] = np.sum(volts * h, axis=1)
    return result


def _sync_probes(name):
    count, lines, _, pulses, *_ = TIMING[name]
    half_period = count / (2 * lines)
    probes = []
    for line in range(lines):
        start = line * 2 * half_period
        probes.extend((math.ceil(start + 1e-6 * FS), math.ceil(start + 3.5e-6 * FS)))
        for edge in (start, start + 4.7e-6 * FS):
            probes.extend(math.ceil(edge) + offset for offset in (-1, 0, 1))
    for field_start in (0, count // 2):
        for pulse in range(3 * pulses):
            start = field_start + pulse * half_period
            width = half_period - 4.7e-6 * FS if pulses <= pulse < 2 * pulses else 2.35e-6 * FS
            probes.extend((math.ceil(start + 1e-6 * FS), math.ceil(start + 10e-6 * FS),
                           math.ceil(start + half_period - 1e-6 * FS)))
            for edge in (start, start + width):
                probes.extend(math.ceil(edge) + offset for offset in (-1, 0, 1))
    return np.unique(np.asarray(probes, dtype=np.int64) % count)


def verify(metadata):
    metadata = Path(metadata)
    meta = json.loads(metadata.read_text())
    if meta.get('video_encoding') != 'color-cvbs' or meta.get('format') != 'cs16_le':
        raise ValueError('requires color-cvbs CS16 metadata')
    name = meta['standard']
    count, lines, height, _, first, second, active, fsc, sequence = TIMING[name]
    frames = meta['frames']
    if type(frames) is not int or not 2 <= frames <= 51 or frames % sequence:
        raise ValueError('incomplete color sequence')
    if meta['sample_rate_hz'] != 30720000 or meta['samples'] != frames * count:
        raise ValueError('wrong rate/sample count')
    filename = meta['iq_file']
    if Path(filename).name != filename:
        raise ValueError('IQ file must be adjacent to metadata')
    path = metadata.parent / filename
    if path.stat().st_size != frames * count * 4 or meta['bytes'] != path.stat().st_size:
        raise ValueError('wrong IQ size')
    digest = hashlib.sha256()
    with path.open('rb') as source:
        for part in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(part)
    if digest.hexdigest() != meta['sha256']:
        raise ValueError('IQ SHA256 mismatch')
    sensitivity = meta['fm_sensitivity_hz_per_v'] * meta['polarity']
    correction = meta['loop_frequency_correction_hz']
    if not math.isfinite(sensitivity) or sensitivity == 0 or not math.isfinite(correction):
        raise ValueError('invalid FM calibration')
    raw = np.memmap(path, dtype='<i2', mode='r', shape=(frames * count, 2))
    photo = meta.get('pattern') == 'image'
    reference_path = metadata.parent / 'test_card.png'
    if photo or 'reference_sha256' in meta:
        if not isinstance(meta.get('reference_sha256'), str):
            raise ValueError('reference_sha256 is required for photo verification')
        if hashlib.sha256(reference_path.read_bytes()).hexdigest() != meta['reference_sha256']:
            raise ValueError('reference PNG SHA256 mismatch')
    with Image.open(reference_path) as image:
        reference = np.asarray(image.convert('RGB'))
    if reference.shape != (height, 720, 3):
        raise ValueError('wrong reference geometry')

    def recover(indices):
        z = raw[indices, 0].astype(float) + 1j * raw[indices, 1]
        previous = raw[(indices - 1) % len(raw), 0].astype(float) + 1j * raw[(indices - 1) % len(raw), 1]
        hz = np.angle(z * np.conj(previous)) * 30720000 / (2 * np.pi)
        return .2 + (hz - correction) / sensitivity, hz

    errors, burst_errors, reference_errors = [], [], []
    sync_errors, join_errors = [], []
    sync_probes = _sync_probes(name)
    photo_rows = np.unique(np.concatenate((np.rint(np.linspace(0, height - 1, 24)).astype(int),
                                          (0, 1, 64, 65, height // 2, height // 2 + 1, height - 2, height - 1))))
    photo_lines = np.where(photo_rows % 2, second, first) + photo_rows // 2
    photo_x = (np.arange(32) + .5) * 720 / 32
    photo_probes = np.ceil(photo_lines[:, None] * count / lines +
                           (active + photo_x * 52e-6 / 720) * FS).astype(np.int64).ravel()

    def fm_errors(indices):
        expected = sensitivity * (_reference_cvbs(indices, reference, name) - .2) + correction
        _, actual = recover(indices % len(raw))
        return np.abs(actual - expected)

    for frame in range(frames):
        sync_errors.append(float(np.max(fm_errors(frame * count + sync_probes))))
        join_errors.append(fm_errors(frame * count + np.arange(-64, 65)))
        if photo:
            reference_errors.append(float(np.max(fm_errors(frame * count + photo_probes))))
        # Both fields, alternating PAL lines, and all eight patch centers.
        for row in (64, 65, 66, 67, height // 2, height // 2 + 1):
            line = (second if row % 2 else first) + row // 2
            # Texture is checked sample-wise above, not as a flat Y/U/V patch.
            for bar in range(0 if photo else 8):
                center = active + (bar + .5) * 52e-6 / 8
                n = np.arange(math.ceil(line * count / lines + (center - 1.5e-6) * 30720000),
                              math.floor(line * count / lines + (center + 1.5e-6) * 30720000))
                absolute = frame * count + n
                volts, _ = recover(absolute)
                phase = 2 * np.pi * fsc * absolute / 30720000
                y, u, v = np.linalg.lstsq(np.column_stack((np.ones(len(n)), np.sin(phase), np.cos(phase))),
                                         volts, rcond=None)[0] / .7
                if name == 'pal' and (frame * lines + line) % 2:
                    v = -v
                red, blue = y + v / .877, y + u / .492
                green = (y - .299 * red - .114 * blue) / .587
                rgb = np.array((red, green, blue)) * 255
                expected = reference[row, bar * 90 + 45]
                errors.append(float(np.max(np.abs(rgb - expected))))
            n = np.arange(math.ceil(line * count / lines + 5.8e-6 * 30720000),
                          math.floor(line * count / lines + 7.8e-6 * 30720000))
            absolute = frame * count + n
            volts, _ = recover(absolute)
            phase = 2 * np.pi * fsc * absolute / 30720000
            burst = np.linalg.lstsq(np.column_stack((np.ones(len(n)), np.sin(phase), np.cos(phase))),
                                    volts, rcond=None)[0][1:]
            sign = -1 if (frame * lines + line) % 2 else 1
            expected = np.array((-.15 / np.sqrt(2), sign * .15 / np.sqrt(2))) if name == 'pal' else np.array((-.15, 0))
            burst_errors.append(float(np.max(np.abs(burst - expected))))
    result = dict(standard=name, frames=frames,
                  max_burst_component_error_v=max(burst_errors),
                  loop_fm_error_hz=float(join_errors[0][64]),
                  max_frame_join_fm_error_hz=float(np.max(join_errors)),
                  frame_joins_checked=frames,
                  max_sync_fm_error_hz=max(sync_errors),
                  sync_samples_checked=len(sync_probes) * frames,
                  scope=('known-timing/carrier selected-sample prepared-PNG CVBS/FIR check; not a full photo decode, RF or RTL validation'
                         if photo else 'known-timing/carrier offline IQ check; not RF or RTL validation'))
    if photo:
        result.update(max_reference_fm_error_hz=max(reference_errors),
                      max_reference_cvbs_error_v=max(reference_errors) / abs(sensitivity),
                      reference_samples_checked=len(photo_probes) * frames)
    else:
        result['max_patch_rgb_error'] = max(errors)
    if result.get('max_patch_rgb_error', 0) >= 4 or result['max_burst_component_error_v'] >= .005 or \
            result['loop_fm_error_hz'] >= 1600 or result['max_frame_join_fm_error_hz'] >= 1600 or \
            result['max_sync_fm_error_hz'] >= 1600 or result.get('max_reference_fm_error_hz', 0) >= 1600:
        raise ValueError(json.dumps(result))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--metadata', type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(verify(args.metadata), indent=2))


if __name__ == '__main__':
    main()
