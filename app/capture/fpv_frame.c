#include "fpv_frame.h"
#include <linux/fpv_capture.h>
#include <errno.h>
#include <string.h>
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) |
           ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static int validate(const void *packet,size_t size,struct fpv_frame_info *info,
                    unsigned *bpp)
{
    const uint8_t *p=packet;uint32_t tag;unsigned h,version,format;
    size_t payload;
    if(!p || !info || size<20)return -EINVAL;
    tag=le32(p+4);version=tag>>24;format=(tag>>19)&1;
    h=(tag&(1U<<16))?FPV_CAPTURE_NTSC_HEIGHT:FPV_CAPTURE_PAL_HEIGHT;
    /* No future versions or reserved bits may silently change interpretation. */
    if(le32(p)!=0x46505647 || (tag&0x00f00000) ||
       !((version==2 && format==0) || (version==3 && format==1)))return -EBADMSG;
    *bpp=format?2:1;payload=(size_t)FPV_CAPTURE_WIDTH * h * *bpp;
    if(le32(p+8)!=((FPV_CAPTURE_WIDTH<<16)|h) ||
       le32(p+12)!=payload/4 || size!=payload+20 ||
       le32(p+size-4)!=0x454e4400)return -EBADMSG;
    *info=(struct fpv_frame_info){(tag>>17)&3,(tag>>16)&1,tag&0xffff,FPV_CAPTURE_WIDTH,h};
    return 0;
}
int fpv_frame_parse(const void *packet,size_t size,struct fpv_frame_info *info,
                    uint8_t *gray,size_t capacity)
{
    struct fpv_frame_info parsed;unsigned bpp,row=0;const uint8_t *p=packet;
    if(!info)return -EINVAL;
    int ret=validate(packet,size,&parsed,&bpp);if(ret)return ret;
    if(bpp!=1)return -EOPNOTSUPP;
    if(gray && capacity<(size_t)parsed.width*parsed.height)return -ENOSPC;
    if(gray)for(unsigned field=0;field<2;field++)
        for(unsigned y=field;y<parsed.height;y+=2,row++)
            memcpy(gray+(size_t)y*parsed.width,p+16+(size_t)row*parsed.width,parsed.width);
    *info=parsed;return 0;
}
static uint8_t component(int numerator)
{
    /* Clip before division so even out-of-range UYVY has defined rounding. */
    if(numerator<=0)return 0;
    if(numerator>=255*256)return 255;
    return (uint8_t)(numerator/256);
}
static void pixel(uint8_t *rgb,int y,int r,int g,int b)
{
    int c=298*(y-16)+128;
    rgb[0]=component(c+r);
    rgb[1]=component(c+g);
    rgb[2]=component(c+b);
}
int fpv_frame_parse_uyvy422(const void *packet,size_t size,struct fpv_frame_info *info,
                            uint8_t *uyvy,size_t capacity)
{
    struct fpv_frame_info parsed;unsigned bpp;const uint8_t *p=packet;
    if(!info)return -EINVAL;
    int ret=validate(packet,size,&parsed,&bpp);if(ret)return ret;
    if(bpp!=2)return -EOPNOTSUPP;
    size_t bytes=(size_t)parsed.width*parsed.height*2;
    if(uyvy && capacity<bytes)return -ENOSPC;
    if(uyvy)memcpy(uyvy,p+16,bytes);
    *info=parsed;return 0;
}

int fpv_frame_parse_rgb24(const void *packet,size_t size,struct fpv_frame_info *info,
                         uint8_t *rgb,size_t capacity)
{
    struct fpv_frame_info parsed;unsigned bpp,row=0;const uint8_t *p=packet;
    if(!info)return -EINVAL;
    int ret=validate(packet,size,&parsed,&bpp);if(ret)return ret;
    if(rgb && capacity<(size_t)parsed.width*parsed.height*3)return -ENOSPC;
    if(rgb)for(unsigned field=0;field<2;field++)
        for(unsigned y=field;y<parsed.height;y+=2,row++) {
            const uint8_t *src=p+16+(size_t)row*parsed.width*bpp;
            uint8_t *dst=rgb+(size_t)y*parsed.width*3;
            if(bpp==1)for(unsigned x=0;x<parsed.width;x++)
                dst[3*x]=dst[3*x+1]=dst[3*x+2]=src[x];
            else for(unsigned x=0;x<parsed.width;x+=2,src+=4,dst+=6) {
                /* UYVY shares chroma across the two luma samples. */
                int u=(int)src[0]-128,v=(int)src[2]-128;
                int r=409*v,g=-100*u-208*v,b=516*u;
                pixel(dst,src[1],r,g,b);
                pixel(dst+3,src[3],r,g,b);
            }
        }
    *info=parsed;return 0;
}
