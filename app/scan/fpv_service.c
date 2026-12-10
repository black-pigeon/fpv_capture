#include "fpv_service.h"
#include <errno.h>
#include "fpv_spectrum_device.h"
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_us(void) { struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000+t.tv_nsec/1000; }
static uint64_t now_ms(void) { return now_us()/1000; }
/* RF worker is the only capture owner: gain/LO cannot change during a read. */
static void spectrum_capture(struct fpv_service *s)
{
    uint64_t ms=now_ms();if(ms<s->spectrum_ms)return;
    uint32_t power[2048];int e=0;
    uint64_t started=now_us();
    if(fpv_spectrum_device_read(&s->spectrum_fd,s->backend.simulate,s->backend.radio_lo_hz,power)<0)e=errno;
    pthread_mutex_lock(&s->mutex);
    if(e)fpv_spectrum_error(s->spectrum,e);
    else fpv_spectrum_add(s->spectrum,s->backend.radio_lo_hz,s->config.gain_db,s->backend.epoch,ms,power,2048);
    if(s->config.mode==FPV_SCAN_MODE_LOCK) {
        s->lock_perf.spectrum_attempts++;
        s->lock_perf.spectrum_us+=now_us()-started;
    }
    pthread_mutex_unlock(&s->mutex);s->spectrum_ms=ms+(e?1000:50);
}
char *fpv_service_spectrum(struct fpv_service *s)
{
    pthread_mutex_lock(&s->mutex);char *json=fpv_spectrum_json(s->spectrum,now_ms());
    pthread_mutex_unlock(&s->mutex);return json;
}
static int stopped(struct fpv_service *s)
{
    pthread_mutex_lock(&s->mutex);int v=s->stopping||s->quitting||s->reconfigure;pthread_mutex_unlock(&s->mutex);return v;
}
static int pause_ms(struct fpv_service *s,unsigned ms)
{
    uint64_t until=now_ms()+ms;
    while(now_ms()<until){if(stopped(s))return -1;struct timespec t={0,10000000};nanosleep(&t,NULL);}
    return stopped(s)?-1:0;
}
static void phase(struct fpv_service *s,const char *p)
{ pthread_mutex_lock(&s->mutex);snprintf(s->phase,sizeof(s->phase),"%s",p);pthread_mutex_unlock(&s->mutex); }
static void failure(struct fpv_service *s,const char *where)
{
    int e=errno;
    pthread_mutex_lock(&s->mutex);
    snprintf(s->error,sizeof(s->error),"%s: %s (%d)%s",where,strerror(e),e,e==EOPNOTSUPP?"; FPGA/driver v6 required":"");
    pthread_mutex_unlock(&s->mutex);
}
static void clear_locked(struct fpv_service *s)
{ for(unsigned i=0;i<FPV_SCAN_TRACKS;i++){fpv_feed_release(&s->feed,s->tracks[i].frame);memset(&s->tracks[i],0,sizeof(s->tracks[i]));} }
/* Caller holds the service mutex. A detection can exist without a BMP. */
static struct fpv_track *track_for(struct fpv_service *s,uint64_t target,unsigned standard)
{
    struct fpv_track *oldest=&s->tracks[0];
    for(unsigned i=0;i<FPV_SCAN_TRACKS;i++) {
        struct fpv_track *t=&s->tracks[i];
        if(t->id&&t->target_hz==target&&t->standard==standard)return t;
        if(!t->id || (oldest->id && t->observed_ms<oldest->observed_ms))oldest=t;
    }
    fpv_feed_release(&s->feed,oldest->frame);
    *oldest=(struct fpv_track){.id=++s->next_id,.target_hz=target,.standard=standard};
    return oldest;
}
static unsigned sync_quality(const struct fpv_capture_scan_status *status,unsigned ch)
{
    unsigned counts=status->quality[ch].counts,total=counts&65535,good=counts>>16;
    return total?100*good/total:0;
}
/* 1=published locally, 0=session ending, -1=publish failure. */
static int publish(struct fpv_service *s,const struct fpv_scan_hop *h,unsigned ch,
                    struct fpv_image *image,const struct fpv_capture_scan_status *status)
{
    uint64_t started=now_us();
    unsigned std=image->info.standard,height=image->info.height;
    enum fpv_feed_format format=FPV_FEED_FORMAT_BMP;
    size_t size=image->size,offset=image->payload_offset;
    unsigned char *storage=image->data;
    if(image->format==FPV_IMAGE_UYVY422)format=FPV_FEED_FORMAT_UYVY422;
    else {
        offset=0;
        if(image->format==FPV_IMAGE_GRAY8)storage=fpv_scan_bmp(image->data,image->info.width,height,&size);
        else if(image->format==FPV_IMAGE_RGB24)storage=fpv_scan_bmp_rgb24(image->data,image->info.width,height,&size);
        else return -1;
        if(!storage)return -1;
    }
    pthread_mutex_lock(&s->mutex);
    if(s->stopping||s->quitting||s->reconfigure) {
        pthread_mutex_unlock(&s->mutex);if(storage!=image->data)free(storage);return 0;
    }
    struct fpv_feed_meta meta={.captured_mono_ms=now_ms(),.frequency_hz=h->actual_hz[ch],
        .target_hz=h->target_hz[ch],.lo_hz=h->lo_hz,.channel=ch,.standard=std,.width=image->info.width,
        .height=height,.epoch=status->epoch,.quality=sync_quality(status,ch),.simulate=s->backend.simulate,
        .sequence=image->info.sequence};
    struct fpv_feed_frame *frame=NULL;
    int feed=fpv_feed_publish_owned(&s->feed,&meta,format,storage,offset,size,&frame);
    if(s->config.mode==FPV_SCAN_MODE_LOCK) {
        s->lock_perf.publish_us+=now_us()-started;
        if(feed<0)s->lock_perf.feed_errors++;
    }
    if(feed<0){pthread_mutex_unlock(&s->mutex);if(storage!=image->data)free(storage);return -1;}
    if(storage==image->data)image->data=NULL;
    struct fpv_track *t=track_for(s,meta.target_hz,std);
    fpv_feed_release(&s->feed,t->frame);t->frame=frame;
    t->revision++;t->channel=ch;t->height=height;t->quality=meta.quality;
    t->frequency_hz=meta.frequency_hz;t->lo_hz=meta.lo_hz;t->captured_ms=t->observed_ms=meta.captured_mono_ms;
    t->epoch=meta.epoch;t->active=1;
    s->captured_frames++;
    pthread_mutex_unlock(&s->mutex);
    return 1;
}
/* A tune epoch belongs to the entire fixed-frequency session, never a frame. */
static int tune_hop(struct fpv_service *s,const struct fpv_scan_config *cfg,
                    const struct fpv_scan_hop *h,unsigned point)
{
    struct fpv_backend *b=&s->backend;
    pthread_mutex_lock(&s->mutex);s->current=*h;s->completed=point;pthread_mutex_unlock(&s->mutex);
    phase(s,"tuning");
    if(fpv_backend_tune(b,h,cfg->gain_db)<0){failure(s,"RF tune");return -1;}
    pthread_mutex_lock(&s->mutex);s->ddc_tunes++;if(b->rf_changed)s->rf_tunes++;pthread_mutex_unlock(&s->mutex);
    phase(s,b->rf_changed?"rf_settle":"ddc_tuning");
    if(b->rf_changed && pause_ms(s,cfg->settle_ms)<0)return 1;
    if(stopped(s))return 1;
    if(fpv_backend_commit(b)<0){failure(s,"tune commit");return -1;}
    return 0;
}
/* Records retain their images. Only a fresh observation of the same search
 * frequency changes its live marker, including a PAL/NTSC change or lost sync.
 * Other scan windows remain unchanged until the worker revisits them. */
