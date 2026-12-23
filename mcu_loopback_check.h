/* Shared Simulated-MCU round-trip state machine for --live-mpc-check
 * across macOS CoreMIDI (mcu-loopback-macos) and Linux ALSA (mcu-loopback-alsa).
 */
#ifndef MPCLEARN_MCU_LOOPBACK_CHECK_H
#define MPCLEARN_MCU_LOOPBACK_CHECK_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum {
    LIVE_PHASE_WAIT_INITIAL_SYNC = 0,
    LIVE_PHASE_WAIT_FADER_LCD    = 1,
    LIVE_PHASE_WAIT_VPOT_RING    = 2,
    LIVE_PHASE_WAIT_FLIP_ON      = 3,
    LIVE_PHASE_WAIT_FLIP_OFF     = 4,
    LIVE_PHASE_WAIT_TRANSPORT_1  = 5,
    LIVE_PHASE_WAIT_TRANSPORT_2  = 6,
    LIVE_PHASE_DONE              = 7
} McuLivePhase;

typedef void (*McuLiveSendFn)(void *ctx, const uint8_t *bytes, size_t len);

typedef struct {
    McuLivePhase phase;
    McuLiveSendFn send_fn;
    void *send_ctx;

    unsigned lcd_sysex_count;
    unsigned rgb_sysex_count;
    unsigned motor_count;
    unsigned ring0_count;

    uint16_t init_fader0;
    uint16_t target_fader0;
    uint16_t last_fader0;
    int got_fader0;
    int got_target_motor0;
    int init_playing;
    int got_transport_led;

    uint8_t last_ring0;
    uint8_t vpot_sent_val;
    uint8_t last_row1_strip0[7];
    int row1_strip0_changed;

    uint8_t sysex_buf[256];
    size_t sysex_len;
    int in_sysex;
    uint8_t running_status;
    uint8_t data[2];
    unsigned data_count;
} McuLiveCheck;

static inline void mcu_live_check_init(McuLiveCheck *mc, McuLiveSendFn send_fn, void *send_ctx) {
    memset(mc, 0, sizeof(*mc));
    mc->phase    = LIVE_PHASE_WAIT_INITIAL_SYNC;
    mc->send_fn  = send_fn;
    mc->send_ctx = send_ctx;
}

static inline void mcu_live_send3(McuLiveCheck *mc, uint8_t b0, uint8_t b1, uint8_t b2) {
    if (!mc || !mc->send_fn) return;
    uint8_t m[3] = { b0, b1, b2 };
    mc->send_fn(mc->send_ctx, m, 3u);
}

static inline void mcu_live_send_fader0(McuLiveCheck *mc, uint16_t pos14) {
    if (pos14 > 16383u) pos14 = 16383u;
    mcu_live_send3(mc, 0x90u, 104u, 127u);
    mcu_live_send3(mc, 0xE0u, (uint8_t)(pos14 & 0x7Fu), (uint8_t)((pos14 >> 7) & 0x7Fu));
    mcu_live_send3(mc, 0x90u, 104u, 0u);
}

static inline void mcu_live_advance(McuLiveCheck *mc) {
    if (mc->phase == LIVE_PHASE_WAIT_INITIAL_SYNC) {
        if (mc->lcd_sysex_count > 0u && mc->rgb_sysex_count > 0u &&
            mc->got_fader0 && mc->got_transport_led) {
            mc->row1_strip0_changed = 0;
            mc->got_target_motor0   = 0;
            mc->target_fader0       = (mc->init_fader0 > 8192u) ? 4096u : 12288u;
            mc->phase               = LIVE_PHASE_WAIT_FADER_LCD;
            mcu_live_send_fader0(mc, mc->target_fader0);
        }
    }
}

