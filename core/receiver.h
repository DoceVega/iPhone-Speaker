/* Jitter buffer: one network thread writes, one audio thread reads. No locks. */
#ifndef PS_RECEIVER_H
#define PS_RECEIVER_H
#include <stdint.h>

typedef struct ps_receiver ps_receiver;

typedef struct {
    float margin_ms;       /* safety slack currently being aimed for */
    float headroom_ms;     /* lowest slack seen in the last half second */
    float rate_ppm;        /* playback speed correction */
    uint32_t underruns, concealed_frames, recovered_frames, skips;
    uint64_t packets;
} ps_stats;

ps_receiver *ps_receiver_new(void);
void ps_receiver_free(ps_receiver *r);
/* Lowest safety margin the buffer may shrink to. Call before playback starts. */
void ps_receiver_set_floor(ps_receiver *r, float ms);
/* Network thread. */
void ps_receiver_packet(ps_receiver *r, const uint8_t *data, int len);
/* Audio thread: fills n frames of non-interleaved float stereo. */
void ps_receiver_render(ps_receiver *r, float *left, float *right, int n);
void ps_receiver_stats(ps_receiver *r, ps_stats *out);
#endif
