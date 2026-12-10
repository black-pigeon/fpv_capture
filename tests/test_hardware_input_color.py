"""Exact legacy/color XSA contracts without exporting or changing hardware."""
import copy
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from test_hardware_input import hardware_fixture, SCRIPT
import test_public_tree
from hardware_input import load_hardware, validate_xsa


def color_fixture(board, extra=None):
    data, manifest = hardware_fixture(extra=extra, board=board)
    # Deliberately independent of the validator's contract constants.
    manifest['capture'] = {
        'register_version': 7, 'packet_version': 2, 'channels': 4,
        'dma_count': 1, 'color_packet_version': 3,
        'pixel_formats': ['GRAY8', 'UYVY422'],
    }
    return data, manifest


class HardwareInputColorTest(unittest.TestCase):
    def test_v9_continuous_supports_wide_on_both_boards(self):
        for board in ('e200', 'e310'):
            with self.subTest(board=board):
                data, manifest = color_fixture(board)
                cap = manifest['capture']
                cap.update(register_version=9, continuous_capture=True)
                cap['wideband_fm'] = True
                self.assertEqual(validate_xsa(data, manifest, board=board),
                                 b'fixture-bitstream\x00')
                cap['wide_standard_hold'] = True
                self.assertEqual(validate_xsa(data, manifest, board=board),
                                 b'fixture-bitstream\x00')
                bad = copy.deepcopy(manifest)
                del bad['capture']['continuous_capture']
                with self.assertRaisesRegex(ValueError, 'capture ABI'):
                    validate_xsa(data, bad, board=board)
                del bad['capture']['wideband_fm']
                bad['capture']['continuous_capture'] = True
                with self.assertRaisesRegex(ValueError, 'capture ABI'):
                    validate_xsa(data, bad, board=board)
                del cap['wide_standard_hold']
                del cap['wideband_fm']
                if board == 'e310':
                    with self.assertRaisesRegex(ValueError, 'capture ABI'):
                        validate_xsa(data, manifest, board=board)
                else:
                    self.assertEqual(validate_xsa(data, manifest, board=board),
                                     b'fixture-bitstream\x00')

    def test_v7_api_accepts_exact_contract_for_both_boards(self):
        for board in ('e200', 'e310'):
            with self.subTest(board=board):
                data, manifest = color_fixture(board)
                try:
                    bit = validate_xsa(data, manifest, board=board)
                except ValueError as error:
                    self.fail(f'exact {board} v7 color contract rejected: {error}')
                self.assertEqual(bit, b'fixture-bitstream\x00')

    def test_v7_load_and_cli_extract_matching_bitstream(self):
        for board in ('e200', 'e310'):
            with self.subTest(board=board), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                data, manifest = color_fixture(board)
                xsa, record, output = root / 'input.xsa', root / 'manifest.json', root / 'out.bit'
                xsa.write_bytes(data)
                record.write_text(json.dumps(manifest))
                self.assertEqual(load_hardware(xsa, record, board=board),
                                 (manifest, b'fixture-bitstream\x00'))
                result = subprocess.run(
                    [sys.executable, str(SCRIPT), '--board', board, '--xsa', str(xsa),
                     '--manifest', str(record), '--output-bit', str(output)],
                    capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f'{board.upper()} XSA', result.stdout)
                self.assertIn('register v7, packet v2', result.stdout)
                self.assertEqual(output.read_bytes(), b'fixture-bitstream\x00')
                self.assertEqual(xsa.read_bytes(), data)
                self.assertEqual(json.loads(record.read_text()), manifest)

    def test_v6_exact_contract_remains_accepted_for_both_boards(self):
        for board in ('e200', 'e310'):
            with self.subTest(board=board):
                data, manifest = hardware_fixture(board=board)
                self.assertEqual(validate_xsa(data, manifest, board=board),
                                 b'fixture-bitstream\x00')

    def test_rejects_versions_and_color_format_variants(self):
        variants = (
            ('register_version', 6), ('register_version', 8),
            ('register_version', '7'), ('packet_version', 3),
            ('color_packet_version', 2), ('color_packet_version', 4),
            ('channels', 1), ('dma_count', 2),
            ('pixel_formats', ['GRAY8']), ('pixel_formats', ['UYVY422']),
            ('pixel_formats', ['UYVY422', 'GRAY8']),
            ('pixel_formats', ['GRAY8', 'YUYV422']),
            ('pixel_formats', ['GRAY8', 'UYVY422', 'RGB24']),
            ('pixel_formats', ['GRAY8', 'UYVY422', 'UYVY422']),
            ('pixel_formats', 'GRAY8,UYVY422'), ('pixel_formats', None),
        )
        for board in ('e200', 'e310'):
            for key, value in variants:
                with self.subTest(board=board, key=key, value=value):
                    data, manifest = color_fixture(board)
                    manifest['capture'][key] = value
                    with self.assertRaisesRegex(ValueError, 'capture ABI'):
                        validate_xsa(data, manifest, board=board)

    def test_rejects_missing_and_extra_fields_in_either_contract(self):
        for board in ('e200', 'e310'):
            for color in (False, True):
                data, manifest = color_fixture(board) if color else hardware_fixture(board=board)
                for key in manifest['capture']:
                    with self.subTest(board=board, color=color, missing=key):
                        bad = copy.deepcopy(manifest)
                        del bad['capture'][key]
                        with self.assertRaisesRegex(ValueError, 'capture ABI'):
                            validate_xsa(data, bad, board=board)
                with self.subTest(board=board, color=color, extra=True):
                    bad = copy.deepcopy(manifest)
                    bad['capture']['future_extension'] = 1
                    with self.assertRaisesRegex(ValueError, 'capture ABI'):
                        validate_xsa(data, bad, board=board)

    def test_register_version_alone_does_not_enable_color(self):
        for board in ('e200', 'e310'):
            for version in (5, 7, 8):
                with self.subTest(board=board, version=version):
                    data, manifest = hardware_fixture(board=board)
                    manifest['capture']['register_version'] = version
                    with self.assertRaisesRegex(ValueError, 'capture ABI'):
                        validate_xsa(data, manifest, board=board)

    def test_color_rejects_cross_board_manifest_and_members(self):
        for board, other in (('e200', 'e310'), ('e310', 'e200')):
            with self.subTest(board=board, kind='manifest'):
                data, manifest = color_fixture(other)
                with self.assertRaisesRegex(ValueError, 'format or board'):
                    validate_xsa(data, manifest, board=board)
            for suffix in ('bit', 'mmi'):
                with self.subTest(board=board, suffix=suffix):
                    data, manifest = color_fixture(board, {f'{other}_fpv.{suffix}': b'wrong-board'})
                    with self.assertRaisesRegex(ValueError, 'unapproved XSA archive member'):
                        validate_xsa(data, manifest, board=board)

    def test_color_rejects_source_payload_even_with_matching_hashes(self):
        for board in ('e200', 'e310'):
            for name, payload in (
                ('system.hwh', b'mod' + b'ule hidden(input clk); endmodule\n'),
                ('ps7_init.tcl', b'create_' + b'project hidden .\n'),
            ):
                with self.subTest(board=board, name=name):
                    data, manifest = color_fixture(board, {name: payload})
                    with self.assertRaisesRegex(ValueError, 'FPGA source payload'):
                        validate_xsa(data, manifest, board=board)

    def test_color_hardware_pairs_pass_public_audit(self):
        audit = test_public_tree.PublicTreeTest()
        for board in ('e200', 'e310'):
            with self.subTest(board=board):
                data, manifest = color_fixture(board)
                base = f'firmware/board/{board}/hardware/'
                result = audit.check_content(base + f'{board}_fpv.xsa', data,
                    {base + 'manifest.json': json.dumps(manifest).encode()})
                self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == '__main__':
    unittest.main()
