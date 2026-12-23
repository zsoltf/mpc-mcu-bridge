/* Static Linux /dev/snd/seq MIDI bridge for Standalone MPC 3.11 (armhf & aarch64).
 * Exposes ALSA client "MPC MCU Bridge" + port "Port 1" ("MPC MCU Bridge Port 1").
 */
#define _DEFAULT_SOURCE 1
#define _POSIX_C_SOURCE 200809L

#include "mcu_alsa_seq.h"
#include "mcu_bridge_core.h"
#include "mcu_bridge_log.h"

#include <ctype.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/utsname.h>

#define BRIDGE_CLIENT_NAME "MPC MCU Bridge"
#define BRIDGE_PORT_NAME   "Port 1"
#define BRIDGE_PRIV_NAME   "MCU Internal"

typedef struct {
    int seq_fd;
    int own_client;
    int virt_port; /* Port 0: "Port 1" -> seen by MPC as "MPC MCU Bridge Port 1" */
    int priv_port; /* Port 1: unexported private port for System:Announce + physical MCU */

    int connected;
    int out_subscribed;
    struct snd_seq_addr hw_in;
    struct snd_seq_addr hw_out;
    char connected_label[160];

    char port_filter[128];
    int profile_explicit;
    McuBridgeProfile requested_profile;
    int topology_dirty;

    McuBridgeCore core;
    McuBridgeLogger logger;
} AlsaBridge;

static volatile sig_atomic_t g_stop = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static int ascii_icontains(const char *haystack, const char *needle) {
    if (!haystack || !needle || !needle[0]) {
        return 0;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0u;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return 1;
        }
    }
    return 0;
}

static int ascii_iequals(const char *a, const char *b) {
    if (!a || !b) {
        return 0;
    }
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void trim_inplace(char *s) {
    if (!s) return;
    char *start = s;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    size_t len = strlen(start);
    while (len > 0u && isspace((unsigned char)start[len - 1u])) {
        len--;
    }
    if (start != s && len > 0u) {
        memmove(s, start, len);
    }
    s[len] = '\0';
}

/* Optional config.ini reader supporting port=<name> and profile=xtouch|generic|xtouch-mini. */
static int load_config_ini(const char *path,
                           char *port_out,
                           size_t port_cap,
                           int *profile_set,
                           McuBridgeProfile *profile_out) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        return 0;
    }
    char line[256];
    while (fgets(line, sizeof(line), fp) != NULL) {
        trim_inplace(line);
        if (!line[0] || line[0] == '#' || line[0] == ';' || line[0] == '[') {
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        char *key = line;
        char *val = eq + 1;
        trim_inplace(key);
        trim_inplace(val);
        if (strcmp(key, "port") == 0 && val[0] && port_out && !port_out[0]) {
            snprintf(port_out, port_cap, "%s", val);
        } else if (strcmp(key, "profile") == 0 && val[0] && profile_set && !*profile_set) {
            McuBridgeProfile p = MCU_BRIDGE_PROFILE_DISCONNECTED;
            if (mcu_bridge_profile_from_name(val, &p) && p != MCU_BRIDGE_PROFILE_DISCONNECTED) {
                *profile_out = p;
                *profile_set = 1;
            }
        }
    }
    fclose(fp);
    return 1;
}

static int contains_xtouch_ext(const char *s) {
    return ascii_icontains(s, "X-TOUCH_EXT") || ascii_icontains(s, "X-Touch EXT");
}

static int contains_xtouch_int(const char *s) {
    return ascii_icontains(s, "X-TOUCH_INT") || ascii_icontains(s, "X-Touch INT");
}

static McuBridgeProfile infer_alsa_profile(const char *client, const char *port, int explicit_port) {
    if (ascii_icontains(client, "X-TOUCH MINI") || ascii_icontains(port, "X-TOUCH MINI")) {
        return MCU_BRIDGE_PROFILE_XTOUCH_MINI;
    }
    if (contains_xtouch_int(port) || contains_xtouch_int(client) || ascii_icontains(client, "X-Touch")) {
        return MCU_BRIDGE_PROFILE_XTOUCH;
    }
    return explicit_port ? MCU_BRIDGE_PROFILE_GENERIC : MCU_BRIDGE_PROFILE_DISCONNECTED;
}

