/* Wire protocol, shared by the PC sender and the iPhone receiver. All fields little-endian. */
#ifndef PS_PROTOCOL_H
#define PS_PROTOCOL_H
#include <stdint.h>
#include <string.h>

#define PS_PORT 47800
#define PS_RATE 48000
#define PS_CHUNK 120              /* 2.5 ms of stereo audio per packet */
#ifndef PS_RED_DELAY
#define PS_RED_DELAY 2            /* redundant copy trails by this many 2.5 ms chunks */
#endif
#define PS_MAX_PACKET 1400

enum { PS_PING = 1, PS_PONG = 2, PS_AUDIO = 3 };

#pragma pack(push, 1)
typedef struct { uint8_t magic[2]; uint8_t type; uint8_t version; } ps_header;
typedef struct { ps_header h; uint64_t time_us; } ps_ping;   /* also used for pong */
typedef struct {
    ps_header h;
    uint32_t session;             /* changes when the sender restarts capture */
    uint64_t pos;                 /* stream position of the first new frame */
    uint64_t red_pos;             /* stream position of the first redundant frame */
    uint16_t frames, red_frames;  /* followed by frames*4 then red_frames*4 bytes of s16 stereo */
} ps_audio;
#pragma pack(pop)

static inline ps_header ps_make_header(uint8_t type) {
    ps_header h; h.magic[0] = 'P'; h.magic[1] = 'S'; h.type = type; h.version = 1; return h;
}
static inline int ps_valid(const void *p, int len) {
    const uint8_t *b = (const uint8_t *)p;
    return len >= (int)sizeof(ps_header) && b[0] == 'P' && b[1] == 'S' && b[3] == 1;
}

/* Turns a stream of frames into packets with time-shifted redundancy. */
typedef struct {
    int16_t hist[PS_RED_DELAY + 1][PS_CHUNK * 2];
    uint32_t session;
    uint64_t chunks;
    int fill;
    int redundancy;
} ps_packetizer;

static inline void ps_packetizer_init(ps_packetizer *z, uint32_t session, int redundancy) {
    memset(z, 0, sizeof *z); z->session = session; z->redundancy = redundancy;
}
/* Feed one stereo frame. Returns the packet size when a packet is ready, else 0. */
static inline int ps_packetizer_push(ps_packetizer *z, int16_t l, int16_t r, uint8_t *out) {
    int slot = (int)(z->chunks % (PS_RED_DELAY + 1));
    z->hist[slot][z->fill * 2] = l; z->hist[slot][z->fill * 2 + 1] = r;
    if (++z->fill < PS_CHUNK) return 0;
    z->fill = 0;
    ps_audio a;
    a.h = ps_make_header(PS_AUDIO); a.session = z->session;
    a.pos = z->chunks * PS_CHUNK; a.frames = PS_CHUNK;
    a.red_pos = 0; a.red_frames = 0;
    int len = (int)sizeof a;
    memcpy(out + len, z->hist[slot], PS_CHUNK * 4); len += PS_CHUNK * 4;
    if (z->redundancy && z->chunks >= PS_RED_DELAY) {
        int old = (int)((z->chunks - PS_RED_DELAY) % (PS_RED_DELAY + 1));
        a.red_pos = (z->chunks - PS_RED_DELAY) * PS_CHUNK; a.red_frames = PS_CHUNK;
        memcpy(out + len, z->hist[old], PS_CHUNK * 4); len += PS_CHUNK * 4;
    }
    memcpy(out, &a, sizeof a);
    z->chunks++;
    return len;
}
#endif
