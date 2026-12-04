"""Board selection in firmware packaging keeps the E200 defaults."""
from pathlib import Path
import json
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from firmware.scripts import package_rootfs_update as rootfs
from firmware.scripts import package_test_sd as sd


class PackagingBoardTest(unittest.TestCase):
    def test_rootfs_archive_records_actual_hardware_register_version(self):
        for board in ('e200', 'e310'):
            for version in (6, 7):
                with self.subTest(board=board, version=version), tempfile.TemporaryDirectory() as temporary:
                    directory = Path(temporary)
                    image = directory / 'rootfs.cpio.gz'
                    image.write_bytes(b'rootfs fixture')
                    manifest = {'board': board, 'capture': {'register_version': version},
                                'bitstream': {'sha256': '1' * 64}}
                    with patch.object(rootfs, 'ROOT', directory), \
                            patch.object(rootfs, 'verify', return_value=manifest), \
                            patch.object(rootfs, 'digest', return_value='0' * 64), \
                            patch('sys.argv', ['package_rootfs_update.py', '--board', board,
                                  '--rootfs', str(image), '--name', 'test-color-rootfs']):
                        rootfs.main()
                    output = directory / f'firmware/build/{board}/images/test-color-rootfs'
                    record = json.loads((output / 'release.json').read_text())
                    self.assertEqual(record['required_fpga_register_version'], version)
                    self.assertEqual(record['required_fpga_sha256'], '1' * 64)
                    self.assertIn(f'capture register v{version}', (output / 'README.txt').read_text())

    def test_archive_records_actual_gray_and_color_hardware_contract(self):
        for board in ('e200', 'e310'):
            for version in (6, 7):
                with self.subTest(board=board, version=version), tempfile.TemporaryDirectory() as temporary:
                    directory = Path(temporary)
                    boot = directory / f'firmware/build/{board}/sd'
                    boot.mkdir(parents=True)
                    for name in sd.core_files(board):
                        (boot / name).write_bytes(b'boot fixture')
                    capture = {'register_version': version, 'packet_version': 2}
                    if version == 7:
                        capture.update(color_packet_version=3, pixel_formats=['GRAY8', 'UYVY422'])
                    manifest = {'board': board, 'capture': capture}
                    with patch.object(sd, 'ROOT', directory), \
                            patch.object(sd, '__file__', str(directory / 'firmware/scripts/package_test_sd.py')), \
                            patch.object(sd, 'verify', return_value=manifest), \
                            patch.object(sd, 'verify_ethernet_dtb', return_value={}), \
                            patch.object(sd, 'digest', return_value='0' * 64), \
                            patch('sys.argv', ['package_test_sd.py', '--board', board, '--name', 'test-color']):
                        sd.main()
                    record = json.loads((boot / 'test-build.json').read_text())
                    self.assertEqual(record['hardware_register_version'], version)
                    self.assertEqual(record['video_packet_version'], 2)
                    if version == 7:
                        self.assertEqual(record['color_packet_version'], 3)
                        self.assertEqual(record['pixel_formats'], ['GRAY8', 'UYVY422'])
                    else:
                        self.assertNotIn('color_packet_version', record)
                        self.assertNotIn('pixel_formats', record)

    def test_sd_cli_board_defaults_and_explicit_selection(self):
        for board, options in [('e200', []), ('e310', ['--board', 'e310'])]:
            with self.subTest(board=board), patch('sys.argv', ['package_test_sd.py', '--verify-only', *options]), \
                    patch.object(sd, 'verify', return_value={}) as verify:
                sd.main()
                verify.assert_called_once_with(sd.ROOT / f'firmware/build/{board}/sd', None, None, board=board)

    def test_rootfs_cli_board_defaults_and_explicit_selection(self):
        for board, options in [('e200', []), ('e310', ['--board', 'e310'])]:
            with self.subTest(board=board), patch('sys.argv', ['package_rootfs_update.py', '--verify-only', *options]), \
                    patch.object(rootfs, 'verify', return_value={}) as verify:
                rootfs.main()
                verify.assert_called_once_with(rootfs.ROOT / f'firmware/build/buildroot/{board}/images/rootfs.cpio.gz',
                                               None, None, board=board)

    def test_explicit_input_paths_are_forwarded_for_selected_board(self):
        for module, options, first in [
            (sd, [], sd.ROOT / 'firmware/build/e310/sd'),
            (rootfs, ['--rootfs', '/tmp/selected-rootfs.cpio.gz'], Path('/tmp/selected-rootfs.cpio.gz')),
        ]:
            with self.subTest(module=module.__name__), patch('sys.argv', [module.__name__, '--verify-only',
                    '--board', 'e310', '--xsa', '/tmp/reviewed.xsa',
                    '--hardware-manifest', '/tmp/reviewed.json', *options]), \
                    patch.object(module, 'verify', return_value={}) as verify:
                module.main()
                verify.assert_called_once_with(first, Path('/tmp/reviewed.xsa'), Path('/tmp/reviewed.json'), board='e310')

    def test_rootfs_verifies_selected_board_and_preserves_stream_checks(self):
        for board in ['e200', 'e310']:
            with self.subTest(board=board), tempfile.TemporaryDirectory() as temporary:
                directory = Path(temporary)
                target = directory / f'firmware/build/buildroot/{board}/target'
                files = {}
                elf = bytearray(20)
                elf[:4] = b'\x7fELF'
                struct.pack_into('<H', elf, 18, 40)
                for name in ['fpv-capture', 'fpv-radio-probe', 'fpv-webd']:
                    data = bytes(elf)
                    if name == 'fpv-webd':
                        data += b'window_phase rf_tunes offset_hz frequency_locked captured_frames waiting_signal '
                        data += b'/api/v1/stream multipart/mixed; boundary=fpv-stream-v1 X-FPV-Metadata dropped_before'
                    path = 'usr/sbin/' + name
                    files[path] = data
                    (target / path).parent.mkdir(parents=True, exist_ok=True)
                    (target / path).write_bytes(data)
                for name in ['index.html', 'app.js', 'style.css']:
                    data = (rootfs.ROOT / 'app/web' / name).read_bytes()
                    files['usr/share/e200-fpv/web/' + name] = data
                    path = directory / 'app/web' / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(data)
                for name in ['etc/init.d/S95fpv-web', 'usr/sbin/fpv-net-diag']:
                    data = (rootfs.ROOT / f'firmware/board/{board}/buildroot/rootfs-overlay' / name).read_bytes()
                    files[name] = data
                    path = directory / f'firmware/board/{board}/buildroot/rootfs-overlay' / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(data)
                files['etc/network/interfaces'] = b'address 192.168.1.10\n'
                modes = {name: 0o100755 for name in files}
                with patch.object(rootfs, 'ROOT', directory), \
                        patch.object(rootfs, 'cpio_files', return_value=(files, modes)), \
                        patch.object(rootfs, 'load_hardware', return_value=({'board': board}, b'')) as load:
                    self.assertEqual(rootfs.verify(Path('fixture.cpio.gz'), board=board), {'board': board})
                    load.assert_called_once_with(None, None, board=board)
                    files['usr/sbin/fpv-webd'] = files['usr/sbin/fpv-webd'].replace(b'X-FPV-Metadata', b'other-header')
                    (target / 'usr/sbin/fpv-webd').write_bytes(files['usr/sbin/fpv-webd'])
                    with self.assertRaises(AssertionError):
                        rootfs.verify(Path('fixture.cpio.gz'), board=board)

    def test_spectrum_package_requires_matching_assets_and_endpoint(self):
        sd.verify_spectrum_assets({}, {})  # Previous hardware stays compatible.
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            (directory / 'app/web').mkdir(parents=True)
            (directory / 'app/web/spectrum.js').write_bytes(b'spectrum-test')
            files = {'usr/share/e200-fpv/web/spectrum.js': b'spectrum-test',
                     'usr/sbin/fpv-webd': b'ELF /api/spectrum endpoint'}
            with patch.object(sd, 'ROOT', directory):
                sd.verify_spectrum_assets(files, {'spectrum': {}})
                files['usr/share/e200-fpv/web/spectrum.js'] = b'old-version'
                with self.assertRaises(AssertionError):
                    sd.verify_spectrum_assets(files, {'spectrum': {}})
                files['usr/share/e200-fpv/web/spectrum.js'] = b'spectrum-test'
                files['usr/sbin/fpv-webd'] = b'ELF previous-version'
                with self.assertRaises(AssertionError):
                    sd.verify_spectrum_assets(files, {'spectrum': {}})

    def test_spectrum_device_tree_resolves_dedicated_receive_dma(self):
        template = r"""/dts-v1/;
        / {
            #address-cells = <1>; #size-cells = <1>;
            intc: interrupt-controller { interrupt-controller; #interrupt-cells = <3>; };
            fpv-spectrum@43c40000 {
                compatible = "microphase,fpv-spectrum-1.0";
                reg = <0x43c40000 0x10000>;
                status = "okay"; dmas = <&dma CHANNEL>; dma-names = "rx";
            };
            amba_pl {
                #address-cells = <1>; #size-cells = <1>; ranges;
                dma: dma@40440000 {
                    #dma-cells = <1>; reg = <0x40440000 0x10000>;
                    dma-channel@40440030 {
                        compatible = "xlnx,axi-dma-s2mm-channel";
                        interrupt-parent = <&intc>; interrupts = <0 IRQ 4>;
                        xlnx,datawidth = <32>;
                    };
                };
            };
        };"""
        with tempfile.TemporaryDirectory() as temporary:
            dts, dtb = [Path(temporary) / n for n in ('test.dts', 'test.dtb')]
            for channel, irq, valid in [(1, 31, True), (0, 31, False), (1, 30, False)]:
                dts.write_text(template.replace('CHANNEL', str(channel)).replace('IRQ', str(irq)))
                subprocess.run(['dtc', '-I', 'dts', '-O', 'dtb', '-o', str(dtb), str(dts)],
                               check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                if valid:
                    sd.verify_spectrum_dtb(dtb)
                else:
                    with self.assertRaises(AssertionError):
                        sd.verify_spectrum_dtb(dtb)

    def test_sd_uses_per_board_bitstream_and_kernel(self):
        self.assertEqual(sd.CORE, sd.core_files('e200'))
        self.assertIn('e310_fpv.bit', sd.core_files('e310'))
        self.assertNotIn('e200_fpv.bit', sd.core_files('e310'))
        self.assertEqual(sd.kernel_source('e200'), sd.ROOT / 'firmware/linux')
        self.assertEqual(sd.kernel_source('e310'), sd.ROOT / 'firmware/build/e310/sources/linux')
        with self.assertRaises(ValueError):
            sd.core_files('e310v2')


if __name__ == '__main__':
    unittest.main()