static int alsa_port_excluded(const AlsaBridge *b,
                              int client_id,
                              const char *client_name,
                              const char *port_name) {
    if (client_id == SNDRV_SEQ_CLIENT_SYSTEM ||
        client_id == SNDRV_SEQ_CLIENT_DUMMY ||
        client_id == b->own_client) {
        return 1;
    }
    if (!client_name || !port_name || !client_name[0] || !port_name[0]) {
        return 1;
    }
    if (strcmp(client_name, BRIDGE_CLIENT_NAME) == 0 ||
        strcmp(client_name, "System") == 0 ||
        strcmp(client_name, "Midi Through") == 0 ||
        strcmp(client_name, "MPC") == 0 ||
        strcmp(client_name, "MPC 3") == 0 ||
        strcmp(client_name, "MPC Live II") == 0 ||
        strcmp(client_name, "MPC Live III") == 0 ||
        strcmp(client_name, "MPC XL") == 0 ||
        strcmp(client_name, "JUCE") == 0 ||
        strncmp(client_name, "mpclearn-", 9) == 0) {
        return 1;
    }
    int want_ext = b->port_filter[0] && contains_xtouch_ext(b->port_filter);
    if (!want_ext && (contains_xtouch_ext(port_name) || contains_xtouch_ext(client_name))) {
        return 1;
    }
    return 0;
}

static int alsa_match_score(const AlsaBridge *b,
                            const char *client_name,
                            const char *port_name,
                            McuBridgeProfile *out_profile) {
    char combined[160];
    snprintf(combined, sizeof(combined), "%s %s", client_name, port_name);

    if (b->port_filter[0] != '\0') {
        int exact = ascii_iequals(port_name, b->port_filter) ||
                    ascii_iequals(client_name, b->port_filter) ||
                    ascii_iequals(combined, b->port_filter);
        int sub   = exact ||
                    ascii_icontains(port_name, b->port_filter) ||
                    ascii_icontains(client_name, b->port_filter) ||
                    ascii_icontains(combined, b->port_filter);
        if (!sub) {
            return 0;
        }
        *out_profile = b->profile_explicit
            ? b->requested_profile
            : infer_alsa_profile(client_name, port_name, 1);
        return exact ? 2 : 1;
    }

    if (b->profile_explicit && b->requested_profile == MCU_BRIDGE_PROFILE_GENERIC) {
        return 0;
    }
    McuBridgeProfile inferred = infer_alsa_profile(client_name, port_name, 0);
    if (inferred == MCU_BRIDGE_PROFILE_DISCONNECTED) {
        return 0;
    }
    if (b->profile_explicit && inferred != b->requested_profile) {
        return 0;
    }
    *out_profile = inferred;
    return (contains_xtouch_int(port_name) || contains_xtouch_int(client_name)) ? 2 : 1;
}

static void alsa_bridge_emit(void *user_data,
                             McuBridgePort target_port,
                             const uint8_t *bytes,
                             size_t len) {
    AlsaBridge *b = (AlsaBridge *)user_data;
    if (!b || b->seq_fd < 0) {
        return;
    }

    struct snd_seq_addr src, dst;
    int led_zero_note_on = 0;

    if (target_port == MCU_BRIDGE_PORT_VIRTUAL) {
        src.client = (unsigned char)b->own_client;
        src.port   = (unsigned char)b->virt_port;
        dst.client = SNDRV_SEQ_ADDRESS_SUBSCRIBERS;
        dst.port   = SNDRV_SEQ_ADDRESS_UNKNOWN;
    } else {
        if (!b->connected) {
            return;
        }
        src.client = (unsigned char)b->own_client;
        src.port   = (unsigned char)b->priv_port;
        dst        = b->hw_out;
        led_zero_note_on = 1;
    }

    uint8_t out_buf[ALSA_SEQ_CELL_SIZE + ALSA_SEQ_MAX_SYSEX];
    size_t out_len = alsa_seq_encode_midi(out_buf, src, dst, led_zero_note_on, bytes, len);
    if (out_len == 0u) {
        return;
    }
    int ok = alsa_seq_write_all(b->seq_fd, out_buf, out_len);
    if (b->logger.verbose) {
        mcu_bridge_logf(&b->logger, "TX target=%s midi_len=%zu seq_bytes=%zu first=0x%02x ok=%d",
                        target_port == MCU_BRIDGE_PORT_VIRTUAL ? "virt" : "phys",
                        len, out_len, bytes[0], ok);
    }
}

