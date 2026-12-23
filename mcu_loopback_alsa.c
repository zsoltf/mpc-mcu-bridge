/* Simulated-MCU static Linux /dev/snd/seq loopback harness (armhf & aarch64):
 *  --self-test      : offline verification of McuLiveCheck + ALSA 28-byte cell marshalling.
 *  --live-mpc-check : exposes ALSA client "Sim X-Touch" port "X-TOUCH_INT" to verify end-to-end
 *                     round-trip through live mpc-mcu-bridge + Standalone MPC 3.11.
 */
#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 200809L

#include "mcu_alsa_seq.h"
#include "mcu_bridge_core.h"
#include "mcu_loopback_check.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/utsname.h>
#include <time.h>

typedef struct {
    int seq_fd;
    int client_id;
    int port_id;
    McuLiveCheck live;
} LiveAlsaPeer;

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void live_alsa_send_cb(void *ctx, const uint8_t *bytes, size_t len) {
    LiveAlsaPeer *peer = (LiveAlsaPeer *)ctx;
    if (!peer || peer->seq_fd < 0) return;
    struct snd_seq_addr src = { (unsigned char)peer->client_id, (unsigned char)peer->port_id };
    struct snd_seq_addr dst = { SNDRV_SEQ_ADDRESS_SUBSCRIBERS, SNDRV_SEQ_ADDRESS_UNKNOWN };
    uint8_t out_buf[ALSA_SEQ_CELL_SIZE + ALSA_SEQ_MAX_SYSEX];
    size_t out_len = alsa_seq_encode_midi(out_buf, src, dst, 0, bytes, len);
    if (out_len > 0u) {
        (void)alsa_seq_write_all(peer->seq_fd, out_buf, out_len);
    }
}

static void live_alsa_event_cb(void *ctx,
                               const struct snd_seq_event *ev,
                               const uint8_t *var_payload,
                               size_t var_len) {
    LiveAlsaPeer *peer = (LiveAlsaPeer *)ctx;
    uint8_t midi[ALSA_SEQ_MAX_SYSEX];
    size_t n = alsa_seq_event_to_midi(ev, var_payload, var_len, midi);
    if (n > 0u) {
        mcu_live_feed_bytes(&peer->live, midi, n);
    }
}