static void observe_tracks(struct fpv_service *s,const struct fpv_scan_hop *h,
                           const struct fpv_capture_scan_status *status)
{
    pthread_mutex_lock(&s->mutex);
    for(unsigned i=0;i<FPV_SCAN_TRACKS;i++) {
        struct fpv_track *t=&s->tracks[i];if(!t->id)continue;
        for(unsigned ch=0;ch<h->count;ch++)if(t->target_hz==h->target_hz[ch]) {
            t->active=fpv_scan_candidate(status,s->backend.epoch,ch) &&
                t->standard==(status->detect.channel[ch].state&1);
            break;
        }
    }
    pthread_mutex_unlock(&s->mutex);
}
/* One attempt per RF window. Keep candidate markers even without a frame.
 * On a phase, the least recently attempted hit wins; avoid recapturing a
 * fresh thumbnail on short repeated scans. Failed attempts also yield. */
static int scan_candidate(struct fpv_service *s,const struct fpv_scan_hop *h,
                          const struct fpv_capture_scan_status *status,int can_capture)
{
    const uint64_t now=now_ms();
    uint64_t oldest=UINT64_MAX;
    struct fpv_track *chosen=NULL;
    int selected=-1;
    pthread_mutex_lock(&s->mutex);
    for(unsigned ch=0;ch<h->count;ch++)if(fpv_scan_candidate(status,s->backend.epoch,ch)) {
        struct fpv_track *t=track_for(s,h->target_hz[ch],status->detect.channel[ch].state&1);
        t->active=1;t->observed_ms=now;t->frequency_hz=h->actual_hz[ch];
        if(!t->frame){t->channel=ch;t->lo_hz=h->lo_hz;t->epoch=status->epoch;t->quality=sync_quality(status,ch);}
        if(can_capture && (!t->frame || now-t->captured_ms>=1000) && t->attempted_ms<oldest) {
            oldest=t->attempted_ms;chosen=t;selected=(int)ch;
        }
    }
    if(chosen)chosen->attempted_ms=now;
    pthread_mutex_unlock(&s->mutex);return selected;
}
static int wide_stream_holds_standard(const struct fpv_backend *b)
{
    return b->stream_active && b->wide_hold_supported &&
        b->pixel_format == FPV_CAPTURE_PIXEL_FORMAT_UYVY422_WIDE;
}
static int capture_one(struct fpv_service *s,const struct fpv_scan_hop *h,unsigned ch,
                       const struct fpv_capture_scan_status *before)
{
    struct fpv_backend *b=&s->backend;
    if(!wide_stream_holds_standard(b) && !fpv_scan_candidate(before,b->epoch,ch))return 0;
    phase(s,"capturing");struct fpv_image image={0};
    uint64_t started=now_us();
    int rc;
    if(b->scan_gray||b->simulate)rc=fpv_backend_image(b,ch,&image);
    else {
        rc=fpv_backend_raw_image(b,ch,&image);
        if(rc<0&&b->color_support<0)rc=fpv_backend_image(b,ch,&image);
    }
    int error=rc<0?errno:0;
    uint64_t duration=now_us()-started;
    int lock=!b->scan_gray;
    if(lock || rc<0) {
        pthread_mutex_lock(&s->mutex);
        if(rc<0)s->capture_errors++;
        if(lock) {
            struct fpv_lock_perf *p=&s->lock_perf;
            p->attempts++;p->attempt_us+=duration;
            p->read_us+=image.read_us;p->convert_us+=image.convert_us;
            if(rc<0) {
                if(error==ETIMEDOUT)p->timeouts++;
                else if(error==EBADMSG) {
                    p->bad_packets++;
                    if(image.userspace_packet_error)p->user_bad++;
                    else {
                        p->driver_bad[image.driver_packet_error]++;
                        if(image.driver_packet_error==FPV_CAPTURE_PACKET_FOOTER) {
                            uint32_t word=image.driver_footer;
                            if(!image.driver_footer_valid)p->footer_unavailable++;
                            else if((word>>8)!=0x454e44 || !(word&0xff))p->footer_invalid++;
                            else for(unsigned i=0;i<8;i++)if(word&(1U<<i))p->footer_bits[i]++;
                        }
                    }
                }
                else if(error==ENOLINK)p->no_link++;
                else p->other_errors++;
            }
        }
        pthread_mutex_unlock(&s->mutex);
    }
    if(rc<0)return 0;
    struct fpv_capture_scan_status after;
    if(fpv_backend_status(b,&after)<0){free(image.data);failure(s,"frame freshness");return -1;}
    int held=wide_stream_holds_standard(b);
    if(!held)observe_tracks(s,h,&after);
    int published=0;
    if(!stopped(s)) {
        int fresh=fpv_scan_candidate(&after,b->epoch,ch) &&
            (before->detect.channel[ch].state>>8)==(after.detect.channel[ch].state>>8) &&
            image.info.standard==(before->detect.channel[ch].state&1);
        if(held) {
            /* The driver validated the packet against the held standard and
             * wide source. Check for a new RF epoch or a confirmed switch
             * since that read, without requiring narrow sync to remain valid. */
            uint32_t state=after.detect.channel[ch].state;
            fresh=after.epoch==b->epoch && !after.tuning && !(after.fault_mask&(1U<<ch)) &&
                (!(state&FPV_CAPTURE_DETECT_VALID) ||
                 image.info.standard==(state&FPV_CAPTURE_DETECT_NTSC));
        }
        if(fresh)published=publish(s,h,ch,&image,&after);
        else if(lock && fpv_backend_stop_stream(b)<0) {
            free(image.data);failure(s,"stop color capture");return -1;
        }
        if(lock && (!fresh || published<0)) {
            pthread_mutex_lock(&s->mutex);
            if(fresh)s->lock_perf.publish_errors++;
            else s->lock_perf.stale++;
            pthread_mutex_unlock(&s->mutex);
        }
    }
    free(image.data);return published>0;
}
/* Called only between captures, on the same worker that owns the RF device.
 * Newer requests may arrive during SPI access; acknowledge only this target. */
