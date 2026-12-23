// Captures whatever Windows is playing and streams it to the iPhone over UDP.
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <qos2.h>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <string>
#include "../core/protocol.h"

struct Options { bool lowPeriod = true, qos = true, redundancy = true; };

static SOCKET g_sock;
static std::mutex g_peerLock;
static sockaddr_in g_peer{};
static std::atomic<ULONGLONG> g_lastPing{0};
static std::atomic<bool> g_quit{false};

template <class T> static void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

static void mmcss() { DWORD task = 0; AvSetMmThreadCharacteristicsW(L"Pro Audio", &task); }

// Answers pings and remembers where the phone is.
static void answerPings(bool useQos) {
    HANDLE qos = nullptr; QOS_VERSION ver{1, 0}; QOS_FLOWID flow = 0;
    if (useQos && !QOSCreateHandle(&ver, &qos)) qos = nullptr;
    uint8_t buf[256];
    while (!g_quit) {
        sockaddr_in from{}; int flen = sizeof from;
        int len = recvfrom(g_sock, (char*)buf, sizeof buf, 0, (sockaddr*)&from, &flen);
        if (len < (int)sizeof(ps_ping) || !ps_valid(buf, len) || buf[2] != PS_PING) continue;
        bool changed;
        {
            std::lock_guard<std::mutex> hold(g_peerLock);
            changed = from.sin_addr.s_addr != g_peer.sin_addr.s_addr || from.sin_port != g_peer.sin_port;
            // One phone at a time: ignore others while the current one is alive.
            if (changed && GetTickCount64() - g_lastPing < 2000) continue;
            g_peer = from;
        }
        g_lastPing = GetTickCount64();
        if (changed) {
            char ip[64] = {}; inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
            printf("iPhone connected from %s\n", ip);
            if (qos) {
                flow = 0;
                BOOL ok = QOSAddSocketToFlow(qos, g_sock, (sockaddr*)&from, QOSTrafficTypeVoice,
                                             QOS_NON_ADAPTIVE_FLOW, &flow);
                printf("Voice priority: %s\n", ok ? "on" : "not available");
            }
        }
        buf[2] = PS_PONG;
        sendto(g_sock, (char*)buf, sizeof(ps_ping), 0, (sockaddr*)&from, sizeof from);
    }
    if (qos) QOSCloseHandle(qos);
}

// Plays silence with the smallest engine period the driver allows. While it runs,
// Windows services this device that often, and loopback gets audio sooner.
static void silentStream(IMMDevice* dev, bool lowPeriod, std::atomic<bool>* stop) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    mmcss();
    IAudioClient3* client = nullptr; IAudioRenderClient* render = nullptr; WAVEFORMATEX* fmt = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    UINT32 def = 0, fund = 0, minP = 0, maxP = 0, size = 0;
    HRESULT hr = dev->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, (void**)&client);
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&fmt);
    if (SUCCEEDED(hr)) hr = client->GetSharedModeEnginePeriod(fmt, &def, &fund, &minP, &maxP);
    if (SUCCEEDED(hr)) {
        UINT32 period = lowPeriod ? minP : def;
        hr = client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, fmt, nullptr);
        if (SUCCEEDED(hr))
            printf("Audio engine period: %.1f ms (driver default %.1f ms, minimum %.1f ms)\n",
                   period * 1000.0 / fmt->nSamplesPerSec, def * 1000.0 / fmt->nSamplesPerSec,
                   minP * 1000.0 / fmt->nSamplesPerSec);
    }
    if (SUCCEEDED(hr)) hr = client->SetEventHandle(ev);
    if (SUCCEEDED(hr)) hr = client->GetBufferSize(&size);
    if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioRenderClient), (void**)&render);
    if (SUCCEEDED(hr)) hr = client->Start();
    if (FAILED(hr)) printf("Short period not available (0x%08lx). Continuing without it.\n", (unsigned long)hr);
    while (SUCCEEDED(hr) && !*stop) {
        WaitForSingleObject(ev, 100);
        UINT32 padding = 0; BYTE* data = nullptr;
        if (FAILED(client->GetCurrentPadding(&padding))) break;
        UINT32 room = size - padding;
        if (room && SUCCEEDED(render->GetBuffer(room, &data)))
            render->ReleaseBuffer(room, AUDCLNT_BUFFERFLAGS_SILENT);
    }
    if (client) client->Stop();
    release(render); release(client);
    if (fmt) CoTaskMemFree(fmt);
    CloseHandle(ev);
    CoUninitialize();
}

static std::wstring deviceId(IMMDeviceEnumerator* en) {
    IMMDevice* d = nullptr; LPWSTR id = nullptr; std::wstring out;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d)) && SUCCEEDED(d->GetId(&id))) out = id;
    if (id) CoTaskMemFree(id);
    release(d);
    return out;
}

