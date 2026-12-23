/* Unit tests and CLI step driver for mcu_bridge_core. */
#include "mcu_bridge_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAPTURE_CAP 4096u
#define MAX_PKTS 512u

typedef struct {
    uint8_t bytes[CAPTURE_CAP];
    size_t len;
    size_t pkt_offsets[MAX_PKTS];
    size_t pkt_lens[MAX_PKTS];
    size_t pkt_count;
} PortCapture;

typedef struct {
    PortCapture virt;
    PortCapture phys;
} DualCapture;

static unsigned g_checks = 0u;

#define NEED(cond, msg)                                                        \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            exit(1);                                                           \
        }                                                                      \
    } while (0)

static void capture_reset(DualCapture *cap) {
    memset(cap, 0, sizeof(*cap));
}

static void record_emit(void *user_data, McuBridgePort target_port, const uint8_t *bytes, size_t len) {
    DualCapture *cap = (DualCapture *)user_data;
    PortCapture *dst = (target_port == MCU_BRIDGE_PORT_VIRTUAL) ? &cap->virt : &cap->phys;
    NEED(dst->len + len <= CAPTURE_CAP, "capture buffer capacity");
    NEED(dst->pkt_count < MAX_PKTS, "packet array capacity");
    dst->pkt_offsets[dst->pkt_count] = dst->len;
    dst->pkt_lens[dst->pkt_count]    = len;
    dst->pkt_count++;
    memcpy(dst->bytes + dst->len, bytes, len);
    dst->len += len;
}

static void test_profiles_and_metadata(void) {
    McuBridgeProfile p = MCU_BRIDGE_PROFILE_DISCONNECTED;
    NEED(mcu_bridge_profile_from_name("disconnected", &p) && p == MCU_BRIDGE_PROFILE_DISCONNECTED,
         "parse disconnected");
    NEED(mcu_bridge_profile_from_name("xtouch", &p) && p == MCU_BRIDGE_PROFILE_XTOUCH,
         "parse xtouch");
    NEED(mcu_bridge_profile_from_name("generic", &p) && p == MCU_BRIDGE_PROFILE_GENERIC,
         "parse generic");
    NEED(mcu_bridge_profile_from_name("xtouch-mini", &p) && p == MCU_BRIDGE_PROFILE_XTOUCH_MINI,
         "parse xtouch-mini");
    NEED(!mcu_bridge_profile_from_name("unknown", &p), "reject unknown profile");
    NEED(!mcu_bridge_profile_from_name(NULL, &p), "reject null profile name");

    NEED(strcmp(mcu_bridge_profile_name(MCU_BRIDGE_PROFILE_XTOUCH), "xtouch") == 0, "xtouch name");
    NEED(mcu_bridge_profile_info(MCU_BRIDGE_PROFILE_XTOUCH)->raw_fader_echo == 0u, "xtouch servo off");
    NEED(mcu_bridge_profile_info(MCU_BRIDGE_PROFILE_GENERIC)->raw_fader_echo == 1u, "generic servo on");
    NEED(mcu_bridge_profile_info(MCU_BRIDGE_PROFILE_XTOUCH_MINI)->master_input_max == 16256u, "mini master max");
}

