"""Receiver color contract: bounded BMP validation without changing routing/schema.

The fixtures have hand-selected BGR bytes and ordinary BITMAPINFOHEADERs;
production parsing/Client/save_frame run unmodified against these bytes.
"""
import contextlib
import http.server
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import threading
import unittest
import urllib.parse

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools/fpv_receiver'))
from fpv_client import Client, Frame, ProtocolError, StreamDisconnected, iter_messages, save_frame
from test_fpv_receiver import SESSION, bmp, metadata, part


def color_bmp(height=576, top_down=True):
    data = bytearray(54 + 2160 * height)
    struct.pack_into('<2sIHHI', data, 0, b'BM', len(data), 0, 0, 54)
    struct.pack_into('<IiiHHIIiiII', data, 14, 40, 720,
                     -height if top_down else height, 1, 24, 0,
                     2160 * height, 0, 0, 0, 0)
    # Logical rows 0, 1 and last: red/green/blue, cyan/yellow, magenta/white.
    for row, pixels in ((0, b'\0\0\xff\0\xff\0\xff\0\0'),
                        (1, b'\xff\xff\0\0\xff\xff'),
                        (height - 1, b'\xff\0\xff\xff\xff\xff')):
        offset = 54 + (row if top_down else height - 1 - row) * 2160
        data[offset:offset + len(pixels)] = pixels
    return bytes(data)


def decode(data, meta=None):
    wire = part('image/bmp', data, meta or metadata()) + b'--fpv-stream-v1--\r\n'
    return list(iter_messages(io.BytesIO(wire)))


@contextlib.contextmanager
def server_for(wire):
    requests = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            requests.append(urllib.parse.urlsplit(self.path))
            self.send_response(200)
            self.send_header('Content-Type', 'multipart/mixed; boundary=fpv-stream-v1')
            self.send_header('Connection', 'close')
            self.end_headers()
            self.wfile.write(wire(len(requests)) if callable(wire) else wire)

    server = http.server.HTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, kwargs={'poll_interval': .01})
    thread.start()
    try:
        yield Client(f'http://127.0.0.1:{server.server_port}'), requests
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


def stream_wire(frames):
    hello = dict(api_version=1, type='hello', session_id=SESSION, cursor=0)
    return (part('application/json', json.dumps(hello).encode()) +
            b''.join(part('image/bmp', data, meta) for meta, data in frames) +
            b'--fpv-stream-v1--\r\n')


