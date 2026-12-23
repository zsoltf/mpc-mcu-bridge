/* macOS CoreMIDI native translator for MPC MCU Bridge (universal arm64 + x86_64). */
#define _DARWIN_C_SOURCE 1
#define _POSIX_C_SOURCE 200809L

#include "mcu_bridge_core.h"
#include "mcu_bridge_log.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <ctype.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

#define VIRTUAL_PORT_NAME "MPC MCU Bridge"
#define OUT_BATCH_MAX_PKTS 128u
#define OUT_BATCH_BUF_CAP  8192u

typedef struct {
    McuBridgePort port[OUT_BATCH_MAX_PKTS];
    size_t offset[OUT_BATCH_MAX_PKTS];
    size_t len[OUT_BATCH_MAX_PKTS];
    uint8_t data[OUT_BATCH_BUF_CAP];
    size_t count;
    size_t used;
} OutBatch;

typedef struct {
    pthread_mutex_t lock;
    McuBridgeCore core;
    OutBatch *active_batch;

    MIDIClientRef client;
    MIDIPortRef in_port;
    MIDIPortRef out_port;
    MIDIEndpointRef virt_src;
    MIDIEndpointRef virt_dest;

    MIDIEndpointRef phys_src;
    MIDIEndpointRef phys_dest;
    MIDIUniqueID phys_src_uid;
    MIDIUniqueID phys_dest_uid;
    int connected;
    char connected_name[128];

    const char *port_filter;
    int profile_explicit;
    McuBridgeProfile requested_profile;
    volatile sig_atomic_t topology_dirty;

    McuBridgeLogger logger;
} MacBridge;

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

static void cfstring_to_cstr(CFStringRef cfs, char *out, size_t cap) {
    if (!out || cap == 0u) {
        return;
    }
    out[0] = '\0';
    if (!cfs) {
        return;
    }
    if (!CFStringGetCString(cfs, out, (CFIndex)cap, kCFStringEncodingUTF8)) {
        out[0] = '\0';
    }
}

static void get_endpoint_names(MIDIEndpointRef ep,
                               char *name_out, size_t name_cap,
                               char *disp_out, size_t disp_cap,
                               MIDIUniqueID *uid_out) {
    name_out[0] = '\0';
    disp_out[0] = '\0';
    if (uid_out) {
        *uid_out = 0;
    }
    if (!ep) {
        return;
    }
    CFStringRef s = NULL;
    if (MIDIObjectGetStringProperty(ep, kMIDIPropertyName, &s) == noErr && s) {
        cfstring_to_cstr(s, name_out, name_cap);
        CFRelease(s);
    }
    s = NULL;
    if (MIDIObjectGetStringProperty(ep, kMIDIPropertyDisplayName, &s) == noErr && s) {
        cfstring_to_cstr(s, disp_out, disp_cap);
        CFRelease(s);
    }
    if (!disp_out[0] && name_out[0]) {
        snprintf(disp_out, disp_cap, "%s", name_out);
    }
    if (!name_out[0] && disp_out[0]) {
        snprintf(name_out, name_cap, "%s", disp_out);
    }
    if (uid_out) {
        SInt32 uid = 0;
        if (MIDIObjectGetIntegerProperty(ep, kMIDIPropertyUniqueID, &uid) == noErr) {
            *uid_out = (MIDIUniqueID)uid;
        }
    }
}

static int contains_xtouch_ext(const char *s) {
    return ascii_icontains(s, "X-TOUCH_EXT") || ascii_icontains(s, "X-Touch EXT");
}

static int contains_xtouch_int(const char *s) {
    return ascii_icontains(s, "X-TOUCH_INT") || ascii_icontains(s, "X-Touch INT");
}