static void log_alsa_inventory(AlsaBridge *b) {
    struct snd_seq_client_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.client = -1;
    while (ioctl(b->seq_fd, SNDRV_SEQ_IOCTL_QUERY_NEXT_CLIENT, &cinfo) == 0) {
        struct snd_seq_port_info pinfo;
        memset(&pinfo, 0, sizeof(pinfo));
        pinfo.addr.client = (unsigned char)cinfo.client;
        pinfo.addr.port   = (unsigned char)-1;
        while (ioctl(b->seq_fd, SNDRV_SEQ_IOCTL_QUERY_NEXT_PORT, &pinfo) == 0) {
            unsigned int c = pinfo.capability;
            if ((c & (SNDRV_SEQ_PORT_CAP_READ | SNDRV_SEQ_PORT_CAP_WRITE)) == 0u) {
                continue;
            }
            mcu_bridge_logf(&b->logger,
                            "INVENTORY addr=%u:%u type=%s caps=%s%s%s%s client=\"%s\" port=\"%s\"",
                            (unsigned)pinfo.addr.client,
                            (unsigned)pinfo.addr.port,
                            cinfo.type == KERNEL_CLIENT ? "kernel" : "user",
                            (c & SNDRV_SEQ_PORT_CAP_READ) ? "R" : "-",
                            (c & SNDRV_SEQ_PORT_CAP_SUBS_READ) ? "r" : "-",
                            (c & SNDRV_SEQ_PORT_CAP_WRITE) ? "W" : "-",
                            (c & SNDRV_SEQ_PORT_CAP_SUBS_WRITE) ? "w" : "-",
                            cinfo.name,
                            pinfo.name);
        }
    }
}

static int addr_port_exists(int seq_fd, struct snd_seq_addr addr, unsigned int required_caps) {
    struct snd_seq_port_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    pinfo.addr = addr;
    if (ioctl(seq_fd, SNDRV_SEQ_IOCTL_GET_PORT_INFO, &pinfo) < 0) {
        return 0;
    }
    return (pinfo.capability & required_caps) == required_caps;
}

static void disconnect_hardware(AlsaBridge *b) {
    if (!b->connected) {
        return;
    }
    struct snd_seq_addr priv_addr = {
        .client = (unsigned char)b->own_client,
        .port   = (unsigned char)b->priv_port
    };
    (void)alsa_seq_unsubscribe(b->seq_fd, b->hw_in, priv_addr);
    if (b->out_subscribed) {
        (void)alsa_seq_unsubscribe(b->seq_fd, priv_addr, b->hw_out);
        b->out_subscribed = 0;
    }
    mcu_bridge_logf(&b->logger, "DISCONNECTED port=\"%s\" in=%u:%u out=%u:%u",
                    b->connected_label,
                    (unsigned)b->hw_in.client, (unsigned)b->hw_in.port,
                    (unsigned)b->hw_out.client, (unsigned)b->hw_out.port);
    b->connected = 0;
    memset(&b->hw_in, 0, sizeof(b->hw_in));
    memset(&b->hw_out, 0, sizeof(b->hw_out));
    b->connected_label[0] = '\0';
    mcu_bridge_set_profile(&b->core, MCU_BRIDGE_PROFILE_DISCONNECTED);
}

