#include "fpv_backend.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static uint64_t image_now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000+t.tv_nsec/1000;
}

/* Probe once per open capture device. An older kernel or FPGA still uses
 * the single-shot color path; runtime stream errors are not hidden. */
static int start_color_stream(struct fpv_backend *b)
{
    if(!b->stream_support) {
        uint32_t caps=0;
        if(ioctl(b->fd,FPV_CAPTURE_GET_CAPS,&caps)<0 && errno!=ENOTTY)return -1;
        b->stream_support=(caps&FPV_CAPTURE_CAP_CONTINUOUS)?1:-1;
        b->wide_hold_supported=!!(caps&FPV_CAPTURE_CAP_WIDE_HOLD);
    }
    if(b->stream_support<0 || b->stream_active)return 0;
    if(ioctl(b->fd,FPV_CAPTURE_STREAM_START,NULL)<0) {
        /* Wide capture must wait for its selected source. A one-shot read
         * while it acquires could publish a narrow frame on the same track. */
        if(errno==EAGAIN && b->pixel_format!=FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE)return 0;
        return -1;
    }
    b->stream_active=1;
    return 0;
}

/* Keep the typed display path separate from the long-standing gray API. The
 * latter always uses V2, including when called after a color display frame. */
int fpv_backend_raw_image(struct fpv_backend *b,unsigned ch,struct fpv_image *image)
{
    if(!image || ch>3){errno=EINVAL;return -1;}
    memset(image,0,sizeof(*image));
    if(b->simulate || b->color_support<0){errno=EOPNOTSUPP;return -1;}
    unsigned format=FPV_CAPTURE_PIXEL_FORMAT_UYVY422;
    if(b->prefer_wide)format=FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE;
    if(!b->frame_config_valid || b->config.config.channel!=ch || b->pixel_format!=format) {
        if(fpv_backend_stop_stream(b)<0)return -1;
        struct fpv_capture_config_v3 cfg={b->config,format};cfg.config.config.channel=ch;
        int applied=ioctl(b->fd,FPV_CAPTURE_CONFIG_V3,&cfg);
        if(applied<0 && b->prefer_wide && (errno==EINVAL || errno==EOPNOTSUPP)) {
            b->prefer_wide=0;cfg.pixel_format=FPV_CAPTURE_PIXEL_FORMAT_UYVY422;
            applied=ioctl(b->fd,FPV_CAPTURE_CONFIG_V3,&cfg);
        }
        if(applied<0){b->frame_config_valid=0;if(errno!=ENOTTY&&errno!=EOPNOTSUPP)return -1;b->color_support=-1;}
        else {b->config=cfg.config;b->pixel_format=cfg.pixel_format;b->color_support=1;b->frame_config_valid=1;}
    }
    if(b->color_support!=1){errno=EOPNOTSUPP;return -1;}
    unsigned char *packet=malloc(FPV_CAPTURE_MAX_PACKET_BYTES);
    if(!packet)return -1;
    uint64_t started=image_now_us();
    if(start_color_stream(b)<0) {
        int error=errno;
        free(packet);
        /* Keep the configured input armed while wide FM acquires. */
        if(error!=EAGAIN)b->frame_config_valid=0;
        errno=error;
        return -1;
    }
    ssize_t n=read(b->fd,packet,FPV_CAPTURE_MAX_PACKET_BYTES);uint64_t read_end=image_now_us();
    struct fpv_frame_info info;int error=n<0?errno:EBADMSG;
    int valid=n>=20&&(size_t)n<=FPV_CAPTURE_MAX_PACKET_BYTES&&packet[7]==3&&
        (packet[6]&8)&&!fpv_frame_parse_uyvy422(packet,(size_t)n,&info,NULL,0)&&info.channel==ch;
    image->read_us=read_end-started;
    if(!valid){
        if(n>=0)image->userspace_packet_error=1;
        else if(error==EBADMSG) {
            uint32_t reason=0;
            if(!ioctl(b->fd,FPV_CAPTURE_GET_PACKET_ERROR,&reason) &&
               reason<FPV_CAPTURE_PACKET_ERROR_COUNT) {
                image->driver_packet_error=reason;
                if(reason==FPV_CAPTURE_PACKET_FOOTER &&
                   !ioctl(b->fd,FPV_CAPTURE_GET_PACKET_FOOTER,&image->driver_footer))
                    image->driver_footer_valid=1;
            }
        }
        fpv_backend_stop_stream(b);
        free(packet);b->frame_config_valid=0;errno=error;return -1;
    }
    image->size=(size_t)info.width*info.height*2;image->payload_offset=16;
    image->info=info;image->format=FPV_IMAGE_UYVY422;image->data=packet;
    return 0;
}

int fpv_backend_image(struct fpv_backend *b,unsigned ch,struct fpv_image *image)
{
    if(!image){errno=EINVAL;return -1;}
    memset(image,0,sizeof(*image));
    if(ch>3){errno=EINVAL;return -1;}
    if(!b->scan_gray && !b->simulate && b->color_support>=0) {
        if(!fpv_backend_raw_image(b,ch,image)) {
            unsigned char *rgb=malloc(image->size/2*3);
            if(!rgb){free(image->data);image->data=NULL;return -1;}
            uint64_t started=image_now_us();
            int ret=fpv_frame_parse_rgb24(image->data,image->size+20,&image->info,rgb,image->size/2*3);
            image->convert_us+=image_now_us()-started;
            free(image->data);image->data=NULL;
            if(ret){free(rgb);errno=-ret;return -1;}
            image->data=rgb;image->format=FPV_IMAGE_RGB24;
            image->size=image->size/2*3;image->payload_offset=0;return 0;
        }
        if(b->color_support>=0)return -1;
    }
    unsigned standard,height;unsigned char *gray=NULL;
    if(fpv_backend_frame(b,ch,&standard,&gray,&height)<0)return -1;
    *image=(struct fpv_image){.info={ch,standard,0,720,height},.format=FPV_IMAGE_GRAY8,
                            .data=gray,.size=(size_t)720*height};
    return 0;
}