static McuBridgeProfile infer_profile_for_name(const char *name, const char *disp, int has_explicit_port) {
    if (ascii_icontains(name, "X-TOUCH MINI") || ascii_icontains(disp, "X-TOUCH MINI")) {
        return MCU_BRIDGE_PROFILE_XTOUCH_MINI;
    }
    if (contains_xtouch_int(name) || contains_xtouch_int(disp) ||
        ascii_icontains(name, "X-Touch") || ascii_icontains(disp, "X-Touch")) {
        return MCU_BRIDGE_PROFILE_XTOUCH;
    }
    return has_explicit_port ? MCU_BRIDGE_PROFILE_GENERIC : MCU_BRIDGE_PROFILE_DISCONNECTED;
}

static int endpoint_excluded(const MacBridge *b,
                             MIDIEndpointRef ep,
                             const char *name,
                             const char *disp) {
    if (!ep) {
        return 1;
    }
    if (ep == b->virt_src || ep == b->virt_dest) {
        return 1;
    }
    if (strcmp(name, VIRTUAL_PORT_NAME) == 0 || strcmp(disp, VIRTUAL_PORT_NAME) == 0 ||
        strcmp(name, "MPC MCU Bridge Port 1") == 0 || strcmp(disp, "MPC MCU Bridge Port 1") == 0) {
        return 1;
    }
    /* Ignore X-TOUCH_EXT / X-Touch EXT auxiliary DIN port unless explicitly requested via --port. */
    int want_ext = b->port_filter && contains_xtouch_ext(b->port_filter);
    if (!want_ext && (contains_xtouch_ext(name) || contains_xtouch_ext(disp))) {
        return 1;
    }
    return 0;
}

/* Returns match score: 2 = exact match, 1 = substring/default match, 0 = no match. */
static int endpoint_match_score(const MacBridge *b,
                                const char *name,
                                const char *disp,
                                McuBridgeProfile *out_profile) {
    if (b->port_filter && b->port_filter[0]) {
        int exact = ascii_iequals(name, b->port_filter) || ascii_iequals(disp, b->port_filter);
        int sub   = exact || ascii_icontains(name, b->port_filter) || ascii_icontains(disp, b->port_filter);
        if (!sub) {
            return 0;
        }
        *out_profile = b->profile_explicit
            ? b->requested_profile
            : infer_profile_for_name(name, disp, 1);
        return exact ? 2 : 1;
    }

    /* Automatic discovery (no --port supplied): generic requires explicit --port. */
    if (b->profile_explicit && b->requested_profile == MCU_BRIDGE_PROFILE_GENERIC) {
        return 0;
    }
    McuBridgeProfile inferred = infer_profile_for_name(name, disp, 0);
    if (inferred == MCU_BRIDGE_PROFILE_DISCONNECTED) {
        return 0;
    }
    if (b->profile_explicit && inferred != b->requested_profile) {
        return 0;
    }
    *out_profile = inferred;
    if (contains_xtouch_int(name) || contains_xtouch_int(disp)) {
        return 2;
    }
    return 1;
}

static void batch_reset(OutBatch *batch) {
    batch->count = 0u;
    batch->used  = 0u;
}

static void bridge_emit_cb(void *user_data,
                           McuBridgePort target_port,
                           const uint8_t *bytes,
                           size_t len) {
    MacBridge *b = (MacBridge *)user_data;
    OutBatch *batch = b->active_batch;
    if (!batch || len == 0u || len > MCU_BRIDGE_SYSEX_MAX) {
        return;
    }
    if (batch->count >= OUT_BATCH_MAX_PKTS || batch->used + len > OUT_BATCH_BUF_CAP) {
        return;
    }
    size_t idx = batch->count++;
    batch->port[idx]   = target_port;
    batch->offset[idx] = batch->used;
    batch->len[idx]    = len;
    memcpy(batch->data + batch->used, bytes, len);
    batch->used += len;
}