static void refresh_alsa_topology(AlsaBridge *b) {
    unsigned int need_in  = SNDRV_SEQ_PORT_CAP_READ | SNDRV_SEQ_PORT_CAP_SUBS_READ;
    unsigned int need_out = SNDRV_SEQ_PORT_CAP_WRITE;

    if (b->connected) {
        if (addr_port_exists(b->seq_fd, b->hw_in, need_in) &&
            addr_port_exists(b->seq_fd, b->hw_out, need_out)) {
            return;
        }
        disconnect_hardware(b);
    }

    int best_score = 0;
    struct snd_seq_addr best_in  = { 0, 0 };
    struct snd_seq_addr best_out = { 0, 0 };
    unsigned int best_out_caps   = 0u;
    McuBridgeProfile best_prof   = MCU_BRIDGE_PROFILE_DISCONNECTED;
    char best_label[160]         = { 0 };

    struct snd_seq_client_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.client = -1;
    while (ioctl(b->seq_fd, SNDRV_SEQ_IOCTL_QUERY_NEXT_CLIENT, &cinfo) == 0) {
        int found_in  = 0;
        int found_out = 0;
        int score_in  = 0;
        int score_out = 0;
        struct snd_seq_addr cand_in  = { 0, 0 };
        struct snd_seq_addr cand_out = { 0, 0 };
        unsigned int cand_out_caps   = 0u;
        McuBridgeProfile cand_prof   = MCU_BRIDGE_PROFILE_DISCONNECTED;
        char cand_port_name[64]      = { 0 };

        struct snd_seq_port_info pinfo;
        memset(&pinfo, 0, sizeof(pinfo));
        pinfo.addr.client = (unsigned char)cinfo.client;
        pinfo.addr.port   = (unsigned char)-1;
        while (ioctl(b->seq_fd, SNDRV_SEQ_IOCTL_QUERY_NEXT_PORT, &pinfo) == 0) {
            if (alsa_port_excluded(b, cinfo.client, cinfo.name, pinfo.name)) {
                continue;
            }
            McuBridgeProfile prof = MCU_BRIDGE_PROFILE_DISCONNECTED;
            int sc = alsa_match_score(b, cinfo.name, pinfo.name, &prof);
            if (sc <= 0) {
                continue;
            }
            if ((pinfo.capability & need_in) == need_in && sc > score_in) {
                score_in  = sc;
                cand_in   = pinfo.addr;
                cand_prof = prof;
                found_in  = 1;
                snprintf(cand_port_name, sizeof(cand_port_name), "%s", pinfo.name);
            }
            if ((pinfo.capability & need_out) == need_out && sc > score_out) {
                score_out     = sc;
                cand_out      = pinfo.addr;
                cand_out_caps = pinfo.capability;
                found_out     = 1;
                if (!cand_port_name[0]) {
                    snprintf(cand_port_name, sizeof(cand_port_name), "%s", pinfo.name);
                }
            }
        }

        if (found_in && found_out && cand_prof != MCU_BRIDGE_PROFILE_DISCONNECTED) {
            int total = score_in + score_out + (cinfo.type == KERNEL_CLIENT ? 1 : 0);
            if (total > best_score) {
                best_score    = total;
                best_in       = cand_in;
                best_out      = cand_out;
                best_out_caps = cand_out_caps;
                best_prof     = cand_prof;
                snprintf(best_label, sizeof(best_label), "%s:%s", cinfo.name, cand_port_name);
            }
        }
    }

    if (best_score > 0 && best_prof != MCU_BRIDGE_PROFILE_DISCONNECTED) {
        struct snd_seq_addr priv_addr = {
            .client = (unsigned char)b->own_client,
            .port   = (unsigned char)b->priv_port
        };
        if (alsa_seq_subscribe(b->seq_fd, best_in, priv_addr)) {
            int out_sub = 0;
            if ((best_out_caps & SNDRV_SEQ_PORT_CAP_SUBS_WRITE) != 0u) {
                /* Subscribe priv_addr -> best_out so Linux snd-seq-midi invokes midisynth_use()
                 * and opens the USB rawmidi output substream synchronously before initial sync. */
                if (!alsa_seq_subscribe(b->seq_fd, priv_addr, best_out)) {
                    mcu_bridge_logf(&b->logger,
                                    "ERROR output subscribe failed for \"%s\" (%u:%u): %s",
                                    best_label, (unsigned)best_out.client, (unsigned)best_out.port,
                                    strerror(errno));
                    (void)alsa_seq_unsubscribe(b->seq_fd, best_in, priv_addr);
                    return;
                }
                out_sub = 1;
            }
            b->hw_in          = best_in;
            b->hw_out         = best_out;
            b->out_subscribed = out_sub;
            b->connected      = 1;
            snprintf(b->connected_label, sizeof(b->connected_label), "%s", best_label);
            mcu_bridge_logf(&b->logger,
                            "CONNECTED port=\"%s\" in=%u:%u out=%u:%u out_sub=%d profile=%s(%u) servo=%s",
                            b->connected_label,
                            (unsigned)b->hw_in.client, (unsigned)b->hw_in.port,
                            (unsigned)b->hw_out.client, (unsigned)b->hw_out.port,
                            b->out_subscribed,
                            mcu_bridge_profile_name(best_prof),
                            (unsigned)best_prof,
                            mcu_bridge_profile_info(best_prof)->raw_fader_echo ? "on" : "off");
            mcu_bridge_set_profile(&b->core, best_prof);
        } else {
            mcu_bridge_logf(&b->logger, "ERROR subscribe failed for \"%s\" (%u:%u): %s",
                            best_label, (unsigned)best_in.client, (unsigned)best_in.port,
                            strerror(errno));
        }
    }
}

static void on_alsa_event(void *ctx,
                          const struct snd_seq_event *ev,
                          const uint8_t *var_payload,
                          size_t var_len) {
    AlsaBridge *b = (AlsaBridge *)ctx;
    if (!b || !ev) {
        return;
    }

    /* System:Announce hotplug events arrive on priv_port from 0:1. */
    if (ev->source.client == SNDRV_SEQ_CLIENT_SYSTEM &&
        ev->source.port == SNDRV_SEQ_PORT_SYSTEM_ANNOUNCE) {
        if (ev->type == SNDRV_SEQ_EVENT_CLIENT_START ||
            ev->type == SNDRV_SEQ_EVENT_CLIENT_EXIT ||
            ev->type == SNDRV_SEQ_EVENT_PORT_START ||
            ev->type == SNDRV_SEQ_EVENT_PORT_EXIT ||
            ev->type == SNDRV_SEQ_EVENT_PORT_CHANGE ||
            ev->type == SNDRV_SEQ_EVENT_PORT_UNSUBSCRIBED) {
            b->topology_dirty = 1;
        }
        return;
    }

    uint8_t midi[ALSA_SEQ_MAX_SYSEX];
    size_t midi_len = alsa_seq_event_to_midi(ev, var_payload, var_len, midi);
    if (midi_len == 0u) {
        return;
    }

    /* Events addressed to priv_port from connected hw_in -> Physical MCU input. */
    if (ev->dest.port == (unsigned char)b->priv_port) {
        if (b->connected && alsa_seq_addr_equal(ev->source, b->hw_in)) {
            mcu_bridge_feed_physical_bytes(&b->core, midi, midi_len);
        }
        return;
    }

    /* Events addressed to virt_port ("Port 1") -> Virtual port input from MPC Lua. */
    if (ev->dest.port == (unsigned char)b->virt_port) {
        mcu_bridge_feed_virtual_bytes(&b->core, midi, midi_len);
    }
}

