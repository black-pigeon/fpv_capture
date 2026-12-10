#!/usr/bin/env python3
"""Run unchanged legacy driver tests plus v7 tests against real driver functions.
Only external MMIO/DMA are faked; no hardware or kernel tree is touched.
"""
from pathlib import Path
import os
import subprocess
import tempfile
ROOT=Path(__file__).resolve().parents[2]
source=(ROOT/'firmware/board/e200/linux/fpv_capture/fpv_capture.c').read_text()
parts=[source[source.index('#define REG_ID'):source.index('static void fpv_free')],
       source[source.index('static int fpv_wait_idle'):source.index('static int fpv_open')],
       source[source.index('static long fpv_ioctl'):source.index('static const struct file_operations')]]
# Extend only the old test double's memory/packet producer. Its legacy assertions
# and the included production functions stay unchanged.
harness=(ROOT/'app/tests/test_capture_driver_host.c').read_text()
harness=harness.replace('FPV_CAPTURE_MAX_BYTES','FPV_CAPTURE_MAX_PACKET_BYTES')
harness=harness.replace('applies++;','format_at_apply = registers[0xd4/4]; applies++;')
harness=harness.replace('static u32 readl(void *address)\n{\n    unsigned offset = reg_offset(address);',
    'static u32 readl(void *address)\n{\n    unsigned offset = reg_offset(address);\n'
    '    if (offset == 0xd4) format_reads++;\n'
    '    if (offset == 0xd8) return (wide_stream_fault << 1) |\n'
    '        (jiffies >= wide_ready_at && !(wide_drop_at_start && starts));\n'
    '    if (offset == REG_STATUS && starts && wide_ack_ticks && jiffies < wide_started_at + wide_ack_ticks)\n'
    '        return registers[REG_STATUS/4] | BIT(1);')
harness=harness.replace('static void writel(u32 value, void *address)\n{\n    unsigned offset = reg_offset(address);',
    'static void writel(u32 value, void *address)\n{\n    unsigned offset = reg_offset(address);\n'
    '    if (offset == 0xd4) format_writes++;')
harness=harness.replace('assert(dma_len == 720 * height + 20);',
    'unsigned color = fpv.version >= 7 && (registers[0xd4/4] & 1);\n'
    '        unsigned payload = 720 * height * (color ? 2 : 1);\n'
    '        assert(dma_len == payload + 20);')
harness=harness.replace('(2U << 24) | (fpv.config.channel << 17)',
    '((color ? 3U : 2U) << 24) | (color << 19) | (fpv.config.channel << 17)')
harness=harness.replace('put32(buffer + 12, 720 * height / 4);','put32(buffer + 12, payload / 4);')
harness=harness.replace('if (!stalled_dma) descriptor.callback(descriptor.callback_param);',
    'if (wide_dma_ticks) { wide_started_at = jiffies; registers[REG_STATUS/4] |= BIT(0); }\n'
    '        else if (!stalled_dma) descriptor.callback(descriptor.callback_param);')
harness=harness.replace('jiffies += ticks;\n    return 0;',
    'jiffies += ticks;\n'
    '    if (wide_dma_ticks && jiffies >= wide_started_at + wide_dma_ticks) {\n'
    '        jiffies = wide_started_at + wide_dma_ticks;\n'
    '        registers[REG_STATUS/4] = STATUS_READY;\n'
    '        descriptor.callback(descriptor.callback_param); return 1;\n'
    '    }\n    return 0;')
with tempfile.TemporaryDirectory(prefix='fpv-color-driver-') as td:
    work=Path(td)
    (work/'driver_functions.inc').write_text('\n'.join(parts))
    (work/'legacy_driver_harness.inc').write_text(harness)
    subprocess.run([os.environ.get('CC','cc'),'-std=gnu11','-Wall','-Wextra','-Werror',
        '-Wno-unused-parameter','-I'+str(work),'-I'+str(ROOT/'app/include'),
        str(ROOT/'app/tests/test_color_driver_host.c'),'-o',str(work/'test')],check=True)
    subprocess.run([str(work/'test')],check=True)
