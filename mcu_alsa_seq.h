/* Direct Linux kernel /dev/snd/seq UAPI helpers for static armhf/aarch64 builds.
 * Zero libasound or dynamic shared-library dependencies.
 */
#ifndef MPCLEARN_MCU_ALSA_SEQ_H
#define MPCLEARN_MCU_ALSA_SEQ_H

#include <errno.h>
#include <fcntl.h>
#include <sound/asequencer.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

_Static_assert(sizeof(struct snd_seq_event) == 28u,
               "Linux ALSA snd_seq_event header must be 28 bytes on 32-bit and 64-bit");
_Static_assert(offsetof(struct snd_seq_event, data) == 16u,
               "Linux ALSA snd_seq_event.data offset must be 16 bytes");

#define ALSA_SEQ_CELL_SIZE 28u
#define ALSA_SEQ_MAX_SYSEX 256u

static inline int alsa_seq_addr_equal(struct snd_seq_addr a, struct snd_seq_addr b) {
    return a.client == b.client && a.port == b.port;
}

static inline int alsa_seq_open_client(const char *client_name, int *out_client_id) {
    int fd = open("/dev/snd/seq", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    int cid = -1;
    if (ioctl(fd, SNDRV_SEQ_IOCTL_CLIENT_ID, &cid) < 0 || cid < 0) {
        close(fd);
        return -1;
    }
    struct snd_seq_client_info cinfo;
    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.client = cid;
    if (ioctl(fd, SNDRV_SEQ_IOCTL_GET_CLIENT_INFO, &cinfo) < 0) {
        close(fd);
        return -1;
    }
    memset(cinfo.name, 0, sizeof(cinfo.name));
    if (client_name) {
        size_t n = strlen(client_name);
        if (n >= sizeof(cinfo.name)) {
            n = sizeof(cinfo.name) - 1u;
        }
        memcpy(cinfo.name, client_name, n);
    }
    cinfo.type = USER_CLIENT;
    if (ioctl(fd, SNDRV_SEQ_IOCTL_SET_CLIENT_INFO, &cinfo) < 0) {
        close(fd);
        return -1;
    }

    /* Ensure generous input/output event pool headroom for SysEx + motor bursts. */
    struct snd_seq_client_pool pool;
    memset(&pool, 0, sizeof(pool));
    pool.client = cid;
    if (ioctl(fd, SNDRV_SEQ_IOCTL_GET_CLIENT_POOL, &pool) == 0) {
        if (pool.input_pool < 1024)  pool.input_pool  = 1024;
        if (pool.output_pool < 1024) pool.output_pool = 1024;
        (void)ioctl(fd, SNDRV_SEQ_IOCTL_SET_CLIENT_POOL, &pool);
    }

    if (out_client_id) {
        *out_client_id = cid;
    }
    return fd;
}

static inline int alsa_seq_create_port(int fd,
                                       int client_id,
                                       const char *port_name,
                                       unsigned int capability,
                                       unsigned int type) {
    struct snd_seq_port_info pinfo;
    memset(&pinfo, 0, sizeof(pinfo));
    pinfo.addr.client   = (unsigned char)client_id;
    pinfo.capability    = capability;
    pinfo.type          = type;
    pinfo.midi_channels = 16;
    if (port_name) {
        size_t n = strlen(port_name);
        if (n >= sizeof(pinfo.name)) {
            n = sizeof(pinfo.name) - 1u;
        }
        memcpy(pinfo.name, port_name, n);
    }
    if (ioctl(fd, SNDRV_SEQ_IOCTL_CREATE_PORT, &pinfo) < 0) {
        return -1;
    }
    return (int)pinfo.addr.port;
}

static inline int alsa_seq_subscribe(int fd, struct snd_seq_addr sender, struct snd_seq_addr dest) {
    struct snd_seq_port_subscribe sub;
    memset(&sub, 0, sizeof(sub));
    sub.sender = sender;
    sub.dest   = dest;
    return ioctl(fd, SNDRV_SEQ_IOCTL_SUBSCRIBE_PORT, &sub) == 0 ? 1 : 0;
}

static inline int alsa_seq_unsubscribe(int fd, struct snd_seq_addr sender, struct snd_seq_addr dest) {
    struct snd_seq_port_subscribe sub;
    memset(&sub, 0, sizeof(sub));
    sub.sender = sender;
    sub.dest   = dest;
    return ioctl(fd, SNDRV_SEQ_IOCTL_UNSUBSCRIBE_PORT, &sub) == 0 ? 1 : 0;
}

/* Encodes one discrete MIDI message into a /dev/snd/seq write() buffer:
 * - Fixed events occupy 28 bytes (sizeof(struct snd_seq_event)).
 * - Variable SysEx occupies 28 + len bytes (unpadded on write(), per libasound/seq_clientmgr.c).
 * - Pitch Bend uses ALSA signed range -8192 .. +8191 (raw_14bit - 8192).
 * - When note_off_as_zero_note_on != 0 (physical MCU LED output), Note Off (0x80)
 *   is emitted as NOTEON velocity 0 (0x90 nn 00 MCU Note Bang LED off).
 */
static inline size_t alsa_seq_encode_midi(uint8_t out_buf[ALSA_SEQ_CELL_SIZE + ALSA_SEQ_MAX_SYSEX],
                                          struct snd_seq_addr source,
                                          struct snd_seq_addr dest,
                                          int note_off_as_zero_note_on,
                                          const uint8_t *bytes,
                                          size_t len) {
    if (!out_buf || !bytes || len == 0u) {
        return 0u;
    }

    struct snd_seq_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.queue  = SNDRV_SEQ_QUEUE_DIRECT;
    ev.source = source;
    ev.dest   = dest;

    if (bytes[0] == 0xF0u) {
        if (len > ALSA_SEQ_MAX_SYSEX) {
            return 0u;
        }
        ev.type         = SNDRV_SEQ_EVENT_SYSEX;
        ev.flags        = SNDRV_SEQ_EVENT_LENGTH_VARIABLE;
        ev.data.ext.len = (unsigned int)len;
        ev.data.ext.ptr = NULL;
        memcpy(out_buf, &ev, ALSA_SEQ_CELL_SIZE);
        memcpy(out_buf + ALSA_SEQ_CELL_SIZE, bytes, len);
        return ALSA_SEQ_CELL_SIZE + len;
    }

    if (len != 3u) {
        return 0u;
    }

    uint8_t status = bytes[0];
    uint8_t type   = status & 0xF0u;
    uint8_t chan   = status & 0x0Fu;
    uint8_t d1     = bytes[1] & 0x7Fu;
    uint8_t d2     = bytes[2] & 0x7Fu;

    ev.flags = SNDRV_SEQ_EVENT_LENGTH_FIXED;

    if (type == 0x80u || (type == 0x90u && d2 == 0u)) {
        if (note_off_as_zero_note_on) {
            ev.type               = SNDRV_SEQ_EVENT_NOTEON;
            ev.data.note.channel  = chan;
            ev.data.note.note     = d1;
            ev.data.note.velocity = 0u;
        } else {
            ev.type               = SNDRV_SEQ_EVENT_NOTEOFF;
            ev.data.note.channel  = chan;
            ev.data.note.note     = d1;
            ev.data.note.velocity = 0u;
        }
    } else if (type == 0x90u) {
        ev.type               = SNDRV_SEQ_EVENT_NOTEON;
        ev.data.note.channel  = chan;
        ev.data.note.note     = d1;
        ev.data.note.velocity = d2;
    } else if (type == 0xB0u) {
        ev.type                 = SNDRV_SEQ_EVENT_CONTROLLER;
        ev.data.control.channel = chan;
        ev.data.control.param   = d1;
        ev.data.control.value   = (int)d2;
    } else if (type == 0xE0u) {
        int raw14 = ((int)d2 << 7) | (int)d1;
        ev.type                 = SNDRV_SEQ_EVENT_PITCHBEND;
        ev.data.control.channel = chan;
        ev.data.control.value   = raw14 - 8192;
    } else {
        return 0u;
    }

    memcpy(out_buf, &ev, ALSA_SEQ_CELL_SIZE);
    return ALSA_SEQ_CELL_SIZE;
}

static inline int alsa_seq_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 0;
        }
        if (n == 0) {
            return 0;
        }
        off += (size_t)n;
    }
    return 1;
}

