/*
 * Headroom-controlled jitter buffer.
 *
 * Instead of modelling network jitter, the reader measures "headroom": how many
 * frames were still spare each time the audio callback asked for audio. It aims to
 * keep the lowest recent headroom equal to a small margin. The margin grows after
 * an underrun and shrinks while things are calm. Speed is nudged (max 0.5%) to
 * reach the target, which also absorbs PC/phone clock drift. Gaps are filled by
 * repeating the last pitch period with a fade.
 */
#include "receiver.h"
#include "protocol.h"
#include <stdatomic.h>
#include <stdlib.h>

#define RING 65536u
#define MASK (RING - 1)
#define HIST 2048
#define HMASK (HIST - 1)
#define BUCKETS 8
#define BUCKET_FRAMES 3072           /* 64 ms, so the window is about half a second */

#define MARGIN_START 480.0           /* 10 ms */
#define MARGIN_MIN   144.0           /*  3 ms */
#define MARGIN_DEFAULT_FLOOR 384.0   /*  8 ms: room for the redundant copy to arrive */
#define MARGIN_MAX   2880.0          /* 60 ms */
#define SKIP_EXCESS  960.0           /* more than 20 ms of extra latency: jump */
#define FADE 96                      /* 2 ms crossfade */

struct ps_receiver {
    int16_t pcm[RING][2];
    _Atomic uint64_t tag[RING];      /* generation<<48 | (pos+1) */
    _Atomic uint64_t end;            /* highest stream position written, exclusive */
    _Atomic uint32_t gen;
    uint32_t session;                /* writer only */
    int have_session;

    /* reader only */
    uint32_t rgen;
    int started;
    uint64_t ipos;
    double frac, rate, margin, floor;
    double bucket[BUCKETS];
    int bucket_i, bucket_fill, buckets_valid;
    float hist[HIST][2];
    unsigned hw;
    float loop[720][2];              /* last pitch period, replayed across gaps */
    int gap_len, gap_period, fade_left, starving, in_gap;

    _Atomic uint32_t underruns, concealed, recovered, skips;
    _Atomic uint64_t packets;
    _Atomic int s_margin, s_head, s_rate;
};

ps_receiver *ps_receiver_new(void) {
    ps_receiver *r = (ps_receiver *)calloc(1, sizeof *r);
    if (r) { r->margin = MARGIN_START; r->floor = MARGIN_DEFAULT_FLOOR; r->rate = 1.0; }
    return r;
}
void ps_receiver_free(ps_receiver *r) { free(r); }

void ps_receiver_set_floor(ps_receiver *r, float ms) {
    double f = ms * (PS_RATE / 1000.0);
    r->floor = f < MARGIN_MIN ? MARGIN_MIN : f > MARGIN_MAX ? MARGIN_MAX : f;
    if (r->margin < r->floor) r->margin = r->floor;
}

static uint64_t make_tag(uint32_t gen, uint64_t pos) {
    return ((uint64_t)(gen & 0xffff) << 48) | (pos + 1);
}

static void write_frames(ps_receiver *r, uint32_t gen, uint64_t pos, const uint8_t *src,
                         int n, int redundant) {
    for (int i = 0; i < n; i++, pos++) {
        uint64_t end = atomic_load_explicit(&r->end, memory_order_relaxed);
        if (end > pos + RING / 2) continue;                    /* far too late */
        uint64_t t = make_tag(gen, pos);
        unsigned s = (unsigned)(pos & MASK);
        if (atomic_load_explicit(&r->tag[s], memory_order_relaxed) == t) continue;
        memcpy(r->pcm[s], src + i * 4, 4);
        atomic_store_explicit(&r->tag[s], t, memory_order_release);
        if (redundant) atomic_fetch_add_explicit(&r->recovered, 1, memory_order_relaxed);
        if (pos + 1 > end) atomic_store_explicit(&r->end, pos + 1, memory_order_release);
    }
}

void ps_receiver_packet(ps_receiver *r, const uint8_t *data, int len) {
    ps_audio a;
    if (!ps_valid(data, len) || len < (int)sizeof a) return;
    memcpy(&a, data, sizeof a);
    if (a.h.type != PS_AUDIO || a.frames > 480 || a.red_frames > 480) return;
    if (len < (int)sizeof a + (a.frames + a.red_frames) * 4) return;
    if (!r->have_session || a.session != r->session) {
        r->have_session = 1; r->session = a.session;
        atomic_store_explicit(&r->end, 0, memory_order_release);
        atomic_fetch_add_explicit(&r->gen, 1, memory_order_release);
    }
    uint32_t gen = atomic_load_explicit(&r->gen, memory_order_relaxed);
    atomic_fetch_add_explicit(&r->packets, 1, memory_order_relaxed);
    /* New audio first, so a redundant copy only counts when it really fills a hole. */
    write_frames(r, gen, a.pos, data + sizeof a, a.frames, 0);
    if (a.red_frames)
        write_frames(r, gen, a.red_pos, data + sizeof a + a.frames * 4, a.red_frames, 1);
}