static int run_live_mpc_check(const char *client_name, const char *port_name, unsigned timeout_ms) {
    LiveAlsaPeer peer;
    memset(&peer, 0, sizeof(peer));
    peer.seq_fd = alsa_seq_open_client(client_name, &peer.client_id);
    if (peer.seq_fd < 0) {
        fprintf(stderr, "FAIL: open(/dev/snd/seq) failed: %s\n", strerror(errno));
        return 1;
    }

    peer.port_id = alsa_seq_create_port(
        peer.seq_fd, peer.client_id, port_name,
        SNDRV_SEQ_PORT_CAP_READ | SNDRV_SEQ_PORT_CAP_SUBS_READ |
        SNDRV_SEQ_PORT_CAP_WRITE | SNDRV_SEQ_PORT_CAP_SUBS_WRITE,
        SNDRV_SEQ_PORT_TYPE_MIDI_GENERIC | SNDRV_SEQ_PORT_TYPE_HARDWARE);
    if (peer.port_id < 0) {
        fprintf(stderr, "FAIL: create ALSA port failed: %s\n", strerror(errno));
        close(peer.seq_fd);
        return 1;
    }

    mcu_live_check_init(&peer.live, live_alsa_send_cb, &peer);

    uint8_t read_buf[146u * ALSA_SEQ_CELL_SIZE];
    uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;

    while (peer.live.phase != LIVE_PHASE_DONE && monotonic_ms() < deadline) {
        struct pollfd pfd = { .fd = peer.seq_fd, .events = POLLIN, .revents = 0 };
        int rc = poll(&pfd, 1u, 50);
        if (rc > 0 && (pfd.revents & POLLIN) != 0) {
            for (;;) {
                ssize_t got = read(peer.seq_fd, read_buf, sizeof(read_buf));
                if (got <= 0) break;
                (void)alsa_seq_parse_read_cells(read_buf, (size_t)got, live_alsa_event_cb, &peer);
            }
        }
    }

    int done = (peer.live.phase == LIVE_PHASE_DONE);
    int read_use = -1;
    int write_use = -1;
    if (done) {
        struct snd_seq_port_info pinfo;
        memset(&pinfo, 0, sizeof(pinfo));
        pinfo.addr.client = (unsigned char)peer.client_id;
        pinfo.addr.port   = (unsigned char)peer.port_id;
        if (ioctl(peer.seq_fd, SNDRV_SEQ_IOCTL_GET_PORT_INFO, &pinfo) < 0) {
            fprintf(stderr, "FAIL live-mpc-check (ALSA \"%s:%s\"): GET_PORT_INFO failed: %s\n",
                    client_name, port_name, strerror(errno));
            close(peer.seq_fd);
            return 1;
        }
        read_use  = pinfo.read_use;
        write_use = pinfo.write_use;
        if (pinfo.read_use < 1 || pinfo.write_use < 1) {
            fprintf(stderr,
                    "FAIL live-mpc-check (ALSA \"%s:%s\" %d:%d): expected read_use>=1 and write_use>=1, got read_use=%d write_use=%d\n",
                    client_name, port_name, peer.client_id, peer.port_id,
                    pinfo.read_use, pinfo.write_use);
            close(peer.seq_fd);
            return 1;
        }
        printf("PASS live-mpc-check (ALSA \"%s:%s\" %d:%d): initial_sync=ok fader0_lcd=ok vpot0_ring=ok flip=ok transport=ok read_use=%d write_use=%d lcd_sysex=%u rgb_sysex=%u motors=%u\n",
               client_name, port_name, peer.client_id, peer.port_id,
               read_use, write_use,
               peer.live.lcd_sysex_count, peer.live.rgb_sysex_count, peer.live.motor_count);
    } else {
        fprintf(stderr,
                "FAIL live-mpc-check (ALSA \"%s:%s\"): timed out at phase=%d (lcd=%u rgb=%u motors=%u fader0=%d transport_led=%d)\n",
                client_name, port_name, (int)peer.live.phase,
                peer.live.lcd_sysex_count, peer.live.rgb_sysex_count, peer.live.motor_count,
                peer.live.got_fader0, peer.live.got_transport_led);
    }

    close(peer.seq_fd);
    return done ? 0 : 1;
}

/* Offline self-test driving McuLiveCheck <-> ALSA 28B cell codec <-> McuBridgeCore. */
typedef struct {
    McuBridgeCore core;
    McuLiveCheck live;
    int flip;
    int touch0;
    int moved0;
    uint8_t init_ring0;
    uint16_t vol0;
    uint16_t pan0;
    uint8_t f0_msb;
    int has_f0_msb;
    uint8_t pending_to_sim[2048];
    size_t pending_to_sim_len;
} OfflineSim;

static size_t sim_fifo_push(uint8_t *fifo, size_t off, const uint8_t *bytes, size_t len) {
    struct snd_seq_addr s = { 1, 0 }, d = { 2, 0 };
    uint8_t pkt[ALSA_SEQ_CELL_SIZE + ALSA_SEQ_MAX_SYSEX];
    size_t wlen = alsa_seq_encode_midi(pkt, s, d, 1, bytes, len);
    if (wlen == 0u) return off;
    if (wlen == ALSA_SEQ_CELL_SIZE) {
        memcpy(fifo + off, pkt, ALSA_SEQ_CELL_SIZE);
        return off + ALSA_SEQ_CELL_SIZE;
    }
    memcpy(fifo + off, pkt, ALSA_SEQ_CELL_SIZE);
    off += ALSA_SEQ_CELL_SIZE;
    size_t ext = wlen - ALSA_SEQ_CELL_SIZE;
    size_t pad = ((ext + 27u) / 28u) * 28u;
    memset(fifo + off, 0, pad);
    memcpy(fifo + off, pkt + ALSA_SEQ_CELL_SIZE, ext);
    return off + pad;
}