typedef void (*AlsaSeqEventCallback)(void *ctx,
                                     const struct snd_seq_event *ev,
                                     const uint8_t *var_payload,
                                     size_t var_len);

/* Parses a raw /dev/snd/seq read() buffer consisting of 28-byte sequencer cells.
 * Variable-length events (SNDRV_SEQ_EVENT_LENGTH_VARIABLE) consume 1 header cell
 * plus ((ext.len + 27) / 28) payload cells in the kernel FIFO read output.
 */
static inline int alsa_seq_parse_read_cells(const uint8_t *buf,
                                            size_t buf_len,
                                            AlsaSeqEventCallback cb,
                                            void *ctx) {
    if (!buf || (buf_len % ALSA_SEQ_CELL_SIZE) != 0u) {
        return 0;
    }
    size_t total_cells = buf_len / ALSA_SEQ_CELL_SIZE;
    size_t cell = 0u;

    while (cell < total_cells) {
        struct snd_seq_event ev;
        memcpy(&ev, buf + cell * ALSA_SEQ_CELL_SIZE, ALSA_SEQ_CELL_SIZE);
        cell++;

        unsigned char len_mode = ev.flags & SNDRV_SEQ_EVENT_LENGTH_MASK;
        if (len_mode == SNDRV_SEQ_EVENT_LENGTH_VARIABLE) {
            size_t ext_len     = (size_t)ev.data.ext.len;
            size_t extra_cells = (ext_len + (ALSA_SEQ_CELL_SIZE - 1u)) / ALSA_SEQ_CELL_SIZE;
            if (extra_cells > total_cells - cell) {
                return 0; /* Truncated variable event cell run */
            }
            const uint8_t *payload = buf + cell * ALSA_SEQ_CELL_SIZE;
            cell += extra_cells;
            if (cb) {
                cb(ctx, &ev, payload, ext_len);
            }
        } else if (len_mode == SNDRV_SEQ_EVENT_LENGTH_FIXED) {
            if (cb) {
                cb(ctx, &ev, NULL, 0u);
            }
        } else {
            /* VARUSR is not emitted by kernel /dev/snd/seq read(). */
            return 0;
        }
    }
    return 1;
}

