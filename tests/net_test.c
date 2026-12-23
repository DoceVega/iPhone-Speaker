/* Real UDP over localhost: a fake PC answers pings and streams a tone. */
#include "../core/protocol.h"
#include "../core/net.h"
#include <arpa/inet.h>
#include <assert.h>
#include <math.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int main(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in me = {0}, phone; socklen_t plen = sizeof phone;
    me.sin_family = AF_INET; me.sin_port = htons(PS_PORT); me.sin_addr.s_addr = inet_addr("127.0.0.1");
    assert(bind(s, (struct sockaddr *)&me, sizeof me) == 0);
    ps_receiver *r = ps_receiver_new();
    ps_net *n = ps_net_start(r, "127.0.0.1", 10);
    assert(n && !ps_net_start(r, "not an ip", 10));
    uint8_t ping[64];
    int len = (int)recvfrom(s, ping, sizeof ping, 0, (struct sockaddr *)&phone, &plen);
    assert(len == sizeof(ps_ping) && ps_valid(ping, len) && ping[2] == PS_PING);
    ping[2] = PS_PONG;
    sendto(s, ping, len, 0, (struct sockaddr *)&phone, plen);
    ps_packetizer z; ps_packetizer_init(&z, 1, 1);
    uint64_t sample = 0; float L[240], R[240], peak = 0;
    for (int tick = 0; tick < 400; tick++) {            /* 2 s in 5 ms steps */
        for (int i = 0; i < 240; i++, sample++) {
            uint8_t p[PS_MAX_PACKET];
            int16_t v = (int16_t)(12000 * sin(2 * M_PI * 440 * sample / 48000.0));
            int k = ps_packetizer_push(&z, v, v, p);
            if (k) sendto(s, p, k, 0, (struct sockaddr *)&phone, plen);
        }
        struct timespec d = {0, 5000000}; nanosleep(&d, NULL);
        ps_receiver_render(r, L, R, 240);
        for (int i = 0; i < 240; i++) if (fabsf(L[i]) > peak) peak = fabsf(L[i]);
    }
    ps_stats st; ps_receiver_stats(r, &st);
    printf("packets %llu, peak %.3f, rtt %.2f ms\n", (unsigned long long)st.packets, peak, ps_net_rtt_ms(n));
    assert(st.packets > 700 && peak > 0.3f && ps_net_rtt_ms(n) >= 0);
    ps_net_stop(n); ps_receiver_free(r); close(s);
    puts("network test passed");
    return 0;
}
