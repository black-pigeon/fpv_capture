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
#ifndef FPV_CAPTURE_GET_CAPS
#define FPV_CAPTURE_GET_CAPS _IOR('F',11,__u32)
#define FPV_CAPTURE_CAP_SCAN_WIDE 1U
#define FPV_CAPTURE_PIXEL_FORMAT_UYVY422_SCAN 3U
#endif
static unsigned wide_ready_at, wide_drop_at_start, wide_dma_ticks, wide_ack_ticks;
static unsigned long wide_started_at;
static unsigned wide_stream_fault;
#define main legacy_driver_main
#include "legacy_driver_harness.inc"
#undef main
#ifndef FPV_CAPTURE_STREAM_START
#define FPV_CAPTURE_STREAM_START _IO('F',12)
#define FPV_CAPTURE_STREAM_STOP _IO('F',13)
#define FPV_CAPTURE_CAP_CONTINUOUS 2U
#endif

static void config_color(void)
{
    struct fpv_capture_config_v3 c={{fpv.config,0},1};
    assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&c));
}
static u8 stream_buffers[FPV_STREAM_SLOTS][FPV_CAPTURE_MAX_COLOR_BYTES];

static void setup_stream(unsigned standard)
{
    reset();
    fpv.version=9; fpv.features=FEATURE_CONTINUOUS;
    for (unsigned i=0;i<FPV_STREAM_SLOTS;i++)
        fpv.slots[i]=(struct fpv_slot){stream_buffers[i],(uintptr_t)stream_buffers[i]};
    fpv.config.standard_mask=standard<<fpv.config.channel;
    config_color();
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    assert(starts==1 && prepared==1 && dma_target==fpv.slots[0].addr);
    assert(do_ioctl(FPV_CAPTURE_STREAM_START,NULL)==-EBUSY);
}

/* Complete the current Simple descriptor once. Capture header/trailer is
 * delivered asynchronously, only after the provider accepts the credit. */
static void stream_complete_footer(u32 sequence, u32 footer, int dma_result)
{
    u8 *target=(u8 *)dma_target;
    unsigned standard=registers[REG_EXPECTED/4]&1;
    unsigned height=standard?480:576;
    const struct dmaengine_result result={dma_result,0};
    assert(dma_issued && descriptor.callback_result);
    assert(dma_len==720*height*2+20);
    put32(target,0x46505647);
    put32(target+4,(3U<<24)|BIT(19)|(fpv.config.channel<<17)|(standard<<16)|sequence);
    put32(target+8,(720U<<16)|height);
    put32(target+12,720*height/2);
    if(footer)put32(target+dma_len-4,footer);
    dma_issued=false;
    registers[REG_STATUS/4]&=~BIT(0);
    descriptor.callback_result(descriptor.callback_param,&result);
}

static void stream_complete(u32 sequence, bool short_packet, int dma_result)
{
    stream_complete_footer(sequence, short_packet ? 0 : 0x454e4400, dma_result);
}

static void complete_during_copy(void)
{
    assert(fpv.head==0 && fpv.queued==FPV_STREAM_SLOTS-1);
    stream_complete(4,false,DMA_TRANS_NOERROR);
    /* DMA completion may append, not overwrite the slot being copied. */
    assert(!dma_issued && starts==4 && prepared==4);
    during_copy=NULL;
}

