#include "fpv_backend.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Keep the typed display path separate from the long-standing gray API. The
 * latter always uses V2, including when called after a color display frame. */
int fpv_backend_image(struct fpv_backend *b,unsigned ch,struct fpv_image *image)
{
    if(!image){errno=EINVAL;return -1;}
    memset(image,0,sizeof(*image));
    if(ch>3){errno=EINVAL;return -1;}
    if(!b->simulate && b->color_support>=0) {
        if(!b->frame_config_valid || b->config.config.channel!=ch ||
           b->pixel_format!=FPV_CAPTURE_PIXEL_FORMAT_UYVY422) {
            struct fpv_capture_config_v3 cfg={b->config,FPV_CAPTURE_PIXEL_FORMAT_UYVY422};
            cfg.config.config.channel=ch;
            if(ioctl(b->fd,FPV_CAPTURE_CONFIG_V3,&cfg)<0) {
                b->frame_config_valid=0;
                if(errno!=ENOTTY && errno!=EOPNOTSUPP)return -1;
                b->color_support=-1;
            } else {
                b->config=cfg.config;b->pixel_format=cfg.pixel_format;
                b->color_support=1;b->frame_config_valid=1;
            }
        }
        if(b->color_support==1) {
            unsigned char *packet=malloc(FPV_CAPTURE_MAX_PACKET_BYTES);
            if(!packet)return -1;
            unsigned char *rgb=malloc(720U*576U*3U);
            if(!rgb){free(packet);return -1;}
            ssize_t n=read(b->fd,packet,FPV_CAPTURE_MAX_PACKET_BYTES);
            struct fpv_frame_info info;
            int error=n<0?errno:EBADMSG;
            int valid=n>=20 && (size_t)n<=FPV_CAPTURE_MAX_PACKET_BYTES &&
                packet[7]==3 && (packet[6]&8) &&
                !fpv_frame_parse_rgb24(packet,(size_t)n,&info,rgb,720U*576U*3U) &&
                info.channel==ch;
            free(packet);
            if(!valid) {
                free(rgb);b->frame_config_valid=0;errno=error;return -1;
            }
            *image=(struct fpv_image){info,FPV_IMAGE_RGB24,rgb,(size_t)info.width*info.height*3};
            return 0;
        }
    }
    unsigned standard,height;unsigned char *gray=NULL;
    if(fpv_backend_frame(b,ch,&standard,&gray,&height)<0)return -1;
    *image=(struct fpv_image){.info={ch,standard,0,720,height},.format=FPV_IMAGE_GRAY8,
                            .data=gray,.size=(size_t)720*height};
    return 0;
}
