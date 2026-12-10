/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_FPV_CAPTURE_H
#define _UAPI_FPV_CAPTURE_H
#include <linux/types.h>
#include <linux/ioctl.h>
/* Fixed-width, pointer-free ABI, identical on ARM32 and host. */
struct fpv_capture_config {
    __u32 channel;
    __u32 standard_mask; /* bit n: 0 PAL, 1 NTSC */
    __u32 enable_mask;
    __u32 timeout_ms;
    __u32 cfo[4];        /* low 16 bits: signed DDS phase increment */
};
struct fpv_capture_config_v2 {
    struct fpv_capture_config config;
    __u32 auto_mask;     /* bit n: detect PAL/NTSC automatically */
};
/* V3 extends V2 without changing either older ioctl or layout. */
struct fpv_capture_config_v3 {
    struct fpv_capture_config_v2 config;
    __u32 pixel_format;
};
#define FPV_CAPTURE_PIXEL_FORMAT_GRAY8 0U
#define FPV_CAPTURE_PIXEL_FORMAT_UYVY422 1U
/* Same UYVY422 packet; prefer the wide FM source when ready (FPGA ABI 8). */
#define FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE 2U
/* Bounded wide-only scan capture; same packet and FPGA mode as WIDE. */
#define FPV_CAPTURE_PIXEL_FORMAT_UYVY422_SCAN 3U
#define FPV_CAPTURE_CAP_SCAN_WIDE 1U
#define FPV_CAPTURE_CAP_CONTINUOUS 2U
/* Wide continuous capture keeps the standard selected at STREAM_START. */
#define FPV_CAPTURE_CAP_WIDE_HOLD 4U
/* state is the coherent hardware word: generation[31:8], reserved[7:4],
 * confidence[3:2], detected_valid[1], detected_NTSC[0]. Periods are in
 * DDC valid samples; invalid detections must be displayed as UNKNOWN. */
struct fpv_capture_detect_channel {
    __u32 state;
    __u32 field_samples;
    __u32 line_samples;
};
struct fpv_capture_detect {
    __u32 auto_mask;
    struct fpv_capture_detect_channel channel[4];
};
#define FPV_CAPTURE_DETECT_NTSC 1U
#define FPV_CAPTURE_DETECT_VALID 2U
#define FPV_CAPTURE_DETECT_CONFIDENCE_SHIFT 2U
#define FPV_CAPTURE_DETECT_CONFIDENCE_MASK 12U
#define FPV_CAPTURE_DETECT_GENERATION_SHIFT 8U
struct fpv_capture_info {
    __u32 status;
    __u32 lock_mask;
    __u32 fault_mask;
    __u32 frame_count[4];
    __u32 last_error;
};
#define FPV_CAPTURE_CONFIG _IOW('F', 1, struct fpv_capture_config)
#define FPV_CAPTURE_INFO   _IOR('F', 2, struct fpv_capture_info)
#define FPV_CAPTURE_GET_CONFIG _IOR('F', 3, struct fpv_capture_config)
/* Legacy CONFIG explicitly selects manual operation on all four channels. */
#define FPV_CAPTURE_CONFIG_V2 _IOW('F', 4, struct fpv_capture_config_v2)
#define FPV_CAPTURE_GET_CONFIG_V2 _IOR('F', 5, struct fpv_capture_config_v2)
#define FPV_CAPTURE_DETECT _IOR('F', 6, struct fpv_capture_detect)
/* v6 tuning transaction: BEGIN must return before touching the RF LO.
 * COMMIT releases acquisition after RF settling/configuration. On failure leave
 * inhibited; a later owner can inspect SCAN_STATUS and complete the transaction. */
struct fpv_capture_tune { __u32 action; __u32 epoch; };
#define FPV_CAPTURE_TUNE_BEGIN 1U
#define FPV_CAPTURE_TUNE_COMMIT 2U
struct fpv_capture_sync_quality {
    __u32 counts;    /* real HSYNC total[15:0], regular intervals[31:16] */
    __u32 intervals; /* minimum[15:0], maximum[31:16], in valid samples */
};
struct fpv_capture_scan_status {
    struct fpv_capture_detect detect;
    __u32 epoch;
    __u32 tuning;
    __u32 lock_mask;
    __u32 fault_mask;
    struct fpv_capture_sync_quality quality[4];
};
#define FPV_CAPTURE_TUNE _IOWR('F', 7, struct fpv_capture_tune)
#define FPV_CAPTURE_SCAN_STATUS _IOR('F', 8, struct fpv_capture_scan_status)
#define FPV_CAPTURE_CONFIG_V3 _IOW('F', 9, struct fpv_capture_config_v3)
#define FPV_CAPTURE_GET_CONFIG_V3 _IOR('F', 10, struct fpv_capture_config_v3)
#define FPV_CAPTURE_GET_CAPS _IOR('F', 11, __u32)
/* Lock-color stream. read() returns one complete valid packet, in capture
 * order. A complete frame carrying only FPGA reject bit 0x40 is dropped and
 * DMA continues. Other packet/transfer errors or read timeout require START. */
#define FPV_CAPTURE_STREAM_START _IO('F', 12)
#define FPV_CAPTURE_STREAM_STOP _IO('F', 13)
/* Most recent packet rejection for a read returning EBADMSG. Optional;
 * ENOTTY from older drivers leaves the cause unknown. Recovery keeps it. */
enum fpv_capture_packet_error {
    FPV_CAPTURE_PACKET_OK,
    FPV_CAPTURE_PACKET_LENGTH,
    FPV_CAPTURE_PACKET_MAGIC,
    FPV_CAPTURE_PACKET_TAG,
    FPV_CAPTURE_PACKET_SHAPE,
    FPV_CAPTURE_PACKET_FOOTER,
    FPV_CAPTURE_PACKET_REJECTED, /* complete packet, FPGA video reject bit */
    FPV_CAPTURE_PACKET_ERROR_COUNT
};
#define FPV_CAPTURE_GET_PACKET_ERROR _IOR('F', 14, __u32)
/* The raw last word for a footer rejection. Zero can be the cleared guard
 * left behind by DMA; it does not establish why the trailer was absent.
 * ENODATA if the last packet result was not a footer rejection. */
#define FPV_CAPTURE_GET_PACKET_FOOTER _IOR('F', 15, __u32)
#define FPV_CAPTURE_WIDTH 720U
#define FPV_CAPTURE_PAL_HEIGHT 576U
#define FPV_CAPTURE_NTSC_HEIGHT 480U
#define FPV_CAPTURE_MAX_BYTES (720U * 576U + 20U)
#define FPV_CAPTURE_MAX_COLOR_BYTES (720U * 576U * 2U + 20U)
#define FPV_CAPTURE_MAX_PACKET_BYTES FPV_CAPTURE_MAX_COLOR_BYTES
#endif