static int send_coremidi_packet(MIDIEndpointRef virt_src,
                                MIDIPortRef out_port,
                                MIDIEndpointRef phys_dest,
                                McuBridgePort target_port,
                                const uint8_t *bytes,
                                size_t len) {
    if (len == 0u || len > MCU_BRIDGE_SYSEX_MAX) {
        return 0;
    }
    uint8_t raw_list[512];
    MIDIPacketList *pkt_list = (MIDIPacketList *)raw_list;
    MIDIPacket *pkt = MIDIPacketListInit(pkt_list);
    pkt = MIDIPacketListAdd(pkt_list, sizeof(raw_list), pkt, 0, len, bytes);
    if (!pkt) {
        return 0;
    }
    if (target_port == MCU_BRIDGE_PORT_VIRTUAL) {
        if (!virt_src) {
            return 0;
        }
        return MIDIReceived(virt_src, pkt_list) == noErr;
    }
    if (!out_port || !phys_dest) {
        return 0;
    }
    return MIDISend(out_port, phys_dest, pkt_list) == noErr;
}

static void flush_out_batch(MacBridge *b,
                            const OutBatch *batch,
                            MIDIEndpointRef virt_src,
                            MIDIPortRef out_port,
                            MIDIEndpointRef phys_dest) {
    for (size_t i = 0u; i < batch->count; i++) {
        const uint8_t *ptr = batch->data + batch->offset[i];
        size_t len = batch->len[i];
        int ok = send_coremidi_packet(virt_src, out_port, phys_dest, batch->port[i], ptr, len);
        if (b->logger.verbose) {
            mcu_bridge_logf(&b->logger, "TX target=%s len=%zu first=0x%02x ok=%d",
                            batch->port[i] == MCU_BRIDGE_PORT_VIRTUAL ? "virt" : "phys",
                            len, ptr[0], ok);
        }
    }
}

static void process_packet_list(MacBridge *b, const MIDIPacketList *pkt_list, int from_physical) {
    if (!b || !pkt_list) {
        return;
    }
    const MIDIPacket *pkt = &pkt_list->packet[0];
    for (UInt32 p = 0u; p < pkt_list->numPackets; p++) {
        const uint8_t *data = pkt->data;
        size_t rem = (size_t)pkt->length;
        size_t pos = 0u;
        while (rem > 0u) {
            size_t slice = rem > 64u ? 64u : rem;
            OutBatch batch;
            batch_reset(&batch);
            MIDIEndpointRef virt_src  = 0;
            MIDIPortRef out_port      = 0;
            MIDIEndpointRef phys_dest = 0;

            pthread_mutex_lock(&b->lock);
            b->active_batch = &batch;
            if (from_physical) {
                mcu_bridge_feed_physical_bytes(&b->core, data + pos, slice);
            } else {
                mcu_bridge_feed_virtual_bytes(&b->core, data + pos, slice);
            }
            b->active_batch = NULL;
            virt_src  = b->virt_src;
            out_port  = b->out_port;
            phys_dest = b->phys_dest;
            pthread_mutex_unlock(&b->lock);

            flush_out_batch(b, &batch, virt_src, out_port, phys_dest);
            pos += slice;
            rem -= slice;
        }
        pkt = MIDIPacketNext(pkt);
    }
}

static void phys_read_cb(const MIDIPacketList *pkt_list, void *read_ref, void *src_ref) {
    (void)src_ref;
    process_packet_list((MacBridge *)read_ref, pkt_list, 1);
}

static void virt_read_cb(const MIDIPacketList *pkt_list, void *read_ref, void *src_ref) {
    (void)src_ref;
    process_packet_list((MacBridge *)read_ref, pkt_list, 0);
}

static void midi_notify_cb(const MIDINotification *message, void *ref_con) {
    MacBridge *b = (MacBridge *)ref_con;
    if (!b || !message) {
        return;
    }
    if (message->messageID == kMIDIMsgSetupChanged ||
        message->messageID == kMIDIMsgObjectAdded ||
        message->messageID == kMIDIMsgObjectRemoved) {
        b->topology_dirty = 1;
    }
}

