-- MPC 3.11 / interface 1.0 MCU controller script paired with mpc-mcu-bridge.
-- MPC owns all musical, mixer, selection, and transport state.
local deviceName = "mpcMcuBridge";
local midiPortIndex = 0;
local mcuChannel = 0;
local bridgeChannel = 1;

local numStrips = 8;
local masterStrip = 8; -- 0-based strip index 8 (9th fader).
local timerIntervalMs = 10;
local displayIntervalMs = 50;
local faderQuietMs = 150;
local transientDisplayMs = 2000;
local maxQueuedPerSlot = 128;

local firstEncoderCC = 16;
local firstRingCC = 48;
local jogWheelCC = 60;
local firstTimecodeCC = 64;
local assignRightCC = 74;
local assignLeftCC = 75;
local profileCC = 120;
local profileQueryValue = 127;

local noteSend = 41;
local notePan = 42;
local noteBankLeft = 46;
local noteBankRight = 47;
local noteChanLeft = 48;
local noteChanRight = 49;
local noteFlip = 50;
local noteShift = 70;
local noteUndo = 81;
local noteCycle = 86;
local noteClick = 89;
local noteRewind = 91;
local noteForward = 92;
local noteStop = 93;
local notePlay = 94;
local noteRecord = 95;
local noteScrub = 101;
local firstTouchNote = 104;
local lastTouchNote = 112;
local noteSmpteLed = 113;
local noteBeatsLed = 114;

local profileDisconnected = 0;
local profileXTouch = 1;
local profileGeneric = 2;

local eligibleTypes = {
    Drum = true,
    Keygroup = true,
    Plugin = true,
    Audio = true,
    MIDI = true,
    CV = true
};

local mixableTypes = {
    Drum = true,
    Keygroup = true,
    Plugin = true,
    Audio = true
};