static void test_all_9_faders_both_directions(void) {
    static const uint16_t k_positions[] = { 0u, 1u, 8192u, 16256u, 16383u };
    DualCapture cap;
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_XTOUCH, record_emit, &cap);

    for (unsigned strip = 0u; strip < MCU_BRIDGE_STRIPS; strip++) {
        for (size_t i = 0u; i < sizeof(k_positions) / sizeof(k_positions[0]); i++) {
            uint16_t pos = k_positions[i];
            uint8_t lsb  = (uint8_t)(pos & 0x7Fu);
            uint8_t msb  = (uint8_t)((pos >> 7) & 0x7Fu);

            /* Physical -> Virtual (xtouch: servo=off, zero physical echo). */
            capture_reset(&cap);
            uint8_t phys_pb[3] = { (uint8_t)(0xE0u + strip), lsb, msb };
            mcu_bridge_feed_physical_bytes(&core, phys_pb, 3u);
            NEED(cap.phys.len == 0u, "xtouch emits no raw fader servo echo");
            NEED(cap.virt.len == 6u && cap.virt.pkt_count == 2u, "two 3-byte Channel 2 CCs emitted");
            NEED(cap.virt.bytes[0] == 0xB1u && cap.virt.bytes[1] == strip && cap.virt.bytes[2] == msb,
                 "CC s carries MSB");
            NEED(cap.virt.bytes[3] == 0xB1u && cap.virt.bytes[4] == strip + 32u && cap.virt.bytes[5] == lsb,
                 "CC s+32 carries LSB");

            /* Virtual -> Physical motor round-trip using those exact 6 bytes. */
            uint8_t virt_ccs[6];
            memcpy(virt_ccs, cap.virt.bytes, 6u);
            capture_reset(&cap);
            mcu_bridge_feed_virtual_bytes(&core, virt_ccs, 6u);
            NEED(cap.virt.len == 0u, "no virtual echo on motor output");
            NEED(cap.phys.len == 3u && cap.phys.pkt_count == 1u, "one 3-byte motor Pitch Bend emitted");
            NEED(cap.phys.bytes[0] == (uint8_t)(0xE0u + strip) &&
                 cap.phys.bytes[1] == lsb &&
                 cap.phys.bytes[2] == msb,
                 "lossless 14-bit Pitch Bend reconstructed");

            /* Orphan/duplicate LSB without new MSB latch must not re-emit stale Pitch Bend. */
            capture_reset(&cap);
            mcu_bridge_feed_virtual_bytes(&core, virt_ccs + 3, 3u);
            NEED(cap.phys.len == 0u, "unlatched duplicate LSB emits nothing");
        }
    }
}

static void test_generic_servo_and_rgb_filtering(void) {
    DualCapture cap;
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_GENERIC, record_emit, &cap);

    /* Generic MCU echoes incoming physical Pitch Bend back to physical output. */
    for (unsigned strip = 0u; strip < MCU_BRIDGE_STRIPS; strip++) {
        capture_reset(&cap);
        uint8_t pb[3] = { (uint8_t)(0xE0u + strip), 0x00u, 0x40u }; /* 8192 */
        mcu_bridge_feed_physical_bytes(&core, pb, 3u);
        NEED(cap.virt.len == 6u, "generic forwards 14-bit CC pair to virtual");
        NEED(cap.phys.len == 3u && memcmp(cap.phys.bytes, pb, 3u) == 0,
             "generic echoes raw Pitch Bend back to physical");
    }

    /* Outbound RGB SysEx F0 00 00 66 14 72 c0..c7 F7: allowed on xtouch, dropped on generic. */
    static const uint8_t k_rgb[15] = {
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x72,
        1, 2, 3, 4, 5, 6, 7, 0, 0xF7
    };
    static const uint8_t k_lcd[15] = {
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x12,
        0x00, 'D', 'r', 'u', 'm', '1', ' ', ' ', 0xF7
    };

    capture_reset(&cap);
    mcu_bridge_feed_virtual_bytes(&core, k_rgb, sizeof(k_rgb));
    mcu_bridge_feed_virtual_bytes(&core, k_lcd, sizeof(k_lcd));
    NEED(cap.phys.len == sizeof(k_lcd) && memcmp(cap.phys.bytes, k_lcd, sizeof(k_lcd)) == 0,
         "generic drops RGB SysEx while forwarding LCD SysEx");

    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_XTOUCH, record_emit, &cap);
    capture_reset(&cap);
    mcu_bridge_feed_virtual_bytes(&core, k_rgb, sizeof(k_rgb));
    mcu_bridge_feed_virtual_bytes(&core, k_lcd, sizeof(k_lcd));
    NEED(cap.phys.len == sizeof(k_rgb) + sizeof(k_lcd) && cap.phys.pkt_count == 2u,
         "xtouch forwards both RGB SysEx and LCD SysEx");
}