static int endpoint_still_present(MIDIEndpointRef target, MIDIUniqueID expected_uid, int is_source) {
    if (!target) {
        return 0;
    }
    ItemCount n = is_source ? MIDIGetNumberOfSources() : MIDIGetNumberOfDestinations();
    for (ItemCount i = 0u; i < n; i++) {
        MIDIEndpointRef ep = is_source ? MIDIGetSource(i) : MIDIGetDestination(i);
        if (ep == target) {
            if (expected_uid != 0) {
                SInt32 uid = 0;
                if (MIDIObjectGetIntegerProperty(ep, kMIDIPropertyUniqueID, &uid) == noErr &&
                    (MIDIUniqueID)uid != expected_uid) {
                    return 0;
                }
            }
            return 1;
        }
    }
    return 0;
}

static void log_coremidi_inventory(McuBridgeLogger *logger) {
    ItemCount ns = MIDIGetNumberOfSources();
    ItemCount nd = MIDIGetNumberOfDestinations();
    mcu_bridge_logf(logger, "INVENTORY sources=%lu destinations=%lu",
                    (unsigned long)ns, (unsigned long)nd);
    for (ItemCount i = 0u; i < ns; i++) {
        char name[128], disp[128];
        MIDIUniqueID uid = 0;
        get_endpoint_names(MIDIGetSource(i), name, sizeof(name), disp, sizeof(disp), &uid);
        mcu_bridge_logf(logger, "SOURCE[%lu] uid=%d name=\"%s\" display=\"%s\"",
                        (unsigned long)i, (int)uid, name, disp);
    }
    for (ItemCount i = 0u; i < nd; i++) {
        char name[128], disp[128];
        MIDIUniqueID uid = 0;
        get_endpoint_names(MIDIGetDestination(i), name, sizeof(name), disp, sizeof(disp), &uid);
        mcu_bridge_logf(logger, "DEST[%lu] uid=%d name=\"%s\" display=\"%s\"",
                        (unsigned long)i, (int)uid, name, disp);
    }
}

static void bridge_set_profile_and_flush(MacBridge *b,
                                         McuBridgeProfile profile,
                                         MIDIEndpointRef new_dest) {
    OutBatch batch;
    batch_reset(&batch);
    MIDIEndpointRef virt_src  = 0;
    MIDIPortRef out_port      = 0;
    MIDIEndpointRef phys_dest = 0;

    pthread_mutex_lock(&b->lock);
    b->phys_dest    = new_dest;
    b->active_batch = &batch;
    mcu_bridge_set_profile(&b->core, profile);
    b->active_batch = NULL;
    virt_src  = b->virt_src;
    out_port  = b->out_port;
    phys_dest = b->phys_dest;
    pthread_mutex_unlock(&b->lock);

    flush_out_batch(b, &batch, virt_src, out_port, phys_dest);
}

