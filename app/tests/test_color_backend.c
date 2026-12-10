/* Legacy production backend tests run unchanged; the new image API additionally
 * exercises V3 on fake ioctl/read boundaries and delegates old calls unchanged. */
#pragma GCC diagnostic push
/* C gives main an implicit return 0; renaming it only removes that privilege. */
#pragma GCC diagnostic ignored "-Wreturn-type"
#define main legacy_backend_main
#include "test_backend.c"
#undef main
#pragma GCC diagnostic pop
static int v3_error, color_read_error, packet_error, reject_wide, footer_supported;
static unsigned v3_calls,color_reads;
static size_t color_read_count;
static struct fpv_capture_config_v3 color_config;
static int image_ioctl(int fd,unsigned long request,...)
{
    va_list ap;va_start(ap,request);void *arg=va_arg(ap,void *);va_end(ap);
    if(request==FPV_CAPTURE_GET_PACKET_ERROR) {
        *(uint32_t *)arg=FPV_CAPTURE_PACKET_FOOTER;return 0;
    }
    if(request==_IOR('F',15,__u32)) {
        if(!footer_supported){errno=ENOTTY;return -1;}
        *(uint32_t *)arg=0x454e4420;return 0;
    }
    if(request==FPV_CAPTURE_CONFIG_V3) {
        assert(fd==42);v3_calls++;
        if(v3_error){errno=v3_error;return -1;}
        color_config=*(struct fpv_capture_config_v3 *)arg;
        if(reject_wide && color_config.pixel_format==2){errno=reject_wide;return -1;}
        assert((color_config.pixel_format==1||color_config.pixel_format==2)&&color_config.config.config.channel<4);
        selected_channel=color_config.config.config.channel;return 0;
    }
    return fake_ioctl(fd,request,arg);
}
static ssize_t image_read(int fd,void *buf,size_t count)
{
    assert(fd==42&&!inhibited);color_reads++;color_read_count=count;
    if(color_read_error){errno=color_read_error;return -1;}
    if(packet_error==1)return (ssize_t)count+1;
    size_t n=720*576*2+20;assert(count>=n);unsigned char *p=buf;memset(p,0,n);
    put_word(p,0x46505647);put_word(p+4,(3U<<24)|(1U<<19)|(selected_channel<<17));
    put_word(p+8,(720U<<16)|576);put_word(p+12,720*576/2);put_word(p+n-4,0x454e4400);
    for(size_t i=16;i<n-4;i+=4){p[i]=90;p[i+1]=81;p[i+2]=240;p[i+3]=81;}
    if(packet_error==2)p[6]^=2;
    if(packet_error==3)p[6]^=8;
    if(packet_error==4)return 0;
    return (ssize_t)n;
}
#define ioctl image_ioctl
#define read image_read
#include "../scan/fpv_image.c"
#undef read
#undef ioctl
static struct fpv_backend ready_backend(void)
{
    struct fpv_backend b;fpv_backend_init(&b,0);b.fd=42;
    b.frame_config_valid=1;b.config=(struct fpv_capture_config_v2){{0,0,15,350,{1,2,3,4}},15};
    inhibited=0;v3_calls=color_reads=0;v3_error=color_read_error=packet_error=reject_wide=0;return b;
}
int main(void)
{
    legacy_backend_main();struct fpv_image image;
    struct fpv_backend b=ready_backend();
    assert(!fpv_backend_image(&b,0,&image)&&image.format==FPV_IMAGE_RGB24);
    assert(image.info.width==720&&image.info.height==576&&image.size==720*576*3);
    assert(!memcmp(image.data,(unsigned char[]){255,0,0,255,0,0},6));free(image.data);
    assert(v3_calls==1&&color_reads==1&&color_read_count==FPV_CAPTURE_MAX_PACKET_BYTES);
    assert(!fpv_backend_image(&b,0,&image));free(image.data);assert(v3_calls==1);
    assert(!fpv_backend_image(&b,2,&image));free(image.data);assert(v3_calls==2);
    assert(color_config.config.config.cfo[0]==1&&color_config.config.auto_mask==15);
    /* The legacy helper explicitly reselects gray after a color frame. */
    unsigned std,height;unsigned char *gray;
    assert(!fpv_backend_frame(&b,2,&std,&gray,&height));free(gray);
    assert(b.pixel_format==0);
    assert(!fpv_backend_image(&b,2,&image));free(image.data);assert(v3_calls==3);
    for(int error=1;error<=4;error++){
        packet_error=error;assert(fpv_backend_image(&b,2,&image)==-1&&errno==EBADMSG&&!image.data);
        assert(!b.frame_config_valid);
    }
    packet_error=0;color_read_error=ETIMEDOUT;
    assert(fpv_backend_image(&b,2,&image)==-1&&errno==ETIMEDOUT&&!image.data);
    assert(fpv_backend_image(&b,4,&image)==-1&&errno==EINVAL&&!image.data);
    for(unsigned i=0;i<2;i++){
        b=ready_backend();v3_error=i?EOPNOTSUPP:ENOTTY;
        assert(!fpv_backend_image(&b,1,&image)&&image.format==FPV_IMAGE_GRAY8);
        assert(image.size==720*576&&image.info.channel==1);free(image.data);
        assert(v3_calls==1&&!color_reads);
        assert(!fpv_backend_image(&b,1,&image));free(image.data);assert(v3_calls==1);
    }
    b=ready_backend();v3_error=EIO;
    assert(fpv_backend_image(&b,1,&image)==-1&&errno==EIO&&!image.data&&!color_reads);
    assert(b.config.config.channel==0&&!b.frame_config_valid);
    b=ready_backend();b.prefer_wide=1;
    assert(!fpv_backend_image(&b,0,&image)&&image.format==FPV_IMAGE_RGB24);free(image.data);
    assert(v3_calls==1&&color_config.pixel_format==2&&b.pixel_format==2);
    assert(!fpv_backend_image(&b,0,&image));free(image.data);assert(v3_calls==1);
    b=ready_backend();
    assert(!fpv_backend_raw_image(&b,0,&image)&&image.format==FPV_IMAGE_UYVY422);
    assert(image.payload_offset==16&&image.size==720*576*2&&image.convert_us==0);
    assert(!memcmp(image.data+image.payload_offset,(unsigned char[]){90,81,240,81},4));
    free(image.data);
    color_read_error=EBADMSG;
    assert(fpv_backend_raw_image(&b,0,&image)<0&&errno==EBADMSG&&!image.data);
    assert(image.driver_packet_error==FPV_CAPTURE_PACKET_FOOTER&&!image.userspace_packet_error);
    assert(!image.driver_footer_valid);
    footer_supported=1;
    assert(fpv_backend_raw_image(&b,0,&image)<0&&errno==EBADMSG&&!image.data);
    assert(image.driver_footer_valid&&image.driver_footer==0x454e4420);
    footer_supported=0;
    color_read_error=0;packet_error=2;
    assert(fpv_backend_raw_image(&b,0,&image)<0&&errno==EBADMSG&&!image.data);
    assert(image.userspace_packet_error);
    const int compatibility_errors[]={EINVAL,EOPNOTSUPP};
    for(unsigned i=0;i<sizeof(compatibility_errors)/sizeof(*compatibility_errors);i++) {
        b=ready_backend();b.prefer_wide=1;reject_wide=compatibility_errors[i];
        assert(!fpv_backend_image(&b,0,&image)&&image.format==FPV_IMAGE_RGB24);free(image.data);
        assert(v3_calls==2&&color_config.pixel_format==1);
        assert(!fpv_backend_image(&b,0,&image));free(image.data);assert(v3_calls==2);
    }
    /* The real mode transition must select GRAY8 in PL, not desaturate RGB. */
    b=ready_backend();b.radio_valid=1;b.radio_gain=20;
    struct fpv_scan_config scan;fpv_scan_defaults(&scan);scan.gain_db=20;
    struct fpv_scan_hop hop;assert(!fpv_scan_plan(&scan,0,&hop));
    b.radio_lo_hz=hop.lo_hz;
    assert(!fpv_backend_open(&b,&scan,hop.lo_hz));
    assert(!fpv_backend_tune(&b,&hop,20)&&!fpv_backend_commit(&b));
    assert(!fpv_backend_image(&b,1,&image)&&image.format==FPV_IMAGE_GRAY8);
    assert(!v3_calls&&!color_reads&&b.pixel_format==0&&b.config.config.timeout_ms==220);free(image.data);
    scan.mode=FPV_SCAN_MODE_LOCK;scan.lock_hz=hop.lo_hz;
    assert(!fpv_scan_plan(&scan,0,&hop)&&!fpv_backend_open(&b,&scan,hop.lo_hz));
    assert(!fpv_backend_tune(&b,&hop,20)&&!fpv_backend_commit(&b));
    assert(!fpv_backend_image(&b,0,&image)&&image.format==FPV_IMAGE_RGB24);
    assert(v3_calls==1&&color_reads==1&&color_config.pixel_format==2&&color_config.config.config.timeout_ms==350);
    free(image.data);
    scan.mode=FPV_SCAN_MODE_SCAN;
    assert(!fpv_scan_plan(&scan,0,&hop)&&!fpv_backend_open(&b,&scan,hop.lo_hz));
    assert(!fpv_backend_tune(&b,&hop,20)&&!fpv_backend_commit(&b));
    assert(!fpv_backend_image(&b,0,&image)&&image.format==FPV_IMAGE_GRAY8);
    assert(v3_calls==1&&color_reads==1&&b.pixel_format==0);free(image.data);
    /* A hardware wide stream must not publish a narrow single-shot while
     * STREAM_START reports that the wide FM chain is still acquiring. */
    b=ready_backend();b.prefer_wide=1;stream_capable=1;stream_not_ready=1;
    for(unsigned retry=0;retry<2;retry++) {
        assert(fpv_backend_raw_image(&b,0,&image)<0&&errno==EAGAIN&&!image.data);
        assert(b.frame_config_valid&&v3_calls==1&&color_reads==0&&!stream_running);
    }
    stream_not_ready=0;
    assert(!fpv_backend_raw_image(&b,0,&image)&&stream_running);
    free(image.data);
    assert(stream_starts==1&&v3_calls==1&&color_reads==1);
    assert(!fpv_backend_stop_stream(&b)&&!stream_running);
    stream_starts=stream_stops=0;
    /* ABI9: reuse the stream after a successful frame, but stop before
     * SPI gain updates, scan configuration and a parser/read failure. */
    b=ready_backend();fail_gain=0;stream_capable=1;b.radio_valid=1;b.radio_gain=20;
    b.phy=(struct ad9361_rf_phy *)(uintptr_t)1;
    stream_not_ready=1;
    assert(!fpv_backend_image(&b,0,&image)&&!stream_running);free(image.data);
    stream_not_ready=0;
    assert(!fpv_backend_image(&b,0,&image));free(image.data);
    assert(!fpv_backend_image(&b,0,&image));free(image.data);
    assert(stream_running&&stream_starts==1&&v3_calls==1);
    assert(!fpv_backend_set_gain(&b,21)&&!stream_running&&stream_stops==1);
    assert(!fpv_backend_image(&b,0,&image));free(image.data);
    assert(stream_running&&stream_starts==2);
    packet_error=3;
    assert(fpv_backend_image(&b,0,&image)<0&&errno==EBADMSG&&!image.data);
    assert(!stream_running&&stream_stops==2);
    packet_error=0;
    assert(!fpv_backend_image(&b,0,&image));free(image.data);
    assert(!fpv_backend_frame(&b,0,&std,&gray,&height));free(gray);
    assert(!stream_running&&stream_stops==3);
    puts("PASS typed color backend, V3 transaction/cache, gray fallback only ENOTTY/EOPNOTSUPP, frame bounds");
}