static void test_xtouch_mini_scaling_and_restrictions(void) {
    DualCapture cap;
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_XTOUCH_MINI, record_emit, &cap);

    /* Master fader scaling: 0->0, 8128->8192, 16256->16383, 16383->16383 (clamped). */
    struct { uint16_t raw; uint16_t expected; } cases[] = {
        { 0u,     0u },
        { 1u,     1u },
        { 8128u,  8192u },
        { 16256u, 16383u },
        { 16383u, 16383u }
    };
    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
        capture_reset(&cap);
        uint8_t pb[3] = {
            0xE8u,
            (uint8_t)(cases[i].raw & 0x7Fu),
            (uint8_t)((cases[i].raw >> 7) & 0x7Fu)
        };
        mcu_bridge_feed_physical_bytes(&core, pb, 3u);
        NEED(cap.phys.len == 0u, "mini has no servo echo");
        NEED(cap.virt.len == 6u, "mini master emits Channel 2 CC 8 / CC 40");
        uint16_t got = (uint16_t)(((uint16_t)cap.virt.bytes[2] << 7) | (uint16_t)cap.virt.bytes[5]);
        NEED(got == cases[i].expected, "mini master scaling formula matches specification");
    }

    /* Outbound motor Pitch Bend skipped on Mini. */
    capture_reset(&cap);
    uint8_t motor_pair[12] = {
        0xB1, 0, 0x40, 0xB1, 32, 0x00,
        0xB1, 8, 0x7F, 0xB1, 40, 0x7F
    };
    mcu_bridge_feed_virtual_bytes(&core, motor_pair, sizeof(motor_pair));
    NEED(cap.phys.len == 0u, "mini suppresses motor Pitch Bend output for strips and master");

    /* Outbound LED note restriction per mcu_led_note_supported: only 40..45 and 86..95 pass. */
    capture_reset(&cap);
    unsigned allowed_count = 0u;
    for (unsigned note = 0u; note < 128u; note++) {
        uint8_t msg[3] = { 0x90u, (uint8_t)note, 0x7Fu };
        mcu_bridge_handle_virtual_msg(&core, msg[0], msg[1], msg[2]);
        if ((note >= 40u && note <= 45u) || (note >= 86u && note <= 95u)) {
            allowed_count++;
        }
    }
    NEED(allowed_count == 16u && cap.phys.pkt_count == 16u && cap.phys.len == 48u,
         "mini allows exactly notes 40..45 and 86..95");

    /* Outbound CCs on Mini: V-Pot rings 48..55 pass; 7-segment display 64..75 dropped. */
    capture_reset(&cap);
    for (unsigned cc = 48u; cc <= 55u; cc++) {
        mcu_bridge_handle_virtual_msg(&core, 0xB0u, (uint8_t)cc, 0x06u);
    }
    for (unsigned cc = 64u; cc <= 75u; cc++) {
        mcu_bridge_handle_virtual_msg(&core, 0xB0u, (uint8_t)cc, 0x31u);
    }
    NEED(cap.phys.pkt_count == 8u && cap.phys.bytes[1] == 48u && cap.phys.bytes[22] == 55u,
         "mini forwards V-Pot ring CCs 48..55 and drops 7-segment CCs 64..75");

    /* Outbound LCD and RGB SysEx dropped on Mini. */
    static const uint8_t k_rgb[15] = {
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x72, 7, 7, 7, 7, 7, 7, 7, 7, 0xF7
    };
    static const uint8_t k_lcd[15] = {
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x12, 0, 'T', 'r', 'k', '1', ' ', ' ', ' ', 0xF7
    };
    capture_reset(&cap);
    mcu_bridge_feed_virtual_bytes(&core, k_rgb, sizeof(k_rgb));
    mcu_bridge_feed_virtual_bytes(&core, k_lcd, sizeof(k_lcd));
    NEED(cap.phys.len == 0u, "mini drops LCD and RGB SysEx");
}