class ColorReceiverTest(unittest.TestCase):
    def accepted(self, data, meta):
        try:
            return decode(data, meta)
        except ProtocolError as error:
            self.fail(f'Valid BMP rejected by receiver: {error}')

    def test_pal_ntsc_bmp24_preserve_exact_bgr_rows_and_metadata(self):
        for standard, height in (('PAL', 576), ('NTSC', 480)):
            for top_down in (True, False):
                with self.subTest(standard=standard, top_down=top_down):
                    data = color_bmp(height, top_down)
                    meta = metadata(standard=standard)
                    meta['frequency_hz'] = 5800000300
                    [(decoded, image)] = self.accepted(data, meta)
                    self.assertEqual(decoded, meta)  # No new/renamed network fields.
                    self.assertEqual(image, data)
                    self.assertEqual(len(image), 1244214 if height == 576 else 1036854)
                    row0 = 54 if top_down else 54 + (height - 1) * 2160
                    row1 = 54 + 2160 if top_down else 54 + (height - 2) * 2160
                    last = 54 + (height - 1) * 2160 if top_down else 54
                    self.assertEqual(image[row0:row0 + 9], b'\0\0\xff\0\xff\0\xff\0\0')
                    self.assertEqual(image[row1:row1 + 6], b'\xff\xff\0\0\xff\xff')
                    self.assertEqual(image[last:last + 6], b'\xff\0\xff\xff\xff\xff')

    def test_zero_uncompressed_image_size_and_bmp8_compatibility(self):
        for standard, height in (('PAL', 576), ('NTSC', 480)):
            for source in (bmp(height), color_bmp(height)):
                for zero_size in (True, False):
                    data = bytearray(source)
                    if zero_size:
                        struct.pack_into('<I', data, 34, 0)  # Legal BI_RGB convention.
                    [(meta, image)] = self.accepted(bytes(data), metadata(standard=standard))
                    self.assertEqual(image, data)
                    self.assertEqual(meta['height'], height)

    def test_reject_malformed_bmp24_header_dimensions_stride_and_compression(self):
        # A validator which checks only length/depth would accept these corruptions.
        fields = (
            ('signature', 0, '<2s', b'ZZ'), ('file size', 2, '<I', 54),
            ('reserved1', 6, '<H', 1), ('reserved2', 8, '<H', 1),
            ('pixel offset', 10, '<I', 55), ('gray offset', 10, '<I', 1078),
            ('DIB size', 14, '<I', 108), ('width', 18, '<i', 719),
            ('negative width', 18, '<i', -720), ('zero width', 18, '<i', 0),
            ('huge width', 18, '<i', 2147483647), ('height', 22, '<i', -480),
            ('zero height', 22, '<i', 0), ('huge height', 22, '<i', -2147483648),
            ('planes', 26, '<H', 2), ('depth', 28, '<H', 32),
            ('RLE8', 30, '<I', 1), ('RLE4', 30, '<I', 2), ('bitfields', 30, '<I', 3),
            ('JPEG', 30, '<I', 4), ('PNG', 30, '<I', 5),
            ('alpha bitfields', 30, '<I', 6), ('unknown compression', 30, '<I', 0xffffffff),
            ('short image size', 34, '<I', 1244159),
            ('long image size', 34, '<I', 1244161),
            ('gray stride', 34, '<I', 414720),
            ('wrong padded stride', 34, '<I', 2164 * 576),
            ('color palette', 46, '<I', 256), ('color important palette', 50, '<I', 1),
        )
        valid = color_bmp()
        for name, offset, encoding, value in fields:
            with self.subTest(field=name):
                data = bytearray(valid)
                struct.pack_into(encoding, data, offset, value)
                with self.assertRaises(ProtocolError):
                    decode(bytes(data))

    def test_reject_incomplete_headers_and_short_extra_or_oversized_payload(self):
        source = color_bmp(480)
        for length in (0, 1, 13, 14, 39, 53, 54):
            with self.subTest(header_bytes=length):
                with self.assertRaises(ProtocolError):
                    decode(source[:length], metadata(standard='NTSC'))
        # Update bfSize as well: payload must agree with geometry, not only bfSize.
        for data in (source[:-1], source[:-2160], source + b'x', source + b'\0' * 2160):
            data = bytearray(data)
            struct.pack_into('<I', data, 2, len(data))
            with self.subTest(bytes=len(data)):
                with self.assertRaises(ProtocolError):
                    decode(bytes(data), metadata(standard='NTSC'))
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaises(ProtocolError):
                save_frame(Frame(metadata(), color_bmp() + b'x'), root)
            self.assertEqual(list(Path(root).iterdir()), [])
        wire = part('image/bmp', source, metadata(standard='NTSC'))
        with self.assertRaises(StreamDisconnected):
            list(iter_messages(io.BytesIO(wire[:-200])))

    def test_oversize_content_length_rejected_before_reading_body(self):
        class GuardReader(io.BytesIO):
            def read(self, n=-1):
                raise AssertionError('Oversized frame body was read/allocated')

        wire = b'--fpv-stream-v1\r\nContent-Type: image/bmp\r\nContent-Length: 1244215\r\n\r\n'
        with self.assertRaises(ProtocolError):
            next(iter_messages(GuardReader(wire)))

    def test_color_client_and_recordings_keep_nominal_frequency_routing(self):
        frames = []
        for index, standard in enumerate(('PAL', 'NTSC', 'PAL'), 1):
            meta = metadata(frame_id=index, standard=standard)
            meta['frequency_hz'] += 300
            data = bmp() if index == 3 else color_bmp(meta['height'])
            frames.append((meta, data))
        with server_for(stream_wire(frames)) as (client, requests):
            received = list(client.frames(target_hz=5800000000, reconnect=False))
            self.assertEqual(urllib.parse.parse_qs(requests[0].query), {'target_hz': ['5800000000']})
        self.assertEqual([(f.metadata, f.bmp) for f in received], frames)
        with tempfile.TemporaryDirectory() as root:
            for frame in received:
                self.assertEqual(frame.target_hz, 5800000000)
                self.assertEqual(frame.frequency_hz, 5800000300)
                image, record = save_frame(frame, root)
                self.assertEqual(image.parent, Path(root) / '5800000000Hz' / frame.metadata['standard'] / SESSION)
                self.assertEqual(image.read_bytes(), frame.bmp)
                sidecar = json.loads(record.read_text())
                self.assertEqual({key: sidecar[key] for key in frame.metadata}, frame.metadata)
            self.assertEqual(len(list(Path(root).rglob('*.bmp'))), 3)
            self.assertFalse((Path(root) / '5800000300Hz').exists())

    def test_color_reconnect_preserves_session_cursor_and_frequency_filter(self):
        def wire_for(index):
            hello = dict(api_version=1, type='hello', session_id=SESSION, cursor=index - 1)
            meta = metadata(frame_id=index, standard='PAL' if index == 1 else 'NTSC')
            meta['frequency_hz'] += 300
            return (part('application/json', json.dumps(hello).encode()) +
                    part('image/bmp', color_bmp(meta['height']), meta) +
                    b'--fpv-stream-v1\r\nContent-Ty')

        with server_for(wire_for) as (client, requests):
            events = []
            receiver = client.frames(target_hz=5800000000, retry_seconds=0, on_event=events.append)
            try:
                first, second = next(receiver), next(receiver)
            finally:
                receiver.close()
            self.assertEqual([first.metadata['frame_id'], second.metadata['frame_id']], [1, 2])
            self.assertEqual([first.metadata['standard'], second.metadata['standard']], ['PAL', 'NTSC'])
            self.assertEqual(urllib.parse.parse_qs(requests[1].query),
                             {'target_hz': ['5800000000'], 'session_id': [SESSION], 'after': ['1']})
            self.assertTrue(any(event['type'] == 'reconnect' for event in events))

    def test_color_client_rejects_wrong_target_and_out_of_order_frames(self):
        for wrong_target in (False, True):
            first = metadata(frame_id=1)
            second = metadata(hz=5860000000 if wrong_target else 5800000000, frame_id=2 if wrong_target else 1)
            frames = [(first, color_bmp()), (second, color_bmp())]
            with server_for(stream_wire(frames)) as (client, _):
                receiver = client.frames(target_hz=5800000000, reconnect=False)
                try:
                    self.assertEqual(next(receiver).metadata, first)
                    with self.assertRaises(ProtocolError):
                        next(receiver)
                finally:
                    receiver.close()


if __name__ == '__main__':
    unittest.main()