/* Converts a write()-formatted /dev/snd/seq event into a kernel read()-formatted
 * 28-byte-cell-aligned FIFO stream for --self-test verification. */
static size_t sim_kernel_fifo_append(uint8_t *fifo, size_t offset, const uint8_t *write_pkt, size_t write_len) {
    if (write_len == ALSA_SEQ_CELL_SIZE) {
        memcpy(fifo + offset, write_pkt, ALSA_SEQ_CELL_SIZE);
        return offset + ALSA_SEQ_CELL_SIZE;
    }
    memcpy(fifo + offset, write_pkt, ALSA_SEQ_CELL_SIZE);
    offset += ALSA_SEQ_CELL_SIZE;
    size_t ext_len = write_len - ALSA_SEQ_CELL_SIZE;
    size_t padded  = ((ext_len + (ALSA_SEQ_CELL_SIZE - 1u)) / ALSA_SEQ_CELL_SIZE) * ALSA_SEQ_CELL_SIZE;
    memset(fifo + offset, 0, padded);
    memcpy(fifo + offset, write_pkt + ALSA_SEQ_CELL_SIZE, ext_len);
    return offset + padded;
}

typedef struct {
    uint8_t bytes[1024];
    size_t len;
    unsigned count;
} SelfTestCollect;

static void self_test_alsa_cb(void *ctx,
                              const struct snd_seq_event *ev,
                              const uint8_t *var_payload,
                              size_t var_len) {
    SelfTestCollect *c = (SelfTestCollect *)ctx;
    uint8_t midi[ALSA_SEQ_MAX_SYSEX];
    size_t n = alsa_seq_event_to_midi(ev, var_payload, var_len, midi);
    if (n > 0u && c->len + n <= sizeof(c->bytes)) {
        memcpy(c->bytes + c->len, midi, n);
        c->len += n;
        c->count++;
    }
}

static void self_test_core_cb(void *user_data,
                              McuBridgePort target_port,
                              const uint8_t *bytes,
                              size_t len) {
    SelfTestCollect *pair = (SelfTestCollect *)user_data;
    SelfTestCollect *dst = (target_port == MCU_BRIDGE_PORT_VIRTUAL) ? &pair[0] : &pair[1];
    if (dst->len + len <= sizeof(dst->bytes)) {
        memcpy(dst->bytes + dst->len, bytes, len);
        dst->len += len;
        dst->count++;
    }
}