/* Converts a single ALSA MIDI event (fixed or variable SysEx) to raw MIDI 1.0 wire bytes. */
static inline size_t alsa_seq_event_to_midi(const struct snd_seq_event *ev,
                                            const uint8_t *var_payload,
                                            size_t var_len,
                                            uint8_t out_midi[ALSA_SEQ_MAX_SYSEX]) {
    if (!ev || !out_midi) {
        return 0u;
    }
    switch (ev->type) {
        case SNDRV_SEQ_EVENT_NOTEON:
            if (ev->data.note.channel >= 16u || ev->data.note.note >= 128u ||
                ev->data.note.velocity >= 128u) {
                return 0u;
            }
            out_midi[0] = (uint8_t)(0x90u | ev->data.note.channel);
            out_midi[1] = ev->data.note.note;
            out_midi[2] = ev->data.note.velocity;
            return 3u;

        case SNDRV_SEQ_EVENT_NOTEOFF:
            if (ev->data.note.channel >= 16u || ev->data.note.note >= 128u) {
                return 0u;
            }
            out_midi[0] = (uint8_t)(0x80u | ev->data.note.channel);
            out_midi[1] = ev->data.note.note;
            out_midi[2] = (ev->data.note.velocity < 128u) ? ev->data.note.velocity : 0u;
            return 3u;

        case SNDRV_SEQ_EVENT_CONTROLLER:
            if (ev->data.control.channel >= 16u || ev->data.control.param >= 128u ||
                ev->data.control.value < 0 || ev->data.control.value >= 128) {
                return 0u;
            }
            out_midi[0] = (uint8_t)(0xB0u | ev->data.control.channel);
            out_midi[1] = (uint8_t)ev->data.control.param;
            out_midi[2] = (uint8_t)ev->data.control.value;
            return 3u;

        case SNDRV_SEQ_EVENT_PITCHBEND: {
            if (ev->data.control.channel >= 16u ||
                ev->data.control.value < -8192 || ev->data.control.value > 8191) {
                return 0u;
            }
            unsigned raw14 = (unsigned)(ev->data.control.value + 8192);
            out_midi[0] = (uint8_t)(0xE0u | ev->data.control.channel);
            out_midi[1] = (uint8_t)(raw14 & 0x7Fu);
            out_midi[2] = (uint8_t)((raw14 >> 7) & 0x7Fu);
            return 3u;
        }

        case SNDRV_SEQ_EVENT_SYSEX:
            if (!var_payload || var_len == 0u || var_len > ALSA_SEQ_MAX_SYSEX) {
                return 0u;
            }
            memcpy(out_midi, var_payload, var_len);
            return var_len;

        default:
            return 0u;
    }
}

#endif /* MPCLEARN_MCU_ALSA_SEQ_H */
