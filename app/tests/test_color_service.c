/* Real parser -> worker -> image HTTP route / stream. Only the RF backend is
 * controlled; packets, conversion, BMP, feed and socket writers are production. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"
#define main legacy_service_main
#include "test_service.c"
#undef main
#pragma GCC diagnostic pop
#include "fpv_stream.h"
#define main webd_main
#include "../tools/fpv-webd.c"
#undef main
static void word32(unsigned char *p,uint32_t n)
{for(unsigned i=0;i<4;i++)p[i]=(unsigned char)(n>>(i*8));}
static atomic_uint inject_errors;
static atomic_int hold_wide;
static atomic_int lose_wide;
static const int capture_failures[]={ETIMEDOUT,EBADMSG,EBADMSG,EBADMSG,ENOLINK,EIO};
static int fake_capture_error(struct fpv_image *image)
{
    unsigned remaining=atomic_load(&inject_errors);
    if(!remaining)return 0;
    atomic_fetch_sub(&inject_errors,1);
    unsigned index=sizeof(capture_failures)/sizeof(*capture_failures)-remaining;
    errno=capture_failures[index];
    if(errno==EBADMSG) {
        image->driver_packet_error=FPV_CAPTURE_PACKET_FOOTER;
        image->driver_footer_valid=index!=3;
        image->driver_footer=index==1?0x454e4428:0;
    }
    return -1;
}
int fpv_backend_raw_image(struct fpv_backend *b,unsigned ch,struct fpv_image *image)
{
    memset(image,0,sizeof(*image));
    assert(!b->scan_gray&&!b->simulate);if(fake_capture_error(image))return -1;
    if(atomic_load(&hold_wide)) {
        b->wide_hold_supported=1;
        b->pixel_format=FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE;
        b->stream_active=!atomic_load(&lose_wide);
        if(!b->stream_active){errno=ENOLINK;return -1;}
    }
    unsigned h=atomic_load(&video_standard)?480:576;
    size_t size=720U*h*2+20;unsigned char *packet=calloc(1,size);assert(packet);
    word32(packet,0x46505647);word32(packet+4,(3U<<24)|(1U<<19)|(ch<<17)|((h==480)<<16));
    word32(packet+8,(720U<<16)|h);word32(packet+12,720U*h/2);word32(packet+size-4,0x454e4400);
    for(size_t i=16;i<size-4;i+=4){packet[i]=128;packet[i+1]=16;packet[i+2]=128;packet[i+3]=235;}
    memcpy(packet+16+720U*h,(unsigned char[]){90,81,240,81},4);
    memcpy(packet+size-4-1440,(unsigned char[]){240,41,110,41},4);
    assert(!fpv_frame_parse_uyvy422(packet,size,&image->info,NULL,0));
    image->data=packet;image->payload_offset=16;
    image->format=FPV_IMAGE_UYVY422;image->size=720U*h*2;return 0;
}
int fpv_backend_image(struct fpv_backend *b,unsigned ch,struct fpv_image *image)
{
    (void)b;(void)ch;(void)image;
    assert(!"locked color must use the raw backend");return -1;
}
struct route_request {int fd;struct fpv_service *service;struct fpv_stream_server *streams;};
static void *route(void *p)
{
    struct route_request *r=p;client(r->fd,r->service,r->streams,".");
    close(r->fd);return NULL;
}
static char *headers(int fd)
{
    char *text=calloc(1,4096);assert(text);
    for(size_t i=0;i<4095;i++) {
        assert(recv(fd,text+i,1,0)==1);
        if(i>=3&&!memcmp(text+i-3,"\r\n\r\n",4))return text;
    }
    assert(!"oversized headers");return NULL;
}
static unsigned char *body(int fd,size_t n)
{
    unsigned char *p=malloc(n);assert(p);
    for(size_t i=0;i<n;){ssize_t got=recv(fd,p+i,n-i,0);assert(got>0);i+=(size_t)got;}return p;
}
static void bmp_bytes(const unsigned char *bmp,size_t n,unsigned h)
{
    assert(n==54+720U*h*3&&bmp[0]=='B'&&bmp[1]=='M'&&bmp[28]==24);
    assert(!memcmp(bmp+54,(unsigned char[]){0,0,0,255,255,255},6));
    assert(!memcmp(bmp+54+2160,(unsigned char[]){0,0,255,0,0,255},6));
    assert(!memcmp(bmp+54+4320,(unsigned char[]){0,0,0,255,255,255},6));
    assert(!memcmp(bmp+54+2160*(h-1),(unsigned char[]){255,0,0,255,0,0},6));
}
static unsigned long long clock_ms(void)
{
    struct timespec t;assert(!clock_gettime(CLOCK_MONOTONIC,&t));
    return (unsigned long long)t.tv_sec*1000+t.tv_nsec/1000000;
}
static void check_live_cadence(void)
{
    atomic_store(&inject_errors,sizeof(capture_failures)/sizeof(*capture_failures));atomic_store(&video_standard,0);scenario=0;
    struct fpv_service s;assert(!fpv_service_init(&s,0));
    struct fpv_scan_config cfg;fpv_scan_defaults(&cfg);cfg.mode=FPV_SCAN_MODE_LOCK;
    cfg.lock_hz=5800000000ULL;cfg.dwell_ms=100;cfg.settle_ms=0;
    assert(!fpv_service_start(&s,&cfg));wait_frames(&s,1,cfg.lock_hz);
    pthread_mutex_lock(&s.mutex);unsigned start=s.captured_frames;pthread_mutex_unlock(&s.mutex);
    unsigned long long clock=clock_ms();
    wait_frames(&s,start+8,cfg.lock_hz);
    assert(clock_ms()-clock<320 && "live capture must not wait for a 50 ms tick after success");
    fpv_service_stop(&s);wait_idle(&s);
    char *status=fpv_service_status(&s);assert(status);
    assert(strstr(status,"\"capture_errors\":6"));
    assert(strstr(status,"\"timeouts\":1")&&strstr(status,"\"bad_packets\":3"));
    assert(strstr(status,"\"footer\":3")&&strstr(status,"\"footer_errors\":{"));
    assert(strstr(status,"\"lock_lost\":1")&&strstr(status,"\"raster_sequence\":1"));
    assert(strstr(status,"\"invalid_trailer\":1")&&strstr(status,"\"unavailable\":1"));
    assert(strstr(status,"\"no_link\":1")&&strstr(status,"\"other_errors\":1"));
    assert(strstr(status,"\"attempt_us\":")&&strstr(status,"\"publish_us\":"));
    free(status);fpv_service_destroy(&s);
}
static void check_wide_hold(void)
{
    atomic_store(&hold_wide,1);
    atomic_store(&video_standard,0);
    atomic_store(&video_present,1);
    struct fpv_service s;
    assert(!fpv_service_init(&s,0));
    struct fpv_scan_config cfg;
    fpv_scan_defaults(&cfg);
    cfg.mode=FPV_SCAN_MODE_LOCK;
    cfg.lock_hz=5800000000ULL;
    cfg.dwell_ms=100;
    cfg.settle_ms=0;
    assert(!fpv_service_start(&s,&cfg));
    wait_frames(&s,1,cfg.lock_hz);
    atomic_store(&video_present,0); /* Narrow detector alone lost lock. */
    pthread_mutex_lock(&s.mutex);
    unsigned before=s.captured_frames;
    pthread_mutex_unlock(&s.mutex);
    wait_frames(&s,before+3,cfg.lock_hz);
    atomic_store(&lose_wide,1);
    for(unsigned n=0;n<100;n++) {
        pthread_mutex_lock(&s.mutex);
        int lost=!s.signal_present && s.lock_perf.no_link;
        pthread_mutex_unlock(&s.mutex);
        if(lost)break;
        struct timespec delay={0,10000000};
        nanosleep(&delay,NULL);
    }
    pthread_mutex_lock(&s.mutex);
    assert(!s.signal_present && s.lock_perf.no_link);
    before=s.captured_frames;
    pthread_mutex_unlock(&s.mutex);
    atomic_store(&lose_wide,0);
    atomic_store(&video_present,1);
    wait_frames(&s,before+3,cfg.lock_hz);
    fpv_service_stop(&s);
    wait_idle(&s);
    fpv_service_destroy(&s);
    atomic_store(&hold_wide,0);
}
int main(void)
{
    check_live_cadence();
    check_wide_hold();
    for(unsigned standard=0;standard<2;standard++) {
        atomic_store(&video_standard,(int)standard);scenario=0;
        struct fpv_service s;assert(!fpv_service_init(&s,0));
        struct fpv_scan_config cfg;fpv_scan_defaults(&cfg);cfg.band_count=1;
        cfg.mode=FPV_SCAN_MODE_LOCK;cfg.lock_hz=5800000000ULL;
        cfg.repeat=0;cfg.dwell_ms=100;cfg.settle_ms=0;
        assert(!fpv_service_start(&s,&cfg));wait_frames(&s,1,cfg.lock_hz);
        fpv_service_stop(&s);wait_idle(&s);
        pthread_mutex_lock(&s.mutex);assert(s.captured_frames>=1&&s.scan_snapshots==0);
        unsigned id=0;for(unsigned i=0;i<FPV_SCAN_TRACKS;i++)if(s.tracks[i].frame) {
            assert(s.tracks[i].frame->meta.format==FPV_FEED_FORMAT_UYVY422);
            id=s.tracks[i].id;
        }
        pthread_mutex_unlock(&s.mutex);assert(id);
        struct fpv_stream_server streams;assert(!fpv_stream_init(&streams,&s.feed));
        int pair[2];assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
        struct timeval timeout={3,0};assert(!setsockopt(pair[0],SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout)));
        char request[256];int len=snprintf(request,sizeof(request),"GET /image/%u.bmp HTTP/1.1\r\nHost: localhost\r\n\r\n",id);
        assert(send(pair[0],request,(size_t)len,0)==len);
        struct route_request r={pair[1],&s,&streams};pthread_t t;assert(!pthread_create(&t,NULL,route,&r));
        char *hdr=headers(pair[0]);assert(strstr(hdr,"HTTP/1.1 200 OK")&&strstr(hdr,"Content-Type: image/bmp"));
        size_t n;assert(sscanf(strstr(hdr,"Content-Length: "),"Content-Length: %zu",&n)==1);free(hdr);
        unsigned char *bmp=body(pair[0],n);bmp_bytes(bmp,n,standard?480:576);free(bmp);
        pthread_join(t,NULL);close(pair[0]);
        for(unsigned raw=0;raw<2;raw++) {
            assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
            assert(!setsockopt(pair[0],SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout)));
            len=snprintf(request,sizeof(request),"GET /api/v1/stream?session_id=%s&after=0%s HTTP/1.1\r\nHost: localhost\r\n\r\n",s.feed.session_id,raw?"&format=uyvy422":"");
            assert(send(pair[0],request,(size_t)len,0)==len);
            r=(struct route_request){pair[1],&s,&streams};assert(!pthread_create(&t,NULL,route,&r));
            hdr=headers(pair[0]);assert(strstr(hdr,"multipart/mixed"));free(hdr);
            hdr=headers(pair[0]);assert(strstr(hdr,"application/json"));
            assert(sscanf(strstr(hdr,"Content-Length: "),"Content-Length: %zu",&n)==1);free(hdr);
            bmp=body(pair[0],n);free(bmp);
            hdr=headers(pair[0]);assert(strstr(hdr,raw?"application/x-fpv-uyvy422":"image/bmp")&&strstr(hdr,"X-FPV-Metadata:"));
            assert(strstr(hdr,raw?"\"pixel_format\":\"UYVY422\"":"\"pixel_format\":\"BMP\""));
            assert(strstr(hdr,standard?"\"standard\":\"NTSC\"":"\"standard\":\"PAL\""));
            assert(sscanf(strstr(hdr,"Content-Length: "),"Content-Length: %zu",&n)==1);free(hdr);
            bmp=body(pair[0],n);
            unsigned h=standard?480:576;
            if(raw) {
                assert(n==720U*h*2);
                assert(!memcmp(bmp,(unsigned char[]){128,16,128,235},4));
                assert(!memcmp(bmp+720U*h,(unsigned char[]){90,81,240,81},4));
            } else bmp_bytes(bmp,n,h);
            free(bmp);
            close(pair[0]);pthread_join(t,NULL);
        }
        fpv_stream_destroy(&streams);fpv_service_destroy(&s);
    }
    puts("PASS color PAL/NTSC packets through worker, web image HTTP length, multipart BMP24 bytes and field rows");
    return 0;
}