static void test_stream(void)
{
    struct fpv_capture_scan_status status;
    struct fpv_capture_tune tune={FPV_CAPTURE_TUNE_BEGIN,0};
    u32 caps;
    for(unsigned standard=0;standard<2;standard++) {
        setup_stream(standard);
        assert(!do_ioctl(FPV_CAPTURE_GET_CAPS,&caps) && caps==FPV_CAPTURE_CAP_CONTINUOUS);
        assert(!do_ioctl(FPV_CAPTURE_SCAN_STATUS,&status) && starts==1 && dma_issued);
        for(unsigned i=0;i<(standard?3U:4U);i++) {
            assert(dma_target==fpv.slots[i].addr);
            stream_complete(i+1,false,DMA_TRANS_NOERROR);
        }
        assert(starts==4 && prepared==4);
        if(standard)during_copy=complete_during_copy;
        else assert(!dma_issued);
        assert(do_read(dma_len-1)==-EMSGSIZE && starts==4);
        assert(do_read(sizeof(received))==(ssize_t)dma_len && received[4]==1);
        assert(dma_target==fpv.slots[0].addr && dma_issued && starts==5);
        stream_complete(5,false,DMA_TRANS_NOERROR);
        for(unsigned i=2;i<=5;i++)
            assert(do_read(sizeof(received))==(ssize_t)dma_len && received[4]==i);
        assert(starts==6 && prepared==6);
        assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL) && terminated==1 && aborts==1);
        assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL) && terminated==1);
        const struct dmaengine_result late={DMA_TRANS_NOERROR,0};
        descriptor.callback_result(descriptor.callback_param,&late);
        assert(starts==6 && !fpv.queued && !dma_issued);
    }
    setup_stream(0);
    /* A complete FPGA frame rejected by its video decoder is dropped, and
     * the same DMA slot is credited again without ending the stream. */
    stream_complete_footer(1,0x454e4440,DMA_TRANS_NOERROR);
    assert(starts==2 && prepared==2 && dma_issued && fpv.queued==0);
    stream_complete(2,false,DMA_TRANS_NOERROR);
    assert(starts==3 && fpv.queued==1);
    assert(do_read(sizeof(received))==(ssize_t)dma_len && received[4]==2);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL));
    setup_stream(0);
    /* Other FPGA error bits still terminate the session for recovery. */
    stream_complete_footer(1,0x454e4408,DMA_TRANS_NOERROR);
    assert(starts==1 && do_read(sizeof(received))==-EBADMSG && terminated==1);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    stream_complete_footer(2,0x454e44c0,DMA_TRANS_NOERROR);
    assert(starts==2 && do_read(sizeof(received))==-EBADMSG && terminated==2);
    setup_stream(0);
    /* The exact slot has a previously valid PAL trailer, but a short DMA
     * run must never accept it. */
    assert(get_unaligned_le32(stream_buffers[0]+dma_len-4)==0);
    stream_complete(1,true,DMA_TRANS_NOERROR);
    assert(starts==1 && do_read(sizeof(received))==-EBADMSG && terminated==1);
    u32 reason=0;
    assert(!do_ioctl(FPV_CAPTURE_GET_PACKET_ERROR,&reason) && reason==FPV_CAPTURE_PACKET_FOOTER);
    const unsigned footer_ioctl=_IOR('F',15,__u32);
    u32 footer=1;
    assert(!do_ioctl(footer_ioctl,&footer) && footer==0);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    stream_complete_footer(2,0x454e4420,DMA_TRANS_NOERROR);
    assert(do_read(sizeof(received))==-EBADMSG && terminated==2);
    assert(!do_ioctl(footer_ioctl,&footer) && footer==0x454e4420);
    /* A new session and a successful packet must not expose that footer. */
    setup_stream(0);
    stream_complete(1,false,DMA_TRANS_NOERROR);
    assert(do_read(sizeof(received))==(ssize_t)dma_len);
    assert(do_ioctl(footer_ioctl,&footer)==-ENODATA);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL));
    setup_stream(0);
    stream_complete(1,true,DMA_TRANS_NOERROR);
    assert(do_read(sizeof(received))==-EBADMSG && terminated==1);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    stream_complete(2,false,DMA_TRANS_READ_FAILED);
    assert(starts==2 && do_read(sizeof(received))==-EIO && terminated==2);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    prepare_failure=true;
    stream_complete(3,false,DMA_TRANS_NOERROR);
    assert(starts==3 && do_read(sizeof(received))==-EIO && terminated==3);
    prepare_failure=false;
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    assert(do_read(sizeof(received))==-ETIMEDOUT && terminated==4);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    assert(!do_ioctl(FPV_CAPTURE_TUNE,&tune) && tune.epoch==1 && terminated==5 && !dma_issued);
    assert(do_ioctl(FPV_CAPTURE_STREAM_START,NULL)==-EBUSY);
    tune.action=FPV_CAPTURE_TUNE_COMMIT;
    assert(!do_ioctl(FPV_CAPTURE_TUNE,&tune));
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    assert(!do_ioctl(FPV_CAPTURE_CONFIG,&fpv.config) && terminated==6 && !dma_issued);
    assert(do_ioctl(FPV_CAPTURE_STREAM_START,NULL)==-EINVAL);
    fpv.features|=FEATURE_WIDE;
    assert(!do_ioctl(FPV_CAPTURE_GET_CAPS,&caps) && caps==(FPV_CAPTURE_CAP_CONTINUOUS|FPV_CAPTURE_CAP_SCAN_WIDE));
    setup_stream(0);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL));
    fpv.features|=FEATURE_WIDE;
    struct fpv_capture_config_v3 wide_color={{fpv.config,0},FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE};
    assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&wide_color));
    wide_ready_at=500;
    assert(do_ioctl(FPV_CAPTURE_STREAM_START,NULL)==-EAGAIN && starts==1);
    wide_ready_at=0;
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL) && starts==2);
    for(unsigned i=0;i<FPV_STREAM_SLOTS;i++)
        stream_complete(i+1,false,DMA_TRANS_NOERROR);
    wide_stream_fault=1;
    assert(do_read(sizeof(received))==-ENOLINK && starts==5 && !dma_issued);
    wide_stream_fault=0;
    setup_stream(0);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL));
    fpv.features|=FEATURE_WIDE|BIT(2);
    wide_color.config.auto_mask=BIT(fpv.config.channel);
    assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&wide_color));
    assert(!do_ioctl(FPV_CAPTURE_GET_CAPS,&caps) && (caps&BIT(2)));
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    stream_complete(1,false,DMA_TRANS_NOERROR);
    states[fpv.config.channel]=0x500;
    lock_after=~0U;
    assert(do_read(sizeof(received))==(ssize_t)dma_len && received[4]==1);
    stream_complete(2,false,DMA_TRANS_NOERROR);
    states[fpv.config.channel]=0x602;
    assert(do_read(sizeof(received))==(ssize_t)dma_len && received[4]==2);
    stream_complete(3,false,DMA_TRANS_NOERROR);
    states[fpv.config.channel]=0x703;
    assert(do_read(sizeof(received))==-ENOLINK && !dma_issued && !fpv.queued);
    states[fpv.config.channel]=0x803;
    lock_after=0;
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    stream_complete_footer(1,0x454e4440,DMA_TRANS_NOERROR);
    assert(do_read(sizeof(received))==-ENOLINK && !dma_issued);
    setup_stream(0);
    interrupted=true;
    assert(do_read(sizeof(received))==-ERESTARTSYS);
    assert(starts==1 && !terminated && dma_issued);
    interrupted=false;
    stream_complete(1,false,DMA_TRANS_NOERROR);
    assert(do_read(sizeof(received))==(ssize_t)dma_len);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL));
    /* A newer detector generation can appear after a valid packet was
     * queued: a status snapshot must prevent handing that old frame out. */
    setup_stream(0);
    assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL));
    struct fpv_capture_config_v3 auto_color={{fpv.config,BIT(fpv.config.channel)},1};
    assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&auto_color));
    assert(!do_ioctl(FPV_CAPTURE_STREAM_START,NULL));
    for(unsigned i=0;i<FPV_STREAM_SLOTS;i++)
        stream_complete(i+1,false,DMA_TRANS_NOERROR);
    states[fpv.config.channel]+=1U<<8;
    assert(do_read(sizeof(received))==-ENOLINK);
    assert(!dma_issued && !fpv.queued);
    setup_stream(0);
    terminate_error=-EIO;
    assert(do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL)==-EIO && fpv.broken && fpv.dma_stop_failed && !aborts);
    terminate_error=0;
    assert(!do_ioctl(FPV_CAPTURE_STREAM_STOP,NULL) && !fpv.broken && !fpv.dma_stop_failed && aborts==1);
    puts("PASS ABI9 continuous PAL/NTSC: one DMA, full/wrap, snapshots, short packet, DMA errors, timeout, tune and stop");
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
    assert(fpv_packet_error(&fpv,buffer,dma_len,480,1)==FPV_CAPTURE_PACKET_OK);
    assert(fpv_packet_error(&fpv,buffer,0,480,1));
    assert(fpv_packet_error(&fpv,buffer,19,480,1));
    assert(fpv_packet_error(&fpv,buffer,dma_len-4,480,1));
    assert(fpv_packet_error(&fpv,buffer,sizeof(buffer)+1,480,1));
    assert(fpv_packet_error(&fpv,buffer,dma_len,576,1));
    assert(fpv_packet_error(&fpv,buffer,dma_len,480,0));
    const unsigned offsets[]={0,7,6,6,6,8,10,12};
    const u8 bits[]={1,1,8,16,2,1,1,1};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(*offsets);i++){
        buffer[offsets[i]]^=bits[i];assert(fpv_packet_error(&fpv,buffer,dma_len,480,1));buffer[offsets[i]]^=bits[i];
    }
    for(unsigned bit=0;bit<32;bit++){
        put32(buffer+dma_len-4,0x454e4400^(1U<<bit));
        const u32 error=fpv_packet_error(&fpv,buffer,dma_len,480,1);
        assert(error && (bit==6 ? error==FPV_CAPTURE_PACKET_REJECTED : error!=FPV_CAPTURE_PACKET_REJECTED));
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
    assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-EOPNOTSUPP&&!applies);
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
    for(unsigned standard=0;standard<2;standard++) {
        reset();fpv.version=8;fpv.config.standard_mask=standard<<fpv.config.channel;
        c=(struct fpv_capture_config_v3){{fpv.config,0},2};
        assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)&&format_at_apply==3);
        assert(!do_ioctl(FPV_CAPTURE_GET_CONFIG_V3,&out)&&out.pixel_format==2);
        assert(do_read(sizeof(received))==720*(standard?480:576)*2+20);
        assert(registers[0xd4/4]==3&&starts==1);
        assert(!do_ioctl(FPV_CAPTURE_CONFIG,&fpv.config)&&format_at_apply==0);
    }
    u32 caps;
    reset();fpv.version=7;
    assert(!do_ioctl(FPV_CAPTURE_GET_CAPS,&caps)&&!caps);
    c=(struct fpv_capture_config_v3){{fpv.config,0},FPV_CAPTURE_PIXEL_FORMAT_UYVY422_SCAN};
    assert(do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)==-EOPNOTSUPP&&!applies);
    for(unsigned scenario=0;scenario<7;scenario++) {
        reset();fpv.version=8;fpv.config.standard_mask=(scenario&1)<<fpv.config.channel;
        assert(!do_ioctl(FPV_CAPTURE_GET_CAPS,&caps)&&caps==FPV_CAPTURE_CAP_SCAN_WIDE);
        c=(struct fpv_capture_config_v3){{fpv.config,0},FPV_CAPTURE_PIXEL_FORMAT_UYVY422_SCAN};
        c.config.config.timeout_ms=220;
        assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&c)&&format_at_apply==3);
        wide_ready_at=scenario==2?999:15;
        wide_drop_at_start=scenario==3;wide_dma_ticks=scenario==4?300:35;
        wide_ack_ticks=scenario==6?19:1;
        if(scenario==5)interrupt_at=25;
        ssize_t ret=do_read(sizeof(received));
        if(scenario<2)assert(ret==720*(scenario?480:576)*2+20&&starts==1&&jiffies>=90);
        if(scenario==2)assert(ret==-ETIMEDOUT&&!starts&&!prepared&&jiffies==220);
        if(scenario==3)assert(ret==-ENOLINK&&starts==1&&terminated==1&&aborts==1);
        if(scenario==4)assert(ret==-ETIMEDOUT&&starts==1&&terminated==1&&jiffies==220);
        if(scenario==5)assert(ret==-ERESTARTSYS&&!starts&&!prepared&&jiffies==25);
        if(scenario==6)assert(ret==-ENOLINK&&starts==1&&terminated==1&&aborts==1&&jiffies<75);
        wide_ready_at=wide_drop_at_start=wide_dma_ticks=wide_ack_ticks=0;
    }
    reset(); fpv.version=9; config_color();
    assert(do_ioctl(FPV_CAPTURE_STREAM_START,NULL)==-EOPNOTSUPP);
    assert(!do_ioctl(FPV_CAPTURE_GET_CAPS,&caps) && !caps);
    /* ABI9 can lose continuous capability when DDR allocation fails.
     * A compatible snapshot still has to use the selected wide source. */
    reset();fpv.version=9;fpv.features=FEATURE_WIDE;
    c=(struct fpv_capture_config_v3){{fpv.config,0},FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE};
    assert(!do_ioctl(FPV_CAPTURE_CONFIG_V3,&c));
    wide_ready_at=999;
    assert(do_ioctl(FPV_CAPTURE_STREAM_START,NULL)==-EOPNOTSUPP);
    assert(do_read(sizeof(received))==-ETIMEDOUT&&!starts&&!prepared);
    wide_ready_at=0;wide_dma_ticks=35;
    assert(do_read(sizeof(received))==720*480*2+20&&starts==1);
    wide_dma_ticks=0;
    test_stream();
    puts("PASS v7/v8 exact color packet bounds, PAL/NTSC DMA, config transactions, v5/v6/legacy gray");
    puts("PASS self-review: D4 writes only on v7 APPLY; legacy read sizes unchanged on v5/v6/v7");
}