static int fetch(ps_receiver *r, uint64_t pos, float *l, float *rr) {
    unsigned s = (unsigned)(pos & MASK);
    if (atomic_load_explicit(&r->tag[s], memory_order_acquire) != make_tag(r->rgen, pos)) return 0;
    *l = r->pcm[s][0] / 32768.0f; *rr = r->pcm[s][1] / 32768.0f;
    return 1;
}

/* Lag (in frames) at which the recent output best repeats itself. */
static int find_period(const ps_receiver *r) {
    int best = 240; double best_score = 0;
    for (int lag = 96; lag <= 720; lag += 2) {
        double xy = 0, yy = 1e-9;
        for (int i = 1; i <= 512; i += 2) {
            float x = r->hist[(r->hw - i) & HMASK][0];
            float y = r->hist[(r->hw - i - lag) & HMASK][0];
            xy += (double)x * y; yy += (double)y * y;
        }
        double score = xy > 0 ? xy * xy / yy : 0;
        if (score > best_score) { best_score = score; best = lag; }
    }
    return best;
}

static void gap_begin(ps_receiver *r) {
    r->gap_period = find_period(r); r->gap_len = 0;
    for (int i = 0; i < r->gap_period; i++) {
        unsigned h = (r->hw - r->gap_period + i) & HMASK;
        r->loop[i][0] = r->hist[h][0]; r->loop[i][1] = r->hist[h][1];
    }
}
static void gap_sample(ps_receiver *r, float *l, float *rr) {
    int i = r->gap_len % r->gap_period;
    float g = 1.0f - r->gap_len / 1920.0f;           /* silent after 40 ms */
    if (g < 0) g = 0;
    *l = r->loop[i][0] * g; *rr = r->loop[i][1] * g;
    r->gap_len++;
}
static void conceal(ps_receiver *r, int *in_gap, float *l, float *rr) {
    if (!*in_gap) { gap_begin(r); *in_gap = 1; }
    gap_sample(r, l, rr);
    r->fade_left = FADE;
    atomic_fetch_add_explicit(&r->concealed, 1, memory_order_relaxed);
}

static void clear_window(ps_receiver *r) {
    r->bucket_i = r->bucket_fill = r->buckets_valid = 0;
    r->bucket[0] = 1e12;
}

/* Track headroom and steer the playback rate. Called once per audio callback. */
static void control(ps_receiver *r, double head, int n, uint64_t end) {
    if (head < r->bucket[r->bucket_i]) r->bucket[r->bucket_i] = head;
    r->bucket_fill += n;
    double low = 1e12;
    int count = r->buckets_valid + 1;
    for (int i = 0; i < count; i++) if (r->bucket[i] < low) low = r->bucket[i];

    r->margin -= n * (4.8 / PS_RATE);                /* shrink 0.1 ms per calm second */
    if (r->margin < r->floor) r->margin = r->floor;

    double err = low - r->margin;
    if (r->buckets_valid == BUCKETS - 1 && err > SKIP_EXCESS) {
        uint64_t jump = (uint64_t)(err);
        if (r->ipos + jump < end) {
            gap_begin(r); r->in_gap = 1;
            r->ipos += jump; r->fade_left = FADE; clear_window(r);
            atomic_fetch_add_explicit(&r->skips, 1, memory_order_relaxed);
            return;
        }
    }
    double adj = err / (3.0 * PS_RATE);
    if (r->buckets_valid < 2 && adj > 0) adj = 0;    /* not enough history to speed up */
    if (adj > 0.005) adj = 0.005;
    if (adj < -0.005) adj = -0.005;
    r->rate = 1.0 + adj;

    atomic_store_explicit(&r->s_head, (int)low, memory_order_relaxed);
    atomic_store_explicit(&r->s_margin, (int)r->margin, memory_order_relaxed);
    atomic_store_explicit(&r->s_rate, (int)(adj * 1e6), memory_order_relaxed);

    if (r->bucket_fill >= BUCKET_FRAMES) {
        r->bucket_fill = 0;
        r->bucket_i = (r->bucket_i + 1) % BUCKETS;
        r->bucket[r->bucket_i] = 1e12;
        if (r->buckets_valid < BUCKETS - 1) r->buckets_valid++;
    }
}