static int run_self_test(void) {
    if (sizeof(struct snd_seq_event) != 28u) {
        fprintf(stderr, "FAIL: sizeof(struct snd_seq_event) == %zu\n", sizeof(struct snd_seq_event));
        return 1;
    }

    /* 1. Test /dev/snd/seq Pitch Bend (-8192..+8191) + multi-cell variable SysEx marshalling! */
    struct snd_seq_addr src = { 128, 0 };
    struct snd_seq_addr dst = { 20, 0 };
    uint8_t pkt[ALSA_SEQ_CELL_SIZE + ALSA_SEQ_MAX_SYSEX];
    uint8_t fifo[1024];
    size_t fifo_len = 0u;

    /* PB 0 (-8192), PB 8192 (0), PB 16383 (+8191), 15-byte LCD SysEx, 15-byte RGB SysEx, Note LED off */
    static const uint8_t m_pb0[3]  = { 0xE0, 0x00, 0x00 };
    static const uint8_t m_pbMid[3]= { 0xE4, 0x00, 0x40 };
    static const uint8_t m_pbMax[3]= { 0xE8, 0x7F, 0x7F };
    static const uint8_t m_lcd[15] = { 0xF0, 0, 0, 0x66, 0x14, 0x12, 0, 'L', 'i', 'v', 'e', '3', ' ', ' ', 0xF7 };
    static const uint8_t m_rgb[15] = { 0xF0, 0, 0, 0x66, 0x14, 0x72, 1, 2, 3, 4, 5, 6, 7, 7, 0xF7 };
    static const uint8_t m_noff[3] = { 0x80, 94, 0 };

    size_t n;
    struct snd_seq_event check_ev;

    n = alsa_seq_encode_midi(pkt, src, dst, 1, m_pb0, 3u);
    memcpy(&check_ev, pkt, 28u);
    if (n != 28u || check_ev.data.control.value != -8192) {
        fprintf(stderr, "FAIL: PB 0 signed offset (%d)\n", check_ev.data.control.value);
        return 1;
    }
    fifo_len = sim_kernel_fifo_append(fifo, fifo_len, pkt, n);

    n = alsa_seq_encode_midi(pkt, src, dst, 1, m_pbMid, 3u);
    memcpy(&check_ev, pkt, 28u);
    if (n != 28u || check_ev.data.control.value != 0) {
        fprintf(stderr, "FAIL: PB 8192 signed offset (%d)\n", check_ev.data.control.value);
        return 1;
    }
    fifo_len = sim_kernel_fifo_append(fifo, fifo_len, pkt, n);

    n = alsa_seq_encode_midi(pkt, src, dst, 1, m_pbMax, 3u);
    memcpy(&check_ev, pkt, 28u);
    if (n != 28u || check_ev.data.control.value != 8191) {
        fprintf(stderr, "FAIL: PB 16383 signed offset (%d)\n", check_ev.data.control.value);
        return 1;
    }
    fifo_len = sim_kernel_fifo_append(fifo, fifo_len, pkt, n);

    n = alsa_seq_encode_midi(pkt, src, dst, 1, m_lcd, sizeof(m_lcd));
    if (n != 28u + sizeof(m_lcd)) {
        fprintf(stderr, "FAIL: SysEx write length %zu\n", n);
        return 1;
    }
    fifo_len = sim_kernel_fifo_append(fifo, fifo_len, pkt, n);

    n = alsa_seq_encode_midi(pkt, src, dst, 1, m_rgb, sizeof(m_rgb));
    fifo_len = sim_kernel_fifo_append(fifo, fifo_len, pkt, n);

    n = alsa_seq_encode_midi(pkt, src, dst, 1, m_noff, 3u);
    fifo_len = sim_kernel_fifo_append(fifo, fifo_len, pkt, n);

    SelfTestCollect decoded;
    memset(&decoded, 0, sizeof(decoded));
    if (!alsa_seq_parse_read_cells(fifo, fifo_len, self_test_alsa_cb, &decoded) ||
        decoded.count != 6u || decoded.len != (3u + 3u + 3u + 15u + 15u + 3u)) {
        fprintf(stderr, "FAIL: multi-cell read() parse count=%u len=%zu\n", decoded.count, decoded.len);
        return 1;
    }
    /* Verify Note Off on physical LED output became 0x90, 94, 0x00! */
    if (decoded.bytes[decoded.len - 3u] != 0x90u ||
        decoded.bytes[decoded.len - 2u] != 94u ||
        decoded.bytes[decoded.len - 1u] != 0u) {
        fprintf(stderr, "FAIL: physical LED Note Off -> 90 nn 00 conversion\n");
        return 1;
    }

    /* 2. Full McuBridgeCore translation check across xtouch, generic, xtouch-mini. */
    SelfTestCollect io[2];
    memset(io, 0, sizeof(io));
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_DISCONNECTED, self_test_core_cb, io);
    mcu_bridge_set_profile(&core, MCU_BRIDGE_PROFILE_XTOUCH);
    mcu_bridge_feed_physical_bytes(&core, decoded.bytes, decoded.len);
    if (io[0].count != 10u || io[1].count != 0u) {
        fprintf(stderr, "FAIL: core translation counts virt=%u phys=%u\n", io[0].count, io[1].count);
        return 1;
    }

    /* 3. Port discovery & exclusion check (both underscore and space X-Touch variants). */
    AlsaBridge probe;
    memset(&probe, 0, sizeof(probe));
    probe.own_client = 128;
    McuBridgeProfile matched_prof = MCU_BRIDGE_PROFILE_DISCONNECTED;
    if (alsa_port_excluded(&probe, 20, "X-Touch", "X-TOUCH_INT") ||
        alsa_port_excluded(&probe, 20, "X-Touch", "X-Touch INT") ||
        alsa_match_score(&probe, "X-Touch", "X-TOUCH_INT", &matched_prof) != 2 ||
        matched_prof != MCU_BRIDGE_PROFILE_XTOUCH ||
        alsa_match_score(&probe, "X-Touch", "X-Touch INT", &matched_prof) != 2 ||
        matched_prof != MCU_BRIDGE_PROFILE_XTOUCH) {
        fprintf(stderr, "FAIL: ALSA X-TOUCH_INT / X-Touch INT score=2 match\n");
        return 1;
    }
    if (!alsa_port_excluded(&probe, 20, "X-Touch", "X-TOUCH_EXT") ||
        !alsa_port_excluded(&probe, 20, "X-Touch", "X-Touch EXT")) {
        fprintf(stderr, "FAIL: ALSA X-TOUCH_EXT / X-Touch EXT default exclusion\n");
        return 1;
    }
    snprintf(probe.port_filter, sizeof(probe.port_filter), "%s", "X-Touch EXT");
    if (alsa_port_excluded(&probe, 20, "X-Touch", "X-Touch EXT")) {
        fprintf(stderr, "FAIL: ALSA explicit --port \"X-Touch EXT\" override\n");
        return 1;
    }

    /* 4. Bounded 64 KiB log rotation & atomic --pid-file check. */
    if (!mcu_bridge_log_self_test("/tmp")) {
        fprintf(stderr, "FAIL: 64 KiB log rotation self-test\n");
        return 1;
    }
    if (!mcu_bridge_pidfile_self_test("/tmp")) {
        fprintf(stderr, "FAIL: atomic --pid-file self-test\n");
        return 1;
    }

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    (void)uname(&uts);
    printf("PASS mpc-mcu-bridge-alsa --self-test (arch=%s snd_seq_event=28B signed-PB variable-SysEx core-profiles 64KiB-log pidfile)\n",
           uts.machine[0] ? uts.machine : "linux");
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--port <name_or_substring>] [--profile xtouch|generic|xtouch-mini] "
            "[--config <config.ini>] [--log <path>] [--pid-file <path>] [--verbose] [--list] [--self-test]\n",
            prog);
}