static void test_chunked_running_status_realtime_and_sysex_recovery(void) {
    DualCapture cap;
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_XTOUCH, record_emit, &cap);

    /* Single-byte stream containing:
     * 1) Running-status Pitch Bend on strip 0 with interleaved 0xF8 clock & 0xFE active sensing:
     *    E0 00 [F8] 40 (8192), then running status 7F [FE] 7F (16383)
     * 2) Running-status Note On on Ch 0: 90 5E 7F (Play down), 5E 00 (Play up)
     * 3) Malformed unclosed SysEx F0 00 00 66 14 12 00 'A' interrupted by B0 10 01 (V-Pot 1 +1)
     * 4) Valid multi-byte MCU SysEx F0 00 00 66 14 14 'V' '1' '.' '0' '0' F7 with 0xF8 inside!
     */
    static const uint8_t stream[] = {
        0xE0, 0x00, 0xF8, 0x40, 0x7F, 0xFE, 0x7F,
        0x90, 0x5E, 0x7F, 0x5E, 0x00,
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x12, 0x00, 'A',
        0xB0, 0x10, 0x01,
        0xF0, 0x00, 0x00, 0x66, 0x14, 0xF8, 0x14, 'V', '1', '.', '0', '0', 0xF7
    };

    capture_reset(&cap);
    for (size_t i = 0u; i < sizeof(stream); i++) {
        mcu_bridge_feed_physical_bytes(&core, &stream[i], 1u);
    }

    static const uint8_t expected_virt[] = {
        0xB1, 0x00, 0x40, 0xB1, 0x20, 0x00, /* PB 8192 */
        0xB1, 0x00, 0x7F, 0xB1, 0x20, 0x7F, /* PB 16383 via running status */
        0x90, 0x5E, 0x7F,                   /* Play on */
        0x90, 0x5E, 0x00,                   /* Play off via running status */
        0xB0, 0x10, 0x01,                   /* V-Pot 1 +1 after malformed SysEx abort */
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x14, 'V', '1', '.', '0', '0', 0xF7 /* Clean SysEx (0xF8 stripped) */
    };
    NEED(cap.virt.len == sizeof(expected_virt) &&
         memcmp(cap.virt.bytes, expected_virt, sizeof(expected_virt)) == 0,
         "single-byte stream with running status, interleaved realtime, and malformed SysEx recovery");

    /* Oversized SysEx (> 256 bytes) safely discarded, followed by clean Note On recovery. */
    uint8_t huge[320];
    huge[0] = 0xF0u;
    huge[1] = 0x00u;
    huge[2] = 0x00u;
    huge[3] = 0x66u;
    huge[4] = 0x14u;
    huge[5] = 0x12u;
    for (size_t i = 6u; i < 319u; i++) {
        huge[i] = 0x20u;
    }
    huge[319] = 0xF7u;

    capture_reset(&cap);
    for (size_t i = 0u; i < sizeof(huge); i++) {
        mcu_bridge_feed_physical_bytes(&core, &huge[i], 1u);
    }
    uint8_t stop_note[3] = { 0x90u, 0x5Du, 0x7Fu };
    mcu_bridge_feed_physical_bytes(&core, stop_note, 3u);
    NEED(cap.virt.len == 3u && memcmp(cap.virt.bytes, stop_note, 3u) == 0,
         "oversized SysEx discarded cleanly and subsequent Note On forwarded");

    /* Boundary 256-byte exact SysEx passes intact. */
    uint8_t max_ok[MCU_BRIDGE_SYSEX_MAX];
    max_ok[0] = 0xF0u;
    max_ok[1] = 0x00u;
    max_ok[2] = 0x00u;
    max_ok[3] = 0x66u;
    for (size_t i = 4u; i < MCU_BRIDGE_SYSEX_MAX - 1u; i++) {
        max_ok[i] = 0x21u;
    }
    max_ok[MCU_BRIDGE_SYSEX_MAX - 1u] = 0xF7u;
    capture_reset(&cap);
    mcu_bridge_feed_physical_bytes(&core, max_ok, sizeof(max_ok));
    NEED(cap.virt.len == sizeof(max_ok) && memcmp(cap.virt.bytes, max_ok, sizeof(max_ok)) == 0,
         "exact 256-byte Mackie SysEx forwarded intact");
}

static void test_profile_query_and_transitions(void) {
    DualCapture cap;
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_DISCONNECTED, record_emit, &cap);

    /* Query while disconnected (0). */
    capture_reset(&cap);
    uint8_t query[3] = { 0xB1u, 120u, 127u };
    mcu_bridge_feed_virtual_bytes(&core, query, 3u);
    NEED(cap.virt.len == 3u &&
         cap.virt.bytes[0] == 0xB1u && cap.virt.bytes[1] == 120u && cap.virt.bytes[2] == 0u,
         "CC 120 query while disconnected returns profile 0");
    NEED(cap.phys.len == 0u, "CC 120 query never leaks to physical MCU");

    /* Physical and virtual traffic dropped while disconnected. */
    capture_reset(&cap);
    uint8_t phys_play[3] = { 0x90u, 94u, 127u };
    uint8_t virt_led[3]  = { 0x90u, 94u, 127u };
    mcu_bridge_feed_physical_bytes(&core, phys_play, 3u);
    mcu_bridge_feed_virtual_bytes(&core, virt_led, 3u);
    NEED(cap.virt.len == 0u && cap.phys.len == 0u, "disconnected profile drops physical/virtual traffic");

    /* Connect xtouch (1): emits CC 120 = 1. */
    capture_reset(&cap);
    mcu_bridge_set_profile(&core, MCU_BRIDGE_PROFILE_XTOUCH);
    NEED(cap.virt.len == 3u &&
         cap.virt.bytes[0] == 0xB1u && cap.virt.bytes[1] == 120u && cap.virt.bytes[2] == 1u,
         "set_profile(xtouch) emits CC 120 = 1 to virtual");

    /* Latch partial MSB on strip 2, then transition to generic (2): partial latch MUST clear! */
    uint8_t partial_msb[3] = { 0xB1u, 2u, 0x55u };
    mcu_bridge_feed_virtual_bytes(&core, partial_msb, 3u);
    capture_reset(&cap);
    mcu_bridge_set_profile(&core, MCU_BRIDGE_PROFILE_GENERIC);
    NEED(cap.virt.len == 3u && cap.virt.bytes[2] == 2u, "set_profile(generic) emits CC 120 = 2");

    uint8_t orphan_lsb[3] = { 0xB1u, 34u, 0x12u };
    mcu_bridge_feed_virtual_bytes(&core, orphan_lsb, 3u);
    NEED(cap.phys.len == 0u, "profile transition cleared partial MSB latch");

    /* Query in generic (2) replies 2; disconnect (0) emits 0. */
    capture_reset(&cap);
    mcu_bridge_feed_virtual_bytes(&core, query, 3u);
    NEED(cap.virt.len == 3u && cap.virt.bytes[2] == 2u, "CC 120 query returns 2");

    capture_reset(&cap);
    mcu_bridge_set_profile(&core, MCU_BRIDGE_PROFILE_DISCONNECTED);
    NEED(cap.virt.len == 3u && cap.virt.bytes[2] == 0u, "disconnect emits CC 120 = 0");
}