static inline void mcu_live_check_fader_phase_done(McuLiveCheck *mc) {
    if (mc->phase == LIVE_PHASE_WAIT_FADER_LCD &&
        mc->row1_strip0_changed && mc->got_target_motor0) {
        /* Restore initial fader 0 level, then test V-Pot 0 turn!
         * Use 16 detents (16/127 = 0.126 > 0.10 ring step): turn CCW (80 = 64+16)
         * when Strip 1 ring is already near max CW (>= 9), otherwise CW (16). */
        mcu_live_send_fader0(mc, mc->init_fader0);
        mc->ring0_count   = 0u;
        mc->vpot_sent_val = ((mc->last_ring0 & 0x0Fu) >= 9u) ? 80u : 16u;
        mc->phase         = LIVE_PHASE_WAIT_VPOT_RING;
        mcu_live_send3(mc, 0xB0u, 16u, mc->vpot_sent_val);
    }
}

static inline void mcu_live_on_sysex(McuLiveCheck *mc, const uint8_t *sx, size_t len) {
    if (len < 7u || sx[0] != 0xF0u || sx[len - 1u] != 0xF7u) return;
    if (sx[1] != 0x00u || sx[2] != 0x00u || sx[3] != 0x66u) return;

    if (sx[5] == 0x72u && len == 15u) {
        mc->rgb_sysex_count++;
        mcu_live_advance(mc);
        return;
    }

    if (sx[5] == 0x12u && len >= 15u) {
        mc->lcd_sysex_count++;
        uint8_t offset = sx[6];
        if (offset == 56u) { /* Strip 0 Row 1 */
            if (memcmp(mc->last_row1_strip0, sx + 7, 7u) != 0) {
                memcpy(mc->last_row1_strip0, sx + 7, 7u);
                mc->row1_strip0_changed = 1;
            }
            mcu_live_check_fader_phase_done(mc);
            if (mc->phase != LIVE_PHASE_WAIT_FADER_LCD) {
                return;
            }
        }
        mcu_live_advance(mc);
    }
}

static inline void mcu_live_on_msg(McuLiveCheck *mc, uint8_t st, uint8_t d1, uint8_t d2) {
    uint8_t type = st & 0xF0u;
    uint8_t chan = st & 0x0Fu;

    if (type == 0xE0u && chan <= 8u) {
        mc->motor_count++;
        uint16_t pos14 = (uint16_t)(((uint16_t)d2 << 7) | (uint16_t)d1);
        if (chan == 0u) {
            mc->last_fader0 = pos14;
            if (!mc->got_fader0) {
                mc->init_fader0 = pos14;
                mc->got_fader0  = 1;
            } else if (mc->phase == LIVE_PHASE_WAIT_FADER_LCD) {
                int diff = (int)pos14 - (int)mc->target_fader0;
                if (diff < 0) diff = -diff;
                if (diff <= 2) {
                    mc->got_target_motor0 = 1;
                }
            }
            mcu_live_check_fader_phase_done(mc);
        }
        mcu_live_advance(mc);
        return;
    }

    if (st == 0xB0u && d1 == 48u) {
        mc->last_ring0 = d2;
        mc->ring0_count++;
        if (mc->phase == LIVE_PHASE_WAIT_VPOT_RING) {
            if (mc->ring0_count == 1u) {
                /* Restore initial Pan via opposite relative delta (preserving non-centered Pan). */
                uint8_t restore_val = (mc->vpot_sent_val >= 64u) ? 16u : 80u;
                mcu_live_send3(mc, 0xB0u, 16u, restore_val);
            } else if (mc->ring0_count >= 2u) {
                /* Restore V-Pot batch drained & ring confirmed -> test FLIP (50)! */
                mc->phase = LIVE_PHASE_WAIT_FLIP_ON;
                mcu_live_send3(mc, 0x90u, 50u, 127u);
                mcu_live_send3(mc, 0x90u, 50u, 0u);
            }
        }
        return;
    }

    if ((st == 0x90u || st == 0x80u)) {
        uint8_t vel = (st == 0x80u) ? 0u : d2;

        if (!mc->got_transport_led && (d1 == 93u || d1 == 94u)) {
            if (d1 == 94u && vel > 0u) {
                mc->init_playing = 1;
                mc->got_transport_led = 1;
            } else if (d1 == 93u && vel > 0u) {
                mc->init_playing = 0;
                mc->got_transport_led = 1;
            }
            mcu_live_advance(mc);
            return;
        }

        if (mc->phase == LIVE_PHASE_WAIT_FLIP_ON && d1 == 50u && vel == 127u) {
            mc->phase = LIVE_PHASE_WAIT_FLIP_OFF;
            mcu_live_send3(mc, 0x90u, 50u, 127u);
            mcu_live_send3(mc, 0x90u, 50u, 0u);
            return;
        }

        if (mc->phase == LIVE_PHASE_WAIT_FLIP_OFF && d1 == 50u && vel == 0u) {
            mc->phase = LIVE_PHASE_WAIT_TRANSPORT_1;
            uint8_t btn = mc->init_playing ? 93u : 94u;
            mcu_live_send3(mc, 0x90u, btn, 127u);
            mcu_live_send3(mc, 0x90u, btn, 0u);
            return;
        }

        if (mc->phase == LIVE_PHASE_WAIT_TRANSPORT_1) {
            uint8_t expect_note = mc->init_playing ? 93u : 94u;
            if (d1 == expect_note && vel == 127u) {
                mc->phase = LIVE_PHASE_WAIT_TRANSPORT_2;
                uint8_t restore_btn = mc->init_playing ? 94u : 93u;
                mcu_live_send3(mc, 0x90u, restore_btn, 127u);
                mcu_live_send3(mc, 0x90u, restore_btn, 0u);
                return;
            }
        }

        if (mc->phase == LIVE_PHASE_WAIT_TRANSPORT_2) {
            uint8_t expect_note = mc->init_playing ? 94u : 93u;
            if (d1 == expect_note && vel == 127u) {
                mc->phase = LIVE_PHASE_DONE;
                return;
            }
        }
    }
}