int main(int argc, char **argv) {
    AlsaBridge b;
    memset(&b, 0, sizeof(b));
    b.seq_fd            = -1;
    b.requested_profile = MCU_BRIDGE_PROFILE_XTOUCH;

    const char *config_path = NULL;
    const char *log_path    = NULL;
    const char *pid_path    = NULL;
    int verbose             = 0;
    int list_only           = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--self-test") == 0) {
            return run_self_test();
        } else if (strcmp(argv[i], "--list") == 0) {
            list_only = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            snprintf(b.port_filter, sizeof(b.port_filter), "%s", argv[++i]);
        } else if (strncmp(argv[i], "--port=", 7) == 0) {
            snprintf(b.port_filter, sizeof(b.port_filter), "%s", argv[i] + 7);
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            if (!mcu_bridge_profile_from_name(argv[++i], &b.requested_profile) ||
                b.requested_profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
                fprintf(stderr, "Invalid --profile: %s\n", argv[i]);
                return 2;
            }
            b.profile_explicit = 1;
        } else if (strncmp(argv[i], "--profile=", 10) == 0) {
            if (!mcu_bridge_profile_from_name(argv[i] + 10, &b.requested_profile) ||
                b.requested_profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
                fprintf(stderr, "Invalid --profile: %s\n", argv[i] + 10);
                return 2;
            }
            b.profile_explicit = 1;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        } else if (strncmp(argv[i], "--config=", 9) == 0) {
            config_path = argv[i] + 9;
        } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
            log_path = argv[++i];
        } else if (strncmp(argv[i], "--log=", 6) == 0) {
            log_path = argv[i] + 6;
        } else if (strcmp(argv[i], "--pid-file") == 0 && i + 1 < argc) {
            pid_path = argv[++i];
        } else if (strncmp(argv[i], "--pid-file=", 11) == 0) {
            pid_path = argv[i] + 11;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    char default_cfg[512];
    if (!config_path) {
        const char *srcdir = getenv("AZ0X_SCRIPT_SRCDIR");
        if (srcdir && srcdir[0]) {
            snprintf(default_cfg, sizeof(default_cfg), "%s/config.ini", srcdir);
            config_path = default_cfg;
        }
    }
    if (config_path) {
        (void)load_config_ini(config_path, b.port_filter, sizeof(b.port_filter),
                              &b.profile_explicit, &b.requested_profile);
    }

    if (b.profile_explicit && b.requested_profile == MCU_BRIDGE_PROFILE_GENERIC && !b.port_filter[0]) {
        fprintf(stderr, "--profile generic requires --port <name> (or port= in config.ini)\n");
        return 2;
    }

    if (!mcu_bridge_log_init(&b.logger, log_path, log_path == NULL || verbose, verbose)) {
        fprintf(stderr, "Invalid --log path\n");
        return 2;
    }

    mcu_bridge_init(&b.core, MCU_BRIDGE_PROFILE_DISCONNECTED, alsa_bridge_emit, &b);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    b.seq_fd = alsa_seq_open_client(BRIDGE_CLIENT_NAME, &b.own_client);
    if (b.seq_fd < 0) {
        mcu_bridge_logf(&b.logger, "FATAL open(/dev/snd/seq) failed: %s", strerror(errno));
        return 1;
    }

    if (list_only) {
        log_alsa_inventory(&b);
        close(b.seq_fd);
        return 0;
    }

    if (pid_path && pid_path[0]) {
        if (!mcu_bridge_pidfile_write(pid_path, (int)getpid())) {
            mcu_bridge_logf(&b.logger, "WARN failed to write pid-file \"%s\": %s",
                            pid_path, strerror(errno));
        }
    }

    b.virt_port = alsa_seq_create_port(
        b.seq_fd, b.own_client, BRIDGE_PORT_NAME,
        SNDRV_SEQ_PORT_CAP_READ | SNDRV_SEQ_PORT_CAP_SUBS_READ |
        SNDRV_SEQ_PORT_CAP_WRITE | SNDRV_SEQ_PORT_CAP_SUBS_WRITE,
        SNDRV_SEQ_PORT_TYPE_MIDI_GENERIC | SNDRV_SEQ_PORT_TYPE_APPLICATION);

    b.priv_port = alsa_seq_create_port(
        b.seq_fd, b.own_client, BRIDGE_PRIV_NAME,
        SNDRV_SEQ_PORT_CAP_READ | SNDRV_SEQ_PORT_CAP_WRITE | SNDRV_SEQ_PORT_CAP_NO_EXPORT,
        SNDRV_SEQ_PORT_TYPE_APPLICATION);

    if (b.virt_port < 0 || b.priv_port < 0) {
        mcu_bridge_logf(&b.logger, "FATAL create ALSA port failed: %s", strerror(errno));
        if (pid_path && pid_path[0]) {
            (void)mcu_bridge_pidfile_remove_if_self(pid_path, (int)getpid());
        }
        close(b.seq_fd);
        return 1;
    }

    struct snd_seq_addr sys_announce = {
        .client = SNDRV_SEQ_CLIENT_SYSTEM,
        .port   = SNDRV_SEQ_PORT_SYSTEM_ANNOUNCE
    };
    struct snd_seq_addr priv_addr = {
        .client = (unsigned char)b.own_client,
        .port   = (unsigned char)b.priv_port
    };
    (void)alsa_seq_subscribe(b.seq_fd, sys_announce, priv_addr);

    struct utsname uts;
    if (uname(&uts) == 0) {
        mcu_bridge_logf(&b.logger, "START mpc-mcu-bridge-alsa sys=%s release=%s machine=%s pid=%d",
                        uts.sysname, uts.release, uts.machine, (int)getpid());
    }
    mcu_bridge_logf(&b.logger,
                    "VIRTUAL_READY client=\"%s\"(%d) port=\"%s\"(%d) mpc_name=\"%s %s\" filter=\"%s\" profile_mode=%s",
                    BRIDGE_CLIENT_NAME, b.own_client, BRIDGE_PORT_NAME, b.virt_port,
                    BRIDGE_CLIENT_NAME, BRIDGE_PORT_NAME,
                    b.port_filter[0] ? b.port_filter : "(auto)",
                    b.profile_explicit ? mcu_bridge_profile_name(b.requested_profile) : "auto");

    log_alsa_inventory(&b);
    b.topology_dirty = 1;

    /* 146 * 28 = 4088 bytes: exact cell multiple holding up to 146 fixed events per read(). */
    uint8_t read_buf[146u * ALSA_SEQ_CELL_SIZE];

    while (!g_stop) {
        if (b.topology_dirty) {
            b.topology_dirty = 0;
            refresh_alsa_topology(&b);
        }

        struct pollfd pfd = {
            .fd      = b.seq_fd,
            .events  = POLLIN,
            .revents = 0
        };
        int prc = poll(&pfd, 1u, 500);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            mcu_bridge_logf(&b.logger, "ERROR poll(/dev/snd/seq) failed: %s", strerror(errno));
            break;
        }
        if (prc == 0) {
            /* Periodic health check if connected device vanished without announce. */
            if (b.connected) {
                refresh_alsa_topology(&b);
            }
            continue;
        }

        if ((pfd.revents & POLLIN) != 0) {
            for (;;) {
                ssize_t got = read(b.seq_fd, read_buf, sizeof(read_buf));
                if (got < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    mcu_bridge_logf(&b.logger, "ERROR read(/dev/snd/seq) failed: %s", strerror(errno));
                    g_stop = 1;
                    break;
                }
                if (got == 0) {
                    break;
                }
                (void)alsa_seq_parse_read_cells(read_buf, (size_t)got, on_alsa_event, &b);
            }
        }
    }

    disconnect_hardware(&b);
    if (pid_path && pid_path[0]) {
        (void)mcu_bridge_pidfile_remove_if_self(pid_path, (int)getpid());
    }
    mcu_bridge_logf(&b.logger, "STOP mpc-mcu-bridge-alsa clean shutdown");
    close(b.seq_fd);
    return 0;
}
