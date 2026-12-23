/* Simulated-MCU CoreMIDI loopback harness for macOS:
 *  --full-peer-test [bridge_bin] : spawns mpc-mcu-bridge-macos and exercises real CoreMIDI
 *                                  virtual ports (hotplug CC 120, 9-fader PB, LCD/RGB SysEx,
 *                                  non-MCU filtering, and McuLiveCheck state machine).
 *  --live-mpc-check              : exposes "Sim X-Touch" virtual MCU surface to test against
 *                                  a live running mpc-mcu-bridge-macos + real MPC 3.app.
 */
#define _DARWIN_C_SOURCE 1
#define _POSIX_C_SOURCE 200809L

#include "mcu_loopback_check.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CAP_BUF_MAX 16384u

typedef struct {
    pthread_mutex_t lock;
    uint8_t bytes[CAP_BUF_MAX];
    size_t len;
} ByteCapture;

static void cap_init(ByteCapture *c) {
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->lock, NULL);
}

static void cap_clear(ByteCapture *c) {
    pthread_mutex_lock(&c->lock);
    c->len = 0u;
    pthread_mutex_unlock(&c->lock);
}

static size_t cap_snapshot(ByteCapture *c, uint8_t *dst, size_t max_len) {
    pthread_mutex_lock(&c->lock);
    size_t n = c->len < max_len ? c->len : max_len;
    if (n > 0u) {
        memcpy(dst, c->bytes, n);
    }
    pthread_mutex_unlock(&c->lock);
    return n;
}