static void refresh_topology(MacBridge *b) {
    if (b->connected) {
        int src_ok  = endpoint_still_present(b->phys_src, b->phys_src_uid, 1);
        int dest_ok = endpoint_still_present(b->phys_dest, b->phys_dest_uid, 0);
        if (src_ok && dest_ok) {
            return;
        }
        if (b->phys_src) {
            (void)MIDIPortDisconnectSource(b->in_port, b->phys_src);
        }
        mcu_bridge_logf(&b->logger, "DISCONNECTED port=\"%s\"", b->connected_name);
        b->phys_src       = 0;
        b->phys_src_uid   = 0;
        b->phys_dest_uid  = 0;
        b->connected      = 0;
        b->connected_name[0] = '\0';
        bridge_set_profile_and_flush(b, MCU_BRIDGE_PROFILE_DISCONNECTED, 0);
    }

    MIDIEndpointRef best_src  = 0;
    MIDIEndpointRef best_dest = 0;
    MIDIUniqueID best_src_uid  = 0;
    MIDIUniqueID best_dest_uid = 0;
    int best_score = 0;
    McuBridgeProfile best_profile = MCU_BRIDGE_PROFILE_DISCONNECTED;
    char best_label[128] = { 0 };

    ItemCount ns = MIDIGetNumberOfSources();
    ItemCount nd = MIDIGetNumberOfDestinations();

    for (ItemCount si = 0u; si < ns; si++) {
        MIDIEndpointRef src = MIDIGetSource(si);
        char sname[128], sdisp[128];
        MIDIUniqueID suid = 0;
        get_endpoint_names(src, sname, sizeof(sname), sdisp, sizeof(sdisp), &suid);
        if (endpoint_excluded(b, src, sname, sdisp)) {
            continue;
        }
        McuBridgeProfile sprof = MCU_BRIDGE_PROFILE_DISCONNECTED;
        int sscore = endpoint_match_score(b, sname, sdisp, &sprof);
        if (sscore <= 0) {
            continue;
        }

        /* Pair with matching destination (prefer exact same name/display). */
        for (ItemCount di = 0u; di < nd; di++) {
            MIDIEndpointRef dst = MIDIGetDestination(di);
            char dname[128], ddisp[128];
            MIDIUniqueID duid = 0;
            get_endpoint_names(dst, dname, sizeof(dname), ddisp, sizeof(ddisp), &duid);
            if (endpoint_excluded(b, dst, dname, ddisp)) {
                continue;
            }
            McuBridgeProfile dprof = MCU_BRIDGE_PROFILE_DISCONNECTED;
            int dscore = endpoint_match_score(b, dname, ddisp, &dprof);
            if (dscore <= 0) {
                continue;
            }
            int same_name = (strcmp(sname, dname) == 0 || strcmp(sdisp, ddisp) == 0);
            int pair_score = sscore + dscore + (same_name ? 2 : 0);
            if (pair_score > best_score) {
                best_score    = pair_score;
                best_src      = src;
                best_dest     = dst;
                best_src_uid  = suid;
                best_dest_uid = duid;
                best_profile  = sprof;
                snprintf(best_label, sizeof(best_label), "%s", sdisp[0] ? sdisp : sname);
            }
        }
    }

    if (best_src && best_dest && best_profile != MCU_BRIDGE_PROFILE_DISCONNECTED) {
        OSStatus st = MIDIPortConnectSource(b->in_port, best_src, NULL);
        if (st == noErr) {
            b->phys_src      = best_src;
            b->phys_src_uid  = best_src_uid;
            b->phys_dest_uid = best_dest_uid;
            b->connected     = 1;
            snprintf(b->connected_name, sizeof(b->connected_name), "%s", best_label);
            mcu_bridge_logf(&b->logger, "CONNECTED port=\"%s\" profile=%s(%u) servo=%s",
                            b->connected_name,
                            mcu_bridge_profile_name(best_profile),
                            (unsigned)best_profile,
                            mcu_bridge_profile_info(best_profile)->raw_fader_echo ? "on" : "off");
            bridge_set_profile_and_flush(b, best_profile, best_dest);
        } else {
            mcu_bridge_logf(&b->logger, "ERROR MIDIPortConnectSource failed status=%d port=\"%s\"",
                            (int)st, best_label);
        }
    }
}