// Runs until the output device changes or fails.
static void capture(IMMDeviceEnumerator* en, const Options& opt) {
    IMMDevice* dev = nullptr; IAudioClient* client = nullptr; IAudioCaptureClient* cap = nullptr;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) {
        printf("No audio output device. Plug in the headset.\n"); Sleep(1000); return;
    }
    std::wstring id = deviceId(en);
    std::atomic<bool> stop{false};
    std::thread silence(silentStream, dev, opt.lowPeriod, &stop);
    Sleep(100);

    WAVEFORMATEX fmt{};
    fmt.wFormatTag = 3;                 // IEEE float
    fmt.nChannels = 2; fmt.nSamplesPerSec = PS_RATE; fmt.wBitsPerSample = 32;
    fmt.nBlockAlign = 8; fmt.nAvgBytesPerSec = PS_RATE * 8;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
    if (SUCCEEDED(hr))
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                1000000 /* 100 ms of slack */, 0, &fmt, nullptr);
    if (SUCCEEDED(hr)) hr = client->SetEventHandle(ev);
    if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioCaptureClient), (void**)&cap);
    if (SUCCEEDED(hr)) hr = client->Start();

    ps_packetizer pk;
    ps_packetizer_init(&pk, (uint32_t)GetTickCount64(), opt.redundancy);
    uint8_t packet[PS_MAX_PACKET];
    ULONGLONG checked = GetTickCount64();
    UINT32 biggest = 0;
    unsigned glitches = 0, packets = 0;
    while (SUCCEEDED(hr) && !g_quit) {
        WaitForSingleObject(ev, 20);
        UINT32 next = 0;
        while (SUCCEEDED(hr = cap->GetNextPacketSize(&next)) && next) {
            BYTE* data = nullptr; UINT32 frames = 0; DWORD flags = 0;
            if (FAILED(hr = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
            if (frames > biggest) {
                biggest = frames;
                printf("Capture block: %.1f ms\n", frames * 1000.0 / PS_RATE);
            }
            // Windows flags a gap in what it handed us: a crackle that starts on the PC.
            if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && packets++ > 0)
                printf("PC capture glitch #%u\n", ++glitches);
            const float* in = (const float*)data;
            sockaddr_in peer;
            { std::lock_guard<std::mutex> hold(g_peerLock); peer = g_peer; }
            bool live = GetTickCount64() - g_lastPing < 3000;
            for (UINT32 i = 0; i < frames; i++) {
                int16_t s[2] = {0, 0};
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT))
                    for (int c = 0; c < 2; c++)
                        s[c] = (int16_t)(std::max(-1.0f, std::min(1.0f, in[i * 2 + c])) * 32767.0f);
                int len = ps_packetizer_push(&pk, s[0], s[1], packet);
                if (len && live) sendto(g_sock, (char*)packet, len, 0, (sockaddr*)&peer, sizeof peer);
            }
            cap->ReleaseBuffer(frames);
        }
        if (GetTickCount64() - checked > 1000) {
            checked = GetTickCount64();
            if (deviceId(en) != id) break;   // default output changed
        }
    }
    if (FAILED(hr)) { printf("Capture stopped (0x%08lx). Retrying.\n", (unsigned long)hr); Sleep(1000); }
    stop = true;
    silence.join();
    if (client) client->Stop();
    release(cap); release(client); release(dev);
    CloseHandle(ev);
}

static void printAddresses() {
    char name[256] = {};
    gethostname(name, sizeof name);
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, nullptr, &hints, &res)) return;
    printf("Type one of these into the iPhone app (usually the one starting 192.168):\n");
    for (addrinfo* a = res; a; a = a->ai_next) {
        char ip[64] = {};
        inet_ntop(AF_INET, &((sockaddr_in*)a->ai_addr)->sin_addr, ip, sizeof ip);
        printf("    %s\n", ip);
    }
    freeaddrinfo(res);
}

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--no-low-period")) opt.lowPeriod = false;
        else if (!strcmp(argv[i], "--no-qos")) opt.qos = false;
        else if (!strcmp(argv[i], "--no-redundancy")) opt.redundancy = false;
        else { printf("Options: --no-low-period --no-qos --no-redundancy\n"); return 1; }
    }
    setvbuf(stdout, nullptr, _IONBF, 0);
    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in me{}; me.sin_family = AF_INET; me.sin_port = htons(PS_PORT);
    if (bind(g_sock, (sockaddr*)&me, sizeof me)) {
        printf("Port %d is busy. Is the sender already running?\n", PS_PORT); Sleep(5000); return 1;
    }
    // An unreachable phone must not turn into receive errors on Windows.
    BOOL off = FALSE; DWORD bytes = 0;
    WSAIoctl(g_sock, _WSAIOW(IOC_VENDOR, 12), &off, sizeof off, nullptr, 0, &bytes, nullptr, nullptr);
    DWORD timeout = 200;
    setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof timeout);

    printf("PhoneSpeaker sender\n");
    printAddresses();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    mmcss();
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), (void**)&en))) return 1;
    std::thread listener(answerPings, opt.qos);
    listener.detach();
    for (;;) capture(en, opt);
}