static void cap_read_proc(const MIDIPacketList *pkt_list, void *read_ref, void *src_ref) {
    (void)src_ref;
    ByteCapture *c = (ByteCapture *)read_ref;
    if (!c || !pkt_list) return;
    pthread_mutex_lock(&c->lock);
    const MIDIPacket *pkt = &pkt_list->packet[0];
    for (UInt32 i = 0u; i < pkt_list->numPackets; i++) {
        size_t n = (size_t)pkt->length;
        if (c->len + n <= CAP_BUF_MAX) {
            memcpy(c->bytes + c->len, pkt->data, n);
            c->len += n;
        }
        pkt = MIDIPacketNext(pkt);
    }
    pthread_mutex_unlock(&c->lock);
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void pump_ms(unsigned ms) {
    uint64_t end = monotonic_ms() + (uint64_t)ms;
    while (monotonic_ms() < end) {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    }
}

static void get_ep_name(MIDIEndpointRef ep, char *out, size_t cap) {
    out[0] = '\0';
    if (!ep) return;
    CFStringRef s = NULL;
    if (MIDIObjectGetStringProperty(ep, kMIDIPropertyName, &s) == noErr && s) {
        CFStringGetCString(s, out, (CFIndex)cap, kCFStringEncodingUTF8);
        CFRelease(s);
    }
}

static MIDIEndpointRef find_endpoint_exact(const char *name, int is_source, MIDIEndpointRef exclude) {
    ItemCount n = is_source ? MIDIGetNumberOfSources() : MIDIGetNumberOfDestinations();
    for (ItemCount i = 0u; i < n; i++) {
        MIDIEndpointRef ep = is_source ? MIDIGetSource(i) : MIDIGetDestination(i);
        if (ep == exclude) continue;
        char ep_name[128];
        get_ep_name(ep, ep_name, sizeof(ep_name));
        if (strcmp(ep_name, name) == 0) {
            return ep;
        }
    }
    return 0;
}

static int send_bytes_to_dest(MIDIPortRef out_port, MIDIEndpointRef dest, const uint8_t *bytes, size_t len) {
    uint8_t raw[1024];
    MIDIPacketList *plist = (MIDIPacketList *)raw;
    MIDIPacket *pkt = MIDIPacketListInit(plist);
    pkt = MIDIPacketListAdd(plist, sizeof(raw), pkt, 0, len, bytes);
    if (!pkt) return 0;
    return MIDISend(out_port, dest, plist) == noErr;
}

static int emit_bytes_from_virt_src(MIDIEndpointRef virt_src, const uint8_t *bytes, size_t len) {
    uint8_t raw[1024];
    MIDIPacketList *plist = (MIDIPacketList *)raw;
    MIDIPacket *pkt = MIDIPacketListInit(plist);
    pkt = MIDIPacketListAdd(plist, sizeof(raw), pkt, 0, len, bytes);
    if (!pkt) return 0;
    return MIDIReceived(virt_src, plist) == noErr;
}

static int buf_contains(const uint8_t *hay, size_t hlen, const uint8_t *needle, size_t nlen) {
    if (nlen == 0u || hlen < nlen) return 0;
    for (size_t i = 0u; i + nlen <= hlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

/* Mock MPC responder driving mpcMcuBridge wire contract for Subtest A2. */
typedef struct {
    MIDIPortRef mpc_out_port;
    MIDIEndpointRef bridge_dest;
    int active;
    int flip;
    int playing;
    int touch0;
    int moved0;
    uint8_t fader0_msb;
    int has_fader0_msb;
    uint16_t vol0;
    uint16_t pan0;
} MockMpcResponder;

static void mock_mpc_send_motor(MockMpcResponder *m, uint8_t strip, uint16_t pos14) {
    uint8_t ccs[6] = {
        0xB1u, strip, (uint8_t)((pos14 >> 7) & 0x7Fu),
        0xB1u, (uint8_t)(32u + strip), (uint8_t)(pos14 & 0x7Fu)
    };
    (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, ccs, 6u);
}

static void mock_mpc_send_lcd0(MockMpcResponder *m, uint8_t row, const char text7[7]) {
    uint8_t sx[15] = { 0xF0, 0x00, 0x00, 0x66, 0x14, 0x12, (uint8_t)(row * 56u),
                       0, 0, 0, 0, 0, 0, 0, 0xF7 };
    memcpy(sx + 7, text7, 7u);
    (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, sx, 15u);
}

static void mock_mpc_handle_msg(MockMpcResponder *m, uint8_t st, uint8_t d1, uint8_t d2) {
    if (!m->active) return;

    if (st == 0xB1u) {
        if (d1 == 120u && d2 == 1u) {
            /* Initial profile=1 connect sync from MPC Lua! */
            static const uint8_t rgb[15] = {
                0xF0, 0x00, 0x00, 0x66, 0x14, 0x72, 1, 2, 7, 0, 0, 0, 0, 0, 0xF7
            };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, rgb, 15u);
            mock_mpc_send_lcd0(m, 0u, "Drum1  ");
            mock_mpc_send_lcd0(m, 1u, "0.00   ");
            mock_mpc_send_motor(m, 0u, m->vol0);
            mock_mpc_send_motor(m, 8u, 11598u);
            uint8_t ring[3] = { 0xB0u, 48u, 70u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, ring, 3u);
            uint8_t leds[6] = { 0x90u, 93u, 127u, 0x90u, 94u, 0u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, leds, 6u);
            return;
        }
        if (d1 == 0u) {
            m->fader0_msb     = d2;
            m->has_fader0_msb = 1;
            return;
        }
        if (d1 == 32u && m->has_fader0_msb) {
            m->has_fader0_msb = 0;
            uint16_t raw = (uint16_t)(((uint16_t)m->fader0_msb << 7) | (uint16_t)d2);
            m->vol0 = raw;
            if (m->touch0) {
                m->moved0 = 1;
            }
            if (raw > 8192u) {
                mock_mpc_send_lcd0(m, 1u, "+3.50  ");
            } else {
                mock_mpc_send_lcd0(m, 1u, "-6.02  ");
            }
            return;
        }
    }

    if (st == 0xB0u && d1 == 16u) {
        int delta = (d2 < 64u) ? (int)d2 : -((int)d2 - 64);
        if (delta > 0) {
            m->pan0 = 9600u;
            uint8_t ring[3] = { 0xB0u, 48u, 7u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, ring, 3u);
            mock_mpc_send_lcd0(m, 1u, "P+025  ");
        } else if (delta < 0) {
            m->pan0 = 8192u;
            uint8_t ring[3] = { 0xB0u, 48u, 70u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, ring, 3u);
            mock_mpc_send_lcd0(m, 1u, "P+000  ");
        }
        return;
    }

    if ((st == 0x90u && d2 == 0u) || st == 0x80u) {
        if (d1 == 104u && (m->touch0 || m->moved0)) {
            m->touch0 = 0;
            m->moved0 = 0;
            mock_mpc_send_motor(m, 0u, m->flip ? m->pan0 : m->vol0);
        }
        return;
    }

    if (st == 0x90u && d2 > 0u) {
        if (d1 == 104u) {
            m->touch0 = 1;
            m->moved0 = 0;
        } else if (d1 == 32u) {
            m->pan0 = 8192u;
            uint8_t ring[3] = { 0xB0u, 48u, 70u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, ring, 3u);
            mock_mpc_send_lcd0(m, 1u, "P+000  ");
        } else if (d1 == 50u) {
            m->flip = !m->flip;
            uint8_t led[3] = { 0x90u, 50u, m->flip ? 127u : 0u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, led, 3u);
            mock_mpc_send_motor(m, 0u, m->flip ? m->pan0 : m->vol0);
        } else if (d1 == 94u) {
            m->playing = 1;
            uint8_t leds[6] = { 0x90u, 94u, 127u, 0x90u, 93u, 0u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, leds, 6u);
        } else if (d1 == 93u) {
            m->playing = 0;
            uint8_t leds[6] = { 0x90u, 93u, 127u, 0x90u, 94u, 0u };
            (void)send_bytes_to_dest(m->mpc_out_port, m->bridge_dest, leds, 6u);
        }
    }
}

typedef struct {
    ByteCapture cap;
    MockMpcResponder responder;
} MockMpcCtx;

static void mock_mpc_read_proc(const MIDIPacketList *pkt_list, void *read_ref, void *src_ref) {
    MockMpcCtx *ctx = (MockMpcCtx *)read_ref;
    cap_read_proc(pkt_list, &ctx->cap, src_ref);
    if (!ctx->responder.active) return;

    const MIDIPacket *pkt = &pkt_list->packet[0];
    for (UInt32 p = 0u; p < pkt_list->numPackets; p++) {
        size_t i = 0u;
        while (i + 3u <= pkt->length) {
            uint8_t st = pkt->data[i];
            if (st == 0xF0u) {
                while (i < pkt->length && pkt->data[i] != 0xF7u) i++;
                if (i < pkt->length) i++;
            } else if ((st & 0x80u) != 0u) {
                mock_mpc_handle_msg(&ctx->responder, st, pkt->data[i + 1u], pkt->data[i + 2u]);
                i += 3u;
            } else {
                i++;
            }
        }
        pkt = MIDIPacketNext(pkt);
    }
}

typedef struct {
    MIDIEndpointRef sim_src;
    pthread_mutex_t lock;
    McuLiveCheck live;
} LiveMacPeer;

static void live_mac_send_cb(void *ctx, const uint8_t *bytes, size_t len) {
    LiveMacPeer *peer = (LiveMacPeer *)ctx;
    (void)emit_bytes_from_virt_src(peer->sim_src, bytes, len);
}

static void live_mac_dest_read_proc(const MIDIPacketList *pkt_list, void *read_ref, void *src_ref) {
    (void)src_ref;
    LiveMacPeer *peer = (LiveMacPeer *)read_ref;
    if (!peer || !pkt_list) return;
    pthread_mutex_lock(&peer->lock);
    const MIDIPacket *pkt = &pkt_list->packet[0];
    for (UInt32 i = 0u; i < pkt_list->numPackets; i++) {
        mcu_live_feed_bytes(&peer->live, pkt->data, pkt->length);
        pkt = MIDIPacketNext(pkt);
    }
    pthread_mutex_unlock(&peer->lock);
}

static int wait_for_bytes(ByteCapture *cap, const uint8_t *expected, size_t elen, unsigned timeout_ms) {
    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    uint8_t snap[CAP_BUF_MAX];
    while (monotonic_ms() < deadline) {
        size_t n = cap_snapshot(cap, snap, sizeof(snap));
        if (buf_contains(snap, n, expected, elen)) {
            return 1;
        }
        pump_ms(15u);
    }
    return 0;
}

static int run_full_peer_test(const char *bridge_bin) {
    const char *sim_port_name = "Sim X-Touch Loopback";
    char log_path[512];
    const char *tmp_dir = getenv("TMPDIR");
    snprintf(log_path, sizeof(log_path), "%s/mpc-mcu-peer-log-XXXXXX",
             (tmp_dir && tmp_dir[0]) ? tmp_dir : "/tmp");
    int lfd = mkstemp(log_path);
    if (lfd < 0) {
        perror("mkstemp");
        return 1;
    }
    close(lfd);

    pid_t bridge_pid = fork();
    if (bridge_pid < 0) {
        perror("fork");
        unlink(log_path);
        return 1;
    }
    if (bridge_pid == 0) {
        char *const args[] = {
            (char *)bridge_bin,
            (char *)"--port",
            (char *)sim_port_name,
            (char *)"--profile",
            (char *)"xtouch",
            (char *)"--log",
            log_path,
            NULL
        };
        execv(bridge_bin, args);
        _exit(127);
    }

    int rc = 1;
    MIDIClientRef client     = 0;
    MIDIPortRef mpc_in_port  = 0;
    MIDIPortRef mpc_out_port = 0;
    MIDIEndpointRef sim_src  = 0;
    MIDIEndpointRef sim_dest = 0;

    MockMpcCtx mpc_ctx;
    memset(&mpc_ctx, 0, sizeof(mpc_ctx));
    cap_init(&mpc_ctx.cap);

    ByteCapture sim_cap;
    cap_init(&sim_cap);

    if (MIDIClientCreate(CFSTR("MPC MCU Loopback Tester"), NULL, NULL, &client) != noErr ||
        MIDIInputPortCreate(client, CFSTR("Mock MPC In"), mock_mpc_read_proc, &mpc_ctx, &mpc_in_port) != noErr ||
        MIDIOutputPortCreate(client, CFSTR("Mock MPC Out"), &mpc_out_port) != noErr) {
        fprintf(stderr, "FAIL: CoreMIDI tester client setup\n");
        goto cleanup;
    }

    /* Wait up to 3 s for mpc-mcu-bridge-macos to publish "MPC MCU Bridge" virtual source & dest. */
    MIDIEndpointRef bridge_src  = 0;
    MIDIEndpointRef bridge_dest = 0;
    uint64_t deadline = monotonic_ms() + 3000ull;
    while (monotonic_ms() < deadline) {
        bridge_src  = find_endpoint_exact("MPC MCU Bridge", 1, 0);
        bridge_dest = find_endpoint_exact("MPC MCU Bridge", 0, 0);
        if (bridge_src && bridge_dest) break;
        pump_ms(25u);
    }
    if (!bridge_src || !bridge_dest) {
        fprintf(stderr, "FAIL: MPC MCU Bridge virtual endpoints did not appear\n");
        goto cleanup;
    }
    if (MIDIPortConnectSource(mpc_in_port, bridge_src, NULL) != noErr) {
        fprintf(stderr, "FAIL: MIDIPortConnectSource to MPC MCU Bridge\n");
        goto cleanup;
    }
    pump_ms(50u);

    /* A1.1: Query CC 120 = 127 while "Sim X-Touch Loopback" is absent -> expect B1 78 00! */
    cap_clear(&mpc_ctx.cap);
    static const uint8_t k_query[3]   = { 0xB1, 120, 127 };
    static const uint8_t k_prof0[3]   = { 0xB1, 120, 0 };
    static const uint8_t k_prof1[3]   = { 0xB1, 120, 1 };
    (void)send_bytes_to_dest(mpc_out_port, bridge_dest, k_query, 3u);
    if (!wait_for_bytes(&mpc_ctx.cap, k_prof0, 3u, 1500u)) {
        fprintf(stderr, "FAIL: bridge did not reply CC 120 = 0 while disconnected\n");
        goto cleanup;
    }

    /* A1.2: Hotplug-create "Sim X-Touch Loopback" -> expect automatic CC 120 = 1 notification! */
    cap_clear(&mpc_ctx.cap);
    CFStringRef cf_sim = CFStringCreateWithCString(NULL, sim_port_name, kCFStringEncodingUTF8);
    OSStatus st1 = MIDISourceCreate(client, cf_sim, &sim_src);
    OSStatus st2 = MIDIDestinationCreate(client, cf_sim, cap_read_proc, &sim_cap, &sim_dest);
    CFRelease(cf_sim);
    if (st1 != noErr || st2 != noErr) {
        fprintf(stderr, "FAIL: create Sim X-Touch virtual endpoints\n");
        goto cleanup;
    }
    if (!wait_for_bytes(&mpc_ctx.cap, k_prof1, 3u, 2500u)) {
        fprintf(stderr, "FAIL: bridge did not hotplug-detect Sim X-Touch and emit CC 120 = 1\n");
        goto cleanup;
    }

    /* A1.3: Virtual -> Physical multi-message packet (9 motor faders + LCD SysEx + RGB SysEx + 0xF8 clock). */
    cap_clear(&sim_cap);
    uint8_t virt_burst[128];
    size_t vlen = 0u;
    for (uint8_t s = 0u; s < 9u; s++) {
        uint16_t pos = (uint16_t)(1000u * (s + 1u));
        virt_burst[vlen++] = 0xB1u; virt_burst[vlen++] = s; virt_burst[vlen++] = (uint8_t)((pos >> 7) & 0x7Fu);
        virt_burst[vlen++] = 0xB1u; virt_burst[vlen++] = (uint8_t)(32u + s); virt_burst[vlen++] = (uint8_t)(pos & 0x7Fu);
    }
    virt_burst[vlen++] = 0xF8u; /* MIDI Clock must be filtered out! */
    static const uint8_t k_lcd[15] = { 0xF0, 0, 0, 0x66, 0x14, 0x12, 0, 'K', 'i', 'c', 'k', ' ', ' ', ' ', 0xF7 };
    static const uint8_t k_rgb[15] = { 0xF0, 0, 0, 0x66, 0x14, 0x72, 1, 2, 3, 4, 5, 6, 7, 7, 0xF7 };
    memcpy(virt_burst + vlen, k_lcd, 15u); vlen += 15u;
    memcpy(virt_burst + vlen, k_rgb, 15u); vlen += 15u;
    (void)send_bytes_to_dest(mpc_out_port, bridge_dest, virt_burst, vlen);

    if (!wait_for_bytes(&sim_cap, k_rgb, 15u, 1500u)) {
        fprintf(stderr, "FAIL: Sim X-Touch did not receive RGB SysEx over CoreMIDI\n");
        goto cleanup;
    }
    uint8_t sim_snap[CAP_BUF_MAX];
    size_t sim_n = cap_snapshot(&sim_cap, sim_snap, sizeof(sim_snap));
    if (!buf_contains(sim_snap, sim_n, k_lcd, 15u)) {
        fprintf(stderr, "FAIL: Sim X-Touch missing LCD SysEx\n");
        goto cleanup;
    }
    for (uint8_t s = 0u; s < 9u; s++) {
        uint16_t pos = (uint16_t)(1000u * (s + 1u));
        uint8_t pb[3] = { (uint8_t)(0xE0u + s), (uint8_t)(pos & 0x7Fu), (uint8_t)((pos >> 7) & 0x7Fu) };
        if (!buf_contains(sim_snap, sim_n, pb, 3u)) {
            fprintf(stderr, "FAIL: Sim X-Touch missing motor Pitch Bend on strip %u\n", (unsigned)s);
            goto cleanup;
        }
    }
    for (size_t i = 0u; i < sim_n; i++) {
        if (sim_snap[i] == 0xF8u) {
            fprintf(stderr, "FAIL: MIDI Clock 0xF8 leaked to physical CoreMIDI output\n");
            goto cleanup;
        }
    }

    /* A1.4: Physical -> Virtual multi-message packet + multi-chunk SysEx + non-MCU filtering. */
    cap_clear(&mpc_ctx.cap);
    static const uint8_t phys_burst[] = {
        0xE0, 0x00, 0x40, /* Fader 1 -> 8192 */
        0xE8, 0x7F, 0x7F, /* Master 9 -> 16383 */
        0xF8,             /* MIDI Clock (dropped) */
        0x91, 0x3C, 0x7F, /* Ch 2 Note (dropped) */
        0xB0, 0x10, 0x03, /* V-Pot 1 +3 */
        0x90, 0x5E, 0x7F, /* Play Note On */
        0xF0, 0x00, 0x00, 0x66, 0x14 /* Chunk 1 of SysEx */
    };
    static const uint8_t phys_sx_tail[] = { 0x14, '1', '.', '0', '0', '0', 0xF7 };
    (void)emit_bytes_from_virt_src(sim_src, phys_burst, sizeof(phys_burst));
    pump_ms(20u);
    (void)emit_bytes_from_virt_src(sim_src, phys_sx_tail, sizeof(phys_sx_tail));

    static const uint8_t expect_sx_full[] = { 0xF0, 0x00, 0x00, 0x66, 0x14, 0x14, '1', '.', '0', '0', '0', 0xF7 };
    if (!wait_for_bytes(&mpc_ctx.cap, expect_sx_full, sizeof(expect_sx_full), 1500u)) {
        fprintf(stderr, "FAIL: Mock MPC did not receive reassembled multi-chunk SysEx\n");
        goto cleanup;
    }
    uint8_t mpc_snap[CAP_BUF_MAX];
    size_t mpc_n = cap_snapshot(&mpc_ctx.cap, mpc_snap, sizeof(mpc_snap));
    static const uint8_t expect_f0[6] = { 0xB1, 0, 0x40, 0xB1, 32, 0x00 };
    static const uint8_t expect_f8[6] = { 0xB1, 8, 0x7F, 0xB1, 40, 0x7F };
    static const uint8_t leak_ch2[3]  = { 0x91, 0x3C, 0x7F };
    if (!buf_contains(mpc_snap, mpc_n, expect_f0, 6u) ||
        !buf_contains(mpc_snap, mpc_n, expect_f8, 6u) ||
        buf_contains(mpc_snap, mpc_n, leak_ch2, 3u)) {
        fprintf(stderr, "FAIL: Physical -> Virtual fader CC translation or Ch2 leak check\n");
        goto cleanup;
    }

    /* A1.5: Hotplug unplug ("Sim X-Touch Loopback" disposed) -> expect CC 120 = 0! */
    cap_clear(&mpc_ctx.cap);
    MIDIEndpointDispose(sim_src);  sim_src  = 0;
    MIDIEndpointDispose(sim_dest); sim_dest = 0;
    if (!wait_for_bytes(&mpc_ctx.cap, k_prof0, 3u, 2500u)) {
        fprintf(stderr, "FAIL: bridge did not emit CC 120 = 0 on physical endpoint removal\n");
        goto cleanup;
    }

    /* A2: Exercise full McuLiveCheck round-trip state machine over real CoreMIDI! */
    LiveMacPeer live_peer;
    memset(&live_peer, 0, sizeof(live_peer));
    pthread_mutex_init(&live_peer.lock, NULL);
    mcu_live_check_init(&live_peer.live, live_mac_send_cb, &live_peer);

    mpc_ctx.responder.mpc_out_port = mpc_out_port;
    mpc_ctx.responder.bridge_dest  = bridge_dest;
    mpc_ctx.responder.vol0         = 11598u;
    mpc_ctx.responder.pan0         = 8192u;
    mpc_ctx.responder.active       = 1;

    cf_sim = CFStringCreateWithCString(NULL, sim_port_name, kCFStringEncodingUTF8);
    st1 = MIDISourceCreate(client, cf_sim, &sim_src);
    st2 = MIDIDestinationCreate(client, cf_sim, live_mac_dest_read_proc, &live_peer, &sim_dest);
    CFRelease(cf_sim);
    live_peer.sim_src = sim_src;
    if (st1 != noErr || st2 != noErr) {
        pthread_mutex_destroy(&live_peer.lock);
        fprintf(stderr, "FAIL: re-create Sim X-Touch for McuLiveCheck\n");
        goto cleanup;
    }

    deadline = monotonic_ms() + 4000ull;
    int live_done = 0;
    while (monotonic_ms() < deadline) {
        pthread_mutex_lock(&live_peer.lock);
        live_done = (live_peer.live.phase == LIVE_PHASE_DONE);
        pthread_mutex_unlock(&live_peer.lock);
        if (live_done) break;
        pump_ms(20u);
    }
    pthread_mutex_destroy(&live_peer.lock);
    if (!live_done) {
        fprintf(stderr, "FAIL: McuLiveCheck state machine timed out at phase %d\n",
                (int)live_peer.live.phase);
        goto cleanup;
    }

    rc = 0;

cleanup:
    if (sim_dest)     MIDIEndpointDispose(sim_dest);
    if (sim_src)      MIDIEndpointDispose(sim_src);
    if (mpc_in_port)  MIDIPortDispose(mpc_in_port);
    if (mpc_out_port) MIDIPortDispose(mpc_out_port);
    if (client)       MIDIClientDispose(client);

    if (bridge_pid > 0) {
        kill(bridge_pid, SIGTERM);
        int wstatus = 0;
        (void)waitpid(bridge_pid, &wstatus, 0);
        if (rc == 0 && (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0)) {
            fprintf(stderr, "FAIL: mpc-mcu-bridge-macos did not exit 0 on SIGTERM\n");
            rc = 1;
        }
    }

    if (rc == 0) {
        struct stat lst;
        if (stat(log_path, &lst) != 0 || lst.st_size <= 0 || (uint64_t)lst.st_size > 65536u) {
            fprintf(stderr, "FAIL: bridge log missing or exceeded 64 KiB\n");
            rc = 1;
        } else {
            char log_text[8192];
            int fd = open(log_path, O_RDONLY);
            ssize_t gn = fd >= 0 ? read(fd, log_text, sizeof(log_text) - 1u) : -1;
            if (fd >= 0) close(fd);
            if (gn <= 0) {
                rc = 1;
            } else {
                log_text[gn] = '\0';
                if (!strstr(log_text, "VIRTUAL_READY") ||
                    !strstr(log_text, "CONNECTED") ||
                    !strstr(log_text, "DISCONNECTED") ||
                    !strstr(log_text, "STOP")) {
                    fprintf(stderr, "FAIL: bridge log missing expected lifecycle records\n");
                    rc = 1;
                }
            }
        }
    }

    unlink(log_path);
    pthread_mutex_destroy(&mpc_ctx.cap.lock);
    pthread_mutex_destroy(&sim_cap.lock);

    if (rc == 0) {
        printf("PASS mcu-loopback-macos --full-peer-test (live CoreMIDI virtual ports: CC 120 hotplug, 9-fader PB, multi-chunk SysEx, LCD+RGB, non-MCU filter, McuLiveCheck round-trip, bounded log)\n");
    }
    return rc;
}

static int run_live_mpc_check(const char *sim_port_name, unsigned timeout_ms) {
    LiveMacPeer peer;
    memset(&peer, 0, sizeof(peer));
    pthread_mutex_init(&peer.lock, NULL);
    mcu_live_check_init(&peer.live, live_mac_send_cb, &peer);

    MIDIClientRef client     = 0;
    MIDIEndpointRef sim_src  = 0;
    MIDIEndpointRef sim_dest = 0;

    CFStringRef cf_port = CFStringCreateWithCString(NULL, sim_port_name, kCFStringEncodingUTF8);
    if (MIDIClientCreate(CFSTR("MPC MCU Sim X-Touch"), NULL, NULL, &client) != noErr ||
        MIDISourceCreate(client, cf_port, &sim_src) != noErr ||
        MIDIDestinationCreate(client, cf_port, live_mac_dest_read_proc, &peer, &sim_dest) != noErr) {
        if (cf_port) CFRelease(cf_port);
        if (sim_dest) MIDIEndpointDispose(sim_dest);
        if (sim_src)  MIDIEndpointDispose(sim_src);
        if (client)   MIDIClientDispose(client);
        pthread_mutex_destroy(&peer.lock);
        fprintf(stderr, "FAIL: could not create CoreMIDI Sim X-Touch endpoints\n");
        return 1;
    }
    CFRelease(cf_port);
    peer.sim_src = sim_src;

    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
    int done = 0;
    while (monotonic_ms() < deadline) {
        pthread_mutex_lock(&peer.lock);
        done = (peer.live.phase == LIVE_PHASE_DONE);
        pthread_mutex_unlock(&peer.lock);
        if (done) break;
        pump_ms(20u);
    }

    int rc = done ? 0 : 1;
    if (done) {
        printf("PASS live-mpc-check (macOS CoreMIDI \"%s\"): initial_sync=ok fader0_lcd=ok vpot0_ring=ok flip=ok transport=ok lcd_sysex=%u rgb_sysex=%u motors=%u\n",
               sim_port_name, peer.live.lcd_sysex_count, peer.live.rgb_sysex_count, peer.live.motor_count);
    } else {
        fprintf(stderr,
                "FAIL live-mpc-check (macOS CoreMIDI \"%s\"): timed out at phase=%d (lcd=%u rgb=%u motors=%u fader0=%d transport_led=%d)\n",
                sim_port_name, (int)peer.live.phase,
                peer.live.lcd_sysex_count, peer.live.rgb_sysex_count, peer.live.motor_count,
                peer.live.got_fader0, peer.live.got_transport_led);
    }

    MIDIEndpointDispose(sim_dest);
    MIDIEndpointDispose(sim_src);
    MIDIClientDispose(client);
    pthread_mutex_destroy(&peer.lock);
    return rc;
}

int main(int argc, char **argv) {
    const char *bridge_bin = "controllers/mcu-lua-bridge/package/mpc-mcu-bridge-macos";
    if (access("./package/mpc-mcu-bridge-macos", X_OK) == 0) {
        bridge_bin = "./package/mpc-mcu-bridge-macos";
    }
    const char *port_name  = "Sim X-Touch";
    unsigned timeout_ms    = 8000u;
    int mode               = 0; /* 1 = full-peer-test, 2 = live-mpc-check */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--full-peer-test") == 0) {
            mode = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                bridge_bin = argv[++i];
            }
        } else if (strcmp(argv[i], "--live-mpc-check") == 0) {
            mode = 2;
        } else if (strcmp(argv[i], "--port-name") == 0 && i + 1 < argc) {
            port_name = argv[++i];
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            timeout_ms = (unsigned)strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr,
                    "Usage:\n"
                    "  %s --full-peer-test [path/to/mpc-mcu-bridge-macos]\n"
                    "  %s --live-mpc-check [--port-name \"Sim X-Touch\"] [--timeout-ms 8000]\n",
                    argv[0], argv[0]);
            return 2;
        }
    }

    if (mode == 1) {
        return run_full_peer_test(bridge_bin);
    }
    if (mode == 2) {
        return run_live_mpc_check(port_name, timeout_ms);
    }
    fprintf(stderr, "Specify --full-peer-test or --live-mpc-check\n");
    return 2;
}
