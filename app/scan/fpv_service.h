#ifndef FPV_SERVICE_H
#define FPV_SERVICE_H
#include "fpv_backend.h"
#include "fpv_feed.h"
#include "fpv_spectrum.h"
#include <pthread.h>
struct fpv_track {
    unsigned id, revision, channel, standard, height, quality;
    uint64_t frequency_hz, target_hz, lo_hz, captured_ms, observed_ms, attempted_ms;
    uint32_t epoch;
    int active;
    struct fpv_feed_frame *frame;
};
/* Session totals; attempt_us includes read_us and convert_us. */
struct fpv_lock_perf {
    uint64_t attempt_us, read_us, convert_us, publish_us, spectrum_us;
    unsigned attempts, timeouts, bad_packets, no_link, other_errors;
    unsigned stale, publish_errors, feed_errors, spectrum_attempts;
    unsigned driver_bad[FPV_CAPTURE_PACKET_ERROR_COUNT], user_bad;
    unsigned footer_bits[8], footer_invalid, footer_unavailable;
};
struct fpv_service {
    struct fpv_spectrum_store *spectrum;
    int spectrum_fd;
    uint64_t spectrum_ms;
    struct fpv_feed feed;
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_t worker;
    struct fpv_backend backend;
    struct fpv_scan_config config, pending_config;
    struct fpv_scan_hop current;
    struct fpv_track tracks[FPV_SCAN_TRACKS];
    unsigned next_id, completed, total, rounds, capture_errors, rf_tunes, ddc_tunes;
    unsigned captured_frames, gain_target_db, gain_updates;
    struct fpv_lock_perf lock_perf;
    unsigned scan_snapshots;
    uint64_t scan_snapshot_ms;
    int gain_pending;
    int running, stopping, quitting, reconfigure, lock_ready, signal_present;
    char phase[32], error[192];
};
int fpv_service_init(struct fpv_service *s,int simulate);
void fpv_service_destroy(struct fpv_service *s);
/* Starts idle acquisition or queues scan->lock, lock->scan and lock->lock.
 * The worker owns tuning; inspect status.switching before another command. */
int fpv_service_start(struct fpv_service *s,const struct fpv_scan_config *c);
/* Queue a worker-owned gain update, or set the default while idle. */
int fpv_service_set_gain(struct fpv_service *s,unsigned gain);
void fpv_service_stop(struct fpv_service *s);
int fpv_service_clear(struct fpv_service *s);
char *fpv_service_spectrum(struct fpv_service *s);
char *fpv_service_status(struct fpv_service *s);
unsigned char *fpv_service_image(struct fpv_service *s,unsigned id,size_t *size);
#endif