static int apply_gain(struct fpv_service *s,struct fpv_scan_config *cfg)
{
    pthread_mutex_lock(&s->mutex);
    int pending=s->gain_pending&&!s->stopping&&!s->quitting&&!s->reconfigure;
    unsigned gain=s->gain_target_db;
    pthread_mutex_unlock(&s->mutex);
    if(!pending)return 0;
    int changed=gain!=cfg->gain_db;
    if(changed) {
        phase(s,"gain_update");
        if(fpv_backend_set_gain(&s->backend,gain)<0){failure(s,"RX gain");return -1;}
    }
    pthread_mutex_lock(&s->mutex);
    cfg->gain_db=s->config.gain_db=gain;
    if(s->gain_target_db==gain)s->gain_pending=0;
    if(changed){s->gain_updates++;s->signal_present=0;
        for(unsigned i=0;i<FPV_SCAN_TRACKS;i++)s->tracks[i].active=0;
    }
    pthread_mutex_unlock(&s->mutex);
    return changed;
}
static int scan_pass(struct fpv_service *s,struct fpv_scan_config *cfg)
{
    struct fpv_backend *b=&s->backend;
    struct fpv_scan_hop h;
    if(fpv_scan_plan(cfg,0,&h)<0)return -1;
    phase(s,"initializing");
    if(fpv_backend_open(b,cfg,h.lo_hz)<0){failure(s,"RF/device init");return -1;}
    unsigned total=fpv_scan_points(cfg),completed=0;
    for(unsigned p=0;p<total&&!stopped(s);) {
        if(fpv_scan_plan(cfg,p,&h)<0)return -1;
        unsigned phases=h.phases;
        unsigned first=s->rounds%phases;
        int attempted=0;
        /* Phase rotation changes only DDC order, never the RF window order.
         * Planner offsets advance by four slots except for the last phase. */
        for(unsigned i=0;i<phases;i++) {
            unsigned index=(first+i)%phases;
            if(fpv_scan_plan(cfg,p+4*index,&h)<0)return -1;
            int tuned=tune_hop(s,cfg,&h,completed);if(tuned)return tuned<0?-1:0;
            if(apply_gain(s,cfg)<0)return -1;
            spectrum_capture(s);
            phase(s,"observing");if(pause_ms(s,cfg->dwell_ms)<0)return 0;
            struct fpv_capture_scan_status before;
            if(fpv_backend_status(b,&before)<0){failure(s,"FPGA snapshot");return -1;}
            observe_tracks(s,&h,&before);
            int ch=scan_candidate(s,&h,&before,!attempted&&!stopped(s));
            if(ch>=0) {
                attempted=1;
                uint64_t started=now_ms();
                int ret=capture_one(s,&h,(unsigned)ch,&before);
                pthread_mutex_lock(&s->mutex);
                s->scan_snapshots++;s->scan_snapshot_ms+=now_ms()-started;
                pthread_mutex_unlock(&s->mutex);
                if(ret<0)return -1;
            }
            completed+=h.count;
            pthread_mutex_lock(&s->mutex);s->completed=completed;pthread_mutex_unlock(&s->mutex);
            if(stopped(s))return 0;
        }
        p=completed;
    }
    return 0;
}
static int lock_pass(struct fpv_service *s,struct fpv_scan_config *cfg)
{
    struct fpv_backend *b=&s->backend;
    struct fpv_scan_hop h;
    if(fpv_scan_plan(cfg,0,&h)<0)return -1;
    phase(s,"initializing");
    if(fpv_backend_open(b,cfg,h.lo_hz)<0){failure(s,"RF/device init");return -1;}
    int tuned=tune_hop(s,cfg,&h,0);if(tuned)return tuned<0?-1:0;
    pthread_mutex_lock(&s->mutex);s->lock_ready=1;pthread_mutex_unlock(&s->mutex);
    /* Only initial acquisition waits the observation interval. Frames then
     * reuse the LO, NCO, detector and DMA configuration until user control. */
    phase(s,"observing");if(pause_ms(s,cfg->dwell_ms)<0)return 0;
    while(!stopped(s)) {
        uint64_t tick=now_ms();
        int gain=apply_gain(s,cfg);if(gain<0)return -1;
        if(gain){phase(s,"observing");if(pause_ms(s,cfg->dwell_ms)<0)break;}
        spectrum_capture(s);
        struct fpv_capture_scan_status before;
        if(fpv_backend_status(b,&before)<0){failure(s,"FPGA snapshot");return -1;}
        int held=wide_stream_holds_standard(b);
        if(!held)observe_tracks(s,&h,&before);
        int present=held || fpv_scan_candidate(&before,b->epoch,0);
        pthread_mutex_lock(&s->mutex);s->signal_present=present;pthread_mutex_unlock(&s->mutex);
        if(present) {
            int ret=capture_one(s,&h,0,&before);
            if(ret<0)return -1;
            if(held && !wide_stream_holds_standard(b)) {
                pthread_mutex_lock(&s->mutex);
                s->signal_present=0;
                for(unsigned i=0;i<FPV_SCAN_TRACKS;i++)s->tracks[i].active=0;
                pthread_mutex_unlock(&s->mutex);
            }
            /* Physical capture already waits for a frame. Simulated frames,
             * no-signal periods and failed attempts retain a bounded pace. */
            if(ret>0 && !b->simulate)continue;
        } else {
            if(fpv_backend_stop_stream(b)<0){failure(s,"stop color capture");return -1;}
            phase(s,"waiting_signal");
        }
        uint64_t elapsed=now_ms()-tick;
        if(pause_ms(s,elapsed<50?(unsigned)(50-elapsed):1)<0)break;
    }
    if(fpv_backend_stop_stream(b)<0){failure(s,"stop color capture");return -1;}
    return 0;
}
static void configure_locked(struct fpv_service *s,const struct fpv_scan_config *c)
{
    if(fpv_spectrum_reset(s->spectrum,c)<0)fpv_spectrum_error(s->spectrum,errno);
    s->spectrum_ms=0;
    s->config=*c;s->completed=0;s->total=fpv_scan_points(c);s->rounds=0;s->capture_errors=0;
    s->rf_tunes=0;s->ddc_tunes=0;s->captured_frames=0;s->lock_ready=0;s->signal_present=0;
    s->scan_snapshots=0;s->scan_snapshot_ms=0;
    s->lock_perf=(struct fpv_lock_perf){0};
    s->gain_target_db=c->gain_db;s->gain_updates=0;s->gain_pending=0;
    memset(&s->current,0,sizeof(s->current));s->error[0]=0;
    clear_locked(s);s->stopping=0;s->running=1;strcpy(s->phase,"starting");
}
static void *worker(void *arg)
{
    struct fpv_service *s=arg;
    pthread_mutex_lock(&s->mutex);
    while(!s->quitting) {
        while(!s->running&&!s->quitting)pthread_cond_wait(&s->condition,&s->mutex);
        if(s->quitting)break;
        struct fpv_scan_config cfg=s->config;
        pthread_mutex_unlock(&s->mutex);
        int ret;
        do {
            ret=cfg.mode==FPV_SCAN_MODE_LOCK?lock_pass(s,&cfg):scan_pass(s,&cfg);
            pthread_mutex_lock(&s->mutex);if(!ret&&!s->stopping&&!s->reconfigure&&cfg.mode==FPV_SCAN_MODE_SCAN&&s->completed==s->total)s->rounds++;pthread_mutex_unlock(&s->mutex);
        } while(!ret&&cfg.repeat&&!stopped(s));
        if(ret)fpv_backend_close(&s->backend);
        pthread_mutex_lock(&s->mutex);
        if(s->reconfigure&&!s->stopping&&!s->quitting) {
            struct fpv_scan_config next=s->pending_config;
            s->reconfigure=0;configure_locked(s,&next);continue;
        }
        s->reconfigure=0;s->lock_ready=0;s->signal_present=0;
        s->gain_pending=0;s->gain_target_db=s->config.gain_db;
        s->running=0;s->stopping=0;snprintf(s->phase,sizeof(s->phase),"%s",ret?"error":"idle");
    }
    pthread_mutex_unlock(&s->mutex);fpv_backend_close(&s->backend);return NULL;
}
int fpv_service_init(struct fpv_service *s,int simulate)
{
    memset(s,0,sizeof(*s));s->spectrum_fd=-1;
    s->spectrum=fpv_spectrum_create();if(!s->spectrum)return ENOMEM;
    if(fpv_feed_init(&s->feed)<0){int e=errno;fpv_spectrum_destroy(s->spectrum);return e;}
    int rc=pthread_mutex_init(&s->mutex,NULL);
    if(rc){fpv_feed_destroy(&s->feed);fpv_spectrum_destroy(s->spectrum);return rc;}
    rc=pthread_cond_init(&s->condition,NULL);
    if(rc){pthread_mutex_destroy(&s->mutex);fpv_feed_destroy(&s->feed);fpv_spectrum_destroy(s->spectrum);return rc;}
    fpv_scan_defaults(&s->config);s->gain_target_db=s->config.gain_db;fpv_backend_init(&s->backend,simulate);strcpy(s->phase,"idle");
    rc=pthread_create(&s->worker,NULL,worker,s);
    if(rc){pthread_cond_destroy(&s->condition);pthread_mutex_destroy(&s->mutex);fpv_feed_destroy(&s->feed);fpv_spectrum_destroy(s->spectrum);}
    return rc;
}
int fpv_service_start(struct fpv_service *s,const struct fpv_scan_config *c)
{
    pthread_mutex_lock(&s->mutex);
    if(s->running) {
        if(s->stopping||s->reconfigure||(c->mode==FPV_SCAN_MODE_SCAN&&s->config.mode==FPV_SCAN_MODE_SCAN)) {
            pthread_mutex_unlock(&s->mutex);return -1;
        }
        s->pending_config=*c;s->reconfigure=1;
        pthread_mutex_unlock(&s->mutex);return 0;
    }
    configure_locked(s,c);
    pthread_cond_signal(&s->condition);pthread_mutex_unlock(&s->mutex);return 0;
}
int fpv_service_set_gain(struct fpv_service *s,unsigned gain)
{
    if(gain>60){errno=EINVAL;return -1;}
    pthread_mutex_lock(&s->mutex);
    if(s->stopping||s->reconfigure||s->quitting) {
        pthread_mutex_unlock(&s->mutex);errno=EBUSY;return -1;
    }
    s->gain_target_db=gain;
    if(s->running)s->gain_pending=1;
    else {s->config.gain_db=gain;s->gain_pending=0;}
    pthread_mutex_unlock(&s->mutex);return 0;
}
void fpv_service_stop(struct fpv_service *s) { pthread_mutex_lock(&s->mutex);if(s->running){s->stopping=1;s->reconfigure=0;}pthread_mutex_unlock(&s->mutex); }
int fpv_service_clear(struct fpv_service *s)
{
    pthread_mutex_lock(&s->mutex);
    if(s->running){pthread_mutex_unlock(&s->mutex);return -1;}
    clear_locked(s);pthread_mutex_unlock(&s->mutex);return 0;
}
void fpv_service_destroy(struct fpv_service *s)
{
    pthread_mutex_lock(&s->mutex);s->quitting=1;pthread_cond_signal(&s->condition);pthread_mutex_unlock(&s->mutex);
    pthread_join(s->worker,NULL);if(s->spectrum_fd>=0)close(s->spectrum_fd);fpv_spectrum_destroy(s->spectrum);clear_locked(s);pthread_cond_destroy(&s->condition);pthread_mutex_destroy(&s->mutex);fpv_feed_destroy(&s->feed);
}
/* Escape all backend text; never interpolate arbitrary strings into JSON. */
static void json_string(FILE *f,const char *v)
{
    fputc('"',f);for(const unsigned char *p=(const unsigned char *)v;*p;p++) {
        if(*p=='"'||*p=='\\'){fputc('\\',f);fputc(*p,f);}
        else if(*p<32)fprintf(f,"\\u%04x",*p);else fputc(*p,f);
    }fputc('"',f);
}
char *fpv_service_status(struct fpv_service *s)
{
    char *out=NULL;size_t size;FILE *f=open_memstream(&out,&size);if(!f)return NULL;
    pthread_mutex_lock(&s->mutex);
    fprintf(f,"{\"simulate\":%s,\"running\":%s,\"stopping\":%s,\"phase\":",s->backend.simulate?"true":"false",s->running?"true":"false",s->stopping?"true":"false");
    json_string(f,s->phase);
    const struct fpv_board *board=fpv_board_current();
    fprintf(f,",\"board\":\"%s\",\"rx_port\":",board->name);
    int port=fpv_board_rx_port(board,s->current.lo_hz);
    if(port<0)fputs("null",f);else fprintf(f,"\"%s_BALANCED\"",port?"B":"A");
    fprintf(f,",\"mode\":\"%s\",\"switching\":%s,\"frequency_locked\":%s,\"signal_present\":%s,\"captured_frames\":%u,\"lock_hz\":%llu",
        s->config.mode==FPV_SCAN_MODE_LOCK?"lock":"scan",s->reconfigure?"true":"false",
        s->running&&s->lock_ready?"true":"false",s->running&&s->signal_present?"true":"false",
        s->captured_frames,(unsigned long long)s->config.lock_hz);
    fprintf(f,",\"gain_pending\":%s,\"gain_target_db\":%u,\"gain_updates\":%u",
        s->gain_pending?"true":"false",s->gain_target_db,s->gain_updates);
    fprintf(f,",\"error\":");json_string(f,s->error);
    fprintf(f,",\"completed_points\":%u,\"total_points\":%u,\"rounds\":%u,\"capture_errors\":%u,\"lo_hz\":%llu",s->completed,s->total,s->rounds,s->capture_errors,(unsigned long long)s->current.lo_hz);
    fprintf(f,",\"scan_snapshots\":%u,\"scan_snapshot_ms\":%llu",s->scan_snapshots,(unsigned long long)s->scan_snapshot_ms);
    if(s->config.mode==FPV_SCAN_MODE_LOCK) {
        const struct fpv_lock_perf *p=&s->lock_perf;
        fprintf(f,",\"lock_perf\":{\"attempts\":%u,\"attempt_us\":%llu,\"read_us\":%llu,\"convert_us\":%llu,"
            "\"publish_us\":%llu,\"spectrum_attempts\":%u,\"spectrum_us\":%llu,\"timeouts\":%u,\"bad_packets\":%u,\"no_link\":%u,"
            "\"other_errors\":%u,\"stale\":%u,\"publish_errors\":%u,\"feed_errors\":%u,\"bad_packet_reasons\":{\"unknown\":%u,\"length\":%u,\"magic\":%u,\"tag\":%u,\"shape\":%u,\"footer\":%u,\"userspace\":%u}",
            p->attempts,(unsigned long long)p->attempt_us,(unsigned long long)p->read_us,(unsigned long long)p->convert_us,
            (unsigned long long)p->publish_us,p->spectrum_attempts,(unsigned long long)p->spectrum_us,p->timeouts,p->bad_packets,p->no_link,
            p->other_errors,p->stale,p->publish_errors,p->feed_errors,
            p->driver_bad[0],p->driver_bad[FPV_CAPTURE_PACKET_LENGTH],p->driver_bad[FPV_CAPTURE_PACKET_MAGIC],
            p->driver_bad[FPV_CAPTURE_PACKET_TAG],p->driver_bad[FPV_CAPTURE_PACKET_SHAPE],
            p->driver_bad[FPV_CAPTURE_PACKET_FOOTER],p->user_bad);
        /* Flags describe FPGA packetization; several may be set on one frame.
         * An invalid trailer says nothing about the hardware root cause. */
        fprintf(f,",\"footer_errors\":{\"invalid_trailer\":%u,\"unavailable\":%u,"
            "\"backpressure\":%u,\"arm_timeout\":%u,\"frame_timeout\":%u,\"lock_lost\":%u,"
            "\"reserved_0x10\":%u,\"raster_sequence\":%u,\"rejected\":%u,\"reserved_0x80\":%u}}",
            p->footer_invalid,p->footer_unavailable,p->footer_bits[0],p->footer_bits[1],
            p->footer_bits[2],p->footer_bits[3],p->footer_bits[4],p->footer_bits[5],
            p->footer_bits[6],p->footer_bits[7]);
    }
    fprintf(f,",\"rf_tunes\":%u,\"ddc_tunes\":%u,\"window_phase\":%u,\"window_phases\":%u,\"center_span_hz\":%u,\"channels\":[",
        s->rf_tunes,s->ddc_tunes,s->current.phase+!!s->current.count,s->current.phases,FPV_SCAN_CENTER_SPAN_HZ);
    for(unsigned ch=0;ch<s->current.count;ch++)
        fprintf(f,"%s{\"channel\":%u,\"target_hz\":%llu,\"frequency_hz\":%llu,\"offset_hz\":%lld}",ch?",":"",ch,
            (unsigned long long)s->current.target_hz[ch],(unsigned long long)s->current.actual_hz[ch],
            (long long)s->current.actual_hz[ch]-(long long)s->current.lo_hz);
    fprintf(f,"],\"config\":{\"mode\":\"%s\",\"frequency_mhz\":%.6f,\"bands\":[",
        s->config.mode==FPV_SCAN_MODE_LOCK?"lock":"scan",s->config.lock_hz/1e6);
    for(unsigned b=0;b<s->config.band_count;b++)fprintf(f,"%s[%llu,%llu]",b?",":"",(unsigned long long)s->config.bands[b].start_hz,(unsigned long long)s->config.bands[b].end_hz);
    fprintf(f,"],\"step_mhz\":%.6f,\"dwell_ms\":%u,\"settle_ms\":%u,\"gain_db\":%u,\"repeat\":%u},\"tracks\":[",s->config.step_hz/1e6,s->config.dwell_ms,s->config.settle_ms,s->config.gain_db,s->config.repeat);
    unsigned count=0;uint64_t now=now_ms();
    for(unsigned i=0;i<FPV_SCAN_TRACKS;i++) {
        const struct fpv_track *t=&s->tracks[i];if(!t->id||(!t->frame&&!t->active))continue;
        fprintf(f,"%s{\"id\":%u,\"revision\":%u,\"frequency_hz\":%llu,\"target_hz\":%llu,\"lo_hz\":%llu,\"channel\":%u,\"standard\":\"%s\",\"epoch\":%u,\"sync_quality\":%u,\"age_ms\":%llu,\"active\":%s,\"has_image\":%s,\"width\":%u,\"height\":%u,\"pixel_format\":\"%s\"}",count++?",":"",t->id,t->revision,(unsigned long long)t->frequency_hz,(unsigned long long)t->target_hz,(unsigned long long)t->lo_hz,t->channel,t->standard?"NTSC":"PAL",t->epoch,t->quality,(unsigned long long)(now-(t->frame?t->captured_ms:t->observed_ms)),
            s->running&&!s->stopping&&!s->reconfigure&&!s->error[0]&&t->active?"true":"false",t->frame?"true":"false",t->frame?720:0,t->height,
            t->frame&&t->frame->meta.format==FPV_FEED_FORMAT_UYVY422?"UYVY422":"BMP");
    }
    fputs("]}",f);pthread_mutex_unlock(&s->mutex);fclose(f);return out;
}
unsigned char *fpv_service_image(struct fpv_service *s,unsigned id,size_t *size)
{
    struct fpv_feed_frame *frame=NULL;
    pthread_mutex_lock(&s->mutex);
    for(unsigned i=0;i<FPV_SCAN_TRACKS;i++)if(s->tracks[i].frame&&s->tracks[i].id==id) {
        frame=s->tracks[i].frame;fpv_feed_retain(&s->feed,frame);break;
    }
    pthread_mutex_unlock(&s->mutex);
    if(!frame)return NULL;
    unsigned char *p=NULL;
    if(frame->meta.format==FPV_FEED_FORMAT_BMP) {
        p=malloc(frame->size);if(p){memcpy(p,frame->data,frame->size);*size=frame->size;}
    } else p=fpv_scan_bmp_uyvy422(frame->data,frame->meta.width,frame->meta.height,size);
    fpv_feed_release(&s->feed,frame);return p;
}