static void offline_mpc_respond(OfflineSim *sim, const uint8_t *virt, size_t len) {
    if (len != 3u) return;
    uint8_t st = virt[0], d1 = virt[1], d2 = virt[2];
    if (st == 0xB1u && d1 == 120u && d2 == 1u) {
        static const uint8_t rgb[15]  = { 0xF0,0,0,0x66,0x14,0x72, 1,2,7,0,0,0,0,0, 0xF7 };
        static const uint8_t lcd0[15] = { 0xF0,0,0,0x66,0x14,0x12, 0,  'D','r','u','m','1',' ',' ', 0xF7 };
        static const uint8_t lcd1[15] = { 0xF0,0,0,0x66,0x14,0x12, 56, '0','.','0','0',' ',' ',' ', 0xF7 };
        static const uint8_t f0[6]    = { 0xB1, 0, 0x5A, 0xB1, 32, 0x4E };
        uint8_t ring0[3]              = { 0xB0, 48, sim->init_ring0 ? sim->init_ring0 : 70u };
        static const uint8_t leds[6]  = { 0x90, 93, 127, 0x90, 94, 0 };
        mcu_bridge_feed_virtual_bytes(&sim->core, rgb, 15u);
        mcu_bridge_feed_virtual_bytes(&sim->core, lcd0, 15u);
        mcu_bridge_feed_virtual_bytes(&sim->core, lcd1, 15u);
        mcu_bridge_feed_virtual_bytes(&sim->core, f0, 6u);
        mcu_bridge_feed_virtual_bytes(&sim->core, ring0, 3u);
        mcu_bridge_feed_virtual_bytes(&sim->core, leds, 6u);
    } else if (st == 0xB1u && d1 == 0u) {
        sim->f0_msb = d2; sim->has_f0_msb = 1;
    } else if (st == 0xB1u && d1 == 32u && sim->has_f0_msb) {
        sim->has_f0_msb = 0;
        sim->vol0 = (uint16_t)(((uint16_t)sim->f0_msb << 7) | d2);
        if (sim->touch0) {
            sim->moved0 = 1;
        }
        uint8_t lcd1[15] = { 0xF0,0,0,0x66,0x14,0x12, 56,
                             sim->vol0 > 8192u ? '+' : '-', '3','.','0','0',' ',' ', 0xF7 };
        mcu_bridge_feed_virtual_bytes(&sim->core, lcd1, 15u);
    } else if (st == 0xB0u && d1 == 16u) {
        int delta = (d2 < 64u) ? (int)d2 : -((int)d2 - 64);
        uint8_t next_ring = (sim->init_ring0 == 11u)
            ? (delta < 0 ? 10u : 11u)
            : (delta > 0 ? 7u : 70u);
        uint8_t ring[3] = { 0xB0, 48, next_ring };
        mcu_bridge_feed_virtual_bytes(&sim->core, ring, 3u);
    } else if ((st == 0x90u && d2 == 0u) || st == 0x80u) {
        if (d1 == 104u && (sim->touch0 || sim->moved0)) {
            sim->touch0 = 0;
            sim->moved0 = 0;
            uint8_t f0[6] = {
                0xB1, 0, (uint8_t)((sim->vol0 >> 7) & 0x7Fu),
                0xB1, 32, (uint8_t)(sim->vol0 & 0x7Fu)
            };
            mcu_bridge_feed_virtual_bytes(&sim->core, f0, 6u);
        }
    } else if (st == 0x90u && d2 > 0u) {
        if (d1 == 104u) {
            sim->touch0 = 1;
            sim->moved0 = 0;
        } else if (d1 == 50u) {
            sim->flip = !sim->flip;
            uint8_t led[3] = { 0x90, 50, sim->flip ? 127u : 0u };
            mcu_bridge_feed_virtual_bytes(&sim->core, led, 3u);
        } else if (d1 == 94u) {
            uint8_t leds[6] = { 0x90, 94, 127, 0x90, 93, 0 };
            mcu_bridge_feed_virtual_bytes(&sim->core, leds, 6u);
        } else if (d1 == 93u) {
            uint8_t leds[6] = { 0x90, 93, 127, 0x90, 94, 0 };
            mcu_bridge_feed_virtual_bytes(&sim->core, leds, 6u);
        }
    }
}

