-- Lua 5.4 unit & C-core end-to-end integration test suite for mpcMcuBridge.lua.
-- Substitutes MPC 3.11 SDK objects (properties, midiOut, mappings, timer, sequencer).
-- Real MPC host threading, CoreMIDI/ALSA scheduling, and audio engine remain unobserved here.

local scriptDir = (function()
    local src = debug.getinfo(1, "S").source or "";
    if src:sub(1, 1) == "@" then
        src = src:sub(2);
    elseif arg and arg[0] then
        src = arg[0];
    end
    return src:match("^(.*)/[^/]+$") or ".";
end)();

local function f32(x)
    return (string.unpack("f", string.pack("f", x)));
end

local function approxEq(a, b, eps)
    return math.abs(a - b) <= (eps or 1e-5);
end

local function calcVolumeDb(vol)
    local vf = f32(vol);
    local gain = vf * vf * 1.9952623844146729;
    if gain <= 0 then return -100.0; end
    local db = 20.0 * math.log(gain, 10);
    if db < -100.0 then return -100.0; end
    return db;
end

local checks = 0;
local function need(cond, msg)
    checks = checks + 1;
    if not cond then
        error("FAIL: " .. tostring(msg), 2);
    end
end

-- Builds a complete mock MPC 3.11 SDK harness for mpcMcuBridge.lua.
local function newHarness()
    local h = {
        properties = {},
        noteMappings = {},
        ccMappings = {},
        outEvents = {},
        ledState = {},
        ccState = { [0] = {}, [1] = {} },
        lcdState = { [0] = {}, [1] = {} },
        motorState = {},
        feedback = {},
        now = 1000,
        timerInterval = nil,
        playhead = 0,
        undoCalls = 0,
        redoCalls = 0,
        barBackCalls = 0,
        barForwardCalls = 0,
        stepBackCalls = 0,
        stepForwardCalls = 0,
        jumpBeats = {}
    };

    local function property(initial, isFloat, onChange)
        local value = isFloat and type(initial) == "number" and f32(initial) or initial;
        local listeners = {};
        local p = {};
        function p:listen(fn, id)
            need(type(id) == "string" and id ~= "", "listener id required");
            listeners[id] = fn;
        end
        function p:stopListening(id)
            listeners[id] = nil;
        end
        function p:external(v)
            if isFloat and type(v) == "number" then v = f32(v); end
            if v == value then return; end
            value = v;
            if onChange then onChange(v); end
            local calls = {};
            for _, fn in pairs(listeners) do calls[#calls + 1] = fn; end
            for i = 1, #calls do calls[i](v); end
        end
        function p:clean()
            return next(listeners) == nil;
        end
        setmetatable(p, {
            __index = function(_, k)
                if k == "value" then return value; end
            end,
            __newindex = function(_, k, v)
                need(k == "value", "only .value is writeable");
                p:external(v);
            end
        });
        h.properties[#h.properties + 1] = p;
        return p;
    end

    h.property = property;

    local normalTracks = { Count = property(4, false) };
    for i = 0, 127 do
        local volDb = property(0.0, false);
        local tType = property("Drum", false);
        local vol = property(f32(0.707945764), true, function(newVol)
            if tType.value == "MIDI" or tType.value == "CV" then
                volDb:external(0.0);
            else
                volDb:external(calcVolumeDb(newVol));
            end
        end);
        volDb:external(calcVolumeDb(vol.value));
        normalTracks[i] = {
            Type = tType,
            Name = property(string.format("Track %d", i + 1), false),
            Colour = property(0xFFFF0000, false),
            Volume = vol,
            VolumeDB = volDb,
            Pan = property(0.5, true),
            Mute = property(false, false),
            Solo = property(false, false),
            RecArm = property(false, false),
            Send1 = property(0.0, true),
            Send2 = property(0.25, true),
            Send3 = property(0.5, true),
            Send4 = property(1.0, true)
        };
    end

    local masterTracks = { Count = property(2, false) };
    for i = 0, 127 do
        local mType = property(i == 0 and "Send" or (i == 1 and "Output" or "Submix"), false);
        local mVolDb = property(0.0, false);
        local mVol = property(f32(0.707945764), true, function(v)
            mVolDb:external(calcVolumeDb(v));
        end);
        masterTracks[i] = {
            Type = mType,
            Name = property(i == 1 and "Master Out" or ("Aux " .. i), false),
            Volume = mVol,
            VolumeDB = mVolDb
        };
    end

    local currentTrack = {
        Index = property(0, false),
        Name = property("Track 1", false)
    };

    local sequencer = {
        Playing = property(false, false),
        RecordState = property(0, false),
        OverdubState = property(0, false),
        Loop = property(false, false),
        MetronomeEnabled = property(false, false),
        PlayheadPosition = function() return h.playhead; end,
        Play = function() end,
        Stop = function() end,
        Record = function() end,
        Overdub = function() end,
        RecordOff = function() end,
        BarBack = function() h.barBackCalls = h.barBackCalls + 1; end,
        BarForward = function() h.barForwardCalls = h.barForwardCalls + 1; end,
        StepBack = function() h.stepBackCalls = h.stepBackCalls + 1; end,
        StepForward = function() h.stepForwardCalls = h.stepForwardCalls + 1; end,
        JumpByBeat = function(d) h.jumpBeats[#h.jumpBeats + 1] = d; end
    };
    sequencer.Play = function() sequencer.Playing:external(true); end;
    sequencer.Stop = function() sequencer.Playing:external(false); end;
    sequencer.Record = function() sequencer.RecordState:external(2); end;
    sequencer.Overdub = function() sequencer.OverdubState:external(2); end;
    sequencer.RecordOff = function()
        sequencer.RecordState:external(0);
        sequencer.OverdubState:external(0);
    end;

    _G.mpc = {
        tracks = {
            normalTracks = normalTracks,
            masterTracks = masterTracks,
            currentTrack = currentTrack,
            SetCurrentTrack = function(name)
                local count = normalTracks.Count.value;
                for i = 0, count - 1 do
                    if normalTracks[i].Name.value == name then
                        currentTrack.Name:external(name);
                        currentTrack.Index:external(i);
                        return;
                    end
                end
            end
        },
        sequencer = sequencer,
        commandManager = {
            Undo = function() h.undoCalls = h.undoCalls + 1; end,
            Redo = function() h.redoCalls = h.redoCalls + 1; end
        },
        ui = {
            ShowTUIFeedback = function(msg) h.feedback[#h.feedback + 1] = msg; end
        }
    };

    local function mapKey(ch, num)
        return string.format("%d:%d", ch, num);
    end

    _G.mpcMcuBridge = {
        mappings = {
            script = {
                AddNoteToScript = function(ch, note)
                    local k = mapKey(ch, note);
                    need(not h.noteMappings[k], "duplicate note mapping " .. k);
                    h.noteMappings[k] = true;
                end,
                RemoveNoteToScript = function(ch, note)
                    local k = mapKey(ch, note);
                    need(h.noteMappings[k], "removing unmapped note " .. k);
                    h.noteMappings[k] = nil;
                end,
                AddCCToScript = function(ch, cc)
                    local k = mapKey(ch, cc);
                    need(not h.ccMappings[k], "duplicate CC mapping " .. k);
                    h.ccMappings[k] = true;
                end,
                RemoveCCToScript = function(ch, cc)
                    local k = mapKey(ch, cc);
                    need(h.ccMappings[k], "removing unmapped CC " .. k);
                    h.ccMappings[k] = nil;
                end,
                SetHandleSysex = function()
                    error("SetHandleSysex must NEVER be called");
                end
            }
        },
        midiOut = {
            SendMIDINoteOn = function(ch, note, vel, port)
                need(port == 0 and ch >= 0 and ch <= 15 and note >= 0 and note <= 127 and vel >= 0 and vel <= 127,
                     "valid SendMIDINoteOn");
                if ch == 0 then h.ledState[note] = vel; end
                h.outEvents[#h.outEvents + 1] = { kind = "noteon", ch = ch, note = note, vel = vel };
            end,
            SendMIDINoteOff = function(ch, note, vel, port)
                need(port == 0, "valid SendMIDINoteOff");
                if ch == 0 then h.ledState[note] = 0; end
                h.outEvents[#h.outEvents + 1] = { kind = "noteoff", ch = ch, note = note, vel = vel };
            end,
            SendMIDICC = function(ch, cc, val, port)
                need(port == 0 and ch >= 0 and ch <= 15 and cc >= 0 and cc <= 127 and val >= 0 and val <= 127,
                     "valid SendMIDICC");
                if not h.ccState[ch] then h.ccState[ch] = {}; end
                h.ccState[ch][cc] = val;
                h.outEvents[#h.outEvents + 1] = { kind = "cc", ch = ch, cc = cc, val = val };
            end,
            SendMIDISysex = function(bytes, port)
                need(port == 0 and type(bytes) == "string" and #bytes > 0, "valid SendMIDISysex");
                local b1 = string.byte(bytes, 1);
                local bn = string.byte(bytes, #bytes);
                need(b1 ~= 0xF0 and bn ~= 0xF7, "SendMIDISysex payload must omit F0/F7");
                if #bytes == 13 and bytes:sub(1, 5) == "\x00\x00\x66\x14\x12" then
                    local off = string.byte(bytes, 6);
                    local row = off >= 56 and 1 or 0;
                    local slot = ((off - row * 56) // 7) + 1;
                    h.lcdState[row][slot] = bytes:sub(7, 13);
                end
                h.outEvents[#h.outEvents + 1] = { kind = "sysex", payload = bytes };
            end
        },
        timer = {
            Start = function(ms)
                need(type(ms) == "number" and ms > 0, "valid timer interval");
                h.timerInterval = ms;
            end,
            Stop = function()
                h.timerInterval = nil;
            end,
            Now = function()
                return h.now;
            end
        }
    };

    dofile(scriptDir .. "/mpcMcuBridge.lua");

    function h:clearOut()
        self.outEvents = {};
    end

    function h:tick(deltaMs)
        self.now = self.now + (deltaMs or 10);
        if self.timerInterval ~= nil then
            mpcMcuBridge.HandleTimer();
        end
    end

    function h:sendFaderIn(strip0, pos14)
        local msb = (pos14 >> 7) & 0x7F;
        local lsb = pos14 & 0x7F;
        mpcMcuBridge.HandleMIDICC(1, strip0, msb);
        mpcMcuBridge.HandleMIDICC(1, 32 + strip0, lsb);
    end

    function h:lastMotorOut(strip0)
        local msb = nil;
        local lastPos = nil;
        for i = 1, #self.outEvents do
            local e = self.outEvents[i];
            if e.kind == "cc" and e.ch == 1 then
                if e.cc == strip0 then
                    msb = e.val;
                elseif e.cc == 32 + strip0 and msb ~= nil then
                    lastPos = ((msb << 7) | e.val);
                    msb = nil;
                end
            end
        end
        return lastPos;
    end

    function h:lastCC(ch, cc)
        for i = #self.outEvents, 1, -1 do
            local e = self.outEvents[i];
            if e.kind == "cc" and e.ch == ch and e.cc == cc then
                return e.val;
            end
        end
        return self.ccState[ch] and self.ccState[ch][cc] or nil;
    end

    function h:lastLed(note)
        for i = #self.outEvents, 1, -1 do
            local e = self.outEvents[i];
            if e.kind == "noteon" and e.ch == 0 and e.note == note then
                return e.vel;
            end
        end
        return self.ledState[note];
    end

    function h:lastLcdCell(slot, row)
        local targetOffset = (slot - 1) * 7 + row * 56;
        for i = #self.outEvents, 1, -1 do
            local e = self.outEvents[i];
            if e.kind == "sysex" and #e.payload == 13 and
               e.payload:sub(1, 5) == "\x00\x00\x66\x14\x12" and
               string.byte(e.payload, 6) == targetOffset then
                return e.payload:sub(7, 13);
            end
        end
        return self.lcdState[row][slot];
    end

    function h:rgbEvents()
        local out = {};
        for i = 1, #self.outEvents do
            local e = self.outEvents[i];
            if e.kind == "sysex" and e.payload:sub(1, 5) == "\x00\x00\x66\x14\x72" then
                out[#out + 1] = e.payload:sub(6, 13);
            end
        end
        return out;
    end

    function h:sevenSegTimeUpdates()
        local count = 0;
        for i = 1, #self.outEvents do
            local e = self.outEvents[i];
            if e.kind == "cc" and e.ch == 0 and e.cc >= 64 and e.cc <= 73 then
                count = count + 1;
            end
        end
        return count;
    end

    return h;
end

-- 1. All 9 motorized faders, touch suppression + release snap-back, empty/CV parking.
do
    local h = newHarness();
    mpc.tracks.normalTracks.Count:external(5);
    mpc.tracks.normalTracks[3].Type:external("MIDI");
    mpc.tracks.normalTracks[4].Type:external("CV");

    mpcMcuBridge.OnLoad();
    need(h.timerInterval == 10, "OnLoad starts single 10 ms timer");
    need(h:lastCC(1, 120) == 127, "OnLoad queries bridge profile via Ch2 CC 120 = 127");
    need(#h.feedback == 1, "OnLoad shows TUI feedback");

    -- Complete handshake as X-Touch (profile 1).
    h:clearOut();
    mpcMcuBridge.HandleMIDICC(1, 120, 1);

    -- Populated Drum/MIDI tracks position motors; CV (strip 4) and empty (strips 5..7) park at 0; Master (8) binds masterTracks[1] ("Output").
    local expectedUnity = math.floor(f32(0.707945764) * 16383.0 + 0.5);
    for s = 0, 3 do
        need(h:lastMotorOut(s) == expectedUnity, "populated strip motor synced: " .. s);
    end
    for s = 4, 7 do
        need(h:lastMotorOut(s) == 0, "CV and empty bank strips park motor at 0: " .. s);
    end
    need(h:lastMotorOut(8) == expectedUnity, "master fader 8 binds first Output masterTrack");

    -- Inbound fader moves across all 9 strips (0..8) -> MPC Volume updates.
    for s = 0, 3 do
        h:sendFaderIn(s, 8192);
        need(approxEq(mpc.tracks.normalTracks[s].Volume.value, f32(8192 / 16383.0)),
             "strip fader updates MPC track Volume: " .. s);
    end
    h:sendFaderIn(8, 16383);
    need(approxEq(mpc.tracks.masterTracks[1].Volume.value, 1.0), "master fader 8 updates Output Volume");
    h:sendFaderIn(8, 0);
    need(approxEq(mpc.tracks.masterTracks[1].Volume.value, 0.0), "master fader 8 reaches 0.0");

    -- Advance 150 ms so the unsensed fader moves above complete their quiet window before host pre-positioning.
    h:clearOut();
    for _ = 1, 15 do h:tick(10); end
    need(h:lastMotorOut(0) == 8192 and h:lastMotorOut(8) == 0,
         "unsensed fader moves assert motor targets after 150 ms quiet window");

    -- Touch suppression (104..112) and release motor assertion (channel strip 0 and Master 8).
    -- Reproduce exact physical X-Touch scenario: strip 0 starts at ~20% (3277), user touches cap (104),
    -- drags up to 15000, and releases cap -> zero motor bytes during drag, immediate 15000 motor send on release!
    h:clearOut();
    mpc.tracks.normalTracks[0].Volume:external(f32(3277 / 16383.0));
    need(h:lastMotorOut(0) == 3277, "strip 0 pre-positioned at ~20% (3277)");

    mpcMcuBridge.HandleMIDINoteOn(0, 104, 127); -- Touch strip 0
    h:clearOut();
    h:sendFaderIn(0, 6000);
    h:sendFaderIn(0, 11000);
    h:sendFaderIn(0, 15000);
    need(h:lastMotorOut(0) == nil, "touched fader drag emits zero motor Pitch Bend while held");
    mpcMcuBridge.HandleMIDINoteOff(0, 104, 0); -- Release strip 0 -> MUST emit 15000 to update X-Touch servo target!
    need(h:lastMotorOut(0) == 15000, "touch release immediately emits 15000 so X-Touch never snaps back to 20%");

    -- Dragging away from 15000 and back to 15000 while touched STILL re-asserts 15000 on release!
    mpcMcuBridge.HandleMIDINoteOn(0, 104, 127);
    h:clearOut();
    h:sendFaderIn(0, 4000);
    h:sendFaderIn(0, 15000);
    need(h:lastMotorOut(0) == nil, "away-and-back touched drag suppressed while held");
    mpcMcuBridge.HandleMIDINoteOff(0, 104, 0);
    need(h:lastMotorOut(0) == 15000, "away-and-back touched drag re-asserts 15000 on touch release");

    -- Host automation while touched without physical move snaps on release:
    mpcMcuBridge.HandleMIDINoteOn(0, 104, 127);
    h:clearOut();
    mpc.tracks.normalTracks[0].Volume:external(1.0);
    need(h:lastMotorOut(0) == nil, "touch hold suppresses host-driven motor writes on strip 0");
    mpcMcuBridge.HandleMIDINoteOff(0, 104, 0);
    need(h:lastMotorOut(0) == 16383, "touch release snaps motor 0 to authoritative MPC value");

    -- Master touch drag + host clamp snaps to authoritative MPC value on release:
    mpcMcuBridge.HandleMIDINoteOn(0, 112, 127); -- Touch Master 8
    h:sendFaderIn(8, 4096);
    mpc.tracks.masterTracks[1].Volume:external(0.75);
    h:clearOut();
    need(h:lastMotorOut(8) == nil, "master touch suppresses motor write");
    mpcMcuBridge.HandleMIDINoteOff(0, 112, 0);
    need(h:lastMotorOut(8) == math.floor(f32(0.75) * 16383.0 + 0.5),
         "master touch release snaps back to MPC authoritative level");

    -- Empty strip dragged while touched stays unparked while held, then parks back to 0 on release!
    mpcMcuBridge.HandleMIDINoteOn(0, 104 + 6, 127);
    h:clearOut();
    h:sendFaderIn(6, 12000);
    need(h:lastMotorOut(6) == nil, "touched empty strip does not fight finger");
    mpcMcuBridge.HandleMIDINoteOff(0, 104 + 6, 0);
    need(h:lastMotorOut(6) == 0, "released empty strip snaps back to 0");

    -- Unsensed fader move (not faderTouched): 150 ms quiet window suppresses motor output mid-throw,
    -- extends on continued travel, and latches final target on HandleTimer once 150 ms elapses!
    h:clearOut();
    h:sendFaderIn(0, 9500);
    need(approxEq(mpc.tracks.normalTracks[0].Volume.value, f32(9500 / 16383.0)),
         "unsensed fader move updates MPC Volume immediately");
    need(h:lastMotorOut(0) == nil, "unsensed fader move suppresses motor output at t=0");
    h:tick(100);
    need(h:lastMotorOut(0) == nil, "unsensed fader move stays quiet at t=100ms");
    h:sendFaderIn(0, 11000); -- Continued unsensed travel extends quiet window to t+150ms!
    h:tick(140);
    need(h:lastMotorOut(0) == nil, "extended unsensed quiet window still active at +140ms");
    h:tick(10);
    need(h:lastMotorOut(0) == 11000, "unsensed fader move asserts authoritative target 11000 at +150ms");

    -- Unsensed nudge on an empty strip also stays quiet for 150 ms, then re-parks at 0!
    h:clearOut();
    h:sendFaderIn(6, 7000);
    need(h:lastMotorOut(6) == nil, "unsensed nudge on empty strip suppressed during 150 ms quiet window");
    for _ = 1, 14 do h:tick(10); end
    need(h:lastMotorOut(6) == nil, "empty strip still quiet at 140 ms");
    h:tick(10);
    need(h:lastMotorOut(6) == 0, "empty strip re-parks to 0 after 150 ms quiet expiry");

    -- 60-step monotonic ramp (3000 -> 15000) with lagging/frozen VolumeDB: Row 1 LCD dB must stay
    -- strictly monotonic because formatVolumeCell computes dB directly from track.Volume.value!
    mpcMcuBridge.HandleMIDINoteOn(0, 104, 127);
    local prevDb = -200.0;
    for step = 0, 59 do
        local pos = 3000 + math.floor(step * 12000 / 59 + 0.5); -- 3000 .. 15000
        h:sendFaderIn(0, pos);
        -- Inject stale/lagging VolumeDB from 5 steps earlier to prove formatVolumeCell ignores it!
        mpc.tracks.normalTracks[0].VolumeDB:external(-16.84);
        local cell = h:lastLcdCell(1, 1);
        local parsed = tonumber((cell:gsub("%s+", "")));
        need(type(parsed) == "number", "Row 1 LCD cell parses as numeric dB at pos=" .. pos .. ": " .. tostring(cell));
        need(parsed >= prevDb,
             string.format("Row 1 dB strictly monotonic at step %d (prev=%.2f cur=%.2f)", step, prevDb, parsed));
        prevDb = parsed;
    end
    mpcMcuBridge.HandleMIDINoteOff(0, 104, 0);
    need(approxEq(prevDb, 4.47, 0.02), "60-step ramp reached +4.47 dB at 15000 monotonically");

    mpcMcuBridge.OnUnload();
end

-- 2. Pan, Sends 1..4, FLIP, LCD labels/values, and 2-char assignment display.
do
    local h = newHarness();
    mpc.tracks.normalTracks.Count:external(4);
    mpc.tracks.normalTracks[0].Name:external("Keygroup 01");
    mpc.tracks.normalTracks[0].Type:external("Keygroup");
    mpc.tracks.normalTracks[1].Type:external("Audio");
    mpc.tracks.normalTracks[1].Volume:external(0.0); -- -INF
    mpc.tracks.normalTracks[2].Type:external("MIDI");
    mpc.tracks.normalTracks[2].Volume:external(0.5); -- 64
    mpc.tracks.normalTracks[3].Type:external("CV");

    mpcMcuBridge.OnLoad();
    mpcMcuBridge.HandleMIDICC(1, 120, 1);

    -- Check LCD row 0 middle elision and row 1 formatting.
    need(h:lastLcdCell(1, 0) == "Keyp01 ", "LCD row 0 middle-elides 'Keygroup 01' -> 'Keyp01 '");
    need(h:lastLcdCell(1, 1) == "0.00   ", "LCD row 1 shows 0.00 dB at unity");
    need(h:lastLcdCell(2, 1) == "-INF   ", "LCD row 1 shows -INF at <= -96 dB");
    need(h:lastLcdCell(3, 1) == " 64    ", "LCD row 1 shows 0..127 integer for MIDI track");
    need(h:lastLcdCell(4, 1) == "------ ", "LCD row 1 shows ------ for CV track");
    need(h:lastLcdCell(5, 0) == "       " and h:lastLcdCell(5, 1) == "       ", "empty strip blanks LCD");

    -- Check PAN assignment display ('PN' -> CC 75 = 0x10, CC 74 = 0x0E) & rings.
    need(h:lastCC(0, 75) == 0x10 and h:lastCC(0, 74) == 0x0E, "2-char assignment shows PN");
    need(h:lastLed(42) == 127 and h:lastLed(41) == 0, "PAN LED lit, SEND LED off");
    need(h:lastCC(0, 48) == 70, "Pan ring at center 0.5 has center bit 64 (6 + 64 = 70)");
    need(h:lastCC(0, 50) == 0 and h:lastCC(0, 51) == 0, "MIDI and CV Pan rings are dark (0)");

    -- Turn Pan V-Pot clockwise (+10 detents) -> drains on 10 ms tick, shows transient Pan on row 1, push resets to 0.5.
    h:clearOut();
    mpcMcuBridge.HandleMIDICC(0, 16, 10);
    h:tick(10);
    need(mpc.tracks.normalTracks[0].Pan.value > 0.5, "V-Pot turn increases Pan");
    need(h:lastCC(0, 48) ~= 70 and (h:lastCC(0, 48) & 64) == 0, "off-center Pan clears center bit");
    local panCell = h:lastLcdCell(1, 1);
    need(panCell ~= nil and panCell:sub(1, 2) == "P+", "transient Pan LCD readout P+0xx shown: " .. tostring(panCell));

    -- After 2000 ms, transient Pan readout reverts to VolumeDB ("0.00   ").
    h:clearOut();
    h:tick(2000);
    need(h:lastLcdCell(1, 1) == "0.00   ", "transient Pan readout reverts to VolumeDB after 2000 ms");

    -- V-Pot push (note 32) resets Pan to 0.5.
    mpcMcuBridge.HandleMIDINoteOn(0, 32, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 32, 0);
    need(mpc.tracks.normalTracks[0].Pan.value == 0.5, "V-Pot push resets Pan to 0.5");
    need(h:lastLcdCell(1, 1) == "P+000  ", "Pan push displays P+000");

    -- Cycle SEND mode (Note 41): Send1 -> Send2 -> Send3 -> Send4 -> Send1.
    local expectedSendValues = { 0.0, 0.25, 0.5, 1.0 };
    for sIdx = 1, 4 do
        h:clearOut();
        mpcMcuBridge.HandleMIDINoteOn(0, 41, 127);
        mpcMcuBridge.HandleMIDINoteOff(0, 41, 0);
        need(h:lastLed(41) == 127 and h:lastLed(42) == 0, "SEND LED lit");
        need(h:lastCC(0, 75) == 0x13 and h:lastCC(0, 74) == (0x30 + sIdx),
             "2-char assignment shows S" .. sIdx);
        local expectedRing = math.floor(f32(f32(expectedSendValues[sIdx] * 10) + 0.5)) + 1;
        need(h:lastCC(0, 48) == expectedRing, "Send" .. sIdx .. " ring has no center bit: " .. expectedRing);
    end
    -- Right now in Send4 (value 1.0): push V-Pot 1 resets Send4 to 0.0 and shows "4:   0 ".
    h:clearOut();
    mpcMcuBridge.HandleMIDINoteOn(0, 32, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 32, 0);
    need(mpc.tracks.normalTracks[0].Send4.value == 0.0, "V-Pot push in SEND resets Send4 to 0.0");
    need(h:lastLcdCell(1, 1) == "4:   0 ", "Send4 reset displays '4:   0 '");

    -- Next press of SEND wraps to Send1; set Send1 to 1.0 and toggle FLIP (Note 50).
    mpcMcuBridge.HandleMIDINoteOn(0, 41, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 41, 0);
    mpc.tracks.normalTracks[0].Send1:external(1.0);
    h:clearOut();
    mpcMcuBridge.HandleMIDINoteOn(0, 50, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 50, 0);
    need(h:lastLed(50) == 127, "FLIP LED lit");
    need(h:lastMotorOut(0) == 16383, "FLIP moves strip 0 motor to Send1 (1.0 -> 16383)");
    need(h:lastMotorOut(2) == 0, "FLIP parks MIDI strip 2 motor at 0 because Send1 is inactive on MIDI");
    need(h:lastLcdCell(1, 1) == "1: 100 ", "FLIP shows Send1 '1: 100 ' on LCD row 1");
    need(h:lastCC(0, 50) == 6, "FLIP puts MIDI Volume (0.5 -> ring 6) onto V-Pot 3 ring");

    -- Flipped fader 0 edits Send1; flipped V-Pot 1 edits Volume; flipped V-Pot push is safe no-op!
    h:sendFaderIn(0, 8192);
    need(approxEq(mpc.tracks.normalTracks[0].Send1.value, f32(8192 / 16383.0)), "flipped fader edits Send1");
    local volBeforePush = mpc.tracks.normalTracks[0].Volume.value;
    mpcMcuBridge.HandleMIDINoteOn(0, 32, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 32, 0);
    need(mpc.tracks.normalTracks[0].Volume.value == volBeforePush, "flipped Volume push is a safe no-op");
    mpcMcuBridge.HandleMIDICC(0, 16, 5);
    h:tick(10);
    need(mpc.tracks.normalTracks[0].Volume.value > volBeforePush, "flipped V-Pot edits Volume");

    -- Master fader 8 STILL controls Master Output Volume during FLIP!
    h:sendFaderIn(8, 4096);
    need(approxEq(mpc.tracks.masterTracks[1].Volume.value, f32(4096 / 16383.0)),
         "Master fader 8 always controls Output Volume during FLIP");

    mpcMcuBridge.OnUnload();
end

-- 3. X-Touch RGB scribble strips sent ONLY on profile_id == 1, NEVER on 2 or 3.
do
    local h = newHarness();
    mpc.tracks.normalTracks.Count:external(3);
    mpc.tracks.normalTracks[0].Colour:external(0xFFFF0000); -- Red -> 1
    mpc.tracks.normalTracks[1].Colour:external(0xFF00FF00); -- Green -> 2
    mpc.tracks.normalTracks[2].Colour:external(0xFF000000); -- Populated dark/black -> fallback 7 (white)

    mpcMcuBridge.OnLoad();
    need(#h:rgbEvents() == 0, "no RGB SysEx emitted before profile 1 handshake");

    -- Profile 2 (generic): ZERO RGB SysEx.
    h:clearOut();
    mpcMcuBridge.HandleMIDICC(1, 120, 2);
    mpc.tracks.normalTracks[0].Colour:external(0xFF0000FF);
    need(#h:rgbEvents() == 0, "RGB SysEx NEVER emitted on profile_id == 2 (generic)");

    -- Profile 3 (xtouch-mini): ZERO RGB SysEx.
    h:clearOut();
    mpcMcuBridge.HandleMIDICC(1, 120, 3);
    mpc.tracks.normalTracks[0].Colour:external(0xFFFF0000);
    need(#h:rgbEvents() == 0, "RGB SysEx NEVER emitted on profile_id == 3 (xtouch-mini)");

    -- Profile 1 (xtouch): RGB SysEx emitted with exact palette + white fallback + 0 for empty slots!
    h:clearOut();
    mpcMcuBridge.HandleMIDICC(1, 120, 1);
    local rgbs = h:rgbEvents();
    need(#rgbs == 1, "RGB SysEx emitted once (deduplicated) on profile_id == 1");
    need(rgbs[1] == string.char(1, 2, 7, 0, 0, 0, 0, 0),
         "RGB palette maps Red=1, Green=2, dark-populated=7, empty=0");

    -- Deduplication check: setting identical Name/Colour/Pan/Volume emits zero redundant wire messages.
    h:clearOut();
    mpc.tracks.normalTracks[0].Name:external(mpc.tracks.normalTracks[0].Name.value);
    mpc.tracks.normalTracks[0].Colour:external(0xFFFF0010); -- Same Red palette code 1!
    need(#h.outEvents == 0, "deduplication suppresses unchanged RGB palette and LCD cells");

    mpcMcuBridge.OnUnload();
end

-- 3b. Ordered V-Pot saturation/reversal, authoritative rebasing, and 128-detent queue cap.
do
    local h = newHarness();
    mpcMcuBridge.OnLoad();
    mpcMcuBridge.HandleMIDICC(1, 120, 1);

    -- Ordered saturation must retain reversal within a 10 ms batch (+63 saturates at 1.0, then -63 steps down from 1.0).
    mpc.tracks.normalTracks[0].Pan:external(0.99);
    mpcMcuBridge.HandleMIDICC(0, 16, 63);  -- +63 -> clamps to 1.0
    mpcMcuBridge.HandleMIDICC(0, 16, 127); -- -63 -> 1.0 - 63/127
    h:tick(10);
    need(mpc.tracks.normalTracks[0].Pan.value == f32(1.0 - f32(63 / 127)),
         "ordered saturation/reversal within 10 ms V-Pot batch matches float32 contract");

    -- Authoritative rebase: external MPC change before HandleTimer rebases pending detents onto latest MPC value.
    mpcMcuBridge.HandleMIDICC(0, 16, 2); -- +2 pending
    mpc.tracks.normalTracks[0].Pan:external(0.25);
    h:tick(10);
    need(mpc.tracks.normalTracks[0].Pan.value == f32(0.25 + f32(1 / 127) + f32(1 / 127)),
         "queued V-Pot detents rebase onto latest authoritative MPC value");

    -- 128-detent per-slot burst cap: queueing 128 (+1) detents fills the slot, so trailing (-63) overflow detents are dropped.
    mpc.tracks.normalTracks[0].Pan:external(0.0);
    for _ = 1, 128 do mpcMcuBridge.HandleMIDICC(0, 16, 1); end   -- queue now full at 128 (+1 each)
    for _ = 1, 20 do mpcMcuBridge.HandleMIDICC(0, 16, 127); end  -- overflow (-63 * 20) dropped because cap=128
    h:tick(10);
    need(mpc.tracks.normalTracks[0].Pan.value == 1.0,
         "per-slot 128-detent burst cap drops excess detents cleanly");

    mpcMcuBridge.OnUnload();
end

-- 4. Continuous 250 ms V-Pot burst across 32-bit timer.Now() wrap WITHOUT 7-seg starvation.
do
    local h = newHarness();
    h.now = 0xFFFFFF9C; -- 100 ms before 32-bit unsigned wraparound!
    mpcMcuBridge.OnLoad();
    mpcMcuBridge.HandleMIDICC(1, 120, 1);
    mpc.tracks.normalTracks[0].Pan:external(0.0);
    h:clearOut();

    local displayUpdatesAt = {};
    -- Simulate 250 ms: V-Pot CC arriving every 2 ms (5 detents per 10 ms timer tick = 125 detents total),
    -- while playhead advances continuously.
    for step10 = 1, 25 do
        for sub = 1, 5 do
            h.now = h.now + 2;
            h.playhead = h.playhead + 30;
            mpcMcuBridge.HandleMIDICC(0, 16, 1);
        end
        local beforeCount = h:sevenSegTimeUpdates();
        mpcMcuBridge.HandleTimer();
        local afterCount = h:sevenSegTimeUpdates();
        if afterCount > beforeCount then
            displayUpdatesAt[#displayUpdatesAt + 1] = step10 * 10;
        end
    end

    need(#displayUpdatesAt == 5,
         "7-segment playhead display updated every 50 ms (5 times in 250 ms) during continuous V-Pot burst");
    for i = 1, 5 do
        need(displayUpdatesAt[i] == i * 50, "display update #" .. i .. " occurred at " .. (i * 50) .. " ms");
    end
    need(mpc.tracks.normalTracks[0].Pan.value > 0.95, "all 125 V-Pot detents drained across 25 10ms batches");

    mpcMcuBridge.OnUnload();
end

-- 5. Banking, Selection, Auto-page, Clip exclusion, Channel buttons, Transport & Jog.
do
    local h = newHarness();
    mpc.tracks.normalTracks.Count:external(11);
    -- Track 1 is "Clip" -> must be excluded from eligible strips (10 eligible tracks total: 0, 2..10).
    mpc.tracks.normalTracks[1].Type:external("Clip");

    mpcMcuBridge.OnLoad();
    mpcMcuBridge.HandleMIDICC(1, 120, 1);
    need(h:lastLcdCell(1, 0) == "Track1 " and h:lastLcdCell(2, 0) == "Track3 ",
         "Clip track excluded from eligible channel strips");

    -- Manual BANK > (note 47): steps offset 0 -> 8 (Track 10 and Track 11 on strips 1..2; "Track10" -> "Trak10 ").
    h:clearOut();
    mpcMcuBridge.HandleMIDINoteOn(0, 47, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 47, 0);
    need(h:lastLcdCell(1, 0) == "Trak10 " and h:lastLcdCell(2, 0) == "Trak11 ",
         "BANK > advances by 8 eligible tracks");
    -- Unrelated property update must NOT override manual BANK browsing!
    mpc.tracks.normalTracks[0].Volume:external(0.5);
    need(h:lastLcdCell(1, 0) == "Trak10 ", "manual BANK browsing preserved when selection did not change");

    -- CH < (note 48) steps back by 1 (offset 8 -> 7); CH > (note 49) steps forward by 1 (offset 7 -> 8).
    mpcMcuBridge.HandleMIDINoteOn(0, 48, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 48, 0);
    need(h:lastLcdCell(1, 0) == "Track9 ", "CH < steps offset by -1");
    mpcMcuBridge.HandleMIDINoteOn(0, 49, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 49, 0);
    need(h:lastLcdCell(1, 0) == "Trak10 ", "CH > steps offset by +1");

    -- External currentTrack selection change to Track 4 (index 3, eligible pos 2, outside [8..15]) auto-pages to offset 0!
    mpc.tracks.currentTrack.Index:external(3);
    mpc.tracks.currentTrack.Name:external("Track 4");
    need(h:lastLcdCell(1, 0) == "Track1 " and h:lastLed(26) == 127,
         "external selection outside active window auto-pages bank 0 into view");

    -- External currentTrack selection change to Track 10 (index 9, eligible pos 8, outside [0..7]) auto-pages to offset 8!
    mpc.tracks.currentTrack.Index:external(9);
    mpc.tracks.currentTrack.Name:external("Track 10");
    need(h:lastLcdCell(1, 0) == "Trak10 " and h:lastLed(24) == 127,
         "external selection outside active window auto-pages bank 8 into view");

    -- Return to bank 0 via external selection of Track 1 (index 0):
    mpc.tracks.currentTrack.Index:external(0);
    mpc.tracks.currentTrack.Name:external("Track 1");
    need(h:lastLcdCell(1, 0) == "Track1 " and h:lastLed(24) == 127,
         "external selection back to Track 1 auto-pages bank 0");

    -- SELECT button 2 (note 25 -> Track 3, index 2) calls SetCurrentTrack and updates SELECT LEDs.
    mpcMcuBridge.HandleMIDINoteOn(0, 25, 127);
    mpcMcuBridge.HandleMIDINoteOff(0, 25, 0);
    need(mpc.tracks.currentTrack.Index.value == 2, "SELECT note 25 selects bound Track 3");
    need(h:lastLed(24) == 0 and h:lastLed(25) == 127, "SELECT LEDs updated");

    -- REC (0), SOLO (8), MUTE (16) toggle track flags and LEDs.
    mpcMcuBridge.HandleMIDINoteOn(0, 0, 127); mpcMcuBridge.HandleMIDINoteOff(0, 0, 0);
    mpcMcuBridge.HandleMIDINoteOn(0, 8, 127); mpcMcuBridge.HandleMIDINoteOff(0, 8, 0);
    mpcMcuBridge.HandleMIDINoteOn(0, 16, 127); mpcMcuBridge.HandleMIDINoteOff(0, 16, 0);
    need(mpc.tracks.normalTracks[0].RecArm.value and h:lastLed(0) == 127, "REC arm toggle + LED");
    need(mpc.tracks.normalTracks[0].Solo.value and h:lastLed(8) == 127, "SOLO toggle + LED");
    need(mpc.tracks.normalTracks[0].Mute.value and h:lastLed(16) == 127, "MUTE toggle + LED");

    -- Transport & utilities: PLAY (94), STOP (93), REC (95), SHIFT+REC (Overdub), CYCLE (86), CLICK (89),
    -- REW/FF (91/92), UNDO/SHIFT+UNDO (81), Jog (CC 60) + SCRUB (101).
    need(h:lastLed(93) == 127 and h:lastLed(94) == 0, "STOP LED lit when stopped");
    mpcMcuBridge.HandleMIDINoteOn(0, 94, 127); mpcMcuBridge.HandleMIDINoteOff(0, 94, 0);
    need(mpc.sequencer.Playing.value and h:lastLed(94) == 127 and h:lastLed(93) == 0, "PLAY starts & lights LED");
    mpcMcuBridge.HandleMIDINoteOn(0, 93, 127); mpcMcuBridge.HandleMIDINoteOff(0, 93, 0);
    need(not mpc.sequencer.Playing.value and h:lastLed(93) == 127, "STOP stops & lights LED");

    mpcMcuBridge.HandleMIDINoteOn(0, 95, 127); mpcMcuBridge.HandleMIDINoteOff(0, 95, 0);
    need(mpc.sequencer.RecordState.value == 2 and h:lastLed(95) == 127, "REC starts recording & lights LED");
    mpcMcuBridge.HandleMIDINoteOn(0, 95, 127); mpcMcuBridge.HandleMIDINoteOff(0, 95, 0);
    need(mpc.sequencer.RecordState.value == 0 and h:lastLed(95) == 0, "REC toggles off");

    mpcMcuBridge.HandleMIDINoteOn(0, 70, 127); -- Hold SHIFT
    mpcMcuBridge.HandleMIDINoteOn(0, 95, 127); mpcMcuBridge.HandleMIDINoteOff(0, 95, 0);
    need(mpc.sequencer.OverdubState.value == 2 and h:lastLed(95) == 127, "SHIFT+REC toggles Overdub on");
    mpcMcuBridge.HandleMIDINoteOn(0, 81, 127); mpcMcuBridge.HandleMIDINoteOff(0, 81, 0);
    need(h.redoCalls == 1 and h.undoCalls == 0, "SHIFT+UNDO calls Redo");
    mpcMcuBridge.HandleMIDICC(0, 60, 1);
    need(h.stepForwardCalls == 1, "SHIFT+Jog steps forward finely");
    mpcMcuBridge.HandleMIDINoteOff(0, 70, 0); -- Release SHIFT

    mpcMcuBridge.HandleMIDINoteOn(0, 81, 127); mpcMcuBridge.HandleMIDINoteOff(0, 81, 0);
    need(h.undoCalls == 1, "UNDO (note 81) calls Undo");
    mpcMcuBridge.HandleMIDINoteOn(0, 86, 127); mpcMcuBridge.HandleMIDINoteOff(0, 86, 0);
    need(mpc.sequencer.Loop.value and h:lastLed(86) == 127, "CYCLE toggles Loop + LED");
    mpcMcuBridge.HandleMIDINoteOn(0, 89, 127); mpcMcuBridge.HandleMIDINoteOff(0, 89, 0);
    need(mpc.sequencer.MetronomeEnabled.value and h:lastLed(89) == 127, "CLICK toggles Metronome + LED");
    mpcMcuBridge.HandleMIDINoteOn(0, 91, 127); mpcMcuBridge.HandleMIDINoteOff(0, 91, 0);
    mpcMcuBridge.HandleMIDINoteOn(0, 92, 127); mpcMcuBridge.HandleMIDINoteOff(0, 92, 0);
    need(h.barBackCalls == 1 and h.barForwardCalls == 1, "REW/FF call BarBack/BarForward");

    mpcMcuBridge.HandleMIDICC(0, 60, 67); -- -3 beats
    need(#h.jumpBeats == 1 and h.jumpBeats[1] == -3, "normal Jog calls JumpByBeat(-3)");
    mpcMcuBridge.HandleMIDINoteOn(0, 101, 127); mpcMcuBridge.HandleMIDINoteOff(0, 101, 0); -- SCRUB on
    need(h:lastLed(101) == 127, "SCRUB LED lit");
    mpcMcuBridge.HandleMIDICC(0, 60, 66); -- -2 fine steps
    need(h.stepBackCalls == 2, "SCRUB+Jog calls StepBack");

    mpcMcuBridge.OnUnload();
end

-- 6. Every B4 transition reset (bank/channel shift, normal/master Count/Type change, Flip, Send switch, profile 0).
do
    local transitions = {
        {
            name = "BANK > shift",
            trigger = function()
                mpcMcuBridge.HandleMIDINoteOn(0, 47, 127);
                mpcMcuBridge.HandleMIDINoteOff(0, 47, 0);
            end,
            newSlot0Track = 8
        },
        {
            name = "CH > shift",
            trigger = function()
                mpcMcuBridge.HandleMIDINoteOn(0, 49, 127);
                mpcMcuBridge.HandleMIDINoteOff(0, 49, 0);
            end,
            newSlot0Track = 1
        },
        {
            name = "normalTracks.Count change",
            trigger = function()
                mpc.tracks.normalTracks.Count:external(6);
            end,
            newSlot0Track = 0
        },
        {
            name = "bound normalTrack Type change",
            trigger = function()
                mpc.tracks.normalTracks[0].Type:external("Audio");
            end,
            newSlot0Track = 0
        },
        {
            name = "FLIP toggle",
            trigger = function()
                mpcMcuBridge.HandleMIDINoteOn(0, 50, 127);
                mpcMcuBridge.HandleMIDINoteOff(0, 50, 0);
            end,
            newSlot0Track = 0,
            flipped = true
        },
        {
            name = "PAN -> SEND assignment switch",
            trigger = function()
                mpcMcuBridge.HandleMIDINoteOn(0, 41, 127);
                mpcMcuBridge.HandleMIDINoteOff(0, 41, 0);
            end,
            newSlot0Track = 0
        },
        {
            name = "profile_id 0 disconnect -> profile_id 1 reconnect",
            trigger = function()
                mpcMcuBridge.HandleMIDICC(1, 120, 0);
            end,
            disconnected = true,
            newSlot0Track = 0
        }
    };

    for _, tc in ipairs(transitions) do
        local h = newHarness();
        mpc.tracks.normalTracks.Count:external(12);
        mpcMcuBridge.OnLoad();
        mpcMcuBridge.HandleMIDICC(1, 120, 1);

        -- Stage dirty partial state on strip 0 and strip 1 before transition:
        -- (1) Touch barrier held down on strip 0 (Note 104),
        -- (2) Unsensed 150 ms quiet barrier active on strip 1 (sendFaderIn without touch),
        -- (3) Partial MSB latch on strip 0 (CC 0 = 0x7F without LSB),
        -- (4) Queued V-Pot detent on slot 1 (CC 16 = 10, not yet drained by HandleTimer).
        mpcMcuBridge.HandleMIDINoteOn(0, 104, 127);
        h:sendFaderIn(1, 14000);
        mpcMcuBridge.HandleMIDICC(1, 0, 0x7F);
        mpcMcuBridge.HandleMIDICC(0, 16, 10);

        local prePan0 = mpc.tracks.normalTracks[0].Pan.value;
        local preTargetIdx = tc.newSlot0Track;
        local preVolNew = mpc.tracks.normalTracks[preTargetIdx].Volume.value;
        local prePanNew = mpc.tracks.normalTracks[preTargetIdx].Pan.value;
        local preSend1New = mpc.tracks.normalTracks[preTargetIdx].Send1.value;

        -- Fire the B4 transition!
        tc.trigger();

        if tc.disconnected then
            need(h.timerInterval == nil, "profile 0 stops timer");
            for _, p in ipairs(h.properties) do
                need(p:clean(), "profile 0 detaches all MPC property listeners");
            end
            -- Orphan LSB & timer while disconnected must do nothing, then reconnect profile 1:
            mpcMcuBridge.HandleMIDICC(1, 32, 0x7F);
            need(mpc.tracks.normalTracks[0].Volume.value == preVolNew,
                 "orphan LSB ignored after profile 0 reset");
            mpcMcuBridge.HandleMIDICC(1, 120, 1);
            need(h.timerInterval == 10, "profile 1 reconnect restarts 10 ms timer");
        else
            -- (a) Orphan LSB (CC 32) must NOT combine with pre-transition MSB latch!
            mpcMcuBridge.HandleMIDICC(1, 32, 0x7F);
            need(mpc.tracks.normalTracks[preTargetIdx].Volume.value == preVolNew and
                 mpc.tracks.normalTracks[preTargetIdx].Pan.value == prePanNew,
                 tc.name .. ": partial MSB latch cleared");

            -- (b) Timer tick must NOT apply pre-transition queued V-Pot detents!
            h:tick(10);
            need(mpc.tracks.normalTracks[0].Pan.value == prePan0 and
                 mpc.tracks.normalTracks[preTargetIdx].Pan.value == prePanNew and
                 mpc.tracks.normalTracks[preTargetIdx].Volume.value == preVolNew and
                 mpc.tracks.normalTracks[preTargetIdx].Send1.value == preSend1New,
                 tc.name .. ": pending V-Pot queue cleared");

            -- (c) External MPC change must move motor 0 and motor 1 immediately
            --     (both touch barrier on strip 0 and 150 ms quiet barrier on strip 1 were cleared)!
            h:clearOut();
            if tc.flipped then
                mpc.tracks.normalTracks[preTargetIdx].Pan:external(0.25);
                mpc.tracks.normalTracks[preTargetIdx + 1].Pan:external(0.25);
            else
                mpc.tracks.normalTracks[preTargetIdx].Volume:external(0.25);
                mpc.tracks.normalTracks[preTargetIdx + 1].Volume:external(0.25);
            end
            need(h:lastMotorOut(0) == math.floor(f32(0.25) * 16383.0 + 0.5),
                 tc.name .. ": remapped strip touch barrier cleared");
            need(h:lastMotorOut(1) == math.floor(f32(0.25) * 16383.0 + 0.5),
                 tc.name .. ": remapped strip 150 ms quiet barrier cleared");
        end

        mpcMcuBridge.OnUnload();
    end

    -- Master B4 reset on masterTracks.Count / Type change, plus OnUnload zero-leak verification:
    local h = newHarness();
    mpcMcuBridge.OnLoad();
    mpcMcuBridge.HandleMIDICC(1, 120, 1);
    mpcMcuBridge.HandleMIDINoteOn(0, 112, 127); -- Hold Master touch
    mpcMcuBridge.HandleMIDICC(1, 8, 0x7F);      -- Partial Master MSB latch
    mpc.tracks.masterTracks[0].Type:external("Output"); -- Master binding shifts from idx 1 to idx 0!
    local m0Vol = mpc.tracks.masterTracks[0].Volume.value;
    mpcMcuBridge.HandleMIDICC(1, 40, 0x7F);     -- Orphan Master LSB must be ignored
    need(mpc.tracks.masterTracks[0].Volume.value == m0Vol, "master Type remap clears Master MSB latch");
    h:clearOut();
    mpc.tracks.masterTracks[0].Volume:external(0.5);
    need(h:lastMotorOut(8) == math.floor(f32(0.5) * 16383.0 + 0.5),
         "master Type remap clears Master touch barrier");

    -- Verify OnUnload stops timer and leaves ZERO mappings and ZERO property listeners!
    mpcMcuBridge.OnUnload();
    need(h.timerInterval == nil, "OnUnload stops timer");
    need(next(h.noteMappings) == nil, "OnUnload removes every note mapping");
    need(next(h.ccMappings) == nil, "OnUnload removes every CC mapping");
    for idx, p in ipairs(h.properties) do
        need(p:clean(), "OnUnload leaves zero lingering listeners on property #" .. idx);
    end
end

-- 7. End-to-End C-Core <-> Lua Integration Test (real compiled mcu_bridge_core binary!).
do
    local cBin = os.getenv("MCU_BRIDGE_TEST_BIN") or (scriptDir .. "/package/mcu_bridge_core_test");

    local function toHex(bytesStr)
        local t = {};
        for i = 1, #bytesStr do
            t[i] = string.format("%02x", string.byte(bytesStr, i));
        end
        return table.concat(t);
    end

    local function fromHex(hex)
        local t = {};
        for i = 1, #hex, 2 do
            t[#t + 1] = tonumber(hex:sub(i, i + 1), 16);
        end
        return t;
    end

    local coreState = "INIT";
    local function coreStep(op, arg)
        local cmd = string.format("%q --step %s %s %s", cBin, coreState, op, arg or "");
        local pipe = assert(io.popen(cmd, "r"));
        local out = pipe:read("*a");
        local ok = pipe:close();
        need(ok == true or ok == 0, "C core --step execution succeeded for " .. op);
        local st = out:match("STATE (%x*)");
        local virt = out:match("VIRT (%x*)");
        local phys = out:match("PHYS (%x*)");
        need(st and #st > 0, "C core returned STATE");
        coreState = st;
        return fromHex(virt or ""), fromHex(phys or "");
    end

    -- Encodes Lua midiOut events into raw wire bytes (adding F0..F7 around SendMIDISysex).
    local function encodeLuaOutBytes(events)
        local b = {};
        for i = 1, #events do
            local e = events[i];
            if e.kind == "noteon" then
                b[#b + 1] = string.char(0x90 | e.ch, e.note, e.vel);
            elseif e.kind == "noteoff" then
                b[#b + 1] = string.char(0x80 | e.ch, e.note, e.vel);
            elseif e.kind == "cc" then
                b[#b + 1] = string.char(0xB0 | e.ch, e.cc, e.val);
            elseif e.kind == "sysex" then
                b[#b + 1] = "\xF0" .. e.payload .. "\xF7";
            end
        end
        return table.concat(b);
    end

    -- Delivers translated Virtual port MIDI bytes from C core into mapped mpcMcuBridge callbacks.
    local function deliverVirtToLua(h, byteArr)
        local i = 1;
        while i <= #byteArr do
            local st = byteArr[i];
            if st == 0xF0 then
                while i <= #byteArr and byteArr[i] ~= 0xF7 do i = i + 1; end
                i = i + 1;
            else
                local kind = st & 0xF0;
                local ch = st & 0x0F;
                local d1 = byteArr[i + 1] or 0;
                local d2 = byteArr[i + 2] or 0;
                local k = string.format("%d:%d", ch, d1);
                if kind == 0x90 and h.noteMappings[k] then
                    if d2 == 0 then
                        mpcMcuBridge.HandleMIDINoteOff(ch, d1, 0);
                    else
                        mpcMcuBridge.HandleMIDINoteOn(ch, d1, d2);
                    end
                elseif kind == 0x80 and h.noteMappings[k] then
                    mpcMcuBridge.HandleMIDINoteOff(ch, d1, d2);
                elseif kind == 0xB0 and h.ccMappings[k] then
                    mpcMcuBridge.HandleMIDICC(ch, d1, d2);
                end
                i = i + 3;
            end
        end
    end

    local h = newHarness();
    mpc.tracks.normalTracks.Count:external(2);
    mpc.tracks.normalTracks[0].Name:external("Kick 808");
    mpc.tracks.normalTracks[0].Colour:external(0xFF0000FF); -- Blue -> palette 4
    mpc.tracks.normalTracks[0].Volume:external(0.5);
    mpc.tracks.masterTracks[1].Volume:external(1.0);

    -- C core connects physical X-Touch (profile 1) BEFORE Lua OnLoad (tests OnLoad CC 120 query!).
    coreStep("SET_PROFILE", "1");

    mpcMcuBridge.OnLoad();
    local loadOut = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    local virtReply, _ = coreStep("VIRT", toHex(loadOut));
    -- C core must reply B1 78 01 (Ch2 CC 120 = 1) to Lua's OnLoad query!
    need(#virtReply == 3 and virtReply[1] == 0xB1 and virtReply[2] == 120 and virtReply[3] == 1,
         "C core answers Lua OnLoad CC 120 query with profile 1");

    -- Deliver B1 78 01 into Lua -> Lua emits full refresh -> feed back into C core -> inspect raw MCU wire!
    deliverVirtToLua(h, virtReply);
    local refreshBytes = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    local _, physWire = coreStep("VIRT", toHex(refreshBytes));
    local physStr = "";
    do
        local chars = {};
        for i = 1, #physWire do chars[i] = string.char(physWire[i]); end
        physStr = table.concat(chars);
    end

    -- Verify raw MCU motor Pitch Bend on strip 0 (0.5 -> 8192 -> E0 00 40) and Master 8 (1.0 -> 16383 -> E8 7F 7F):
    local posHalf = math.floor(f32(0.5) * 16383.0 + 0.5);
    local pb0 = string.char(0xE0, posHalf & 0x7F, (posHalf >> 7) & 0x7F);
    local pb8 = string.char(0xE8, 0x7F, 0x7F);
    need(physStr:find(pb0, 1, true) ~= nil, "E2E physical output contains raw Pitch Bend E0 for strip 0");
    need(physStr:find(pb8, 1, true) ~= nil, "E2E physical output contains raw Pitch Bend E8 for Master 8");

    -- Verify raw 2x56 LCD SysEx F0 00 00 66 14 12 00 'Kic808 ' F7:
    local expectedLcd0 = "\xF0\x00\x00\x66\x14\x12\x00Kic808 \xF7";
    need(physStr:find(expectedLcd0, 1, true) ~= nil, "E2E physical output contains raw MCU LCD SysEx");

    -- Verify raw X-Touch RGB SysEx F0 00 00 66 14 72 04 01 00..00 F7:
    local expectedRgb = "\xF0\x00\x00\x66\x14\x72" .. string.char(4, 1, 0, 0, 0, 0, 0, 0) .. "\xF7";
    need(physStr:find(expectedRgb, 1, true) ~= nil, "E2E physical output contains raw X-Touch RGB SysEx");

    -- Now feed raw physical MCU input bytes (Fader 1 -> 16383: E0 7F 7F, V-Pot 1 +4: B0 10 04, Play: 90 5E 7F,
    -- PLUS non-MCU junk 91 3C 7F + F8 MIDI clock!) through C core -> Lua -> C core!
    local rawPhysIn = "\xE0\x7F\x7F\xF8\xB0\x10\x04\x90\x5E\x7F\x91\x3C\x7F";
    local virtIn, servoOut = coreStep("PHYS", toHex(rawPhysIn));
    need(#servoOut == 0, "E2E xtouch profile emits zero servo echo");
    deliverVirtToLua(h, virtIn);
    h:tick(10); -- Drain queued V-Pot detent batch!

    need(approxEq(mpc.tracks.normalTracks[0].Volume.value, 1.0), "E2E raw Pitch Bend E0 7F 7F drove MPC Volume to 1.0");
    need(approxEq(mpc.tracks.normalTracks[0].Pan.value, f32(0.5 + f32(4 / 127))), "E2E raw V-Pot drove MPC Pan");
    need(mpc.sequencer.Playing.value == true, "E2E raw Play Note 94 started MPC sequencer");

    -- Feed Lua's resulting feedback back through C core -> verify Play LED (90 5E 7F), Stop LED off (90 5D 00),
    -- Pan ring CC 48, and "+6.00  " LCD row 1 SysEx on physical wire!
    local fbBytes = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    local _, physFb = coreStep("VIRT", toHex(fbBytes));
    local fbStr = "";
    do
        local chars = {};
        for i = 1, #physFb do chars[i] = string.char(physFb[i]); end
        fbStr = table.concat(chars);
    end
    need(fbStr:find("\x90\x5E\x7F", 1, true) ~= nil and fbStr:find("\x90\x5D\x00", 1, true) ~= nil,
         "E2E physical output updates Play/Stop LEDs");
    need(fbStr:find("\xF0\x00\x00\x66\x14\x12\x38P+", 1, true) ~= nil,
         "E2E physical output updates strip 0 row 1 LCD SysEx (offset 0x38)");

    -- E2E physical X-Touch touched fader drag + touch release test (profile=1, raw_fader_echo=0):
    -- 1. Pre-position strip 0 at 3277 (~20%), flush initial motor E0 to physical wire.
    mpc.tracks.normalTracks[0].Volume:external(f32(3277 / 16383.0));
    h:tick(200); -- Ensure any prior unsensed quiet window from earlier E2E step has expired
    local preDragBytes = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    coreStep("VIRT", toHex(preDragBytes));

    -- 2. Physical X-Touch sends Touch 0 ON (90 68 7F) + drag to 15000 (E0 18 75, 15000 = 0x75<<7 | 0x18):
    local virtTouchDrag, physEcho1 = coreStep("PHYS", "90687fe01875");
    need(#physEcho1 == 0, "E2E xtouch emits zero direct servo echo on touched drag");
    deliverVirtToLua(h, virtTouchDrag);
    local dragLuaOut = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    local _, physDuringTouch = coreStep("VIRT", toHex(dragLuaOut));
    for i = 1, #physDuringTouch do
        need(physDuringTouch[i] ~= 0xE0, "E2E zero 0xE0 motor Pitch Bend sent while fader 0 is touched");
    end

    -- 3. Physical X-Touch sends Touch 0 OFF (90 68 00) -> MUST emit E0 18 75 (15000) to X-Touch!
    local virtTouchRel, _ = coreStep("PHYS", "906800");
    deliverVirtToLua(h, virtTouchRel);
    local relLuaOut = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    local _, physOnRelease = coreStep("VIRT", toHex(relLuaOut));
    local relStr = "";
    do
        local chars = {};
        for i = 1, #physOnRelease do chars[i] = string.char(physOnRelease[i]); end
        relStr = table.concat(chars);
    end
    need(relStr:find("\xE0\x18\x75", 1, true) ~= nil,
         "E2E xtouch emits E0 18 75 (15000) immediately on NoteOff 104 so physical fader holds released position");

    -- Switch C core to profile 2 (generic): verify raw fader servo echo ON and zero RGB SysEx!
    local virtGen, _ = coreStep("SET_PROFILE", "2");
    deliverVirtToLua(h, virtGen);
    local genRefresh = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    local _, genPhys = coreStep("VIRT", toHex(genRefresh));
    local genPhysStr = "";
    do
        local chars = {};
        for i = 1, #genPhys do chars[i] = string.char(genPhys[i]); end
        genPhysStr = table.concat(chars);
    end
    need(genPhysStr:find("\xF0\x00\x00\x66\x14\x72", 1, true) == nil,
         "E2E generic profile never emits X-Touch RGB SysEx");
    local _, genServo = coreStep("PHYS", "e12040");
    need(#genServo == 3 and genServo[1] == 0xE1 and genServo[2] == 0x20 and genServo[3] == 0x40,
         "E2E generic profile echoes physical fader Pitch Bend for servo loop");

    -- Switch C core to profile 3 (xtouch-mini): verify 16256 -> 16383 Master scaling and motor/LCD/RGB/7-seg suppression!
    local virtMini, _ = coreStep("SET_PROFILE", "3");
    deliverVirtToLua(h, virtMini);
    local miniRefresh = encodeLuaOutBytes(h.outEvents);
    h:clearOut();
    local _, miniPhys = coreStep("VIRT", toHex(miniRefresh));
    local miniPhysStr = "";
    do
        local chars = {};
        for i = 1, #miniPhys do chars[i] = string.char(miniPhys[i]); end
        miniPhysStr = table.concat(chars);
    end
    need(miniPhysStr:find("\xF0\x00\x00\x66\x14\x12", 1, true) == nil and
         miniPhysStr:find("\xF0\x00\x00\x66\x14\x72", 1, true) == nil,
         "E2E xtouch-mini suppresses all LCD and RGB SysEx");
    for i = 1, #miniPhys, 3 do
        local st = miniPhys[i];
        local d1 = miniPhys[i + 1];
        need((st & 0xF0) ~= 0xE0, "E2E xtouch-mini emits zero motor Pitch Bend");
        if st == 0xB0 then
            need(d1 >= 48 and d1 <= 55, "E2E xtouch-mini emits only V-Pot ring CCs 48..55");
        elseif st == 0x90 or st == 0x80 then
            need((d1 >= 40 and d1 <= 45) or (d1 >= 86 and d1 <= 95),
                 "E2E xtouch-mini emits only supported button LED notes");
        end
    end
    -- Mini physical Master fader max E8 00 7F (16256) scales to 16383 -> Master Volume = 1.0!
    mpc.tracks.masterTracks[1].Volume:external(0.0);
    local virtMiniMaster, _ = coreStep("PHYS", "e8007f");
    deliverVirtToLua(h, virtMiniMaster);
    need(approxEq(mpc.tracks.masterTracks[1].Volume.value, 1.0),
         "E2E xtouch-mini Master E8 00 7F (16256) scales to 16383 -> MPC Master Volume 1.0");

    mpcMcuBridge.OnUnload();
    for _, p in ipairs(h.properties) do need(p:clean(), "E2E clean listeners after OnUnload"); end
end

print(string.format(
    "PASS test-lua.lua: %d assertions passed (9 motorized faders + touch/snap/park, Pan/Send1-4/FLIP/LCD/7-seg, RGB profile isolation, 250ms V-Pot burst without 50ms display starvation, all B4 transition resets, OnUnload zero-leak, and C-core <-> Lua E2E wire integration)",
    checks));