static void test_non_mcu_filtering(void) {
    DualCapture cap;
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_XTOUCH, record_emit, &cap);

    /* Non-MCU physical messages that must never reach MPC / Lua: */
    static const uint8_t junk_phys[] = {
        0x91, 60, 100,                     /* Note On Ch 2 */
        0x8F, 60, 0,                       /* Note Off Ch 16 */
        0xB1, 7, 100,                      /* CC Ch 2 from physical */
        0xBF, 74, 64,                      /* CC Ch 16 */
        0xA0, 60, 50,                      /* Poly Aftertouch Ch 1 */
        0xC0, 5,                           /* Program Change Ch 1 */
        0xD0, 0x1C,                        /* Channel Pressure Ch 1 */
        0xE9, 0x00, 0x40,                  /* Pitch Bend Ch 10 */
        0xEF, 0x7F, 0x7F,                  /* Pitch Bend Ch 16 */
        0xF1, 0x00,                        /* MTC Quarter Frame */
        0xF2, 0x00, 0x00,                  /* Song Position Pointer */
        0xF3, 0x01,                        /* Song Select */
        0xF6,                              /* Tune Request */
        0xF8, 0xFA, 0xFB, 0xFC, 0xFE, 0xFF,/* Clock / Transport / Sensing / Reset */
        0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7,/* Universal Non-Realtime SysEx */
        0xF0, 0x47, 0x7F, 0x4A, 0xF7       /* Akai SysEx */
    };
    capture_reset(&cap);
    mcu_bridge_feed_physical_bytes(&core, junk_phys, sizeof(junk_phys));
    NEED(cap.virt.len == 0u && cap.phys.len == 0u,
         "all non-MCU physical channels, system common/realtime, and non-Mackie SysEx dropped");

    /* Non-MCU virtual messages that must never leak to physical hardware: */
    static const uint8_t junk_virt[] = {
        0x91, 60, 100,                     /* Note On Ch 2 */
        0x92, 60, 100,                     /* Note On Ch 3 */
        0xB1, 10, 64,                      /* Unmapped Ch 2 CC */
        0xB1, 120, 1,                      /* Non-query value on CC 120 */
        0xB2, 48, 5,                       /* CC Ch 3 */
        0xC0, 1,                           /* Program Change */
        0xD0, 0x05,                        /* Channel Pressure */
        0xE0, 0x00, 0x40,                  /* Direct Pitch Bend on virtual port */
        0xF8, 0xFA, 0xFC,                  /* MIDI Clock / Start / Stop */
        0xF0, 0x7E, 0x7F, 0x06, 0x02, 0xF7 /* Non-Mackie SysEx */
    };
    capture_reset(&cap);
    mcu_bridge_feed_virtual_bytes(&core, junk_virt, sizeof(junk_virt));
    NEED(cap.phys.len == 0u && cap.virt.len == 0u,
         "all non-MCU virtual output dropped");
}

