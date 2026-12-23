/* Stateless MIDI translation & packet-framing core for MPC MCU Bridge.
 * Embeddable in macOS CoreMIDI and static Linux ALSA /dev/snd/seq binaries.
 * Mirrors capability and profile semantics from program-observer/mcu-profile.h.
 */
#ifndef MPCLEARN_MCU_BRIDGE_CORE_H
#define MPCLEARN_MCU_BRIDGE_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MCU_BRIDGE_STRIPS 9u
#define MCU_BRIDGE_SYSEX_MAX 256u
#define MCU_BRIDGE_PROFILE_CC 120u
#define MCU_BRIDGE_PROFILE_QUERY_VAL 127u

enum {
    MCU_BRIDGE_CAP_MASTER_INPUT = 1u << 0,
    MCU_BRIDGE_CAP_GLOBAL       = 1u << 1,
    MCU_BRIDGE_CAP_JOG          = 1u << 2,
    MCU_BRIDGE_CAP_LCD          = 1u << 3,
    MCU_BRIDGE_CAP_TIME         = 1u << 4,
    MCU_BRIDGE_CAP_METERS       = 1u << 5,
    MCU_BRIDGE_CAP_COLOR        = 1u << 6,
    MCU_BRIDGE_CAP_STRIP_FADER  = 1u << 7,
    MCU_BRIDGE_CAP_STRIP_MOTOR  = 1u << 8,
    MCU_BRIDGE_CAP_MASTER_MOTOR = 1u << 9,
    MCU_BRIDGE_CAP_TOUCH        = 1u << 10
};

typedef enum {
    MCU_BRIDGE_PROFILE_DISCONNECTED = 0,
    MCU_BRIDGE_PROFILE_XTOUCH       = 1,
    MCU_BRIDGE_PROFILE_GENERIC      = 2,
    MCU_BRIDGE_PROFILE_XTOUCH_MINI  = 3
} McuBridgeProfile;

typedef enum {
    MCU_BRIDGE_PORT_VIRTUAL  = 0, /* Towards Virtual 'MPC MCU Bridge' (MPC Lua) */
    MCU_BRIDGE_PORT_PHYSICAL = 1  /* Towards Physical MCU hardware */
} McuBridgePort;

typedef struct {
    const char *name;
    unsigned capabilities;
    unsigned raw_fader_echo;
    unsigned master_input_max;
    const char *default_client;
    const char *default_port;
} McuBridgeProfileInfo;

typedef void (*McuBridgeEmitFn)(void *user_data,
                                McuBridgePort target_port,
                                const uint8_t *bytes,
                                size_t len);

typedef struct {
    uint8_t running_status;
    uint8_t data[2];
    uint8_t data_count;
    uint8_t in_sysex;
    uint8_t sysex_overflow;
    uint16_t sysex_len;
    uint8_t sysex_buf[MCU_BRIDGE_SYSEX_MAX];
} McuBridgeMidiStream;

typedef struct {
    McuBridgeProfile profile;
    uint8_t lua_fader_msb[MCU_BRIDGE_STRIPS];
    McuBridgeMidiStream phys_stream;
    McuBridgeMidiStream virt_stream;
    McuBridgeEmitFn emit;
    void *user_data;
} McuBridgeCore;

/* Profile metadata and capability helpers matching mcu-profile.h. */
const McuBridgeProfileInfo *mcu_bridge_profile_info(McuBridgeProfile profile);
const char *mcu_bridge_profile_name(McuBridgeProfile profile);
int mcu_bridge_profile_from_name(const char *name, McuBridgeProfile *out_profile);
unsigned mcu_bridge_profile_capabilities(McuBridgeProfile profile);
int mcu_bridge_led_note_supported(McuBridgeProfile profile, unsigned channel, unsigned note);
uint16_t mcu_bridge_scale_master_input(McuBridgeProfile profile, uint16_t raw_14bit);

/* Core lifecycle and hotplug profile transitions. */
void mcu_bridge_init(McuBridgeCore *core,
                     McuBridgeProfile initial_profile,
                     McuBridgeEmitFn emit,
                     void *user_data);
void mcu_bridge_reset_streams(McuBridgeCore *core);
void mcu_bridge_set_profile(McuBridgeCore *core, McuBridgeProfile profile);

/* Arbitrary chunked byte-stream ingestion (supports running status, interleaved
 * 0xF8..0xFF real-time bytes, and bounded multi-chunk SysEx F0..F7). */
void mcu_bridge_feed_physical_bytes(McuBridgeCore *core, const uint8_t *bytes, size_t len);
void mcu_bridge_feed_virtual_bytes(McuBridgeCore *core, const uint8_t *bytes, size_t len);

/* Discrete message helpers (for structured sequencers such as ALSA snd_seq). */
void mcu_bridge_handle_physical_msg(McuBridgeCore *core, uint8_t status, uint8_t data1, uint8_t data2);
void mcu_bridge_handle_physical_sysex(McuBridgeCore *core, const uint8_t *sysex, size_t len);
void mcu_bridge_handle_virtual_msg(McuBridgeCore *core, uint8_t status, uint8_t data1, uint8_t data2);
void mcu_bridge_handle_virtual_sysex(McuBridgeCore *core, const uint8_t *sysex, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* MPCLEARN_MCU_BRIDGE_CORE_H */