static void offline_core_emit(void *ud, McuBridgePort port, const uint8_t *bytes, size_t len) {
    OfflineSim *sim = (OfflineSim *)ud;
    if (port == MCU_BRIDGE_PORT_VIRTUAL) {
        offline_mpc_respond(sim, bytes, len);
    } else {
        sim->pending_to_sim_len = sim_fifo_push(sim->pending_to_sim, sim->pending_to_sim_len, bytes, len);
    }
}

static void offline_sim_send(void *ctx, const uint8_t *bytes, size_t len) {
    OfflineSim *sim = (OfflineSim *)ctx;
    mcu_bridge_feed_physical_bytes(&sim->core, bytes, len);
}

static void offline_cell_to_live(void *ctx, const struct snd_seq_event *ev, const uint8_t *vp, size_t vl) {
    OfflineSim *sim = (OfflineSim *)ctx;
    uint8_t midi[ALSA_SEQ_MAX_SYSEX];
    size_t n = alsa_seq_event_to_midi(ev, vp, vl, midi);
    if (n > 0u) {
        mcu_live_feed_bytes(&sim->live, midi, n);
    }
}

static int run_self_test_with_ring(uint8_t init_ring0) {
    OfflineSim sim;
    memset(&sim, 0, sizeof(sim));
    sim.init_ring0 = init_ring0;
    mcu_bridge_init(&sim.core, MCU_BRIDGE_PROFILE_DISCONNECTED, offline_core_emit, &sim);
    mcu_live_check_init(&sim.live, offline_sim_send, &sim);

    mcu_bridge_set_profile(&sim.core, MCU_BRIDGE_PROFILE_XTOUCH);
    for (unsigned guard = 0u; guard < 24u && sim.pending_to_sim_len > 0u; guard++) {
        uint8_t copy[2048];
        size_t clen = sim.pending_to_sim_len;
        memcpy(copy, sim.pending_to_sim, clen);
        sim.pending_to_sim_len = 0u;
        if (!alsa_seq_parse_read_cells(copy, clen, offline_cell_to_live, &sim)) {
            fprintf(stderr, "FAIL: alsa_seq_parse_read_cells in loopback self-test\n");
            return 1;
        }
    }

    if (sim.live.phase != LIVE_PHASE_DONE) {
        fprintf(stderr, "FAIL: offline McuLiveCheck (init_ring0=%u) stopped at phase %d\n",
                (unsigned)init_ring0, (int)sim.live.phase);
        return 1;
    }
    return 0;
}

static int run_self_test(void) {
    if (run_self_test_with_ring(70u) != 0 || run_self_test_with_ring(11u) != 0) {
        return 1;
    }

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    (void)uname(&uts);
    printf("PASS mcu-loopback-alsa --self-test (arch=%s McuLiveCheck 7-phase ALSA cell round-trip center+saturated)\n",
           uts.machine[0] ? uts.machine : "linux");
    return 0;
}

int main(int argc, char **argv) {
    const char *client_name = "Sim X-Touch";
    const char *port_name   = "X-TOUCH_INT";
    unsigned timeout_ms     = 8000u;
    int mode                = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--self-test") == 0) {
            mode = 1;
        } else if (strcmp(argv[i], "--live-mpc-check") == 0) {
            mode = 2;
        } else if (strcmp(argv[i], "--client-name") == 0 && i + 1 < argc) {
            client_name = argv[++i];
        } else if (strcmp(argv[i], "--port-name") == 0 && i + 1 < argc) {
            port_name = argv[++i];
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            timeout_ms = (unsigned)strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr,
                    "Usage:\n"
                    "  %s --self-test\n"
                    "  %s --live-mpc-check [--client-name \"Sim X-Touch\"] [--port-name \"X-TOUCH_INT\"] [--timeout-ms 8000]\n",
                    argv[0], argv[0]);
            return 2;
        }
    }

    if (mode == 1) {
        return run_self_test();
    }
    if (mode == 2) {
        return run_live_mpc_check(client_name, port_name, timeout_ms);
    }
    fprintf(stderr, "Specify --self-test or --live-mpc-check\n");
    return 2;
}
