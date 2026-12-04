#include <linux/fpv_capture.h>
/* Permit the pre-feature driver to run: these are the agreed ABI literals,
 * rather than a compile failure being mistaken for a behavioral red test. */
#ifndef FPV_CAPTURE_CONFIG_V3
struct fpv_capture_config_v3 { struct fpv_capture_config_v2 config; __u32 pixel_format; };
#define FPV_CAPTURE_CONFIG_V3 _IOW('F',9,struct fpv_capture_config_v3)
#define FPV_CAPTURE_GET_CONFIG_V3 _IOR('F',10,struct fpv_capture_config_v3)
#define FPV_CAPTURE_MAX_PACKET_BYTES (720U*576U*2U+20U)
#endif
static unsigned format_at_apply, format_reads, format_writes;
#define main legacy_driver_main
#include "legacy_driver_harness.inc"
#undef main
static void config_color(void)
{
    struct fpv_capture_config_v3 c={{fpv.config,0},1};
    assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&c));
}
int main(void)
{
    legacy_driver_main();
    _Static_assert(FPV_CAPTURE_CONFIG_V3==0x40284609U,"v3 config ABI");
    _Static_assert(FPV_CAPTURE_GET_CONFIG_V3==0x8028460aU,"v3 get ABI");
    _Static_assert(sizeof(struct fpv_capture_config_v3)==40,"v3 layout");
    struct fpv_capture_config_v3 c,out;
    reset();fpv.version=7;config_color();
    assert(applies==1&&registers[0xd4/4]==1&&format_at_apply==1);
    assert(!do_ioctl(FPV_CAPTURE_GET_CONFIG_V3,&out)&&out.pixel_format==1&&out.config.auto_mask==0);
    assert(do_read(720*480*2+19)==-EMSGSIZE&&!prepared&&!starts);
    assert(do_read(sizeof(received))==720*480*2+20&&dma_len==720*480*2+20);
    assert(do_read(SIZE_MAX)==720*480*2+20&&registers[0xd4/4]==format_at_apply);
    assert(fpv_packet_valid(&fpv,dma_len,480,1));
    assert(!fpv_packet_valid(&fpv,0,480,1));
    assert(!fpv_packet_valid(&fpv,19,480,1));
    assert(!fpv_packet_valid(&fpv,dma_len-4,480,1));
    assert(!fpv_packet_valid(&fpv,sizeof(buffer)+1,480,1));
    assert(!fpv_packet_valid(&fpv,dma_len,576,1));
    assert(!fpv_packet_valid(&fpv,dma_len,480,0));
    const unsigned offsets[]={0,7,6,6,6,8,10,12};
    const u8 bits[]={1,1,8,16,2,1,1,1};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(*offsets);i++){
        buffer[offsets[i]]^=bits[i];assert(!fpv_packet_valid(&fpv,dma_len,480,1));buffer[offsets[i]]^=bits[i];
    }
    for(unsigned bit=0;bit<32;bit++){
        put32(buffer+dma_len-4,0x454e4400^(1U<<bit));assert(!fpv_packet_valid(&fpv,dma_len,480,1));
    }
    /* Legacy callers reset color atomically to gray on v7. */
    assert(!do_ioctl(FPV_CAPTURE_CONFIG,&fpv.config)&&registers[0xd4/4]==0);
    assert(!do_ioctl(FPV_CAPTURE_GET_CONFIG_V3,&out)&&out.pixel_format==0);
    config_color();struct fpv_capture_config_v2 v2={fpv.config,0};
    assert(!do_ioctl(FPV_CAPTURE_CONFIG_V2,&v2)&&registers[0xd4/4]==0);
    for(unsigned version=5;version<=6;version++) {
        reset();fpv.version=version;c=(struct fpv_capture_config_v3){{fpv.config,0},1};
        assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-EOPNOTSUPP&&!applies);
        registers[0xd4/4]=0xfeed; /* Old hardware must never receive a write here. */
        c.pixel_format=0;assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)&&registers[0xd4/4]==0xfeed);
        assert(!do_ioctl(FPV_CAPTURE_GET_CONFIG_V3,&out)&&out.pixel_format==0);
    }
    for(unsigned bad=0;bad<6;bad++) {
        reset();fpv.version=7;c=(struct fpv_capture_config_v3){{fpv.config,0},1};
        switch(bad) {
        case 0:c.config.config.standard_mask=16;break;
        case 1:c.config.config.enable_mask=16;break;
        case 2:c.config.config.enable_mask=1;break;
        case 3:c.config.config.timeout_ms=99;break;
        case 4:c.config.config.timeout_ms=5001;break;
        case 5:c.config.config.cfo[3]=0x10000;break;
        }
        assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-EINVAL&&!applies);
        assert(!do_ioctl(FPV_CAPTURE_GET_CONFIG_V3,&out)&&out.pixel_format==0&&out.config.auto_mask==15);
    }
    reset();fpv.version=7;c=(struct fpv_capture_config_v3){{fpv.config,0},2};
    assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-EINVAL&&!applies);
    c.pixel_format=1;c.config.config.channel=4;
    assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-EINVAL&&!applies);
    c.config.config.channel=2;c.config.auto_mask=16;
    assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-EINVAL&&!applies);
    c.config.auto_mask=0;radio_clock=false;
    assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-ETIMEDOUT&&fpv.broken);
    assert(!do_ioctl(FPV_CAPTURE_GET_CONFIG_V3,&out)&&out.pixel_format==0&&out.config.auto_mask==15);
    reset();fpv.version=7;fpv.config.standard_mask=0;config_color();
    assert(do_read(sizeof(received))==720*576*2+20);
    reset();fpv.version=7;config_color();stale_source=true;
    assert(do_read(sizeof(received))==-EBADMSG&&terminated==1&&aborts==1);
    /* Separate review regression: each legacy ABI reselects gray and accepts
     * the original read buffer on every supported version, for both standards.
     * The MMIO format is shared state and must never be rewritten by START. */
    for(unsigned version=5;version<=7;version++)for(unsigned standard=0;standard<2;standard++) {
        reset();fpv.version=version;fpv.config.standard_mask=standard<<2;
        unsigned before=format_writes;
        if(version==7)config_color();
        struct fpv_capture_config old=fpv.config;
        assert(!do_ioctl(FPV_CAPTURE_CONFIG,&old));
        assert(format_writes==before+(version==7?2:0));
        before=format_writes;
        assert(do_read(FPV_CAPTURE_MAX_BYTES)==720U*(standard?480U:576U)+20U);
        assert(format_writes==before);
        if(version==7)config_color();
        v2=(struct fpv_capture_config_v2){fpv.config,0};
        assert(!do_ioctl(FPV_CAPTURE_CONFIG_V2,&v2));
        before=format_writes;
        assert(do_read(FPV_CAPTURE_MAX_BYTES)==720U*(standard?480U:576U)+20U);
        assert(format_writes==before);
        assert(!do_ioctl(FPV_CAPTURE_GET_CONFIG_V3,&out)&&out.pixel_format==0);
    }
    assert(!format_reads);
    puts("PASS v7 exact color packet bounds, PAL/NTSC DMA, config transactions, v5/v6/legacy gray");
    puts("PASS self-review: D4 writes only on v7 APPLY; legacy read sizes unchanged on v5/v6/v7");
}
