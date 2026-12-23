/* Simulated network: capture bursts, jitter, loss, spikes and clock drift. */
#include "../core/protocol.h"
#include "../core/receiver.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

typedef struct { double at; int len; uint8_t d[PS_MAX_PACKET]; } pkt;

static double rnd(void) { return rand() / (RAND_MAX + 1.0); }

static ps_stats run(const char *name, double seconds, double block_ms, double jitter_ms,
                    double loss, double spike_every, double spike_ms, double drift_ppm, int red, double floor_ms) {
    static pkt q[4096]; int head = 0, tail = 0;
    ps_receiver *r = ps_receiver_new();
    ps_receiver_set_floor(r, (float)floor_ms);
    head = tail = 0;
    ps_packetizer z; ps_packetizer_init(&z, 7, red);
    double send_t = block_ms / 1000, out_t = 0, last_at = 0, max_step = 0, prev = 0;
    uint64_t sample = 0; int block = (int)(block_ms * 48 + .5);
    double pc_rate = 48000 * (1 + drift_ppm / 1e6);
    ps_stats st = {0}, warm = {0}; int warmed = 0;
    float L[256], R[256];
    while (out_t < seconds) {
        while (send_t <= out_t) {
            for (int i = 0; i < block; i++, sample++) {
                int16_t v = (int16_t)(12000 * sin(2 * M_PI * 440 * sample / 48000.0));
                uint8_t buf[PS_MAX_PACKET];
                int len = ps_packetizer_push(&z, v, v, buf);
                if (!len || rnd() < loss) continue;
                double at = send_t + (2 + rnd() * jitter_ms) / 1000;
                if (spike_every > 0 && fmod(send_t, spike_every) < spike_ms / 1000)
                    at = send_t - fmod(send_t, spike_every) + spike_ms / 1000;
                if (at < last_at) at = last_at;     /* Wi-Fi keeps order */
                last_at = at;
                q[tail].at = at; q[tail].len = len; memcpy(q[tail].d, buf, len);
                tail = (tail + 1) % 4096;
            }
            send_t += block / pc_rate;
        }
        while (head != tail && q[head].at <= out_t) {
            ps_receiver_packet(r, q[head].d, q[head].len); head = (head + 1) % 4096;
        }
        ps_receiver_render(r, L, R, 256);
        for (int i = 0; i < 256; i++) {
            assert(isfinite(L[i]) && fabsf(L[i]) <= 1.0f);
            if (out_t > 10 && fabs(L[i] - prev) > max_step) max_step = fabs(L[i] - prev);
            prev = L[i];
        }
        out_t += 256.0 / 48000;
        if (!warmed && out_t > 10) { ps_receiver_stats(r, &warm); warmed = 1; }
    }
    ps_receiver_stats(r, &st);
    st.underruns -= warm.underruns; st.concealed_frames -= warm.concealed_frames; st.skips -= warm.skips;
    printf("%-26s margin %5.1f ms  headroom %5.1f ms  rate %6.0f ppm  underruns %4u  concealed %6.1f ms"
           "  recovered %6u  skips %3u  maxstep %.3f\n", name, st.margin_ms, st.headroom_ms,
           st.rate_ppm, st.underruns, st.concealed_frames / 48.0, st.recovered_frames, st.skips, max_step);
    ps_receiver_free(r);
    return st;
}

int main(void) {
    srand(1);
    ps_stats a = run("clean, 10ms capture", 120, 10, 0.5, 0, 0, 0, 0, 1, 3);
    ps_stats b = run("clean, 3ms capture", 120, 3, 0.5, 0, 0, 0, 0, 1, 3);
    ps_stats c = run("jitter 8ms", 120, 10, 8, 0, 0, 0, 0, 1, 3);
    ps_stats d = run("1% loss, redundancy", 120, 10, 2, 0.01, 0, 0, 0, 1, 3);
    ps_stats e = run("1% loss, no redundancy", 120, 10, 2, 0.01, 0, 0, 0, 0, 3);
    ps_stats f = run("80ms spike every 7s", 120, 10, 2, 0, 7, 80, 0, 1, 3);
    ps_stats g = run("drift +100ppm", 300, 10, 1, 0, 0, 0, 100, 1, 3);
    ps_stats h = run("drift -100ppm", 300, 10, 1, 0, 0, 0, -100, 1, 3);
    assert(a.underruns == 0 && a.concealed_frames == 0);
    assert(b.underruns == 0 && b.headroom_ms < 8);
    assert(c.underruns < 20);
    assert(d.concealed_frames * 2 < e.concealed_frames);
    assert(f.margin_ms < 10);       /* long stalls must not inflate latency */
    assert(g.underruns == 0 && g.skips == 0 && h.underruns < 3);
    /* Uneven Wi-Fi: a short 18 ms hiccup every 3 s. A higher floor must ride it out. */
    ps_stats thin = run("hiccups, lowest floor", 120, 10, 2, 0, 3, 18, 0, 1, 3);
    ps_stats mid = run("hiccups, balanced", 120, 10, 2, 0, 3, 18, 0, 1, 8);
    ps_stats safe = run("hiccups, safe", 120, 10, 2, 0, 3, 18, 0, 1, 20);
    assert(mid.concealed_frames <= thin.concealed_frames + 480 && safe.concealed_frames == 0);
    puts("all simulations passed");
    return 0;
}