static inline void mcu_live_feed_bytes(McuLiveCheck *mc, const uint8_t *bytes, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = bytes[i];
        if (b >= 0xF8u) continue;
        if (b == 0xF0u) {
            mc->in_sysex       = 1;
            mc->sysex_buf[0]   = 0xF0u;
            mc->sysex_len      = 1u;
            mc->running_status = 0u;
            mc->data_count     = 0u;
            continue;
        }
        if (b == 0xF7u) {
            if (mc->in_sysex && mc->sysex_len < sizeof(mc->sysex_buf)) {
                mc->sysex_buf[mc->sysex_len++] = 0xF7u;
                size_t slen = mc->sysex_len;
                mc->in_sysex  = 0;
                mc->sysex_len = 0u;
                mcu_live_on_sysex(mc, mc->sysex_buf, slen);
            } else {
                mc->in_sysex  = 0;
                mc->sysex_len = 0u;
            }
            continue;
        }
        if (b >= 0xF1u) {
            mc->in_sysex       = 0;
            mc->running_status = 0u;
            mc->data_count     = 0u;
            continue;
        }
        if ((b & 0x80u) != 0u) {
            mc->in_sysex       = 0;
            mc->running_status = b;
            mc->data_count     = 0u;
            continue;
        }
        if (mc->in_sysex) {
            if (mc->sysex_len + 1u < sizeof(mc->sysex_buf)) {
                mc->sysex_buf[mc->sysex_len++] = b;
            } else {
                mc->in_sysex = 0;
            }
            continue;
        }
        if (mc->running_status != 0u) {
            uint8_t type = mc->running_status & 0xF0u;
            unsigned need = (type == 0xC0u || type == 0xD0u) ? 1u : 2u;
            mc->data[mc->data_count++] = b;
            if (mc->data_count >= need) {
                uint8_t d1 = mc->data[0];
                uint8_t d2 = (need > 1u) ? mc->data[1] : 0u;
                mc->data_count = 0u;
                mcu_live_on_msg(mc, mc->running_status, d1, d2);
            }
        }
    }
}

#endif /* MPCLEARN_MCU_LOOPBACK_CHECK_H */