static float hermite(float a, float b, float c, float d, float t) {
    float c1 = 0.5f * (c - a), c2 = a - 2.5f * b + 2 * c - 0.5f * d;
    float c3 = 0.5f * (d - a) + 1.5f * (b - c);
    return ((c3 * t + c2) * t + c1) * t + b;
}

void ps_receiver_render(ps_receiver *r, float *left, float *right, int n) {
    uint32_t gen = atomic_load_explicit(&r->gen, memory_order_acquire);
    uint64_t end = atomic_load_explicit(&r->end, memory_order_acquire);
    if (gen != r->rgen) { r->rgen = gen; r->started = 0; }
    if (!r->started) {
        if (end < (uint64_t)r->margin + n + 4) {
            memset(left, 0, n * sizeof *left); memset(right, 0, n * sizeof *right);
            return;
        }
        r->ipos = end - (uint64_t)r->margin - n - 2;
        r->frac = 0; r->rate = 1.0; r->started = 1; r->starving = 0;
        gap_begin(r); r->in_gap = 1; r->fade_left = FADE;
        clear_window(r);
    }
    double head = (double)((int64_t)end - (int64_t)r->ipos) - r->frac - n * r->rate - 2;
    if (head < -(double)PS_RATE / 5) {               /* stream stalled for 200 ms: resync */
        r->started = 0;
        memset(left, 0, n * sizeof *left); memset(right, 0, n * sizeof *right);
        return;
    }
    control(r, head, n, end);

    int starved = 0;
    for (int i = 0; i < n; i++) {
        float l = 0, rr = 0;
        if (r->ipos + 2 >= end) {                    /* nothing newer: hold position */
            starved++;
            conceal(r, &r->in_gap, &l, &rr);
        } else {
            float p[4][2];
            int ok = fetch(r, r->ipos, &p[1][0], &p[1][1]);
            if (ok) {
                if (r->ipos == 0 || !fetch(r, r->ipos - 1, &p[0][0], &p[0][1])) {
                    p[0][0] = p[1][0]; p[0][1] = p[1][1];
                }
                if (!fetch(r, r->ipos + 1, &p[2][0], &p[2][1])) { p[2][0] = p[1][0]; p[2][1] = p[1][1]; }
                if (!fetch(r, r->ipos + 2, &p[3][0], &p[3][1])) { p[3][0] = p[2][0]; p[3][1] = p[2][1]; }
                l = hermite(p[0][0], p[1][0], p[2][0], p[3][0], (float)r->frac);
                rr = hermite(p[0][1], p[1][1], p[2][1], p[3][1], (float)r->frac);
                if (r->in_gap) {                     /* crossfade out of a gap or jump */
                    float ol, orr, w = 1.0f - (float)r->fade_left / FADE;
                    gap_sample(r, &ol, &orr);
                    l = ol + (l - ol) * w; rr = orr + (rr - orr) * w;
                    if (--r->fade_left <= 0) r->in_gap = 0;
                }
            } else {
                conceal(r, &r->in_gap, &l, &rr);     /* lost packet: keep time moving */
            }
            r->frac += r->rate;
            while (r->frac >= 1.0) { r->frac -= 1.0; r->ipos++; }
        }
        left[i] = l; right[i] = rr;
        r->hist[r->hw & HMASK][0] = l; r->hist[r->hw & HMASK][1] = rr; r->hw++;
    }
    if (starved) {
        if (!r->starving) atomic_fetch_add_explicit(&r->underruns, 1, memory_order_relaxed);
        r->starving += starved;                      /* frames spent with nothing to play */
    } else if (r->starving) {
        /* A short dropout is worth buffering against. A long stall is not: covering
           it would add more delay than a game can tolerate. */
        if (r->starving < 1440) {
            r->margin += 240;
            if (r->margin > MARGIN_MAX) r->margin = MARGIN_MAX;
        }
        r->starving = 0;
    }
}

void ps_receiver_stats(ps_receiver *r, ps_stats *o) {
    o->margin_ms = atomic_load(&r->s_margin) / 48.0f;
    o->headroom_ms = atomic_load(&r->s_head) / 48.0f;
    o->rate_ppm = (float)atomic_load(&r->s_rate);
    o->underruns = atomic_load(&r->underruns);
    o->concealed_frames = atomic_load(&r->concealed);
    o->recovered_frames = atomic_load(&r->recovered);
    o->skips = atomic_load(&r->skips);
    o->packets = atomic_load(&r->packets);
}