static int run_self_test(void) {
    /* 1. Profile inference & exclusion logic (both underscore and macOS space variants). */
    if (infer_profile_for_name("X-TOUCH_INT", "X-TOUCH_INT", 0) != MCU_BRIDGE_PROFILE_XTOUCH ||
        infer_profile_for_name("X-Touch INT", "X-Touch INT", 0) != MCU_BRIDGE_PROFILE_XTOUCH) {
        fprintf(stderr, "FAIL: X-TOUCH_INT / X-Touch INT inference\n");
        return 1;
    }
    if (infer_profile_for_name("X-TOUCH MINI", "X-TOUCH MINI", 0) != MCU_BRIDGE_PROFILE_XTOUCH_MINI) {
        fprintf(stderr, "FAIL: X-TOUCH MINI inference\n");
        return 1;
    }
    if (infer_profile_for_name("QCon Pro X", "QCon Pro X", 1) != MCU_BRIDGE_PROFILE_GENERIC) {
        fprintf(stderr, "FAIL: generic inference with --port\n");
        return 1;
    }

    MacBridge probe;
    memset(&probe, 0, sizeof(probe));
    MIDIEndpointRef fake_ep = (MIDIEndpointRef)(uintptr_t)1;
    McuBridgeProfile matched_prof = MCU_BRIDGE_PROFILE_DISCONNECTED;
    if (endpoint_excluded(&probe, fake_ep, "X-Touch INT", "X-Touch INT") ||
        endpoint_match_score(&probe, "X-Touch INT", "X-Touch INT", &matched_prof) != 2 ||
        matched_prof != MCU_BRIDGE_PROFILE_XTOUCH) {
        fprintf(stderr, "FAIL: X-Touch INT score=2 xtouch auto-match\n");
        return 1;
    }
    if (!endpoint_excluded(&probe, fake_ep, "X-Touch EXT", "X-Touch EXT") ||
        !endpoint_excluded(&probe, fake_ep, "X-TOUCH_EXT", "X-TOUCH_EXT")) {
        fprintf(stderr, "FAIL: X-Touch EXT / X-TOUCH_EXT default exclusion\n");
        return 1;
    }
    probe.port_filter = "X-Touch EXT";
    if (endpoint_excluded(&probe, fake_ep, "X-Touch EXT", "X-Touch EXT")) {
        fprintf(stderr, "FAIL: explicit --port \"X-Touch EXT\" override\n");
        return 1;
    }

    /* 2. MIDIPacketList framing + McuBridgeCore round-trip (Pitch Bend, LCD SysEx, RGB SysEx). */
    MacBridge b;
    memset(&b, 0, sizeof(b));
    pthread_mutex_init(&b.lock, NULL);
    mcu_bridge_init(&b.core, MCU_BRIDGE_PROFILE_XTOUCH, bridge_emit_cb, &b);

    uint8_t raw_list[512];
    MIDIPacketList *plist = (MIDIPacketList *)raw_list;
    MIDIPacket *pkt = MIDIPacketListInit(plist);
    static const uint8_t phys_in[] = {
        0xE0, 0x7F, 0x7F, /* Strip 0 Pitch Bend 16383 */
        0xF8,             /* MIDI Clock (filtered) */
        0x90, 0x5E, 0x7F, /* Play Note On */
        0x91, 0x3C, 0x7F  /* Ch 2 Note (filtered) */
    };
    pkt = MIDIPacketListAdd(plist, sizeof(raw_list), pkt, 0, sizeof(phys_in), phys_in);
    if (!pkt) {
        fprintf(stderr, "FAIL: MIDIPacketListAdd\n");
        return 1;
    }

    OutBatch batch;
    batch_reset(&batch);
    b.active_batch = &batch;
    mcu_bridge_feed_physical_bytes(&b.core, plist->packet[0].data, plist->packet[0].length);
    b.active_batch = NULL;

    if (batch.count != 3u || batch.used != 9u ||
        batch.data[0] != 0xB1u || batch.data[1] != 0u || batch.data[2] != 0x7Fu ||
        batch.data[3] != 0xB1u || batch.data[4] != 32u || batch.data[5] != 0x7Fu ||
        batch.data[6] != 0x90u || batch.data[7] != 0x5Eu || batch.data[8] != 0x7Fu) {
        fprintf(stderr, "FAIL: CoreMIDI MIDIPacket -> McuBridgeCore translation\n");
        return 1;
    }

    /* Virtual -> Physical: 14-bit CC pair + 15-byte RGB SysEx + 15-byte LCD SysEx. */
    static const uint8_t virt_in[] = {
        0xB1, 8, 0x40, 0xB1, 40, 0x00,
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x72, 1, 2, 3, 4, 5, 6, 7, 0, 0xF7,
        0xF0, 0x00, 0x00, 0x66, 0x14, 0x12, 0, 'M', 'P', 'C', '3', ' ', ' ', ' ', 0xF7
    };
    batch_reset(&batch);
    b.active_batch = &batch;
    mcu_bridge_feed_virtual_bytes(&b.core, virt_in, sizeof(virt_in));
    b.active_batch = NULL;

    if (batch.count != 3u || batch.used != 33u ||
        batch.data[0] != 0xE8u || batch.data[1] != 0x00u || batch.data[2] != 0x40u) {
        fprintf(stderr, "FAIL: Virtual -> Physical motor + RGB/LCD SysEx\n");
        return 1;
    }

    pthread_mutex_destroy(&b.lock);

    /* 3. Bounded 64 KiB log rotation & atomic --pid-file self-test. */
    const char *tmp_dir = getenv("TMPDIR");
    if (!mcu_bridge_log_self_test(tmp_dir ? tmp_dir : "/tmp")) {
        fprintf(stderr, "FAIL: 64 KiB log rotation self-test\n");
        return 1;
    }
    if (!mcu_bridge_pidfile_self_test(tmp_dir ? tmp_dir : "/tmp")) {
        fprintf(stderr, "FAIL: atomic --pid-file self-test\n");
        return 1;
    }

    printf("PASS mpc-mcu-bridge-macos --self-test (MIDIPacketList framing, profile inference, 9-fader/SysEx core, 64 KiB log rotation, pidfile)\n");
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--port <name_or_substring>] [--profile xtouch|generic|xtouch-mini] "
            "[--log <path>] [--pid-file <path>] [--verbose] [--list] [--self-test]\n",
            prog);
}

