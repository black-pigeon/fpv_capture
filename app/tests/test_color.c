/* Catches packet-format confusion, field swaps, limited-range conversion errors,
 * RGB/BGR swaps, malformed bounds and truncation at the network ring. */
#include "fpv_frame.h"
#include "fpv_scan.h"
#include "fpv_feed.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void put32(unsigned char *p,uint32_t v)
{ for(unsigned i=0;i<4;i++)p[i]=(unsigned char)(v>>(8*i)); }
static uint32_t word(const unsigned char *p)
{ return p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static unsigned char ref_component(int v)
{
    return v<0?0:v>65280?255:(unsigned char)(v/256);
}
static void check_conversion(const unsigned char *packet,const unsigned char *rgb,unsigned h)
{
    for(unsigned y=0;y<h;y++) {
        const unsigned char *src=packet+16+1440U*(y/2+(y&1)*(h/2));
        for(unsigned x=0;x<720;x++) {
            const unsigned char *p=src+4U*(x/2);
            int u=p[0]-128,v=p[2]-128,c=298*(p[(x&1)?3:1]-16)+128;
            const unsigned char *dst=rgb+3U*(720U*y+x);
            assert(dst[0]==ref_component(c+409*v));
            assert(dst[1]==ref_component(c-100*u-208*v));
            assert(dst[2]==ref_component(c+516*u));
        }
    }
}
static void check(unsigned ntsc)
{
    unsigned h=ntsc?480:576;size_t pixels=720U*h,n=2*pixels+20;
    unsigned char *p=calloc(1,n+1),*rgb=malloc(3*pixels+1),*gray=malloc(pixels),*uyvy=malloc(2*pixels);
    struct fpv_frame_info info={0};assert(p&&rgb&&gray&&uyvy);
    put32(p,0x46505647);put32(p+4,0x030e1234|(ntsc<<16));
    put32(p+8,(720U<<16)|h);put32(p+12,(uint32_t)pixels/2);put32(p+n-4,0x454e4400);
    /* Two even field rows black/white; first odd row red. Final row blue. */
    for(size_t i=16;i<n-4;i+=4){p[i]=128;p[i+1]=16;p[i+2]=128;p[i+3]=235;}
    const unsigned char red[4]={90,81,240,81},blue[4]={240,41,110,41};
    memcpy(p+16+720U*h,red,4);memcpy(p+n-4-1440,blue,4);
    memset(rgb,0xa5,3*pixels+1);
    assert(fpv_frame_parse_uyvy422(p,n,&info,uyvy,2*pixels)==0);
    assert(info.channel==3&&info.standard==ntsc&&info.height==h);
    assert(!memcmp(uyvy,p+16,2*pixels));
    assert(fpv_frame_parse_uyvy422(p,n,&info,uyvy,2*pixels-1)==-ENOSPC);
    assert(fpv_frame_parse_uyvy422(p,pixels+20,&info,uyvy,2*pixels)<0);
    assert(fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels)==0);
    assert(info.channel==3&&info.standard==ntsc&&info.sequence==0x1234&&info.height==h);
    assert(!memcmp(rgb,(unsigned char[]){0,0,0,255,255,255},6));
    assert(!memcmp(rgb+2160,(unsigned char[]){255,0,0,255,0,0},6));
    assert(!memcmp(rgb+4320,(unsigned char[]){0,0,0,255,255,255},6));
    assert(!memcmp(rgb+2160*(h-1),(unsigned char[]){0,0,255,0,0,255},6));
    assert(rgb[3*pixels]==0xa5);
    assert(fpv_frame_parse(p,n,&info,gray,pixels)==-EOPNOTSUPP);
    memset(rgb,0xa5,3*pixels+1);
    assert(fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels-1)==-ENOSPC);
    for(size_t i=0;i<3*pixels+1;i++)assert(rgb[i]==0xa5);
    assert(!fpv_frame_parse_rgb24(p,n,&info,NULL,0));
    assert(fpv_frame_parse_rgb24(p,n,NULL,rgb,3*pixels)==-EINVAL);
    assert(fpv_frame_parse_rgb24(NULL,n,&info,rgb,3*pixels)==-EINVAL);
    assert(fpv_frame_parse_rgb24(p,19,&info,rgb,3*pixels)==-EINVAL);
    assert(fpv_frame_parse_rgb24(p,n-1,&info,rgb,3*pixels)==-EBADMSG);
    assert(fpv_frame_parse_rgb24(p,n+1,&info,rgb,3*pixels)==-EBADMSG);
    /* All four reserved bits and every unsupported version are rejected. */
    for(unsigned bit=20;bit<24;bit++) {
        put32(p+4,(0x030e1234|(ntsc<<16))|(1U<<bit));
        assert(fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels)==-EBADMSG);
    }
    for(unsigned version=0;version<256;version++)if(version!=3) {
        put32(p+4,(version<<24)|0x000e1234|(ntsc<<16));
        assert(fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels)==-EBADMSG);
    }
    put32(p+4,0x030e1234|(ntsc<<16));
    const unsigned offsets[]={0,7,6,6,8,10,12};
    const unsigned char bits[]={1,1,8,16,1,1,1};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(*offsets);i++){
        p[offsets[i]]^=bits[i];
        assert(fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels)==-EBADMSG);
        p[offsets[i]]^=bits[i];
    }
    for(unsigned bit=0;bit<32;bit++){
        put32(p+n-4,0x454e4400^(1U<<bit));
        assert(fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels)==-EBADMSG);
    }
    put32(p+n-4,0x454e4400);
    assert(fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels)==0);
    size_t size=0;unsigned char *bmp=fpv_scan_bmp_rgb24(rgb,720,h,&size);assert(bmp);
    assert(size==54+2160U*h&&word(bmp+2)==size&&word(bmp+10)==54);
    assert(word(bmp+14)==40&&word(bmp+18)==720&&word(bmp+22)==(uint32_t)-(int32_t)h);
    assert(bmp[26]==1&&bmp[28]==24&&word(bmp+30)==0&&word(bmp+34)==2160U*h);
    assert(!memcmp(bmp+54+2160,(unsigned char[]){0,0,255,0,0,255},6));
    assert(!memcmp(bmp+54+2160*(h-1),(unsigned char[]){255,0,0,255,0,0},6));
    struct fpv_feed feed;assert(!fpv_feed_init(&feed));
    struct fpv_feed_meta meta={.width=720,.height=h,.standard=ntsc};
    assert(!fpv_feed_publish(&feed,&meta,bmp,size));
    uint64_t cursor=0,dropped=0;struct fpv_feed_frame *f;
    assert(fpv_feed_next(&feed,&cursor,0,0,&f,&dropped)==1&&f->size==size);
    assert(!memcmp(f->data,bmp,size));fpv_feed_release(&feed,f);
    unsigned char *raw=malloc(2*pixels);assert(raw);memcpy(raw,uyvy,2*pixels);
    struct fpv_feed_frame *retained=NULL;meta.format=FPV_FEED_FORMAT_UYVY422;
    assert(!fpv_feed_publish_frame(&feed,&meta,FPV_FEED_FORMAT_UYVY422,raw,2*pixels,&retained));
    free(raw);assert(retained&&retained->meta.format==FPV_FEED_FORMAT_UYVY422);
    assert(!memcmp(retained->data,uyvy,2*pixels));
    cursor=1;assert(fpv_feed_next(&feed,&cursor,0,0,&f,&dropped)==1&&f==retained);
    fpv_feed_release(&feed,f);fpv_feed_release(&feed,retained);
    assert(fpv_feed_publish(&feed,&meta,bmp,FPV_FEED_MAX_BYTES+1)==-1&&errno==EINVAL);
    fpv_feed_destroy(&feed);free(bmp);
    uint32_t seed=0x479f7a31;
    for(size_t i=16;i<n-4;i++) {
        seed=1664525U*seed+1013904223U;p[i]=(unsigned char)(seed>>24);
    }
    assert(!fpv_frame_parse_rgb24(p,n,&info,rgb,3*pixels));
    check_conversion(p,rgb,h);
    /* Legacy v2 remains accepted by both APIs; RGB expands each gray value. */
    put32(p+4,0x02060009|(ntsc<<16));put32(p+12,(uint32_t)pixels/4);
    memset(p+16,42,pixels);put32(p+pixels+16,0x454e4400);
    assert(!fpv_frame_parse(p,pixels+20,&info,gray,pixels));
    assert(!fpv_frame_parse_rgb24(p,pixels+20,&info,rgb,3*pixels));
    assert(rgb[0]==42&&rgb[1]==42&&rgb[2]==42&&rgb[3*pixels-1]==42);
    free(p);free(rgb);free(gray);free(uyvy);
}
int main(void)
{
    check(0);check(1);
    unsigned char rgb[]={255,0,0,0,255,0};size_t n;
    unsigned char *bmp=fpv_scan_bmp_rgb24(rgb,1,2,&n);assert(bmp&&n==62);
    assert(!memcmp(bmp+54,(unsigned char[]){0,0,255,0,0,255,0,0},8));free(bmp);
    assert(!fpv_scan_bmp_rgb24(rgb,0,1,&n));assert(!fpv_scan_bmp_rgb24(rgb,721,1,&n));
    assert(!fpv_scan_bmp_rgb24(rgb,1,577,&n));assert(!fpv_scan_bmp_rgb24(NULL,1,1,&n));
    assert(!fpv_scan_bmp_rgb24(rgb,1,1,NULL));
    unsigned char uyvy_pair[]={90,81,240,81};
    unsigned char *direct=fpv_scan_bmp_uyvy422(uyvy_pair,2,1,&n);assert(direct&&n==62);
    assert(!memcmp(direct+54,(unsigned char[]){0,0,255,0,0,255,0,0},8));free(direct);
    puts("PASS color packets, BT601 RGB, field order, BMP24 BGR/headers/padding, network bounds");
}
