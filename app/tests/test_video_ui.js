'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

const paints = [];
let allocations = 0;
const canvas = { getContext: () => ({
    createImageData(width, height) {
        allocations++;
        return { data: new Uint8ClampedArray(width * height * 4) };
    },
    putImageData(image) { paints.push(image.data.slice()); },
}) };
const context = vm.createContext({ TextDecoder,
    document: { getElementById: id => id === 'frame-canvas' ? canvas : { addEventListener() {} } },
    fetch: () => new Promise(() => {}),
});
vm.runInContext(fs.readFileSync(path.join(__dirname, '../web/app.js'), 'utf8'), context);
const { readVideoParts, uyvyCanvas, useRawVideo } = context;

function part(type, body, meta) {
    return Buffer.concat([Buffer.from(`--fpv-stream-v1\r\nContent-Type: ${type}\r\nContent-Length: ${body.length}\r\n` +
        (meta ? `X-FPV-Metadata: ${JSON.stringify(meta)}\r\n` : '') + '\r\n'), body, Buffer.from('\r\n')]);
}
function split(wire) {
    let offset = 0, i = 0;
    return { async read() {
        if (offset === wire.length) return { done: true };
        const n = [1, 2, 71, 32768, 8192][i++ % 5];
        const value = wire.subarray(offset, offset + n); offset += value.length;
        return { done: false, value };
    } };
}
async function main() {
    const meta = { pixel_format: 'UYVY422', width: 720, target_hz: 5804000000, epoch: 8 };
    const parts = [part('application/json', Buffer.from('{"type":"hello"}'))];
    for (const [standard, height] of [['PAL', 576], ['PAL', 576], ['NTSC', 480]]) {
        const bytes = Buffer.alloc(meta.width * height * 2);
        bytes.fill(Buffer.from([128, 16, 128, 235]));
        bytes.set([90, 81, 240, 81], meta.width * height);
        bytes.set([240, 41, 110, 41], bytes.length - meta.width * 2);
        bytes.write('--fpv-stream-v1\r\n', 1626); // Part framing must ignore pixel content.
        parts.push(part('application/x-fpv-uyvy422', bytes, { ...meta, standard, height }));
    }
    await assert.rejects(readVideoParts(split(Buffer.concat(parts)), (data, m) => uyvyCanvas(data, m.width, m.height)), /ended/);
    assert.equal(paints.length, 3);
    assert.equal(allocations, 2, 'reuse the same canvas pixels until the standard changes');
    for (const rgba of paints) {
        assert.deepEqual([...rgba.subarray(0, 8)], [0, 0, 0, 255, 255, 255, 255, 255]);
        assert.deepEqual([...rgba.subarray(2880, 2884)], [255, 0, 0, 255]);
        assert.deepEqual([...rgba.subarray(-2880, -2876)], [0, 0, 255, 255]);
    }
    const bad = Buffer.from('--fpv-stream-v1\r\nContent-Length: 9999999\r\n\r\n');
    await assert.rejects(readVideoParts(split(bad), assert.fail), /part length/);
    await assert.rejects(readVideoParts(split(Buffer.alloc(2049, 65)), assert.fail), /header too long/);
    assert.throws(() => uyvyCanvas(new Uint8Array(42), 720, 480), /geometry/);
    const locked = { mode: 'lock', running: true, lock_hz: meta.target_hz };
    assert.ok(useRawVideo(locked, meta));
    assert.ok(!useRawVideo({ ...locked, switching: true }, meta));
    assert.ok(!useRawVideo({ ...locked, mode: 'scan' }, meta));
    assert.ok(!useRawVideo(locked, { ...meta, pixel_format: 'BMP' }));
    assert.ok(!useRawVideo(locked, { ...meta, target_hz: 5900000000 }));
    console.log('PASS PAL/NTSC Canvas color, field order, fragmented multipart and bounds');
}
main().catch(error => { console.error(error); process.exitCode = 1; });