/* Portable hex serialization of McuBridgeCore data fields for test-lua.lua --step integration. */
typedef struct {
    uint8_t profile;
    uint8_t lua_fader_msb[MCU_BRIDGE_STRIPS];
    McuBridgeMidiStream phys_stream;
    McuBridgeMidiStream virt_stream;
} SerializedCoreState;

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t decode_hex(const char *hex, uint8_t *out, size_t max_len) {
    size_t len = strlen(hex);
    if ((len % 2u) != 0u || (len / 2u) > max_len) {
        fprintf(stderr, "Invalid hex length %zu (max %zu bytes)\n", len, max_len);
        exit(2);
    }
    for (size_t i = 0u; i < len / 2u; i++) {
        int hi = hex_nibble(hex[2u * i]);
        int lo = hex_nibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) {
            fprintf(stderr, "Invalid hex byte at %zu\n", i);
            exit(2);
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return len / 2u;
}

static void print_hex_line(const char *prefix, const uint8_t *bytes, size_t len) {
    printf("%s ", prefix);
    for (size_t i = 0u; i < len; i++) {
        printf("%02x", bytes[i]);
    }
    putchar('\n');
}

static int run_cli_step(int argc, char **argv) {
    /* Usage: mcu_bridge_core_test --step <INIT|state_hex> <SET_PROFILE|PHYS|VIRT> [arg_hex_or_id] */
    if (argc < 4) {
        fprintf(stderr, "Usage: %s --step <INIT|state_hex> <SET_PROFILE|PHYS|VIRT> [arg]\n", argv[0]);
        return 2;
    }
    DualCapture cap;
    capture_reset(&cap);
    McuBridgeCore core;
    mcu_bridge_init(&core, MCU_BRIDGE_PROFILE_DISCONNECTED, record_emit, &cap);

    if (strcmp(argv[2], "INIT") != 0) {
        SerializedCoreState st;
        size_t got = decode_hex(argv[2], (uint8_t *)&st, sizeof(st));
        if (got != sizeof(st)) {
            fprintf(stderr, "State size mismatch\n");
            return 2;
        }
        core.profile     = (McuBridgeProfile)st.profile;
        memcpy(core.lua_fader_msb, st.lua_fader_msb, sizeof(core.lua_fader_msb));
        core.phys_stream = st.phys_stream;
        core.virt_stream = st.virt_stream;
    }

    const char *op  = argv[3];
    const char *arg = (argc >= 5) ? argv[4] : "";

    if (strcmp(op, "SET_PROFILE") == 0) {
        unsigned p = (unsigned)strtoul(arg, NULL, 10);
        mcu_bridge_set_profile(&core, (McuBridgeProfile)p);
    } else if (strcmp(op, "PHYS") == 0) {
        uint8_t buf[2048];
        size_t n = decode_hex(arg, buf, sizeof(buf));
        mcu_bridge_feed_physical_bytes(&core, buf, n);
    } else if (strcmp(op, "VIRT") == 0) {
        uint8_t buf[2048];
        size_t n = decode_hex(arg, buf, sizeof(buf));
        mcu_bridge_feed_virtual_bytes(&core, buf, n);
    } else {
        fprintf(stderr, "Unknown --step op: %s\n", op);
        return 2;
    }

    SerializedCoreState out_st;
    memset(&out_st, 0, sizeof(out_st));
    out_st.profile     = (uint8_t)core.profile;
    memcpy(out_st.lua_fader_msb, core.lua_fader_msb, sizeof(out_st.lua_fader_msb));
    out_st.phys_stream = core.phys_stream;
    out_st.virt_stream = core.virt_stream;

    print_hex_line("STATE", (const uint8_t *)&out_st, sizeof(out_st));
    print_hex_line("VIRT", cap.virt.bytes, cap.virt.len);
    print_hex_line("PHYS", cap.phys.bytes, cap.phys.len);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--step") == 0) {
        return run_cli_step(argc, argv);
    }

    test_profiles_and_metadata();
    test_all_9_faders_both_directions();
    test_generic_servo_and_rgb_filtering();
    test_xtouch_mini_scaling_and_restrictions();
    test_chunked_running_status_realtime_and_sysex_recovery();
    test_profile_query_and_transitions();
    test_non_mcu_filtering();

    printf("PASS mcu_bridge_core_test: %u assertions passed (9 faders round-trip, chunked running-status/realtime/SysEx recovery, xtouch/generic/xtouch-mini profiles, CC 120 transitions, non-MCU filtering)\n",
           g_checks);
    return 0;
}
