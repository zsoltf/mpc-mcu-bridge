/* Stateless MIDI translation & packet-framing core for MPC MCU Bridge. */
#include "mcu_bridge_core.h"

#include <string.h>

#define MCU_MSB_UNLATCHED 0xFFu

static const McuBridgeProfileInfo k_profiles[] = {
    [MCU_BRIDGE_PROFILE_DISCONNECTED] = {
        .name             = "disconnected",
        .capabilities     = 0u,
        .raw_fader_echo   = 0u,
        .master_input_max = 0u,
        .default_client   = NULL,
        .default_port     = NULL
    },
    [MCU_BRIDGE_PROFILE_XTOUCH] = {
        .name             = "xtouch",
        .capabilities     = MCU_BRIDGE_CAP_MASTER_INPUT | MCU_BRIDGE_CAP_GLOBAL |
                            MCU_BRIDGE_CAP_JOG | MCU_BRIDGE_CAP_LCD |
                            MCU_BRIDGE_CAP_TIME | MCU_BRIDGE_CAP_METERS |
                            MCU_BRIDGE_CAP_COLOR | MCU_BRIDGE_CAP_STRIP_FADER |
                            MCU_BRIDGE_CAP_STRIP_MOTOR | MCU_BRIDGE_CAP_MASTER_MOTOR |
                            MCU_BRIDGE_CAP_TOUCH,
        .raw_fader_echo   = 0u,
        .master_input_max = 16383u,
        .default_client   = "X-Touch",
        .default_port     = "X-TOUCH_INT"
    },
    [MCU_BRIDGE_PROFILE_GENERIC] = {
        .name             = "generic",
        .capabilities     = MCU_BRIDGE_CAP_MASTER_INPUT | MCU_BRIDGE_CAP_GLOBAL |
                            MCU_BRIDGE_CAP_JOG | MCU_BRIDGE_CAP_LCD |
                            MCU_BRIDGE_CAP_TIME | MCU_BRIDGE_CAP_STRIP_FADER |
                            MCU_BRIDGE_CAP_STRIP_MOTOR | MCU_BRIDGE_CAP_MASTER_MOTOR |
                            MCU_BRIDGE_CAP_TOUCH,
        .raw_fader_echo   = 1u,
        .master_input_max = 16383u,
        .default_client   = NULL,
        .default_port     = NULL
    },
    [MCU_BRIDGE_PROFILE_XTOUCH_MINI] = {
        .name             = "xtouch-mini",
        .capabilities     = MCU_BRIDGE_CAP_MASTER_INPUT | MCU_BRIDGE_CAP_GLOBAL,
        .raw_fader_echo   = 0u,
        .master_input_max = 16256u,
        .default_client   = "X-TOUCH MINI",
        .default_port     = "X-TOUCH MINI MIDI 1"
    }
};

static int profile_valid(McuBridgeProfile profile) {
    return (unsigned)profile <= (unsigned)MCU_BRIDGE_PROFILE_XTOUCH_MINI;
}

const McuBridgeProfileInfo *mcu_bridge_profile_info(McuBridgeProfile profile) {
    if (!profile_valid(profile)) {
        return &k_profiles[MCU_BRIDGE_PROFILE_DISCONNECTED];
    }
    return &k_profiles[(unsigned)profile];
}

const char *mcu_bridge_profile_name(McuBridgeProfile profile) {
    return mcu_bridge_profile_info(profile)->name;
}

int mcu_bridge_profile_from_name(const char *name, McuBridgeProfile *out_profile) {
    if (!name || !out_profile) {
        return 0;
    }
    for (unsigned i = 0; i <= (unsigned)MCU_BRIDGE_PROFILE_XTOUCH_MINI; i++) {
        if (strcmp(name, k_profiles[i].name) == 0) {
            *out_profile = (McuBridgeProfile)i;
            return 1;
        }
    }
    return 0;
}

unsigned mcu_bridge_profile_capabilities(McuBridgeProfile profile) {
    return mcu_bridge_profile_info(profile)->capabilities;
}

int mcu_bridge_led_note_supported(McuBridgeProfile profile, unsigned channel, unsigned note) {
    if (channel != 0u || note > 127u) {
        return 0;
    }
    if (profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
        return 0;
    }
    if (profile == MCU_BRIDGE_PROFILE_XTOUCH_MINI) {
        return (note >= 40u && note <= 45u) || (note >= 86u && note <= 95u);
    }
    return profile_valid(profile);
}

