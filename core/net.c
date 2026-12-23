#include "net.h"
#include "protocol.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

struct ps_net {
    ps_receiver *rx;
    struct sockaddr_in pc;
    int sock, keepalive_ms;
    pthread_t thread;
    atomic_int stop, rtt_us;
};

static uint64_t now_us(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + t.tv_nsec / 1000;
}

static void *run(void *arg) {
    ps_net *n = (ps_net *)arg;
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    uint8_t buf[2048];
    uint64_t next = 0, last_pong = 0;
    while (!atomic_load(&n->stop)) {
        uint64_t t = now_us();
        if (t >= next) {
            ps_ping p; p.h = ps_make_header(PS_PING); p.time_us = t;
            sendto(n->sock, &p, sizeof p, 0, (struct sockaddr *)&n->pc, sizeof n->pc);
            next = t + (uint64_t)n->keepalive_ms * 1000;
        }
        struct sockaddr_in from; socklen_t flen = sizeof from;
        int len = (int)recvfrom(n->sock, buf, sizeof buf, 0, (struct sockaddr *)&from, &flen);
        if (len <= 0 || from.sin_addr.s_addr != n->pc.sin_addr.s_addr || !ps_valid(buf, len)) {
            if (last_pong && now_us() - last_pong > 3000000) atomic_store(&n->rtt_us, -1);
            continue;
        }
        if (buf[2] == PS_PONG && len >= (int)sizeof(ps_ping)) {
            ps_ping p; memcpy(&p, buf, sizeof p);
            last_pong = now_us();
            atomic_store(&n->rtt_us, (int)(last_pong - p.time_us));
        } else {
            ps_receiver_packet(n->rx, buf, len);
        }
    }
    return NULL;
}

ps_net *ps_net_start(ps_receiver *r, const char *pc_ip, int keepalive_ms) {
    ps_net *n = (ps_net *)calloc(1, sizeof *n);
    if (!n) return NULL;
    n->rx = r; n->keepalive_ms = keepalive_ms > 0 ? keepalive_ms : 500;
    atomic_store(&n->rtt_us, -1);
    n->pc.sin_family = AF_INET; n->pc.sin_port = htons(PS_PORT);
    if (inet_pton(AF_INET, pc_ip, &n->pc.sin_addr) != 1) { free(n); return NULL; }
    n->sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (n->sock < 0) { free(n); return NULL; }
    int size = 1 << 18;
    setsockopt(n->sock, SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    struct timeval tv = {0, 5000};
    setsockopt(n->sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#ifdef SO_NET_SERVICE_TYPE
    int voice = NET_SERVICE_TYPE_VO;
    setsockopt(n->sock, SOL_SOCKET, SO_NET_SERVICE_TYPE, &voice, sizeof voice);
#endif
    if (pthread_create(&n->thread, NULL, run, n) != 0) { close(n->sock); free(n); return NULL; }
    return n;
}

void ps_net_stop(ps_net *n) {
    if (!n) return;
    atomic_store(&n->stop, 1);
    pthread_join(n->thread, NULL);
    close(n->sock);
    free(n);
}

float ps_net_rtt_ms(ps_net *n) {
    int us = n ? atomic_load(&n->rtt_us) : -1;
    return us < 0 ? -1.0f : us / 1000.0f;
}