int main(int argc, char **argv) {
    const char *port_filter = NULL;
    const char *log_path    = NULL;
    const char *pid_path    = NULL;
    int profile_explicit    = 0;
    McuBridgeProfile req_profile = MCU_BRIDGE_PROFILE_XTOUCH;
    int verbose   = 0;
    int list_only = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--self-test") == 0) {
            return run_self_test();
        } else if (strcmp(argv[i], "--list") == 0) {
            list_only = 1;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            verbose = 1;
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port_filter = argv[++i];
        } else if (strncmp(argv[i], "--port=", 7) == 0) {
            port_filter = argv[i] + 7;
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            if (!mcu_bridge_profile_from_name(argv[++i], &req_profile) ||
                req_profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
                fprintf(stderr, "Invalid --profile: %s (expected xtouch, generic, or xtouch-mini)\n", argv[i]);
                return 2;
            }
            profile_explicit = 1;
        } else if (strncmp(argv[i], "--profile=", 10) == 0) {
            if (!mcu_bridge_profile_from_name(argv[i] + 10, &req_profile) ||
                req_profile == MCU_BRIDGE_PROFILE_DISCONNECTED) {
                fprintf(stderr, "Invalid --profile: %s\n", argv[i] + 10);
                return 2;
            }
            profile_explicit = 1;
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

    if (profile_explicit && req_profile == MCU_BRIDGE_PROFILE_GENERIC && (!port_filter || !port_filter[0])) {
        fprintf(stderr, "--profile generic requires --port <endpoint_name>\n");
        return 2;
    }

    MacBridge b;
    memset(&b, 0, sizeof(b));
    pthread_mutex_init(&b.lock, NULL);
    b.port_filter       = port_filter;
    b.profile_explicit  = profile_explicit;
    b.requested_profile = req_profile;
    b.topology_dirty    = 1;

    if (!mcu_bridge_log_init(&b.logger, log_path, log_path == NULL || verbose, verbose)) {
        fprintf(stderr, "Invalid --log path\n");
        pthread_mutex_destroy(&b.lock);
        return 2;
    }

    if (list_only) {
        log_coremidi_inventory(&b.logger);
        pthread_mutex_destroy(&b.lock);
        return 0;
    }

    mcu_bridge_init(&b.core, MCU_BRIDGE_PROFILE_DISCONNECTED, bridge_emit_cb, &b);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct utsname uts;
    if (uname(&uts) == 0) {
        mcu_bridge_logf(&b.logger, "START mpc-mcu-bridge-macos sys=%s release=%s machine=%s pid=%d",
                        uts.sysname, uts.release, uts.machine, (int)getpid());
    }

    OSStatus st = MIDIClientCreate(CFSTR(VIRTUAL_PORT_NAME), midi_notify_cb, &b, &b.client);
    if (st != noErr) {
        mcu_bridge_logf(&b.logger, "FATAL MIDIClientCreate failed status=%d", (int)st);
        pthread_mutex_destroy(&b.lock);
        return 1;
    }
    st = MIDIInputPortCreate(b.client, CFSTR("MPC MCU Bridge Physical In"), phys_read_cb, &b, &b.in_port);
    if (st != noErr) {
        mcu_bridge_logf(&b.logger, "FATAL MIDIInputPortCreate failed status=%d", (int)st);
        MIDIClientDispose(b.client);
        pthread_mutex_destroy(&b.lock);
        return 1;
    }
    st = MIDIOutputPortCreate(b.client, CFSTR("MPC MCU Bridge Physical Out"), &b.out_port);
    if (st != noErr) {
        mcu_bridge_logf(&b.logger, "FATAL MIDIOutputPortCreate failed status=%d", (int)st);
        MIDIClientDispose(b.client);
        pthread_mutex_destroy(&b.lock);
        return 1;
    }
    st = MIDISourceCreate(b.client, CFSTR(VIRTUAL_PORT_NAME), &b.virt_src);
    if (st != noErr) {
        mcu_bridge_logf(&b.logger, "FATAL MIDISourceCreate failed status=%d", (int)st);
        MIDIClientDispose(b.client);
        pthread_mutex_destroy(&b.lock);
        return 1;
    }
    st = MIDIDestinationCreate(b.client, CFSTR(VIRTUAL_PORT_NAME), virt_read_cb, &b, &b.virt_dest);
    if (st != noErr) {
        mcu_bridge_logf(&b.logger, "FATAL MIDIDestinationCreate failed status=%d", (int)st);
        MIDIEndpointDispose(b.virt_src);
        MIDIClientDispose(b.client);
        pthread_mutex_destroy(&b.lock);
        return 1;
    }

    if (pid_path && pid_path[0]) {
        (void)mcu_bridge_pidfile_write(pid_path, (int)getpid());
    }
    mcu_bridge_logf(&b.logger, "VIRTUAL_READY port=\"%s\" filter=\"%s\" profile_mode=%s",
                    VIRTUAL_PORT_NAME,
                    port_filter ? port_filter : "(auto)",
                    profile_explicit ? mcu_bridge_profile_name(req_profile) : "auto");
    log_coremidi_inventory(&b.logger);

    unsigned ticks = 0u;
    while (!g_stop) {
        if (b.topology_dirty || (ticks % 4u) == 0u) {
            b.topology_dirty = 0;
            refresh_topology(&b);
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.20, false);
        ticks++;
    }

    if (b.connected) {
        if (b.phys_src) {
            (void)MIDIPortDisconnectSource(b.in_port, b.phys_src);
        }
        bridge_set_profile_and_flush(&b, MCU_BRIDGE_PROFILE_DISCONNECTED, 0);
    }

    if (pid_path && pid_path[0]) {
        (void)mcu_bridge_pidfile_remove_if_self(pid_path, (int)getpid());
    }
    mcu_bridge_logf(&b.logger, "STOP mpc-mcu-bridge-macos clean shutdown");
    if (b.virt_dest) MIDIEndpointDispose(b.virt_dest);
    if (b.virt_src)  MIDIEndpointDispose(b.virt_src);
    if (b.in_port)   MIDIPortDispose(b.in_port);
    if (b.out_port)  MIDIPortDispose(b.out_port);
    if (b.client)    MIDIClientDispose(b.client);
    pthread_mutex_destroy(&b.lock);
    return 0;
}