uint16_t mcu_bridge_scale_master_input(McuBridgeProfile profile, uint16_t raw_14bit) {
    if (raw_14bit > 16383u) {
        raw_14bit = 16383u;
    }
    if (profile == MCU_BRIDGE_PROFILE_XTOUCH_MINI) {
        uint32_t scaled = ((uint32_t)raw_14bit * 16383u + 8128u) / 16256u;
        return (uint16_t)(scaled > 16383u ? 16383u : scaled);
    }
    return raw_14bit;
}

static void emit_msg3(McuBridgeCore *core, McuBridgePort port, uint8_t b0, uint8_t b1, uint8_t b2) {
    if (!core || !core->emit) {
        return;
    }
    uint8_t msg[3] = { b0, b1, b2 };
    core->emit(core->user_data, port, msg, 3u);
}

static void emit_bytes(McuBridgeCore *core, McuBridgePort port, const uint8_t *bytes, size_t len) {
    if (!core || !core->emit || !bytes || len == 0u) {
        return;
    }
    core->emit(core->user_data, port, bytes, len);
}

static void stream_reset(McuBridgeMidiStream *s) {
    memset(s, 0, sizeof(*s));
}

void mcu_bridge_reset_streams(McuBridgeCore *core) {
    if (!core) {
        return;
    }
    memset(core->lua_fader_msb, MCU_MSB_UNLATCHED, sizeof(core->lua_fader_msb));
    stream_reset(&core->phys_stream);
    stream_reset(&core->virt_stream);
}

void mcu_bridge_init(McuBridgeCore *core,
                     McuBridgeProfile initial_profile,
                     McuBridgeEmitFn emit,
                     void *user_data) {
    if (!core) {
        return;
    }
    memset(core, 0, sizeof(*core));
    core->profile   = profile_valid(initial_profile) ? initial_profile : MCU_BRIDGE_PROFILE_DISCONNECTED;
    core->emit      = emit;
    core->user_data = user_data;
    mcu_bridge_reset_streams(core);
}

void mcu_bridge_set_profile(McuBridgeCore *core, McuBridgeProfile profile) {
    if (!core) {
        return;
    }
    if (!profile_valid(profile)) {
        profile = MCU_BRIDGE_PROFILE_DISCONNECTED;
    }
    mcu_bridge_reset_streams(core);
    core->profile = profile;
    emit_msg3(core, MCU_BRIDGE_PORT_VIRTUAL, 0xB1u, MCU_BRIDGE_PROFILE_CC, (uint8_t)profile);
}

/* Validates F0 00 00 66 ... F7 framing and 7-bit payload integrity. */
static int is_valid_mackie_sysex(const uint8_t *sysex, size_t len) {
    if (!sysex || len < 6u || len > MCU_BRIDGE_SYSEX_MAX) {
        return 0;
    }
    if (sysex[0] != 0xF0u || sysex[len - 1u] != 0xF7u) {
        return 0;
    }
    if (sysex[1] != 0x00u || sysex[2] != 0x00u || sysex[3] != 0x66u) {
        return 0;
    }
    for (size_t i = 1u; i + 1u < len; i++) {
        if ((sysex[i] & 0x80u) != 0u) {
            return 0;
        }
    }
    return 1;
}

void mcu_bridge_handle_physical_msg(McuBridgeCore *core, uint8_t status, uint8_t data1, uint8_t data2) {
    if (!core || core->profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
        return;
    }
    if ((data1 & 0x80u) != 0u || (data2 & 0x80u) != 0u) {
        return;
    }

    uint8_t type = status & 0xF0u;
    uint8_t chan = status & 0x0Fu;

    /* Motorized/master faders: Pitch Bend 0xE0..0xE8 -> Channel 2 CC s (MSB) + CC s+32 (LSB). */
    if (type == 0xE0u && chan < MCU_BRIDGE_STRIPS) {
        uint16_t raw = (uint16_t)(((uint16_t)data2 << 7) | (uint16_t)data1);
        uint16_t out = (chan == 8u) ? mcu_bridge_scale_master_input(core->profile, raw) : raw;
        uint8_t msb  = (uint8_t)((out >> 7) & 0x7Fu);
        uint8_t lsb  = (uint8_t)(out & 0x7Fu);

        emit_msg3(core, MCU_BRIDGE_PORT_VIRTUAL, 0xB1u, chan, msb);
        emit_msg3(core, MCU_BRIDGE_PORT_VIRTUAL, 0xB1u, (uint8_t)(chan + 32u), lsb);

        if (mcu_bridge_profile_info(core->profile)->raw_fader_echo) {
            emit_msg3(core, MCU_BRIDGE_PORT_PHYSICAL, status, data1, data2);
        }
        return;
    }

    /* Channel 1 (0) MCU notes and CCs forward unchanged to virtual port. */
    if (chan == 0u && (type == 0x80u || type == 0x90u || type == 0xB0u)) {
        emit_msg3(core, MCU_BRIDGE_PORT_VIRTUAL, status, data1, data2);
        return;
    }

    /* Drop all non-MCU channel/message traffic. */
}