-- Exact list of mapped Channel 1 (0) notes and CCs, and Channel 2 (1) CCs.
local mappedMcuNotes = {};
do
    for n = 0, 39 do mappedMcuNotes[#mappedMcuNotes + 1] = n; end
    local extras = {
        noteSend, notePan,
        noteBankLeft, noteBankRight, noteChanLeft, noteChanRight,
        noteFlip, noteShift, noteUndo, noteCycle, noteClick,
        noteRewind, noteForward, noteStop, notePlay, noteRecord,
        noteScrub
    };
    for i = 1, #extras do mappedMcuNotes[#mappedMcuNotes + 1] = extras[i]; end
    for n = firstTouchNote, lastTouchNote do mappedMcuNotes[#mappedMcuNotes + 1] = n; end
end

local mappedMcuCCs = {};
do
    for i = 0, numStrips - 1 do mappedMcuCCs[#mappedMcuCCs + 1] = firstEncoderCC + i; end
    mappedMcuCCs[#mappedMcuCCs + 1] = jogWheelCC;
end

local mappedBridgeCCs = {};
do
    for s = 0, masterStrip do mappedBridgeCCs[#mappedBridgeCCs + 1] = s; end
    for s = 0, masterStrip do mappedBridgeCCs[#mappedBridgeCCs + 1] = 32 + s; end
    mappedBridgeCCs[#mappedBridgeCCs + 1] = profileCC;
end

local allLedNotes = {};
do
    for n = 0, 31 do allLedNotes[#allLedNotes + 1] = n; end
    local leds = {
        noteSend, notePan, noteFlip,
        noteCycle, noteClick, noteRewind, noteForward,
        noteStop, notePlay, noteRecord, noteScrub,
        noteSmpteLed, noteBeatsLed
    };
    for i = 1, #leds do allLedNotes[#allLedNotes + 1] = leds[i]; end
end

-- Runtime projection & deduplication state (owned by Lua, derived from MPC).
local active = false;
local listenersAttached = false;
local timerRunning = false;
local profileId = profileGeneric;
local bankOffset = 0;
local assignMode = "PAN"; -- "PAN" or "SEND"
local sendIndex = 1;      -- 1..4
local flip = false;
local shiftHeld = false;
local scrubMode = false;
local lastDisplayMs = 0;

local eligibleIndices = {};
local slotTracks = {};      -- slot (1..8) -> normalTracks index or nil
local slotTypes = {};       -- slot (1..8) -> track Type string or nil
local masterTrackIndex = nil;
local masterTrackType = nil;
local lastNormalCount = nil;
local lastMasterCount = nil;
local lastSelectedIndex = nil;

local normalTypeBindings = {};
local masterTypeBindings = {};
local stripBindings = {};
local masterBinding = nil;
local globalBoundProps = {};

local vpotQueue = {};       -- slot (1..8) -> array of signed detents
local pushDown = {};        -- slot (1..8) -> boolean
local faderMsb = {};        -- strip (0..8) -> 0..127 or nil
local faderTouched = {};    -- strip (0..8) -> boolean
local faderMovedDuringTouch = {}; -- strip (0..8) -> boolean
local faderQuietUntil = {}; -- strip (0..8) -> uint32 timestamp or nil
local displayOverride = {}; -- slot (1..8) -> { mode = "PAN"|"SEND", sendIndex = 1..4, setMs = uint32 }

local ringsSent = {};       -- slot (1..8) -> 0..127
local ledsSent = {};        -- note -> 0..127
local lcdSent = { {}, {} }; -- row (1..2), slot (1..8) -> 7-char string
local rgbSent = nil;        -- 8-byte string
local sevenSegSent = {};    -- cc (64..75) -> 0..127
local motorSent = {};       -- strip (0..8) -> 0..16383 (transmitted motor target only)

-- Retain native IEEE-754 float32 rounding at ring thresholds and detent steps.
local function nativeFloat(value)
    return (string.unpack("f", string.pack("f", value)));
end

local function validUnit(value)
    return type(value) == "number" and value >= 0 and value <= 1;
end

local function nowMs()
    return mpcMcuBridge.timer.Now() & 0xFFFFFFFF;
end

local function elapsedMs(now, since)
    return (now - since) & 0xFFFFFFFF;
end

local function isFaderQuiet(strip0, now)
    local deadline = faderQuietUntil[strip0];
    if deadline == nil then return false; end
    local rem = (deadline - now) & 0xFFFFFFFF;
    return rem > 0 and rem <= faderQuietMs;
end

local function trackSendProperty(track, idx)
    if idx == 1 then return track.Send1; end
    if idx == 2 then return track.Send2; end
    if idx == 3 then return track.Send3; end
    return track.Send4;
end

-- 7-char padded ASCII cell matching channel_ascii in channel-wire.h (6 chars + ' ').
local function channelAscii(text)
    local out = {};
    local len = type(text) == "string" and #text or 0;
    local at = 0;
    for i = 1, len do
        if at >= 6 then break; end
        local c = string.byte(text, i);
        if c >= 32 and c < 127 then
            at = at + 1;
            out[at] = string.char(c);
        elseif (c & 0xC0) ~= 0x80 then
            at = at + 1;
            out[at] = "_";
        end
    end
    while at < 7 do
        at = at + 1;
        out[at] = " ";
    end
    return table.concat(out);
end

-- 6-char compacted middle-elided label + trailing space matching channel_label in channel-wire.h.
local function channelLabel(text)
    if type(text) ~= "string" then
        return "------ ";
    end
    local compact = {};
    local n = 0;
    local len = #text;
    for i = 1, len do
        if n >= 64 then break; end
        local c = string.byte(text, i);
        if c ~= 32 and c ~= 9 then
            if c > 32 and c < 127 then
                n = n + 1;
                compact[n] = string.char(c);
            elseif (c & 0xC0) ~= 0x80 then
                n = n + 1;
                compact[n] = "_";
            end
        end
    end
    if n == 0 then
        return "       ";
    end
    if n <= 6 then
        return table.concat(compact) .. string.rep(" ", 7 - n);
    end
    return compact[1] .. compact[2] .. compact[3] ..
           compact[n - 2] .. compact[n - 1] .. compact[n] .. " ";
end

-- 7-color X-Touch palette conversion matching channel_palette in channel-wire.h.
local function channelPalette(argb)
    if type(argb) ~= "number" then return 0; end
    local intVal = math.floor(argb);
    local r = (intVal >> 16) & 0xFF;
    local g = (intVal >> 8) & 0xFF;
    local b = intVal & 0xFF;
    local maxC = r > g and r or g;
    if b > maxC then maxC = b; end
    if maxC == 0 then return 0; end
    local code = 0;
    if r * 2 >= maxC then code = code | 1; end
    if g * 2 >= maxC then code = code | 2; end
    if b * 2 >= maxC then code = code | 4; end
    return code;
end

-- 7-segment display character encoding matching Ardour/MCU 6-bit ASCII table.
local function sevenSegCode(byte)
    if byte >= 97 and byte <= 122 then byte = byte - 32; end
    if byte >= 64 and byte <= 95 then return byte - 64; end
    if byte >= 32 and byte <= 63 then return byte; end
    return 32;
end

local function sendLed(note, velocity)
    if profileId == profileDisconnected then return; end
    if ledsSent[note] ~= velocity then
        mpcMcuBridge.midiOut.SendMIDINoteOn(mcuChannel, note, velocity, midiPortIndex);
        ledsSent[note] = velocity;
    end
end

local function sendRing(slot, value)
    if profileId == profileDisconnected then return; end
    if ringsSent[slot] ~= value then
        mpcMcuBridge.midiOut.SendMIDICC(mcuChannel, firstRingCC + slot - 1, value, midiPortIndex);
        ringsSent[slot] = value;
    end
end

local function sendSevenSeg(cc, charByte)
    if profileId == profileDisconnected then return; end
    local code = sevenSegCode(charByte);
    if sevenSegSent[cc] ~= code then
        mpcMcuBridge.midiOut.SendMIDICC(mcuChannel, cc, code, midiPortIndex);
        sevenSegSent[cc] = code;
    end
end

local function sendLcdCell(slot, row, cell7)
    if profileId == profileDisconnected then return; end
    local rowIdx = row + 1;
    if lcdSent[rowIdx][slot] ~= cell7 then
        local offset = (slot - 1) * 7 + row * 56;
        local payload = "\x00\x00\x66\x14\x12" .. string.char(offset) .. cell7;
        mpcMcuBridge.midiOut.SendMIDISysex(payload, midiPortIndex);
        lcdSent[rowIdx][slot] = cell7;
    end
end

local function sendMotorRaw(strip0, pos14)
    if profileId == profileDisconnected then return; end
    if pos14 < 0 then pos14 = 0; elseif pos14 > 16383 then pos14 = 16383; end
    if motorSent[strip0] ~= pos14 then
        local msb = (pos14 >> 7) & 0x7F;
        local lsb = pos14 & 0x7F;
        mpcMcuBridge.midiOut.SendMIDICC(bridgeChannel, strip0, msb, midiPortIndex);
        mpcMcuBridge.midiOut.SendMIDICC(bridgeChannel, 32 + strip0, lsb, midiPortIndex);
        motorSent[strip0] = pos14;
    end
end

local function resetWireCache()
    ringsSent = {};
    ledsSent = {};
    lcdSent = { {}, {} };
    rgbSent = nil;
    sevenSegSent = {};
    motorSent = {};
end

-- Blocker B4 transition reset: clears pending V-Pot queues, partial MSB latches,
-- and remapped touch/quiet suppression barriers before rebinding or refreshing feedback.
local function resetTransition(includeMaster, clearWire)
    vpotQueue = {};
    pushDown = {};
    displayOverride = {};
    for s = 0, numStrips - 1 do
        if faderMovedDuringTouch[s] or faderQuietUntil[s] ~= nil then
            motorSent[s] = nil;
        end
        faderMsb[s] = nil;
        faderTouched[s] = false;
        faderMovedDuringTouch[s] = false;
        faderQuietUntil[s] = nil;
    end
    if includeMaster then
        if faderMovedDuringTouch[masterStrip] or faderQuietUntil[masterStrip] ~= nil then
            motorSent[masterStrip] = nil;
        end
        faderMsb[masterStrip] = nil;
        faderTouched[masterStrip] = false;
        faderMovedDuringTouch[masterStrip] = false;
        faderQuietUntil[masterStrip] = nil;
    end
    if clearWire then
        resetWireCache();
    end
end

local function boundNormalTrack(slot)
    local idx = slotTracks[slot];
    if idx == nil or idx < 0 or idx >= mpc.tracks.normalTracks.Count.value then
        return nil;
    end
    local track = mpc.tracks.normalTracks[idx];
    if not track or not eligibleTypes[track.Type.value] then
        return nil;
    end
    return track;
end

local function boundMasterTrack()
    local idx = masterTrackIndex;
    if idx == nil or idx < 0 or idx >= mpc.tracks.masterTracks.Count.value then
        return nil;
    end
    local track = mpc.tracks.masterTracks[idx];
    if not track or track.Type.value ~= "Output" then
        return nil;
    end
    return track;
end

-- Resolves property and parameter kind ("VOL", "PAN", "SEND", or nil) for a channel strip.
local function resolveStripParam(track, forFader)
    if not track then return nil, nil; end
    local tType = track.Type.value;
    if tType == "CV" then return nil, nil; end
    local wantVolume = (forFader and not flip) or (not forFader and flip);
    if wantVolume then
        if mixableTypes[tType] or tType == "MIDI" then
            return track.Volume, "VOL";
        end
        return nil, nil;
    end
    if not mixableTypes[tType] then
        return nil, nil;
    end
    if assignMode == "PAN" then
        return track.Pan, "PAN";
    end
    return trackSendProperty(track, sendIndex), "SEND";
end

local function updateStripMotor(slot)
    if not active or profileId == profileDisconnected then return; end
    local strip0 = slot - 1;
    if faderTouched[strip0] or isFaderQuiet(strip0, nowMs()) then return; end
    local track = boundNormalTrack(slot);
    local prop = resolveStripParam(track, true);
    local target14 = 0;
    if prop and validUnit(prop.value) then
        target14 = math.floor(nativeFloat(prop.value) * 16383.0 + 0.5);
    end
    sendMotorRaw(strip0, target14);
end

local function updateMasterMotor()
    if not active or profileId == profileDisconnected then return; end
    if faderTouched[masterStrip] or isFaderQuiet(masterStrip, nowMs()) then return; end
    local track = boundMasterTrack();
    local target14 = 0;
    if track and validUnit(track.Volume.value) then
        target14 = math.floor(nativeFloat(track.Volume.value) * 16383.0 + 0.5);
    end
    sendMotorRaw(masterStrip, target14);
end

local function updateStripRing(slot)
    if not active or profileId == profileDisconnected then return; end
    local track = boundNormalTrack(slot);
    local prop, kind = resolveStripParam(track, false);
    local ring = 0;
    if prop and validUnit(prop.value) then
        local v = nativeFloat(prop.value);
        ring = math.floor(nativeFloat(nativeFloat(v * 10) + 0.5)) + 1;
        if kind == "PAN" and v == 0.5 then
            ring = ring + 64;
        end
    end
    sendRing(slot, ring);
end

local function formatVolumeCell(track)
    local tType = track.Type.value;
    if tType == "CV" then
        return "------ ";
    end
    local vol = track.Volume.value;
    if not validUnit(vol) then
        return "------ ";
    end
    if tType == "MIDI" then
        local midiVal = math.floor(nativeFloat(vol) * 127.0 + 0.5);
        return channelAscii(string.format("%3d", midiVal));
    end
    if not mixableTypes[tType] then
        return "------ ";
    end
    local vf = nativeFloat(vol);
    local gain = vf * vf * 1.9952623844146729;
    local db = gain > 0 and (20.0 * math.log(gain, 10)) or -100.0;
    if db <= -96.0 then
        return "-INF   ";
    end
    if math.abs(db) < 0.005 then
        db = 0.0;
    end
    local text = db > 0 and string.format("+%.2f", db) or string.format("%.2f", db);
    return channelAscii(text);
end

local function formatPanCell(track)
    if not mixableTypes[track.Type.value] or not validUnit(track.Pan.value) then
        return "------ ";
    end
    local scaled = (nativeFloat(track.Pan.value) - 0.5) * 200.0;
    local panInt = scaled >= 0 and math.floor(scaled) or math.ceil(scaled);
    return channelAscii(string.format("P%+04d", panInt));
end

local function formatSendCell(track, sIdx)
    if not mixableTypes[track.Type.value] then
        return "------ ";
    end
    local prop = trackSendProperty(track, sIdx);
    if not prop or not validUnit(prop.value) then
        return "------ ";
    end
    return channelAscii(string.format("%d:%4.0f", sIdx, nativeFloat(prop.value) * 100.0));
end

local function updateStripLcd(slot)
    if not active or profileId == profileDisconnected then return; end
    local track = boundNormalTrack(slot);
    if not track then
        sendLcdCell(slot, 0, "       ");
        sendLcdCell(slot, 1, "       ");
        return;
    end
    sendLcdCell(slot, 0, channelLabel(track.Name.value));

    local row1;
    if track.Type.value == "CV" then
        row1 = "------ ";
    elseif flip then
        if assignMode == "PAN" then
            row1 = formatPanCell(track);
        else
            row1 = formatSendCell(track, sendIndex);
        end
    elseif displayOverride[slot] then
        local ov = displayOverride[slot];
        if ov.mode == "PAN" then
            row1 = formatPanCell(track);
        else
            row1 = formatSendCell(track, ov.sendIndex);
        end
    else
        row1 = formatVolumeCell(track);
    end
    sendLcdCell(slot, 1, row1);
end

local function updateStripButtons(slot)
    if not active or profileId == profileDisconnected then return; end
    local strip0 = slot - 1;
    local track = boundNormalTrack(slot);
    local idx = slotTracks[slot];
    local curIdx = mpc.tracks.currentTrack.Index.value;
    if not track then
        sendLed(strip0, 0);
        sendLed(8 + strip0, 0);
        sendLed(16 + strip0, 0);
        sendLed(24 + strip0, 0);
        return;
    end
    sendLed(strip0, track.RecArm.value and 127 or 0);
    sendLed(8 + strip0, track.Solo.value and 127 or 0);
    sendLed(16 + strip0, track.Mute.value and 127 or 0);
    sendLed(24 + strip0, (idx ~= nil and curIdx == idx) and 127 or 0);
end

local function updateRgbColors()
    if not active or profileId ~= profileXTouch then return; end
    local bytes = {};
    for slot = 1, numStrips do
        local track = boundNormalTrack(slot);
        if not track then
            bytes[slot] = string.char(0);
        else
            local c = channelPalette(track.Colour.value);
            if c == 0 then c = 7; end
            bytes[slot] = string.char(c);
        end
    end
    local key = table.concat(bytes);
    if rgbSent ~= key then
        mpcMcuBridge.midiOut.SendMIDISysex("\x00\x00\x66\x14\x72" .. key, midiPortIndex);
        rgbSent = key;
    end
end

local function updateModeFeedback()
    if not active or profileId == profileDisconnected then return; end
    sendLed(notePan, assignMode == "PAN" and 127 or 0);
    sendLed(noteSend, assignMode == "SEND" and 127 or 0);
    sendLed(noteFlip, flip and 127 or 0);
    sendLed(noteScrub, scrubMode and 127 or 0);

    local assignStr = assignMode == "PAN" and "PN" or ("S" .. tostring(sendIndex));
    sendSevenSeg(assignLeftCC, string.byte(assignStr, 1));
    sendSevenSeg(assignRightCC, string.byte(assignStr, 2));
end

local function updateTransportFeedback()
    if not active or profileId == profileDisconnected then return; end
    local playing = mpc.sequencer.Playing.value == true;
    sendLed(notePlay, playing and 127 or 0);
    sendLed(noteStop, playing and 0 or 127);

    local recState = mpc.sequencer.RecordState.value or 0;
    local dubState = mpc.sequencer.OverdubState.value or 0;
    local recLed = 0;
    if recState == 2 or dubState == 2 then
        recLed = 127;
    elseif recState == 1 or dubState == 1 then
        recLed = 1;
    end
    sendLed(noteRecord, recLed);

    sendLed(noteCycle, mpc.sequencer.Loop.value and 127 or 0);
    sendLed(noteClick, mpc.sequencer.MetronomeEnabled.value and 127 or 0);
end

-- Playhead 7-segment BBT formatting matching channel_position in channel-wire.h.
local function updateTimeDisplay()
    if not active or profileId == profileDisconnected then return; end
    local pulses = mpc.sequencer.PlayheadPosition();
    local posText = "----------";
    local available = false;
    if type(pulses) == "number" and pulses >= 0 then
        local total = math.floor(pulses);
        local bar = total // 3840;
        local rem = total % 3840;
        local beat = rem // 960;
        local clock = rem % 960;
        if bar < 9999 and beat < 99 and clock <= 99999 then
            posText = string.format("%4d%2d%4d", bar + 1, beat + 1, clock // 10);
            available = true;
        end
    end
    for i = 1, 10 do
        sendSevenSeg(firstTimecodeCC + 10 - i, string.byte(posText, i));
    end
    sendLed(noteSmpteLed, 0);
    sendLed(noteBeatsLed, available and 127 or 0);
end

local function refreshAllStrips()
    if not active or profileId == profileDisconnected then return; end
    for slot = 1, numStrips do
        updateStripButtons(slot);
        updateStripRing(slot);
        updateStripLcd(slot);
        updateStripMotor(slot);
    end
    updateRgbColors();
    updateMasterMotor();
    updateModeFeedback();
    updateTransportFeedback();
    updateTimeDisplay();
end

local function clearStripBindings()
    for slot, binding in pairs(stripBindings) do
        for i = 1, #binding.props do
            binding.props[i]:stopListening(deviceName);
        end
        stripBindings[slot] = nil;
    end
    slotTracks = {};
    slotTypes = {};
end

local function clearMasterBinding()
    if masterBinding then
        for i = 1, #masterBinding.props do
            masterBinding.props[i]:stopListening(deviceName);
        end
        masterBinding = nil;
    end
    masterTrackIndex = nil;
    masterTrackType = nil;
end

local function detachAllListeners()
    clearStripBindings();
    clearMasterBinding();
    for idx, prop in pairs(normalTypeBindings) do
        prop:stopListening(deviceName);
        normalTypeBindings[idx] = nil;
    end
    for idx, prop in pairs(masterTypeBindings) do
        prop:stopListening(deviceName);
        masterTypeBindings[idx] = nil;
    end
    for i = 1, #globalBoundProps do
        globalBoundProps[i]:stopListening(deviceName);
    end
    globalBoundProps = {};
    listenersAttached = false;
    lastNormalCount = nil;
    lastMasterCount = nil;
end

local function refreshMasterBindings()
    if not active or not listenersAttached then return; end
    local count = math.min(math.max(mpc.tracks.masterTracks.Count.value or 0, 0), 128);
    for idx, prop in pairs(masterTypeBindings) do
        if idx >= count then
            prop:stopListening(deviceName);
            masterTypeBindings[idx] = nil;
        end
    end

    local nextMasterIdx = nil;
    local nextMasterType = nil;
    for idx = 0, count - 1 do
        local track = mpc.tracks.masterTracks[idx];
        if not masterTypeBindings[idx] then
            masterTypeBindings[idx] = track.Type;
            track.Type:listen(refreshMasterBindings, deviceName);
        end
        if nextMasterIdx == nil and track.Type.value == "Output" then
            nextMasterIdx = idx;
            nextMasterType = track.Type.value;
        end
    end

    if lastMasterCount ~= nil and (count ~= lastMasterCount or nextMasterIdx ~= masterTrackIndex or nextMasterType ~= masterTrackType) then
        if faderMovedDuringTouch[masterStrip] or faderQuietUntil[masterStrip] ~= nil then
            motorSent[masterStrip] = nil;
        end
        faderMsb[masterStrip] = nil;
        faderTouched[masterStrip] = false;
        faderMovedDuringTouch[masterStrip] = false;
        faderQuietUntil[masterStrip] = nil;
    end
    lastMasterCount = count;

    if masterBinding and masterBinding.index ~= nextMasterIdx then
        for i = 1, #masterBinding.props do
            masterBinding.props[i]:stopListening(deviceName);
        end
        masterBinding = nil;
    end

    masterTrackIndex = nextMasterIdx;
    masterTrackType = nextMasterType;

    if nextMasterIdx ~= nil and not masterBinding then
        local mTrack = mpc.tracks.masterTracks[nextMasterIdx];
        masterBinding = { index = nextMasterIdx, props = { mTrack.Volume } };
        mTrack.Volume:listen(updateMasterMotor, deviceName);
    end
    updateMasterMotor();
end

local function refreshNormalBindings(forceReset)
    if not active or not listenersAttached then return; end
    local count = math.min(math.max(mpc.tracks.normalTracks.Count.value or 0, 0), 128);
    for idx, prop in pairs(normalTypeBindings) do
        if idx >= count then
            prop:stopListening(deviceName);
            normalTypeBindings[idx] = nil;
        end
    end

    local nextEligible = {};
    for idx = 0, count - 1 do
        local track = mpc.tracks.normalTracks[idx];
        if not normalTypeBindings[idx] then
            normalTypeBindings[idx] = track.Type;
            track.Type:listen(function() refreshNormalBindings(true); end, deviceName);
        end
        if eligibleTypes[track.Type.value] then
            nextEligible[#nextEligible + 1] = idx;
        end
    end
    eligibleIndices = nextEligible;

    local n = #eligibleIndices;
    local clampedOffset = bankOffset;
    if n == 0 then
        clampedOffset = 0;
    elseif clampedOffset >= n then
        clampedOffset = ((n - 1) // numStrips) * numStrips;
    end

    local nextSlots = {};
    local nextTypes = {};
    local topologyChanged = (forceReset == true) or (lastNormalCount ~= nil and count ~= lastNormalCount) or (clampedOffset ~= bankOffset);
    for slot = 1, numStrips do
        local tIdx = eligibleIndices[clampedOffset + slot];
        local tType = tIdx ~= nil and mpc.tracks.normalTracks[tIdx].Type.value or nil;
        nextSlots[slot] = tIdx;
        nextTypes[slot] = tType;
        if slotTracks[slot] ~= tIdx or slotTypes[slot] ~= tType then
            topologyChanged = true;
        end
    end

    if topologyChanged and lastNormalCount ~= nil then
        resetTransition(false, false);
    end
    lastNormalCount = count;
    bankOffset = clampedOffset;

    -- Phase 1: Detach all moved or removed strip targets before attaching any new ones.
    for slot = 1, numStrips do
        local old = stripBindings[slot];
        if old and old.index ~= nextSlots[slot] then
            for i = 1, #old.props do
                old.props[i]:stopListening(deviceName);
            end
            stripBindings[slot] = nil;
        end
    end

    slotTracks = nextSlots;
    slotTypes = nextTypes;

    -- Phase 2: Attach listeners for newly bound slots.
    for slot = 1, numStrips do
        local idx = slotTracks[slot];
        if idx ~= nil and not stripBindings[slot] then
            local track = mpc.tracks.normalTracks[idx];
            local props = {
                track.Name, track.Colour,
                track.Volume, track.Pan,
                track.Mute, track.Solo, track.RecArm,
                track.Send1, track.Send2, track.Send3, track.Send4
            };
            stripBindings[slot] = { index = idx, props = props };

            track.Name:listen(function() updateStripLcd(slot); end, deviceName);
            track.Colour:listen(function() updateRgbColors(); end, deviceName);
            track.Volume:listen(function()
                updateStripMotor(slot);
                updateStripRing(slot);
                updateStripLcd(slot);
            end, deviceName);
            track.Pan:listen(function()
                updateStripMotor(slot);
                updateStripRing(slot);
                updateStripLcd(slot);
            end, deviceName);
            track.Mute:listen(function() updateStripButtons(slot); end, deviceName);
            track.Solo:listen(function() updateStripButtons(slot); end, deviceName);
            track.RecArm:listen(function() updateStripButtons(slot); end, deviceName);
            track.Send1:listen(function()
                updateStripMotor(slot);
                updateStripRing(slot);
                updateStripLcd(slot);
            end, deviceName);
            track.Send2:listen(function()
                updateStripMotor(slot);
                updateStripRing(slot);
                updateStripLcd(slot);
            end, deviceName);
            track.Send3:listen(function()
                updateStripMotor(slot);
                updateStripRing(slot);
                updateStripLcd(slot);
            end, deviceName);
            track.Send4:listen(function()
                updateStripMotor(slot);
                updateStripRing(slot);
                updateStripLcd(slot);
            end, deviceName);
        end
    end

    for slot = 1, numStrips do
        updateStripButtons(slot);
        updateStripRing(slot);
        updateStripLcd(slot);
        updateStripMotor(slot);
    end
    updateRgbColors();
end

local function findEligiblePosition(trackIndex)
    if type(trackIndex) ~= "number" then return nil; end
    for i = 1, #eligibleIndices do
        if eligibleIndices[i] == trackIndex then
            return i - 1; -- 0-based position in eligible pool
        end
    end
    return nil;
end

local function onSelectionChanged()
    if not active or not listenersAttached then return; end
    local curIdx = mpc.tracks.currentTrack.Index.value;
    if curIdx ~= lastSelectedIndex then
        lastSelectedIndex = curIdx;
        local pos = findEligiblePosition(curIdx);
        if pos ~= nil and (pos < bankOffset or pos >= bankOffset + numStrips) then
            resetTransition(false, false);
            bankOffset = (pos // numStrips) * numStrips;
            refreshNormalBindings(false);
            return;
        end
    end
    for slot = 1, numStrips do
        updateStripButtons(slot);
    end
end

local function attachAllListeners()
    if listenersAttached then return; end
    listenersAttached = true;

    local function bindGlobal(prop, fn)
        globalBoundProps[#globalBoundProps + 1] = prop;
        prop:listen(fn, deviceName);
    end

    bindGlobal(mpc.tracks.normalTracks.Count, function() refreshNormalBindings(true); end);
    bindGlobal(mpc.tracks.masterTracks.Count, refreshMasterBindings);
    bindGlobal(mpc.tracks.currentTrack.Index, onSelectionChanged);
    bindGlobal(mpc.tracks.currentTrack.Name, onSelectionChanged);
    bindGlobal(mpc.sequencer.Playing, updateTransportFeedback);
    bindGlobal(mpc.sequencer.RecordState, updateTransportFeedback);
    bindGlobal(mpc.sequencer.OverdubState, updateTransportFeedback);
    bindGlobal(mpc.sequencer.Loop, updateTransportFeedback);
    bindGlobal(mpc.sequencer.MetronomeEnabled, updateTransportFeedback);
end

-- Clears physical rings, LEDs, 7-seg, LCDs, RGB (if X-Touch), and parks untouched motors at 0.
local function clearHardwareSurface(wasXTouch)
    for slot = 1, numStrips do
        mpcMcuBridge.midiOut.SendMIDICC(mcuChannel, firstRingCC + slot - 1, 0, midiPortIndex);
    end
    for i = 1, #allLedNotes do
        mpcMcuBridge.midiOut.SendMIDINoteOn(mcuChannel, allLedNotes[i], 0, midiPortIndex);
    end
    for cc = firstTimecodeCC, assignLeftCC do
        mpcMcuBridge.midiOut.SendMIDICC(mcuChannel, cc, sevenSegCode(32), midiPortIndex);
    end
    for row = 0, 1 do
        for slot = 1, numStrips do
            local offset = (slot - 1) * 7 + row * 56;
            mpcMcuBridge.midiOut.SendMIDISysex(
                "\x00\x00\x66\x14\x12" .. string.char(offset) .. "       ", midiPortIndex);
        end
    end
    if wasXTouch then
        mpcMcuBridge.midiOut.SendMIDISysex(
            "\x00\x00\x66\x14\x72\x00\x00\x00\x00\x00\x00\x00\x00", midiPortIndex);
    end
    for s = 0, masterStrip do
        if not faderTouched[s] then
            mpcMcuBridge.midiOut.SendMIDICC(bridgeChannel, s, 0, midiPortIndex);
            mpcMcuBridge.midiOut.SendMIDICC(bridgeChannel, 32 + s, 0, midiPortIndex);
        end
    end
end

local function markTransientDisplay(slot, kind)
    if flip then return; end
    if kind == "PAN" or kind == "SEND" then
        displayOverride[slot] = {
            mode = kind,
            sendIndex = sendIndex,
            setMs = nowMs()
        };
    end
end

local function flushVPots()
    local batches = vpotQueue;
    if next(batches) == nil then return; end
    vpotQueue = {};

    for slot = 1, numStrips do
        local batch = batches[slot];
        if batch and #batch > 0 then
            local track = boundNormalTrack(slot);
            local prop, kind = resolveStripParam(track, false);
            if prop and validUnit(prop.value) then
                local value = nativeFloat(prop.value);
                for i = 1, #batch do
                    local nextVal = nativeFloat(value + nativeFloat(batch[i] / 127));
                    if nextVal < 0 then
                        value = 0;
                    elseif nextVal > 1 then
                        value = 1;
                    else
                        value = nextVal;
                    end
                end
                markTransientDisplay(slot, kind);
                prop.value = value;
                updateStripLcd(slot);
            end
        end
    end
end

local function expireTransientDisplays(now)
    for slot, ov in pairs(displayOverride) do
        local age = elapsedMs(now, ov.setMs);
        if age >= transientDisplayMs and age < 0x80000000 then
            displayOverride[slot] = nil;
            updateStripLcd(slot);
        end
    end
end

local function expireQuietFaders(now)
    for s = 0, masterStrip do
        local deadline = faderQuietUntil[s];
        if deadline ~= nil then
            local rem = (deadline - now) & 0xFFFFFFFF;
            if not (rem > 0 and rem <= faderQuietMs) then
                faderQuietUntil[s] = nil;
                motorSent[s] = nil;
                if s == masterStrip then
                    updateMasterMotor();
                else
                    updateStripMotor(s + 1);
                end
            end
        end
    end
end

local function applyBankStep(delta)
    local n = #eligibleIndices;
    if n == 0 then return; end
    local nextOffset = bankOffset;
    if delta < 0 then
        nextOffset = math.max(0, bankOffset + delta);
    else
        if delta >= numStrips then
            if bankOffset + numStrips < n then
                nextOffset = bankOffset + numStrips;
            end
        else
            if bankOffset + 1 < n then
                nextOffset = bankOffset + 1;
            end
        end
    end
    if nextOffset ~= bankOffset then
        resetTransition(false, false);
        bankOffset = nextOffset;
        refreshNormalBindings(false);
    end
end

local function handleVpotPush(slot)
    vpotQueue[slot] = nil;
    if flip then
        -- Do not jump volume on encoder push; keep flipped volume push a safe no-op.
        return;
    end
    local track = boundNormalTrack(slot);
    local prop, kind = resolveStripParam(track, false);
    if not prop or not validUnit(prop.value) then return; end
    markTransientDisplay(slot, kind);
    if kind == "PAN" then
        prop.value = 0.5;
    elseif kind == "SEND" then
        prop.value = 0.0;
    end
    updateStripLcd(slot);
end

local function handleProfileChange(newProfile)
    if newProfile < 0 or newProfile > 3 then return; end
    if newProfile == profileDisconnected then
        local wasXTouch = (profileId == profileXTouch);
        if profileId ~= profileDisconnected then
            clearHardwareSurface(wasXTouch);
        end
        profileId = profileDisconnected;
        resetTransition(true, true);
        shiftHeld = false;
        scrubMode = false;
        if timerRunning then
            mpcMcuBridge.timer.Stop();
            timerRunning = false;
        end
        detachAllListeners();
        return;
    end

    resetTransition(true, true);
    profileId = newProfile;
    attachAllListeners();
    refreshNormalBindings(false);
    onSelectionChanged();
    refreshMasterBindings();
    refreshAllStrips();
    if not timerRunning then
        lastDisplayMs = nowMs();
        mpcMcuBridge.timer.Start(timerIntervalMs);
        timerRunning = true;
    end
end

-- Observed physical fader travel updates MPC's authoritative parameter; it is NEVER
-- recorded as a transmitted motor position (motorSent). While touched, motor writes are
-- suppressed until touch release; while untouched, a 150 ms quiet window suppresses motor
-- output during travel and re-asserts MPC's target once quiet expires.
local function handleFaderInput(strip0, raw14)
    if faderTouched[strip0] then
        faderMovedDuringTouch[strip0] = true;
    else
        faderQuietUntil[strip0] = (nowMs() + faderQuietMs) & 0xFFFFFFFF;
    end

    if strip0 == masterStrip then
        local mTrack = boundMasterTrack();
        if mTrack and validUnit(mTrack.Volume.value) then
            mTrack.Volume.value = nativeFloat(raw14 / 16383.0);
        end
        return;
    end

    local slot = strip0 + 1;
    local track = boundNormalTrack(slot);
    local prop = resolveStripParam(track, true);
    if prop and validUnit(prop.value) then
        prop.value = nativeFloat(raw14 / 16383.0);
    end
end

function mpcMcuBridge.HandleMIDICC(channel, cc, value)
    if not active then return; end

    if channel == bridgeChannel then
        if cc == profileCC then
            handleProfileChange(value);
            return;
        end
        if profileId == profileDisconnected then return; end
        if cc >= 0 and cc <= masterStrip then
            faderMsb[cc] = value;
            return;
        end
        if cc >= 32 and cc <= 32 + masterStrip then
            local strip0 = cc - 32;
            local msb = faderMsb[strip0];
            if msb ~= nil then
                faderMsb[strip0] = nil;
                local raw14 = ((msb & 0x7F) << 7) | (value & 0x7F);
                handleFaderInput(strip0, raw14);
            end
            return;
        end
        return;
    end

    if channel ~= mcuChannel or profileId == profileDisconnected then return; end

    if cc >= firstEncoderCC and cc < firstEncoderCC + numStrips then
        local slot = cc - firstEncoderCC + 1;
        local delta = value < 64 and value or -(value - 64);
        if delta == 0 then return; end
        local track = boundNormalTrack(slot);
        local prop = resolveStripParam(track, false);
        if not prop then return; end
        local batch = vpotQueue[slot];
        if not batch then
            batch = {};
            vpotQueue[slot] = batch;
        end
        if #batch < maxQueuedPerSlot then
            batch[#batch + 1] = delta;
        end
        return;
    end

    if cc == jogWheelCC then
        local delta = value < 64 and value or -(value - 64);
        if delta == 0 then return; end
        if shiftHeld or scrubMode then
            local steps = math.min(math.abs(delta), 16);
            if delta > 0 then
                for _ = 1, steps do mpc.sequencer.StepForward(); end
            else
                for _ = 1, steps do mpc.sequencer.StepBack(); end
            end
        else
            mpc.sequencer.JumpByBeat(delta);
        end
    end
end

function mpcMcuBridge.HandleMIDINoteOn(channel, note, velocity)
    if not active then return; end
    if velocity == 0 then
        mpcMcuBridge.HandleMIDINoteOff(channel, note, 0);
        return;
    end
    if channel ~= mcuChannel or profileId == profileDisconnected then return; end

    if note >= firstTouchNote and note <= lastTouchNote then
        local strip0 = note - firstTouchNote;
        faderTouched[strip0] = true;
        if faderQuietUntil[strip0] ~= nil then
            faderMovedDuringTouch[strip0] = true;
            faderQuietUntil[strip0] = nil;
        end
        return;
    end

    if note >= 0 and note <= 7 then
        local track = boundNormalTrack(note + 1);
        if track then track.RecArm.value = not track.RecArm.value; end
        return;
    end
    if note >= 8 and note <= 15 then
        local track = boundNormalTrack(note - 8 + 1);
        if track then track.Solo.value = not track.Solo.value; end
        return;
    end
    if note >= 16 and note <= 23 then
        local track = boundNormalTrack(note - 16 + 1);
        if track then track.Mute.value = not track.Mute.value; end
        return;
    end
    if note >= 24 and note <= 31 then
        local track = boundNormalTrack(note - 24 + 1);
        if track and type(track.Name.value) == "string" then
            mpc.tracks.SetCurrentTrack(track.Name.value);
        end
        return;
    end
    if note >= 32 and note <= 39 then
        local slot = note - 32 + 1;
        if not pushDown[slot] then
            pushDown[slot] = true;
            handleVpotPush(slot);
        end
        return;
    end

    if note == notePan then
        if assignMode ~= "PAN" then
            resetTransition(false, false);
            assignMode = "PAN";
            refreshAllStrips();
        end
        return;
    end
    if note == noteSend then
        resetTransition(false, false);
        if assignMode ~= "SEND" then
            assignMode = "SEND";
            sendIndex = 1;
        else
            sendIndex = (sendIndex % 4) + 1;
        end
        refreshAllStrips();
        return;
    end
    if note == noteFlip then
        resetTransition(false, false);
        flip = not flip;
        refreshAllStrips();
        return;
    end

    if note == noteBankLeft then applyBankStep(-numStrips); return; end
    if note == noteBankRight then applyBankStep(numStrips); return; end
    if note == noteChanLeft then applyBankStep(-1); return; end
    if note == noteChanRight then applyBankStep(1); return; end

    if note == noteShift then
        shiftHeld = true;
        return;
    end
    if note == noteScrub then
        scrubMode = not scrubMode;
        sendLed(noteScrub, scrubMode and 127 or 0);
        return;
    end
    if note == noteUndo then
        if shiftHeld then
            mpc.commandManager.Redo();
        else
            mpc.commandManager.Undo();
        end
        return;
    end
    if note == noteCycle then
        mpc.sequencer.Loop.value = not mpc.sequencer.Loop.value;
        return;
    end
    if note == noteClick then
        mpc.sequencer.MetronomeEnabled.value = not mpc.sequencer.MetronomeEnabled.value;
        return;
    end
    if note == noteRewind then
        sendLed(noteRewind, 127);
        mpc.sequencer.BarBack();
        return;
    end
    if note == noteForward then
        sendLed(noteForward, 127);
        mpc.sequencer.BarForward();
        return;
    end
    if note == noteStop then
        mpc.sequencer.Stop();
        return;
    end
    if note == notePlay then
        mpc.sequencer.Play();
        return;
    end
    if note == noteRecord then
        local recState = mpc.sequencer.RecordState.value or 0;
        local dubState = mpc.sequencer.OverdubState.value or 0;
        if shiftHeld then
            if dubState > 0 then
                mpc.sequencer.RecordOff();
            else
                mpc.sequencer.Overdub();
            end
        else
            if recState > 0 or dubState > 0 then
                mpc.sequencer.RecordOff();
            else
                mpc.sequencer.Record();
            end
        end
    end
end

function mpcMcuBridge.HandleMIDINoteOff(channel, note, velocity)
    local _ = velocity;
    if not active or channel ~= mcuChannel or profileId == profileDisconnected then return; end

    if note >= firstTouchNote and note <= lastTouchNote then
        local strip0 = note - firstTouchNote;
        local wasTouched = faderTouched[strip0];
        local moved = faderMovedDuringTouch[strip0] or (faderQuietUntil[strip0] ~= nil);
        faderTouched[strip0] = false;
        faderMovedDuringTouch[strip0] = false;
        faderQuietUntil[strip0] = nil;
        if wasTouched or moved then
            if moved then
                motorSent[strip0] = nil;
            end
            if strip0 == masterStrip then
                updateMasterMotor();
            else
                updateStripMotor(strip0 + 1);
            end
        end
        return;
    end
    if note >= 32 and note <= 39 then
        pushDown[note - 32 + 1] = nil;
        return;
    end
    if note == noteShift then
        shiftHeld = false;
        return;
    end
    if note == noteRewind then
        sendLed(noteRewind, 0);
        return;
    end
    if note == noteForward then
        sendLed(noteForward, 0);
    end
end

function mpcMcuBridge.HandleMIDISysex(sysexChars)
    local _ = sysexChars;
end

function mpcMcuBridge.HandleTimer()
    if not active or profileId == profileDisconnected then return; end
    flushVPots();
    local now = nowMs();
    expireQuietFaders(now);
    expireTransientDisplays(now);
    local elapsed = elapsedMs(now, lastDisplayMs);
    if elapsed >= displayIntervalMs and elapsed < 0x80000000 then
        lastDisplayMs = now;
        updateTimeDisplay();
    elseif elapsed >= 0x80000000 then
        lastDisplayMs = now;
    end
end

function mpcMcuBridge.OnLoad()
    active = true;
    profileId = profileGeneric;
    bankOffset = 0;
    assignMode = "PAN";
    sendIndex = 1;
    flip = false;
    shiftHeld = false;
    scrubMode = false;
    eligibleIndices = {};
    lastNormalCount = nil;
    lastMasterCount = nil;
    lastSelectedIndex = mpc.tracks.currentTrack.Index.value;
    resetTransition(true, true);

    for i = 1, #mappedMcuNotes do
        mpcMcuBridge.mappings.script.AddNoteToScript(mcuChannel, mappedMcuNotes[i]);
    end
    for i = 1, #mappedMcuCCs do
        mpcMcuBridge.mappings.script.AddCCToScript(mcuChannel, mappedMcuCCs[i]);
    end
    for i = 1, #mappedBridgeCCs do
        mpcMcuBridge.mappings.script.AddCCToScript(bridgeChannel, mappedBridgeCCs[i]);
    end

    attachAllListeners();
    refreshNormalBindings(false);
    local selPos = findEligiblePosition(lastSelectedIndex);
    if selPos ~= nil and (selPos < bankOffset or selPos >= bankOffset + numStrips) then
        bankOffset = (selPos // numStrips) * numStrips;
        refreshNormalBindings(false);
    end
    refreshMasterBindings();
    refreshAllStrips();

    lastDisplayMs = nowMs();
    mpcMcuBridge.timer.Start(timerIntervalMs);
    timerRunning = true;

    mpcMcuBridge.midiOut.SendMIDICC(bridgeChannel, profileCC, profileQueryValue, midiPortIndex);
    mpc.ui.ShowTUIFeedback("MPC MCU Bridge loaded");
end

function mpcMcuBridge.OnUnload()
    active = false;
    if timerRunning then
        mpcMcuBridge.timer.Stop();
        timerRunning = false;
    end
    mpcMcuBridge.timer.Stop();

    detachAllListeners();

    if profileId ~= profileDisconnected then
        clearHardwareSurface(profileId == profileXTouch);
    end

    for i = 1, #mappedMcuNotes do
        mpcMcuBridge.mappings.script.RemoveNoteToScript(mcuChannel, mappedMcuNotes[i]);
    end
    for i = 1, #mappedMcuCCs do
        mpcMcuBridge.mappings.script.RemoveCCToScript(mcuChannel, mappedMcuCCs[i]);
    end
    for i = 1, #mappedBridgeCCs do
        mpcMcuBridge.mappings.script.RemoveCCToScript(bridgeChannel, mappedBridgeCCs[i]);
    end

    profileId = profileDisconnected;
    shiftHeld = false;
    scrubMode = false;
    resetTransition(true, true);
end
