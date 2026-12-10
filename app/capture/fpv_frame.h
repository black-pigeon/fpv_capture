#ifndef FPV_FRAME_H
#define FPV_FRAME_H
#include <stdint.h>
#include <stddef.h>
struct fpv_frame_info {
    unsigned channel, standard, sequence, width, height;
};
/* Rejects damaged/error packets; optionally restores even/odd fields to rows. */
int fpv_frame_parse(const void *packet, size_t size, struct fpv_frame_info *info,
                    uint8_t *gray, size_t capacity);
/* Explicit RGB API: accepts v2 GRAY8 and v3 UYVY422, restoring row order.
 * RGB output is full range; UYVY input is studio-range BT.601. NULL output
 * validates only. The legacy gray parser rejects color with EOPNOTSUPP. */
int fpv_frame_parse_rgb24(const void *packet, size_t size, struct fpv_frame_info *info,
                         uint8_t *rgb, size_t capacity);
/* Validates a v3 packet and copies its field-order UYVY422 payload. */
int fpv_frame_parse_uyvy422(const void *packet, size_t size, struct fpv_frame_info *info,
                            uint8_t *uyvy, size_t capacity);
enum fpv_image_format { FPV_IMAGE_GRAY8, FPV_IMAGE_RGB24, FPV_IMAGE_UYVY422 };
struct fpv_image {
    struct fpv_frame_info info;
    enum fpv_image_format format;
    uint8_t *data;
    size_t size, payload_offset; /* Bytes and offset of pixels within data. */
    /* Durations of a color packet read and conversion, including on failure. */
    uint64_t read_us, convert_us;
    unsigned driver_packet_error;
    uint32_t driver_footer;
    int driver_footer_valid;
    int userspace_packet_error;
};
#endif