void mcu_bridge_handle_physical_sysex(McuBridgeCore *core, const uint8_t *sysex, size_t len) {
    if (!core || core->profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
        return;
    }
    if (!is_valid_mackie_sysex(sysex, len)) {
        return;
    }
    emit_bytes(core, MCU_BRIDGE_PORT_VIRTUAL, sysex, len);
}

void mcu_bridge_handle_virtual_msg(McuBridgeCore *core, uint8_t status, uint8_t data1, uint8_t data2) {
    if (!core) {
        return;
    }
    if ((data1 & 0x80u) != 0u || (data2 & 0x80u) != 0u) {
        return;
    }

    /* Channel 2 (0xB1): Lua <-> Bridge 14-bit motor fader & profile handshake lane. */
    if (status == 0xB1u) {
        if (data1 == MCU_BRIDGE_PROFILE_CC && data2 == MCU_BRIDGE_PROFILE_QUERY_VAL) {
            emit_msg3(core, MCU_BRIDGE_PORT_VIRTUAL, 0xB1u, MCU_BRIDGE_PROFILE_CC, (uint8_t)core->profile);
            return;
        }
        if (core->profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
            return;
        }
        if (data1 < MCU_BRIDGE_STRIPS) {
            core->lua_fader_msb[data1] = data2;
            return;
        }
        if (data1 >= 32u && data1 < 32u + MCU_BRIDGE_STRIPS) {
            unsigned strip = (unsigned)(data1 - 32u);
            uint8_t msb = core->lua_fader_msb[strip];
            if (msb != MCU_MSB_UNLATCHED) {
                core->lua_fader_msb[strip] = MCU_MSB_UNLATCHED;
                unsigned caps = mcu_bridge_profile_capabilities(core->profile);
                unsigned motor_cap = (strip == 8u) ? MCU_BRIDGE_CAP_MASTER_MOTOR : MCU_BRIDGE_CAP_STRIP_MOTOR;
                if ((caps & motor_cap) != 0u) {
                    emit_msg3(core, MCU_BRIDGE_PORT_PHYSICAL, (uint8_t)(0xE0u + strip), data2, msb);
                }
            }
            return;
        }
        return;
    }

    if (core->profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
        return;
    }

    /* Channel 1 (0x80, 0x90) LED note feedback. */
    if (status == 0x80u || status == 0x90u) {
        if (mcu_bridge_led_note_supported(core->profile, 0u, data1)) {
            emit_msg3(core, MCU_BRIDGE_PORT_PHYSICAL, status, data1, data2);
        }
        return;
    }

    /* Channel 1 (0xB0) V-Pot rings (48..55) and 7-segment display (64..75). */
    if (status == 0xB0u) {
        if (core->profile == MCU_BRIDGE_PROFILE_XTOUCH_MINI) {
            /* Mini supports V-Pot LED rings (CC 48..55), not 7-segment display CCs. */
            if (data1 >= 48u && data1 <= 55u) {
                emit_msg3(core, MCU_BRIDGE_PORT_PHYSICAL, status, data1, data2);
            }
            return;
        }
        emit_msg3(core, MCU_BRIDGE_PORT_PHYSICAL, status, data1, data2);
        return;
    }

    /* Drop all non-MCU output. */
}

void mcu_bridge_handle_virtual_sysex(McuBridgeCore *core, const uint8_t *sysex, size_t len) {
    if (!core || core->profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
        return;
    }
    if (!is_valid_mackie_sysex(sysex, len)) {
        return;
    }

    if (len >= 6u) {
        uint8_t cmd = sysex[5];
        /* X-Touch RGB scribble-strip color extension (F0 00 00 66 14 72 c0..c7 F7). */
        if (cmd == 0x72u && core->profile != MCU_BRIDGE_PROFILE_XTOUCH) {
            return;
        }
        /* LCD / display / meter SysEx blocked on surfaces without MCU_CAP_LCD. */
        if ((mcu_bridge_profile_capabilities(core->profile) & MCU_BRIDGE_CAP_LCD) == 0u &&
            (cmd == 0x12u || cmd == 0x10u || cmd == 0x11u || cmd == 0x20u || cmd == 0x21u)) {
            return;
        }
    }

    emit_bytes(core, MCU_BRIDGE_PORT_PHYSICAL, sysex, len);
}

static unsigned channel_status_data_len(uint8_t status) {
    uint8_t type = status & 0xF0u;
    if (type == 0xC0u || type == 0xD0u) {
        return 1u;
    }
    return 2u;
}

typedef void (*MsgHandlerFn)(McuBridgeCore *core, uint8_t status, uint8_t d1, uint8_t d2);
typedef void (*SysexHandlerFn)(McuBridgeCore *core, const uint8_t *sysex, size_t len);

static void feed_stream(McuBridgeCore *core,
                        McuBridgeMidiStream *s,
                        const uint8_t *bytes,
                        size_t len,
                        MsgHandlerFn on_msg,
                        SysexHandlerFn on_sysex) {
    if (!core || !s || (!bytes && len > 0u)) {
        return;
    }

    for (size_t i = 0u; i < len; i++) {
        uint8_t b = bytes[i];

        /* System Real-Time (0xF8..0xFF): may interleave anywhere without altering
         * running status, partial channel data, or active SysEx assembly. Dropped. */
        if (b >= 0xF8u) {
            continue;
        }

        if (b == 0xF0u) {
            /* Start of SysEx cancels running status and any unclosed prior SysEx. */
            s->running_status = 0u;
            s->data_count     = 0u;
            s->in_sysex       = 1u;
            s->sysex_overflow = 0u;
            s->sysex_buf[0]   = 0xF0u;
            s->sysex_len      = 1u;
            continue;
        }

        if (b == 0xF7u) {
            s->running_status = 0u;
            s->data_count     = 0u;
            if (s->in_sysex && !s->sysex_overflow && s->sysex_len < MCU_BRIDGE_SYSEX_MAX) {
                s->sysex_buf[s->sysex_len++] = 0xF7u;
                uint16_t completed_len = s->sysex_len;
                s->in_sysex       = 0u;
                s->sysex_overflow = 0u;
                s->sysex_len      = 0u;
                on_sysex(core, s->sysex_buf, completed_len);
            } else {
                s->in_sysex       = 0u;
                s->sysex_overflow = 0u;
                s->sysex_len      = 0u;
            }
            continue;
        }

        /* Other System Common status bytes (0xF1..0xF6) clear running status and
         * abort any unclosed SysEx; their trailing data bytes are ignored. */
        if (b >= 0xF1u) {
            s->running_status = 0u;
            s->data_count     = 0u;
            s->in_sysex       = 0u;
            s->sysex_overflow = 0u;
            s->sysex_len      = 0u;
            continue;
        }

        /* Channel Voice status bytes (0x80..0xEF). */
        if ((b & 0x80u) != 0u) {
            s->in_sysex       = 0u;
            s->sysex_overflow = 0u;
            s->sysex_len      = 0u;
            s->running_status = b;
            s->data_count     = 0u;
            continue;
        }

        /* 7-bit data byte (0x00..0x7F). */
        if (s->in_sysex) {
            if (!s->sysex_overflow) {
                /* Reserve 1 byte at end of buffer for closing 0xF7. */
                if (s->sysex_len + 1u < MCU_BRIDGE_SYSEX_MAX) {
                    s->sysex_buf[s->sysex_len++] = b;
                } else {
                    s->sysex_overflow = 1u;
                }
            }
            continue;
        }

        if (s->running_status != 0u) {
            unsigned needed = channel_status_data_len(s->running_status);
            s->data[s->data_count++] = b;
            if (s->data_count >= needed) {
                uint8_t d1 = s->data[0];
                uint8_t d2 = (needed > 1u) ? s->data[1] : 0u;
                s->data_count = 0u;
                on_msg(core, s->running_status, d1, d2);
            }
        }
    }
}

void mcu_bridge_feed_physical_bytes(McuBridgeCore *core, const uint8_t *bytes, size_t len) {
    feed_stream(core, &core->phys_stream, bytes, len,
                mcu_bridge_handle_physical_msg, mcu_bridge_handle_physical_sysex);
}

void mcu_bridge_feed_virtual_bytes(McuBridgeCore *core, const uint8_t *bytes, size_t len) {
    feed_stream(core, &core->virt_stream, bytes, len,
                mcu_bridge_handle_virtual_msg, mcu_bridge_handle_virtual_sysex);
}
