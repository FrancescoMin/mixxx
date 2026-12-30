// Pioneer-DDJ-FLX4-script.js
// ****************************************************************************
// * Mixxx mapping script file for the Pioneer DDJ-FLX4.
// * Mostly adapted from the DDJ-400 mapping script
// * Authors: Warker, nschloe, dj3730, jusko, Robert904
// ****************************************************************************
//
//  Implemented (as per manufacturer's manual):
//      * Mixer Section (Faders, EQ, Filter, Gain, Cue)
//      * Browsing and loading + Waveform zoom (shift)
//      * Jogwheels, Scratching, Bending, Loop adjust
//      * Cycle Temporange
//      * Beat Sync
//      * Hot Cue Mode
//      * Beat Loop Mode
//      * Beat Jump Mode
//      * Sampler Mode
//      * Keyshift mode
//
//  Custom (Mixxx specific mappings):
//      * BeatFX: Assigned Effect Unit 1
//                v FX_SELECT Load next effect.
//                SHIFT + v FX_SELECT Load previous effect.
//                < LEFT Cycle effect focus leftward
//                > RIGHT Cycle effect focus rightward
//                ON/OFF toggles focused effect slot
//                SHIFT + ON/OFF disables all three effect slots.
//
//      * 32 beat jump forward & back (Shift + </> CUE/LOOP CALL arrows)
//      * Toggle quantize (Shift + channel cue)
//      * Stems selection using PADs (using controller's Keyboard mode)
//
//  Not implemented (after discussion and trial attempts):
//      * Loop Section:
//        * -4BEAT auto loop (hacky---prefer a clean way to set a 4 beat loop
//                            from a previous position on long press)
//
//        * CUE/LOOP CALL - memory & delete (complex and not useful. Hot cues are sufficient)
//
//      * Secondary pad modes (trial attempts complex and too experimental)
//        * Keyboard mode
//        * Pad FX1
//        * Pad FX2
//
//  Not implemented yet (but might be in the future):
//      * Smart CFX
//      * Smart fader

var PioneerDDJFLX4 = {};

PioneerDDJFLX4.lights = {
    beatFx: {
        status: 0x94,
        data1: 0x47,
    },
    shiftBeatFx: {
        status: 0x94,
        data1: 0x43,
    },
    deck1: {
        vuMeter: {
            status: 0xB0,
            data1: 0x02,
        },
        playPause: {
            status: 0x90,
            data1: 0x0B,
        },
        shiftPlayPause: {
            status: 0x90,
            data1: 0x47,
        },
        cue: {
            status: 0x90,
            data1: 0x0C,
        },
        shiftCue: {
            status: 0x90,
            data1: 0x48,
        },
        hotcueMode: {
            status: 0x90,
            data1: 0x1B,
        },
        keyboardMode: {
            status: 0x90,
            data1: 0x69,
        },
        padFX1Mode: {
            status: 0x90,
            data1: 0x1E,
        },
        padFX2Mode: {
            status: 0x90,
            data1: 0x6B,
        },
        beatJumpMode: {
            status: 0x90,
            data1: 0x20,
        },
        beatLoopMode: {
            status: 0x90,
            data1: 0x6D,
        },
        samplerMode: {
            status: 0x90,
            data1: 0x22,
        },
        keyShiftMode: {
            status: 0x90,
            data1: 0x6F,
        },
    },
    deck2: {
        vuMeter: {
            status: 0xB0,
            data1: 0x02,
        },
        playPause: {
            status: 0x91,
            data1: 0x0B,
        },
        shiftPlayPause: {
            status: 0x91,
            data1: 0x47,
        },
        cue: {
            status: 0x91,
            data1: 0x0C,
        },
        shiftCue: {
            status: 0x91,
            data1: 0x48,
        },
        hotcueMode: {
            status: 0x91,
            data1: 0x1B,
        },
        keyboardMode: {
            status: 0x91,
            data1: 0x69,
        },
        padFX1Mode: {
            status: 0x91,
            data1: 0x1E,
        },
        padFX2Mode: {
            status: 0x91,
            data1: 0x6B,
        },
        beatJumpMode: {
            status: 0x91,
            data1: 0x20,
        },
        beatLoopMode: {
            status: 0x91,
            data1: 0x6D,
        },
        samplerMode: {
            status: 0x91,
            data1: 0x22,
        },
        keyShiftMode: {
            status: 0x91,
            data1: 0x6F,
        },
    },
};

// Store timer IDs
PioneerDDJFLX4.timers = {};

// Keep alive timer
PioneerDDJFLX4.sendKeepAlive = function() {
    midi.sendSysexMsg([0xF0, 0x00, 0x40, 0x05, 0x00, 0x00, 0x04, 0x05, 0x00, 0x50, 0x02, 0xf7], 12); // This was reverse engineered with Wireshark
};

// Jog wheel constants
PioneerDDJFLX4.vinylMode = true;
PioneerDDJFLX4.alpha = 1.0/8;
PioneerDDJFLX4.beta = PioneerDDJFLX4.alpha/32;

// Multiplier for fast seek through track using SHIFT+JOGWHEEL
PioneerDDJFLX4.fastSeekScale = 150;
PioneerDDJFLX4.bendScale = 0.8;

PioneerDDJFLX4.tempoRanges = [0.06, 0.10, 0.16, 0.25];

PioneerDDJFLX4.shiftButtonDown = [false, false];

// Jog wheel loop adjust
PioneerDDJFLX4.loopAdjustIn = [false, false];
PioneerDDJFLX4.loopAdjustOut = [false, false];
PioneerDDJFLX4.loopAdjustMultiply = 50;

// Beatjump pad (beatjump_size values)
PioneerDDJFLX4.beatjumpSizeForPad = {
    0x20: -1, // PAD 1
    0x21: 1,  // PAD 2
    0x22: -2, // PAD 3
    0x23: 2,  // PAD 4
    0x24: -4, // PAD 5
    0x25: 4,  // PAD 6
    0x26: -8, // PAD 7
    0x27: 8   // PAD 8
};

// Stems (KEYBOARD) pads mode status for deck 1 and 2, without or with SHIFT pressed
PioneerDDJFLX4.stemsPadsModesStatus = {
    "[Channel1]": [0x97, 0x98],
    "[Channel2]": [0x99, 0x9a],
};

// Stems (KEYBOARD) pad 1 control (pad control = [this value] + [pad  number] - 1)
PioneerDDJFLX4.stemMutePadsFirstControl = 0x40;

// Stems (KEYBOARD) pad 5 control (pad control = [this value] + [pad  number] - 1)
PioneerDDJFLX4.stemFxPadsFirstControl = 0x44;

// Pitch shift (KEY SHIFT) pads mode status for deck 1 and 2, without or with SHIFT pressed
PioneerDDJFLX4.pitchPadsModesStatus = {
    "[Channel1]": [0x97, 0x98],
    "[Channel2]": [0x99, 0x9a],
};

// Pitch shift (KEY SHIFT) pad 1 control (pad control = [this value] + [pad  number] - 1)
PioneerDDJFLX4.pitchPadsFirstControl = 0x70;

// Drum Swap (PAD FX1) & AI Stems Utility (PAD FX2) pads mode status and base notes
PioneerDDJFLX4.groovePadsModesStatus = {
    "[Channel1]": [0x97, 0x98],
    "[Channel2]": [0x99, 0x9A],
};
PioneerDDJFLX4.groovePadsFirstControl = 0x10;
PioneerDDJFLX4.aiUtilityPadsFirstControl = 0x50;
PioneerDDJFLX4.grooveBlinkTick = 0;
PioneerDDJFLX4.grooveBlinkTimer = 0;
PioneerDDJFLX4.grooveMomentaryHeld = {
    "[Channel1]": {roll: false, trans: false, release: false},
    "[Channel2]": {roll: false, trans: false, release: false},
};

PioneerDDJFLX4.quickJumpSize = 32;

// Used for tempo slider
PioneerDDJFLX4.highResMSB = {
    "[Channel1]": {},
    "[Channel2]": {}
};

PioneerDDJFLX4.trackLoadedLED = function(value, group, _control) {
    midi.sendShortMsg(
        0x9F,
        group.match(script.channelRegEx)[1] - 1,
        value > 0 ? 0x7F : 0x00
    );
};

PioneerDDJFLX4.toggleLight = function(midiIn, active) {
    midi.sendShortMsg(midiIn.status, midiIn.data1, active ? 0x7F : 0);
};

//
// Init
//

PioneerDDJFLX4.init = function() {
    engine.setValue("[EffectRack1_EffectUnit1]", "show_focus", 1);

    engine.makeConnection("[Channel1]", "vu_meter", PioneerDDJFLX4.vuMeterUpdate);
    engine.makeConnection("[Channel2]", "vu_meter", PioneerDDJFLX4.vuMeterUpdate);

    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.deck1.vuMeter, false);
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.deck2.vuMeter, false);

    engine.softTakeover("[Channel1]", "rate", true);
    engine.softTakeover("[Channel2]", "rate", true);
    engine.softTakeover("[EffectRack1_EffectUnit1_Effect1]", "meta", true);
    engine.softTakeover("[EffectRack1_EffectUnit1_Effect2]", "meta", true);
    engine.softTakeover("[EffectRack1_EffectUnit1_Effect3]", "meta", true);
    engine.softTakeover("[EffectRack1_EffectUnit1]", "mix", true);

    const samplerCount = 16;
    if (engine.getValue("[App]", "num_samplers") < samplerCount) {
        engine.setValue("[App]", "num_samplers", samplerCount);
    }
    for (let i = 1; i <= samplerCount; ++i) {
        engine.makeConnection("[Sampler" + i + "]", "play", PioneerDDJFLX4.samplerPlayOutputCallbackFunction);
    }

    engine.makeConnection("[Channel1]", "track_loaded", PioneerDDJFLX4.trackLoadedLED);
    engine.makeConnection("[Channel2]", "track_loaded", PioneerDDJFLX4.trackLoadedLED);

    // play the "track loaded" animation on both decks at startup
    midi.sendShortMsg(0x9F, 0x00, 0x7F);
    midi.sendShortMsg(0x9F, 0x01, 0x7F);

    PioneerDDJFLX4.setLoopButtonLights(0x90, 0x7F);
    PioneerDDJFLX4.setLoopButtonLights(0x91, 0x7F);

    engine.makeConnection("[Channel1]", "loop_enabled", PioneerDDJFLX4.loopToggle);
    engine.makeConnection("[Channel2]", "loop_enabled", PioneerDDJFLX4.loopToggle);

    for (i = 1; i <= 3; i++) {
        engine.makeConnection("[EffectRack1_EffectUnit1_Effect" + i +"]", "enabled", PioneerDDJFLX4.toggleFxLight);
    }
    engine.makeConnection("[EffectRack1_EffectUnit1]", "focused_effect", PioneerDDJFLX4.toggleFxLight);

    // Register callbacks for each deck, when a file is loaded and the number of stems is available
    engine.makeConnection("[Channel1]", "stem_count", PioneerDDJFLX4.stemCountChanged);
    engine.makeConnection("[Channel2]", "stem_count", PioneerDDJFLX4.stemCountChanged);

    // Register callbacks for each stems of each decks, to change pad lights when muted/unmuted/FX
    for (let stem=1; stem<=4; stem++) {
        for (let deck=1; deck<=2; deck++) {
            engine.makeConnection(`[Channel${deck}_Stem${stem}]`, "mute", PioneerDDJFLX4.stemMuteChanged);
            engine.makeConnection(`[QuickEffectRack1_[Channel${deck}_Stem${stem}]]`, "enabled", PioneerDDJFLX4.stemFxChanged);
        }
    }

    // Register callbacks for each deck, when a file is loaded to reset pitch shift
    engine.makeConnection("[Channel1]", "track_loaded", PioneerDDJFLX4.pitchAdjusted);
    engine.makeConnection("[Channel2]", "track_loaded", PioneerDDJFLX4.pitchAdjusted);

    // Register callbacks for each deck, when the pitch shift is modified
    engine.makeConnection("[Channel1]", "pitch_adjust", PioneerDDJFLX4.pitchAdjusted);
    engine.makeConnection("[Channel2]", "pitch_adjust", PioneerDDJFLX4.pitchAdjusted);

    // Register callbacks for Drum Swap (PAD FX1 mode) & AI Stems Utility (PAD FX2 mode)
    for (let deck = 1; deck <= 2; deck++) {
        const deckGroup = `[Channel${deck}]`;
        const grooveGroup = `[Channel${deck}_groove]`;
        engine.makeConnection(grooveGroup, "drum_swap_enabled", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_slot", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_slot_loaded", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_armed", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_rate_mult", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_capture_active", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_capture_bars", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_roll_enabled", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_trans_enabled", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_release_enabled", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_release_mode", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_enabled", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_status", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_chunk_ready", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_active", PioneerDDJFLX4.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_disk_cached", PioneerDDJFLX4.grooveStateChanged);
        PioneerDDJFLX4.updateGroovePadLights(deckGroup);
        PioneerDDJFLX4.updateStemPadLights(deckGroup);
        PioneerDDJFLX4.updateAiUtilityPadLights(deckGroup);
    }
    engine.makeConnection("[DrumSwap]", "ai_stem_mode", PioneerDDJFLX4.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_stem_mode_display", PioneerDDJFLX4.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_stem_storage", PioneerDDJFLX4.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_stem_storage_display", PioneerDDJFLX4.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_cache_mb", PioneerDDJFLX4.aiGlobalStateChanged);
    for (let slot = 0; slot < 8; slot++) {
        engine.makeConnection("[GrooveBank]", `slot_${slot}_state`, PioneerDDJFLX4.grooveBankStateChanged);
    }
    PioneerDDJFLX4.grooveBlinkTimer = engine.beginTimer(125, function() {
        PioneerDDJFLX4.grooveBlinkTick = (PioneerDDJFLX4.grooveBlinkTick + 1) & 0xff;
        let hasCapturedSlot = false;
        for (let slot = 0; slot < 8; slot++) {
            if (Math.round(engine.getValue("[GrooveBank]", `slot_${slot}_state`)) === 2) {
                hasCapturedSlot = true;
                break;
            }
        }
        const modeFallback = Math.round(engine.getValue("[DrumSwap]", "ai_stem_mode_display")) === 2;
        const storageFallback = Math.round(engine.getValue("[DrumSwap]", "ai_stem_storage_display")) === 2;
        for (let deck = 1; deck <= 2; deck++) {
            const deckGroup = `[Channel${deck}]`;
            const grooveGroup = `[Channel${deck}_groove]`;
            const swapEnabled = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;
            const aiActive = engine.getValue(grooveGroup, "ai_stem_active") > 0.5;
            const aiChunkReady = engine.getValue(grooveGroup, "ai_stem_chunk_ready") > 0.5;
            const aiStatus = Math.round(engine.getValue(grooveGroup, "ai_stem_status"));
            const diskCached = Math.round(engine.getValue(grooveGroup, "ai_stem_disk_cached"));

            const needsGrooveBlink =
                engine.getValue(grooveGroup, "drum_swap_armed") > 0.5 ||
                engine.getValue(grooveGroup, "drum_capture_active") > 0.5 ||
                (!swapEnabled && hasCapturedSlot);
            if (needsGrooveBlink) {
                PioneerDDJFLX4.updateGroovePadLights(deckGroup);
            }
            if (aiActive && !aiChunkReady) {
                PioneerDDJFLX4.updateStemPadLights(deckGroup);
            }
            if (diskCached === 1 || aiStatus === 1 || modeFallback || storageFallback) {
                PioneerDDJFLX4.updateAiUtilityPadLights(deckGroup);
            }
        }
    });

    PioneerDDJFLX4.keepAliveTimer = engine.beginTimer(200, PioneerDDJFLX4.sendKeepAlive);

    // query the controller for current control positions on startup
    PioneerDDJFLX4.sendKeepAlive(); // the query seems to double as a keep alive message
};

//
// Waveform zoom
//

PioneerDDJFLX4.waveformZoom = function(midichan, control, value, status, group) {
    if (value === 0x7f) {
        script.triggerControl(group, "waveform_zoom_up", 100);
    } else {
        script.triggerControl(group, "waveform_zoom_down", 100);
    }
};

//
// Channel level lights
//

PioneerDDJFLX4.vuMeterUpdate = function(value, group) {
    const newVal = value * 127;

    switch (group) {
    case "[Channel1]":
        midi.sendShortMsg(0xB0, 0x02, newVal);
        break;

    case "[Channel2]":
        midi.sendShortMsg(0xB1, 0x02, newVal);
        break;
    }
};

//
// Effects
//

PioneerDDJFLX4.toggleFxLight = function(_value, _group, _control) {
    const enabled = engine.getValue(PioneerDDJFLX4.focusedFxGroup(), "enabled");

    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.beatFx, enabled);
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.shiftBeatFx, enabled);
};

PioneerDDJFLX4.focusedFxGroup = function() {
    const focusedFx = engine.getValue("[EffectRack1_EffectUnit1]", "focused_effect");
    return "[EffectRack1_EffectUnit1_Effect" + focusedFx + "]";
};

PioneerDDJFLX4.beatFxLevelDepthRotate = function(_channel, _control, value) {
    if (PioneerDDJFLX4.shiftButtonDown[0] || PioneerDDJFLX4.shiftButtonDown[1]) {
        engine.softTakeoverIgnoreNextValue("[EffectRack1_EffectUnit1]", "mix");
        engine.setParameter(PioneerDDJFLX4.focusedFxGroup(), "meta", value / 0x7F);
    } else {
        engine.softTakeoverIgnoreNextValue(PioneerDDJFLX4.focusedFxGroup(), "meta");
        engine.setParameter("[EffectRack1_EffectUnit1]", "mix", value / 0x7F);
    }
};

PioneerDDJFLX4.changeFocusedEffectBy = function(numberOfSteps) {
    let focusedEffect = engine.getValue("[EffectRack1_EffectUnit1]", "focused_effect");

    // Convert to zero-based index
    focusedEffect -= 1;

    // Standard Euclidean modulo by use of two plain modulos
    const numberOfEffectsPerEffectUnit = 3;
    focusedEffect = (((focusedEffect + numberOfSteps) % numberOfEffectsPerEffectUnit) + numberOfEffectsPerEffectUnit) % numberOfEffectsPerEffectUnit;

    // Convert back to one-based index
    focusedEffect += 1;

    engine.setValue("[EffectRack1_EffectUnit1]", "focused_effect", focusedEffect);
};

PioneerDDJFLX4.beatFxSelectPressed = function(_channel, _control, value) {
    if (value === 0) { return; }

    engine.setValue(PioneerDDJFLX4.focusedFxGroup(), "next_effect", value);
};

PioneerDDJFLX4.beatFxSelectShiftPressed = function(_channel, _control, value) {
    if (value === 0) { return; }

    engine.setValue(PioneerDDJFLX4.focusedFxGroup(), "prev_effect", value);
};

PioneerDDJFLX4.beatFxLeftPressed = function(_channel, _control, value) {
    if (value === 0) { return; }

    PioneerDDJFLX4.changeFocusedEffectBy(-1);
};

PioneerDDJFLX4.beatFxRightPressed = function(_channel, _control, value) {
    if (value === 0) { return; }

    PioneerDDJFLX4.changeFocusedEffectBy(1);
};

PioneerDDJFLX4.beatFxOnOffPressed = function(_channel, _control, value) {
    if (value === 0) { return; }

    const toggleEnabled = !engine.getValue(PioneerDDJFLX4.focusedFxGroup(), "enabled");
    engine.setValue(PioneerDDJFLX4.focusedFxGroup(), "enabled", toggleEnabled);
};

PioneerDDJFLX4.beatFxOnOffShiftPressed = function(_channel, _control, value) {
    if (value === 0) { return; }

    engine.setParameter("[EffectRack1_EffectUnit1]", "mix", 0);
    engine.softTakeoverIgnoreNextValue("[EffectRack1_EffectUnit1]", "mix");

    for (let i = 1; i <= 3; i++) {
        engine.setValue("[EffectRack1_EffectUnit1_Effect" + i + "]", "enabled", 0);
    }
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.beatFx, false);
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.shiftBeatFx, false);
};

PioneerDDJFLX4.beatFxChannel1 = function(_channel, control, value, _status, group) {
    let enableChannel = 0;

    if (value === 0x7f) { enableChannel = 1; }

    engine.setValue(group, "group_[Channel1]_enable", enableChannel);
};

PioneerDDJFLX4.beatFxChannel2 = function(_channel, control, value, _status, group) {
    let enableChannel = 0;

    if (value === 0x7f) { enableChannel = 1; }

    engine.setValue(group, "group_[Channel2]_enable", enableChannel);
};

//
// Loop IN/OUT ADJUST
//

PioneerDDJFLX4.toggleLoopAdjustIn = function(channel, _control, value, _status, group) {
    if (value === 0 || engine.getValue(group, "loop_enabled" === 0)) {
        return;
    }
    PioneerDDJFLX4.loopAdjustIn[channel] = !PioneerDDJFLX4.loopAdjustIn[channel];
    PioneerDDJFLX4.loopAdjustOut[channel] = false;
};

PioneerDDJFLX4.toggleLoopAdjustOut = function(channel, _control, value, _status, group) {
    if (value === 0 || engine.getValue(group, "loop_enabled" === 0)) {
        return;
    }
    PioneerDDJFLX4.loopAdjustOut[channel] = !PioneerDDJFLX4.loopAdjustOut[channel];
    PioneerDDJFLX4.loopAdjustIn[channel] = false;
};

// Two signals are sent here so that the light stays lit/unlit in its shift state too
PioneerDDJFLX4.setReloopLight = function(status, value) {
    midi.sendShortMsg(status, 0x4D, value);
    midi.sendShortMsg(status, 0x50, value);
};


PioneerDDJFLX4.setLoopButtonLights = function(status, value) {
    [0x10, 0x11, 0x4E, 0x4C].forEach(function(control) {
        midi.sendShortMsg(status, control, value);
    });
};

PioneerDDJFLX4.startLoopLightsBlink = function(channel, control, status, group) {
    let blink = 0x7F;

    PioneerDDJFLX4.stopLoopLightsBlink(group, control, status);

    PioneerDDJFLX4.timers[group][control] = engine.beginTimer(500, () => {
        blink = 0x7F - blink;

        // When adjusting the loop out position, turn the loop in light off
        if (PioneerDDJFLX4.loopAdjustOut[channel]) {
            midi.sendShortMsg(status, 0x10, 0x00);
            midi.sendShortMsg(status, 0x4C, 0x00);
        } else {
            midi.sendShortMsg(status, 0x10, blink);
            midi.sendShortMsg(status, 0x4C, blink);
        }

        // When adjusting the loop in position, turn the loop out light off
        if (PioneerDDJFLX4.loopAdjustIn[channel]) {
            midi.sendShortMsg(status, 0x11, 0x00);
            midi.sendShortMsg(status, 0x4E, 0x00);
        } else {
            midi.sendShortMsg(status, 0x11, blink);
            midi.sendShortMsg(status, 0x4E, blink);
        }
    });

};

PioneerDDJFLX4.stopLoopLightsBlink = function(group, control, status) {
    PioneerDDJFLX4.timers[group] = PioneerDDJFLX4.timers[group] || {};

    if (PioneerDDJFLX4.timers[group][control] !== undefined) {
        engine.stopTimer(PioneerDDJFLX4.timers[group][control]);
    }
    PioneerDDJFLX4.timers[group][control] = undefined;
    PioneerDDJFLX4.setLoopButtonLights(status, 0x7F);
};

PioneerDDJFLX4.loopToggle = function(value, group, control) {
    const status = group === "[Channel1]" ? 0x90 : 0x91,
        channel = group === "[Channel1]" ? 0 : 1;

    PioneerDDJFLX4.setReloopLight(status, value ? 0x7F : 0x00);

    if (value) {
        PioneerDDJFLX4.startLoopLightsBlink(channel, control, status, group);
    } else {
        PioneerDDJFLX4.stopLoopLightsBlink(group, control, status);
        PioneerDDJFLX4.loopAdjustIn[channel] = false;
        PioneerDDJFLX4.loopAdjustOut[channel] = false;
    }
};

//
// CUE/LOOP CALL
//

PioneerDDJFLX4.cueLoopCallLeft = function(_channel, _control, value, _status, group) {
    if (value) {
        engine.setValue(group, "loop_scale", 0.5);
    }
};

PioneerDDJFLX4.cueLoopCallRight = function(_channel, _control, value, _status, group) {
    if (value) {
        engine.setValue(group, "loop_scale", 2.0);
    }
};

//
// BEAT SYNC
//
// Note that the controller sends different signals for a short press and a long
// press of the same button.
//

PioneerDDJFLX4.syncPressed = function(channel, control, value, status, group) {
    if (engine.getValue(group, "sync_enabled") && value > 0) {
        engine.setValue(group, "sync_enabled", 0);
    } else {
        engine.setValue(group, "beatsync", value);
    }
};

PioneerDDJFLX4.syncLongPressed = function(channel, control, value, status, group) {
    if (value) {
        engine.setValue(group, "sync_enabled", 1);
    }
};

PioneerDDJFLX4.cycleTempoRange = function(_channel, _control, value, _status, group) {
    if (value === 0) { return; } // ignore release

    const currRange = engine.getValue(group, "rateRange");
    let idx = 0;

    for (let i = 0; i < this.tempoRanges.length; i++) {
        if (currRange === this.tempoRanges[i]) {
            // idx get the index of the value in tempoRanges following the currently configured one
            // or cycle back to 0 if the current is the last value of the list.
            idx = (i + 1) % this.tempoRanges.length;
            break;
        }
    }
    engine.setValue(group, "rateRange", this.tempoRanges[idx]);
};

//
// Jog wheels
//

PioneerDDJFLX4.jogTurn = function(channel, _control, value, _status, group) {
    const deckNum = channel + 1;
    // wheel center at 64; <64 rew >64 fwd
    let newVal = value - 64;

    // loop_in / out adjust
    const loopEnabled = engine.getValue(group, "loop_enabled");
    if (loopEnabled > 0) {
        if (PioneerDDJFLX4.loopAdjustIn[channel]) {
            newVal = newVal * PioneerDDJFLX4.loopAdjustMultiply + engine.getValue(group, "loop_start_position");
            engine.setValue(group, "loop_start_position", newVal);
            return;
        }
        if (PioneerDDJFLX4.loopAdjustOut[channel]) {
            newVal = newVal * PioneerDDJFLX4.loopAdjustMultiply + engine.getValue(group, "loop_end_position");
            engine.setValue(group, "loop_end_position", newVal);
            return;
        }
    }

    if (engine.isScratching(deckNum)) {
        engine.scratchTick(deckNum, newVal);
    } else { // fallback
        engine.setValue(group, "jog", newVal * this.bendScale);
    }
};


PioneerDDJFLX4.jogSearch = function(_channel, _control, value, _status, group) {
    const newVal = (value - 64) * PioneerDDJFLX4.fastSeekScale;
    engine.setValue(group, "jog", newVal);
};

PioneerDDJFLX4.jogTouch = function(channel, _control, value) {
    const deckNum = channel + 1;

    // skip while adjusting the loop points
    if (PioneerDDJFLX4.loopAdjustIn[channel] || PioneerDDJFLX4.loopAdjustOut[channel]) {
        return;
    }

    if (value !== 0 && this.vinylMode) {
        engine.scratchEnable(deckNum, 720, 33+1/3, this.alpha, this.beta);
    } else {
        engine.scratchDisable(deckNum);
    }
};

//
// Shift button
//

PioneerDDJFLX4.shiftPressed = function(channel, _control, value, _status, _group) {
    PioneerDDJFLX4.shiftButtonDown[channel] = value === 0x7F;
};


//
// Tempo sliders
//
// The tempo option in Mixxx's deck preferences determine whether down/up
// increases/decreases the rate. Therefore it must be inverted here so that the
// UI and the control sliders always move in the same direction.
//

PioneerDDJFLX4.tempoSliderMSB = function(channel, control, value, status, group) {
    PioneerDDJFLX4.highResMSB[group].tempoSlider = value;
};

PioneerDDJFLX4.tempoSliderLSB = function(channel, control, value, status, group) {
    const fullValue = (PioneerDDJFLX4.highResMSB[group].tempoSlider << 7) + value;

    engine.setValue(
        group,
        "rate",
        1 - (fullValue / 0x2000)
    );
};

//
// Beat Jump mode
//
// Note that when we increase/decrease the sizes on the pad buttons, we use the
// value of the first pad (0x21) as an upper/lower limit beyond which we don't
// allow further increasing/decreasing of all the values.
//

PioneerDDJFLX4.beatjumpPadPressed = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    engine.setValue(group, "beatjump_size", Math.abs(PioneerDDJFLX4.beatjumpSizeForPad[control]));
    engine.setValue(group, "beatjump", PioneerDDJFLX4.beatjumpSizeForPad[control]);
};

PioneerDDJFLX4.increaseBeatjumpSizes = function(_channel, control, value, _status, group) {
    if (value === 0 || PioneerDDJFLX4.beatjumpSizeForPad[0x21] * 16 > 16) {
        return;
    }
    Object.keys(PioneerDDJFLX4.beatjumpSizeForPad).forEach(function(pad) {
        PioneerDDJFLX4.beatjumpSizeForPad[pad] = PioneerDDJFLX4.beatjumpSizeForPad[pad] * 16;
    });
    engine.setValue(group, "beatjump_size", PioneerDDJFLX4.beatjumpSizeForPad[0x21]);
};

PioneerDDJFLX4.decreaseBeatjumpSizes = function(_channel, control, value, _status, group) {
    if (value === 0 || PioneerDDJFLX4.beatjumpSizeForPad[0x21] / 16 < 1/16) {
        return;
    }
    Object.keys(PioneerDDJFLX4.beatjumpSizeForPad).forEach(function(pad) {
        PioneerDDJFLX4.beatjumpSizeForPad[pad] = PioneerDDJFLX4.beatjumpSizeForPad[pad] / 16;
    });
    engine.setValue(group, "beatjump_size", PioneerDDJFLX4.beatjumpSizeForPad[0x21]);
};

//
// Sampler mode
//

PioneerDDJFLX4.samplerPlayOutputCallbackFunction = function(value, group, _control) {
    if (value === 1) {
        const curPad = group.match(script.samplerRegEx)[1];
        let deckIndex = 0;
        let padIndex = 0;

        if (curPad >=1 && curPad <= 4) {
            deckIndex = 0;
            padIndex = curPad - 1;
        } else if (curPad >=5 && curPad <= 8) {
            deckIndex = 2;
            padIndex = curPad - 5;
        } else if (curPad >=9 && curPad <= 12) {
            deckIndex = 0;
            padIndex = curPad - 5;
        } else if (curPad >=13 && curPad <= 16) {
            deckIndex = 2;
            padIndex = curPad - 9;
        }

        PioneerDDJFLX4.startSamplerBlink(
            0x97 + deckIndex,
            0x30 + padIndex,
            group);
    }
};

PioneerDDJFLX4.padModeKeyPressed = function(_channel, _control, value, _status, _group) {
    const deck = (_status === 0x90 ? PioneerDDJFLX4.lights.deck1 : PioneerDDJFLX4.lights.deck2);

    const deckGroup = (_status === 0x90 ? "[Channel1]" : "[Channel2]");
    if (_control === 0x1B) {
        PioneerDDJFLX4.toggleLight(deck.hotcueMode, true);
    } else if (_control === 0x69) {
        PioneerDDJFLX4.toggleLight(deck.keyboardMode, true);
        PioneerDDJFLX4.updateStemPadLights(deckGroup);
    } else if (_control === 0x1E) {
        PioneerDDJFLX4.toggleLight(deck.padFX1Mode, true);
        PioneerDDJFLX4.updateGroovePadLights(deckGroup);
    } else if (_control === 0x6B) {
        PioneerDDJFLX4.toggleLight(deck.padFX2Mode, true);
        PioneerDDJFLX4.updateAiUtilityPadLights(deckGroup);
    } else if (_control === 0x20) {
        PioneerDDJFLX4.toggleLight(deck.beatJumpMode, true);
    } else if (_control === 0x6D) {
        PioneerDDJFLX4.toggleLight(deck.beatLoopMode, true);
    } else if (_control === 0x22) {
        PioneerDDJFLX4.toggleLight(deck.samplerMode, true);
    } else if (_control === 0x6F) {
        PioneerDDJFLX4.toggleLight(deck.keyShiftMode, true);
    }
};

PioneerDDJFLX4.samplerPadPressed = function(_channel, _control, value, _status, group) {
    if (engine.getValue(group, "track_loaded")) {
        engine.setValue(group, "cue_gotoandplay", value);
    } else {
        engine.setValue(group, "LoadSelectedTrack", value);
    }
};

PioneerDDJFLX4.samplerPadShiftPressed = function(_channel, _control, value, _status, group) {
    if (engine.getValue(group, "play")) {
        engine.setValue(group, "cue_gotoandstop", value);
    } else if (engine.getValue(group, "track_loaded")) {
        engine.setValue(group, "eject", value);
    }
};

PioneerDDJFLX4.startSamplerBlink = function(channel, control, group) {
    let val = 0x7f;

    PioneerDDJFLX4.stopSamplerBlink(channel, control);
    PioneerDDJFLX4.timers[channel][control] = engine.beginTimer(250, () => {
        val = 0x7f - val;

        // blink the appropriate pad
        midi.sendShortMsg(channel, control, val);
        // also blink the pad while SHIFT is pressed
        midi.sendShortMsg((channel+1), control, val);

        const isPlaying = engine.getValue(group, "play") === 1;

        if (!isPlaying) {
            // kill timer
            PioneerDDJFLX4.stopSamplerBlink(channel, control);
            // set the pad LED to ON
            midi.sendShortMsg(channel, control, 0x7f);
            // set the pad LED to ON while SHIFT is pressed
            midi.sendShortMsg((channel+1), control, 0x7f);
        }
    });
};

PioneerDDJFLX4.stopSamplerBlink = function(channel, control) {
    PioneerDDJFLX4.timers[channel] = PioneerDDJFLX4.timers[channel] || {};

    if (PioneerDDJFLX4.timers[channel][control] !== undefined) {
        engine.stopTimer(PioneerDDJFLX4.timers[channel][control]);
        PioneerDDJFLX4.timers[channel][control] = undefined;
    }
};


PioneerDDJFLX4.toggleQuantize = function(_channel, _control, value, _status, group) {
    if (value) {
        script.toggleControl(group, "quantize");
    }
};

PioneerDDJFLX4.quickJumpForward = function(_channel, _control, value, _status, group) {
    if (value) {
        engine.setValue(group, "beatjump", PioneerDDJFLX4.quickJumpSize);
    }
};

PioneerDDJFLX4.quickJumpBack = function(_channel, _control, value, _status, group) {
    if (value) {
        engine.setValue(group, "beatjump", -PioneerDDJFLX4.quickJumpSize);
    }
};

//
// Stems mode (KEYBOARD: Pad 1-4 Mute / Shift Solo<->Un-Solo; Pad 5-8 QuickEffect Enable / Shift Next Preset)
//

PioneerDDJFLX4.stemMutePadPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }

    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const stemNum = control - PioneerDDJFLX4.stemMutePadsFirstControl + 1;

    if (stemNum < 1 || stemNum > stemCount) {
        return;
    }

    const stemGroup = `[${group.substring(1, group.length - 1)}_Stem${stemNum}]`;
    const isMuted = engine.getValue(stemGroup, "mute") > 0.5;
    engine.setValue(stemGroup, "mute", isMuted ? 0 : 1);
    PioneerDDJFLX4.updateStemPadLights(group);
};

PioneerDDJFLX4.stemMutePadShiftPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }

    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const targetStem = control - PioneerDDJFLX4.stemMutePadsFirstControl + 1;

    if (targetStem < 1 || targetStem > stemCount) {
        return;
    }

    // Smart Solo / Un-Solo toggle: if targetStem is already the ONLY unmuted stem,
    // pressing Shift+Pad again unmutes all active stems to restore the full mix.
    const prefix = group.substring(1, group.length - 1);
    let alreadySoloed = true;
    for (let stemIdx = 1; stemIdx <= stemCount; stemIdx++) {
        const muted = engine.getValue(`[${prefix}_Stem${stemIdx}]`, "mute") > 0.5;
        if (stemIdx === targetStem ? muted : !muted) {
            alreadySoloed = false;
            break;
        }
    }

    for (let stemIdx = 1; stemIdx <= stemCount; stemIdx++) {
        const stemGroup = `[${prefix}_Stem${stemIdx}]`;
        if (alreadySoloed) {
            engine.setValue(stemGroup, "mute", 0);
        } else {
            engine.setValue(stemGroup, "mute", stemIdx === targetStem ? 0 : 1);
        }
    }
    PioneerDDJFLX4.updateStemPadLights(group);
};

PioneerDDJFLX4.stemFxPadPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }

    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const stemNum = control - PioneerDDJFLX4.stemFxPadsFirstControl + 1;

    if (stemNum < 1 || stemNum > stemCount) {
        return;
    }

    const stemGroup = `[QuickEffectRack1_[${group.substring(1, group.length - 1)}_Stem${stemNum}]]`;
    const enabled = engine.getValue(stemGroup, "enabled") > 0.5;
    engine.setValue(stemGroup, "enabled", enabled ? 0 : 1);
    PioneerDDJFLX4.updateStemPadLights(group);
};

PioneerDDJFLX4.stemFxPadShiftPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }

    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const stemNum = control - PioneerDDJFLX4.stemFxPadsFirstControl + 1;

    if (stemNum < 1 || stemNum > stemCount) {
        return;
    }

    const stemGroup = `[QuickEffectRack1_[${group.substring(1, group.length - 1)}_Stem${stemNum}]]`;
    engine.setValue(stemGroup, "next_chain_preset", 1);
};

PioneerDDJFLX4.updateStemPadLights = function(deckGroup) {
    const prefix = deckGroup.substring(1, deckGroup.length - 1);
    for (let stem = 1; stem <= 4; stem++) {
        PioneerDDJFLX4.stemMuteChanged(
            engine.getValue(`[${prefix}_Stem${stem}]`, "mute"),
            `[${prefix}_Stem${stem}]`,
            "mute",
        );
        PioneerDDJFLX4.stemFxChanged(
            engine.getValue(`[QuickEffectRack1_[${prefix}_Stem${stem}]]`, "enabled"),
            `[QuickEffectRack1_[${prefix}_Stem${stem}]]`,
            "enabled",
        );
    }
};

PioneerDDJFLX4.stemCountChanged = function(_value, group, _control) {
    PioneerDDJFLX4.updateStemPadLights(group);
    PioneerDDJFLX4.updateGroovePadLights(group);
    PioneerDDJFLX4.updateAiUtilityPadLights(group);
};

PioneerDDJFLX4.stemMuteChanged = function(value, group, _control) {
    const channelStem = group.match(/\[Channel(\d+)_Stem(\d+)\]/);
    if (!channelStem) {
        return;
    }
    const deck = Number(channelStem[1]);
    const stem = Number(channelStem[2]);
    const channel = `[Channel${deck}]`;
    const statuses = PioneerDDJFLX4.stemsPadsModesStatus[channel];

    if (!statuses || stem > 4) {
        return;
    }

    const stemCount = Math.min(Math.round(engine.getValue(channel, "stem_count")), 4);
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(channel);
    const aiActive = engine.getValue(grooveGroup, "ai_stem_active") > 0.5;
    const aiChunkReady = engine.getValue(grooveGroup, "ai_stem_chunk_ready") > 0.5;
    const diskCached = Math.round(engine.getValue(grooveGroup, "ai_stem_disk_cached"));
    const waitingAi = aiActive && !aiChunkReady && diskCached !== 2;
    const tick = PioneerDDJFLX4.grooveBlinkTick;
    const aiWaitBlinkOn = (tick % 8) === 0 || (tick % 8) === 2;

    let code = 0x00;
    if (stem <= stemCount && value <= 0.5) {
        code = waitingAi ? (aiWaitBlinkOn ? 0x7f : 0x00) : 0x7f;
    }

    for (let i = 0; i < statuses.length; i++) {
        midi.sendShortMsg(
            statuses[i],
            PioneerDDJFLX4.stemMutePadsFirstControl + stem - 1,
            code,
        );
    }
    PioneerDDJFLX4.updateAiUtilityPadLights(channel);
};

PioneerDDJFLX4.stemFxChanged = function(value, group, _control) {
    const channelStem = group.match(/\[QuickEffectRack1_\[Channel(\d+)_Stem(\d+)\]\]/);
    if (!channelStem) {
        return;
    }
    const deck = Number(channelStem[1]);
    const stem = Number(channelStem[2]);
    const channel = `[Channel${deck}]`;
    const statuses = PioneerDDJFLX4.stemsPadsModesStatus[channel];

    if (!statuses || stem > 4) {
        return;
    }

    const stemCount = Math.min(Math.round(engine.getValue(channel, "stem_count")), 4);
    const code = (stem <= stemCount && value > 0.5) ? 0x7f : 0x00;

    for (let i = 0; i < statuses.length; i++) {
        midi.sendShortMsg(
            statuses[i],
            PioneerDDJFLX4.stemFxPadsFirstControl + stem - 1,
            code,
        );
    }
};

//
// Pitch Shift mode
//

PioneerDDJFLX4.pitchAdjusted = function(_value, group, _control) {
    const pitchAdjust = Math.round(engine.getValue(group, "pitch_adjust"));
    let lights = 0b00000000;

    if (pitchAdjust === 0) {
        lights = 0b10000001;
    } else if (pitchAdjust === 1) {
        lights = 0b01000000;
    } else if (pitchAdjust === 2) {
        lights = 0b00100000;
    } else if (pitchAdjust === 3) {
        lights = 0b00010000;
    } else if (pitchAdjust === 4) {
        lights = 0b10010000;
    } else if (pitchAdjust === 5) {
        lights = 0b01010000;
    } else if (pitchAdjust === 6) {
        lights = 0b00110000;
    } else if (pitchAdjust === 7) {
        lights = 0b10110000;
    } else if (pitchAdjust === 8) {
        lights = 0b01110000;
    } else if (pitchAdjust > 8) {
        lights = 0b11110000;
    } else if (pitchAdjust === -1) {
        lights = 0b00000010;
    } else if (pitchAdjust === -2) {
        lights = 0b00000100;
    } else if (pitchAdjust === -3) {
        lights = 0b00001000;
    } else if (pitchAdjust === -4) {
        lights = 0b00001001;
    } else if (pitchAdjust === -5) {
        lights = 0b00001010;
    } else if (pitchAdjust === -6) {
        lights = 0b00001100;
    } else if (pitchAdjust === -7) {
        lights = 0b00001101;
    } else if (pitchAdjust === -8) {
        lights = 0b00001110;
    } else if (pitchAdjust < -8) {
        lights = 0b00001111;
    } else {
        lights = 0b11111111;
    }

    for (let i=0; i<8; i++) {
        let code = 0x00;
        const pad = 0b10000000 >>> i;

        if (lights & pad) {
            code = 0x7f;
        } else {
            code = 0x00;
        }

        PioneerDDJFLX4.pitchPadsModesStatus[group].forEach(
            (padMode) => midi.sendShortMsg(
                padMode,
                PioneerDDJFLX4.pitchPadsFirstControl + i,
                code,
            )
        );
    }
};

PioneerDDJFLX4.pitchPadPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }

    const pad = control - this.pitchPadsFirstControl;
    let pitch = 0;

    if (pad === 0) {
        pitch = 0;
    } else if (pad === 1) {
        pitch = 1;
    } else if (pad === 2) {
        pitch = 2;
    } else if (pad === 3) {
        pitch = 3;
    } else if (pad === 4) {
        pitch = -3;
    } else if (pad === 5) {
        pitch = -2;
    } else if (pad === 6) {
        pitch = -1;
    } else if (pad === 7) {
        pitch = 0;
    }

    engine.setValue(group, "pitch_adjust", pitch);
};

PioneerDDJFLX4.pitchPadShiftPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }

    const pad = control - this.pitchPadsFirstControl;

    let currentPitch = engine.getValue(group, "pitch_adjust");

    if (pad === 0) {
        currentPitch += 1;
    } else if (pad === 1) {
        currentPitch += 2;
    } else if (pad === 2) {
        currentPitch += 3;
    } else if (pad === 3) {
        currentPitch += 4;
    } else if (pad === 4) {
        currentPitch += -4;
    } else if (pad === 5) {
        currentPitch += -3;
    } else if (pad === 6) {
        currentPitch += -2;
    } else if (pad === 7) {
        currentPitch += -1;
    }

    engine.setValue(group, "pitch_adjust", currentPitch);
};


//
// Drum Swap (PAD FX1 mode)
//

PioneerDDJFLX4.grooveGroupForDeck = function(group) {
    return `[${group.substring(1, group.length - 1)}_groove]`;
};

PioneerDDJFLX4.grooveSelectOrToggleSlot = function(group, slotIndex) {
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(group);
    const currentSlot = Math.round(engine.getValue(grooveGroup, "drum_swap_slot"));
    const enabled = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;

    if (enabled && currentSlot === slotIndex) {
        engine.setValue(grooveGroup, "drum_swap_enabled", 0);
    } else {
        engine.setValue(grooveGroup, "drum_swap_slot", slotIndex);
        engine.setValue(grooveGroup, "drum_capture_target_slot", slotIndex);
        engine.setValue(grooveGroup, "drum_swap_enabled", 1);
    }
};

PioneerDDJFLX4.groovePadPressed = function(_channel, control, value, _status, group) {
    const pad = control - PioneerDDJFLX4.groovePadsFirstControl;
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(group);
    const held = PioneerDDJFLX4.grooveMomentaryHeld[group];
    const pressed = value === 0x7f;

    if (pad >= 0 && pad <= 3) {
        if (pressed) {
            PioneerDDJFLX4.grooveSelectOrToggleSlot(group, pad);
        }
    } else if (pad === 4) {
        // Pad 5: Drum Capture trigger (tap)
        if (pressed) {
            engine.setValue(grooveGroup, "drum_capture_trigger", 1);
        }
    } else if (pad === 5) {
        // Pad 6: Drum Roll (momentary hold)
        if (pressed) {
            if (held) {
                held.roll = true;
            }
            engine.setValue(grooveGroup, "drum_roll_enabled", 1);
        } else if (!held || held.roll) {
            if (held) {
                held.roll = false;
            }
            engine.setValue(grooveGroup, "drum_roll_enabled", 0);
        }
    } else if (pad === 6) {
        // Pad 7: Drum Trans (momentary hold)
        if (pressed) {
            if (held) {
                held.trans = true;
            }
            engine.setValue(grooveGroup, "drum_trans_enabled", 1);
        } else if (!held || held.trans) {
            if (held) {
                held.trans = false;
            }
            engine.setValue(grooveGroup, "drum_trans_enabled", 0);
        }
    } else if (pad === 7) {
        // Pad 8: Drum Release (momentary hold)
        if (pressed) {
            if (held) {
                held.release = true;
            }
            engine.setValue(grooveGroup, "drum_release_enabled", 1);
        } else if (!held || held.release) {
            if (held) {
                held.release = false;
            }
            engine.setValue(grooveGroup, "drum_release_enabled", 0);
        }
    }
    PioneerDDJFLX4.updateGroovePadLights(group);
};

PioneerDDJFLX4.groovePadShiftPressed = function(_channel, control, value, _status, group) {
    const pad = control - PioneerDDJFLX4.groovePadsFirstControl;
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(group);
    const held = PioneerDDJFLX4.grooveMomentaryHeld[group];
    const pressed = value === 0x7f;

    if (pad >= 0 && pad <= 3) {
        if (pressed) {
            PioneerDDJFLX4.grooveSelectOrToggleSlot(group, pad + 4);
        }
    } else if (pad === 4) {
        // Shift + Pad 5: cycle drum_capture_bars (1 -> 2 -> 4 -> 1)
        if (pressed) {
            const bars = Math.round(engine.getValue(grooveGroup, "drum_capture_bars"));
            const nextBars = bars < 2 ? 2 : (bars < 4 ? 4 : 1);
            engine.setValue(grooveGroup, "drum_capture_bars", nextBars);
        }
    } else if (pad === 5) {
        // Shift + Pad 6: Drum Roll latch toggle
        if (pressed) {
            if (held) {
                held.roll = false;
            }
            const active = engine.getValue(grooveGroup, "drum_roll_enabled") > 0.5;
            engine.setValue(grooveGroup, "drum_roll_enabled", active ? 0 : 1);
        } else if (held && held.roll) {
            held.roll = false;
            engine.setValue(grooveGroup, "drum_roll_enabled", 0);
        }
    } else if (pad === 6) {
        // Shift + Pad 7: Drum Trans latch toggle
        if (pressed) {
            if (held) {
                held.trans = false;
            }
            const active = engine.getValue(grooveGroup, "drum_trans_enabled") > 0.5;
            engine.setValue(grooveGroup, "drum_trans_enabled", active ? 0 : 1);
        } else if (held && held.trans) {
            held.trans = false;
            engine.setValue(grooveGroup, "drum_trans_enabled", 0);
        }
    } else if (pad === 7) {
        // Shift + Pad 8: cycle drum_release_mode (0 Echo -> 1 Brake -> 2 Backspin -> 0)
        if (pressed) {
            const mode = Math.round(engine.getValue(grooveGroup, "drum_release_mode"));
            const nextMode = (mode + 1) % 3;
            engine.setValue(grooveGroup, "drum_release_mode", nextMode);
        } else if (held && held.release) {
            held.release = false;
            engine.setValue(grooveGroup, "drum_release_enabled", 0);
        }
    }
    PioneerDDJFLX4.updateGroovePadLights(group);
};

PioneerDDJFLX4.grooveBankStateChanged = function(_value, _group, _control) {
    PioneerDDJFLX4.updateGroovePadLights("[Channel1]");
    PioneerDDJFLX4.updateGroovePadLights("[Channel2]");
};

PioneerDDJFLX4.aiGlobalStateChanged = function(_value, _group, _control) {
    PioneerDDJFLX4.updateAiUtilityPadLights("[Channel1]");
    PioneerDDJFLX4.updateAiUtilityPadLights("[Channel2]");
};

PioneerDDJFLX4.grooveStateChanged = function(_value, group, _control) {
    const m = group.match(/\[Channel(\d+)_groove\]/);
    if (!m) {
        return;
    }
    const deckGroup = `[Channel${m[1]}]`;
    PioneerDDJFLX4.updateGroovePadLights(deckGroup);
    PioneerDDJFLX4.updateStemPadLights(deckGroup);
    PioneerDDJFLX4.updateAiUtilityPadLights(deckGroup);
};

//
// AI Stems & Cache Control (PAD FX2 mode, notes 0x50..0x57)
//   Pad 1 (0x50): Toggle deck AI Stems On/Off
//   Pad 2 (0x51): Toggle global 2S <-> 4S mode
//   Pad 3 (0x52): Toggle global RAM <-> .STEM storage
//   Pad 4 (0x53): Save permanent .stem.mp4 on-demand (LED: off=RAM, fast blink=SAV..., solid=DISK)
//   Pad 5 (0x54): Clear unpinned RAM cache (CLR)
//   Pad 6 (0x55): Unmute all active stems on deck
//   Pad 7 (0x56): Swap rate mult down (Shift: reset 1x)
//   Pad 8 (0x57): Swap rate mult up (Shift: reset 1x)
//

PioneerDDJFLX4.aiUtilityPadPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }
    const pad = control - PioneerDDJFLX4.aiUtilityPadsFirstControl;
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(group);

    if (pad === 0) {
        const aiOn = engine.getValue(grooveGroup, "ai_stem_enabled") > 0.5;
        engine.setValue(grooveGroup, "ai_stem_enabled", aiOn ? 0 : 1);
    } else if (pad === 1) {
        const is4s = engine.getValue("[DrumSwap]", "ai_stem_mode") > 0.5;
        engine.setValue("[DrumSwap]", "ai_stem_mode", is4s ? 0 : 1);
    } else if (pad === 2) {
        const isDisk = engine.getValue("[DrumSwap]", "ai_stem_storage") > 0.5;
        engine.setValue("[DrumSwap]", "ai_stem_storage", isDisk ? 0 : 1);
    } else if (pad === 3) {
        engine.setValue(grooveGroup, "ai_stem_save_permanent", 1);
    } else if (pad === 4) {
        engine.setValue("[DrumSwap]", "ai_cache_clear", 1);
    } else if (pad === 5) {
        const prefix = group.substring(1, group.length - 1);
        for (let stem = 1; stem <= 4; stem++) {
            engine.setValue(`[${prefix}_Stem${stem}]`, "mute", 0);
        }
    } else if (pad === 6 || pad === 7) {
        const rates = [0.5, 1.0, 2.0];
        const cur = engine.getValue(grooveGroup, "drum_swap_rate_mult");
        let idx = 1;
        if (cur < 0.75) {
            idx = 0;
        } else if (cur > 1.5) {
            idx = 2;
        }
        const delta = (pad === 7) ? 1 : -1;
        const nextIdx = Math.max(0, Math.min(2, idx + delta));
        engine.setValue(grooveGroup, "drum_swap_rate_mult", rates[nextIdx]);
    }
    PioneerDDJFLX4.updateAiUtilityPadLights(group);
};

PioneerDDJFLX4.aiUtilityPadShiftPressed = function(_channel, control, value, _status, group) {
    if (value !== 0x7f) {
        return;
    }
    const pad = control - PioneerDDJFLX4.aiUtilityPadsFirstControl;
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(group);

    if (pad === 6 || pad === 7) {
        engine.setValue(grooveGroup, "drum_swap_rate_mult", 1.0);
        PioneerDDJFLX4.updateAiUtilityPadLights(group);
        return;
    }
    // Fall through to primary action on Pads 1-6 so accidental Shift hold stays responsive.
    PioneerDDJFLX4.aiUtilityPadPressed(_channel, control, value, _status, group);
};

PioneerDDJFLX4.updateAiUtilityPadLights = function(deckGroup) {
    const statuses = PioneerDDJFLX4.groovePadsModesStatus[deckGroup];
    if (!statuses) {
        return;
    }
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(deckGroup);
    const prefix = deckGroup.substring(1, deckGroup.length - 1);
    const tick = PioneerDDJFLX4.grooveBlinkTick;
    const fastBlinkOn = (tick % 2) === 0;
    const slowBlinkOn = ((tick >> 1) % 2) === 0;

    const aiEnabled = engine.getValue(grooveGroup, "ai_stem_enabled") > 0.5;
    const aiStatus = Math.round(engine.getValue(grooveGroup, "ai_stem_status"));
    const diskCached = Math.round(engine.getValue(grooveGroup, "ai_stem_disk_cached"));
    const modeDisplay = Math.round(engine.getValue("[DrumSwap]", "ai_stem_mode_display"));
    const storageDisplay = Math.round(engine.getValue("[DrumSwap]", "ai_stem_storage_display"));
    const cacheMb = engine.getValue("[DrumSwap]", "ai_cache_mb");
    const rateMult = engine.getValue(grooveGroup, "drum_swap_rate_mult");
    const stemCount = Math.min(Math.round(engine.getValue(deckGroup, "stem_count")), 4);

    let anyMuted = false;
    for (let stem = 1; stem <= stemCount; stem++) {
        if (engine.getValue(`[${prefix}_Stem${stem}]`, "mute") > 0.5) {
            anyMuted = true;
            break;
        }
    }

    // Pad 1: AI Enabled (solid ON when ready/DISK, slow blink while separating, OFF when disabled)
    let pad1Led = 0x00;
    if (diskCached === 2 || (aiEnabled && aiStatus !== 5)) {
        pad1Led = (aiStatus === 1) ? (slowBlinkOn ? 0x7f : 0x00) : 0x7f;
    }
    // Pad 2: 2S (OFF) / 4S (solid ON) / 4S* fallback (slow blink)
    const pad2Led = (modeDisplay === 1) ? 0x7f : (modeDisplay === 2 ? (slowBlinkOn ? 0x7f : 0x00) : 0x00);
    // Pad 3: RAM (OFF) / .STEM (solid ON) / .STM* fallback (slow blink)
    const pad3Led = (storageDisplay === 1) ? 0x7f : (storageDisplay === 2 ? (slowBlinkOn ? 0x7f : 0x00) : 0x00);
    // Pad 4: Save .stem.mp4 (0=OFF, 1=fast blink SAV..., 2=solid DISK)
    const pad4Led = (diskCached === 2) ? 0x7f : (diskCached === 1 ? (fastBlinkOn ? 0x7f : 0x00) : 0x00);
    // Pad 5: CLR RAM cache (lit when RAM cache > 0 MB)
    const pad5Led = (cacheMb > 0.5) ? 0x7f : 0x00;
    // Pad 6: Unmute all stems (lit when at least one active stem is muted)
    const pad6Led = anyMuted ? 0x7f : 0x00;
    // Pad 7/8: Swap rate mult indicators (0.5x / 2.0x)
    const pad7Led = (rateMult < 0.75) ? 0x7f : 0x00;
    const pad8Led = (rateMult > 1.5) ? 0x7f : 0x00;

    const leds = [pad1Led, pad2Led, pad3Led, pad4Led, pad5Led, pad6Led, pad7Led, pad8Led];
    for (let i = 0; i < 8; i++) {
        midi.sendShortMsg(statuses[0], PioneerDDJFLX4.aiUtilityPadsFirstControl + i, leds[i]);
        midi.sendShortMsg(statuses[1], PioneerDDJFLX4.aiUtilityPadsFirstControl + i, leds[i]);
    }
};

PioneerDDJFLX4.updateGroovePadLights = function(deckGroup) {
    const statuses = PioneerDDJFLX4.groovePadsModesStatus[deckGroup];
    if (!statuses) {
        return;
    }
    const grooveGroup = PioneerDDJFLX4.grooveGroupForDeck(deckGroup);
    const enabled = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;
    const armed = engine.getValue(grooveGroup, "drum_swap_armed") > 0.5;
    const slotLoaded = engine.getValue(grooveGroup, "drum_swap_slot_loaded") > 0.5;
    const activeSlot = Math.round(engine.getValue(grooveGroup, "drum_swap_slot"));
    const captureActive = engine.getValue(grooveGroup, "drum_capture_active") > 0.5;
    const rollEnabled = engine.getValue(grooveGroup, "drum_roll_enabled") > 0.5;
    const transEnabled = engine.getValue(grooveGroup, "drum_trans_enabled") > 0.5;
    const releaseEnabled = engine.getValue(grooveGroup, "drum_release_enabled") > 0.5;

    const aiActive = engine.getValue(grooveGroup, "ai_stem_active") > 0.5;
    const nativeStem = engine.getValue(deckGroup, "stem_count") > 0.5 && !aiActive;
    const aiChunkReady = engine.getValue(grooveGroup, "ai_stem_chunk_ready") > 0.5;
    const waitingForAiChunk = armed && !nativeStem && !aiChunkReady;

    const tick = PioneerDDJFLX4.grooveBlinkTick;
    const fastBlinkOn = (tick % 2) === 0;
    const slowBlinkOn = ((tick >> 1) % 2) === 0;
    // Distinctive double-flash stutter (1-0-1-0-0-0-0-0 over 1 s) when waiting on AI chunk
    const aiWaitBlinkOn = (tick % 8) === 0 || (tick % 8) === 2;
    // Subtle heartbeat pulse (1 tick on / 7 off) for inactive captured loops & empty-slot arm
    const heartbeatOn = (tick % 8) === 0;

    let swapLed = 0x00;
    if (enabled || armed) {
        if (!armed) {
            swapLed = 0x7f;
        } else if (!slotLoaded) {
            swapLed = heartbeatOn ? 0x7f : 0x00;
        } else if (waitingForAiChunk) {
            swapLed = aiWaitBlinkOn ? 0x7f : 0x00;
        } else {
            swapLed = slowBlinkOn ? 0x7f : 0x00;
        }
    }

    // Pads 1-4: slots 0-3 (normal) and slots 4-7 (shift)
    for (let i = 0; i < 4; i++) {
        const normalState = Math.round(engine.getValue("[GrooveBank]", `slot_${i}_state`));
        const shiftState = Math.round(engine.getValue("[GrooveBank]", `slot_${i + 4}_state`));

        let normalLed = 0x00;
        if (activeSlot === i && (enabled || armed)) {
            normalLed = swapLed;
        } else if (!enabled && !armed && normalState === 2) {
            normalLed = heartbeatOn ? 0x7f : 0x00;
        }

        let shiftLed = 0x00;
        if (activeSlot === i + 4 && (enabled || armed)) {
            shiftLed = swapLed;
        } else if (!enabled && !armed && shiftState === 2) {
            shiftLed = heartbeatOn ? 0x7f : 0x00;
        }

        midi.sendShortMsg(statuses[0], PioneerDDJFLX4.groovePadsFirstControl + i, normalLed);
        midi.sendShortMsg(statuses[1], PioneerDDJFLX4.groovePadsFirstControl + i, shiftLed);
    }

    // Pad 5: Drum Capture (fast blink while capturing)
    const captureLed = captureActive ? (fastBlinkOn ? 0x7f : 0x00) : 0x00;
    midi.sendShortMsg(statuses[0], PioneerDDJFLX4.groovePadsFirstControl + 4, captureLed);
    midi.sendShortMsg(statuses[1], PioneerDDJFLX4.groovePadsFirstControl + 4, captureLed);

    // Pad 6: Drum Roll
    const rollLed = rollEnabled ? 0x7f : 0x00;
    midi.sendShortMsg(statuses[0], PioneerDDJFLX4.groovePadsFirstControl + 5, rollLed);
    midi.sendShortMsg(statuses[1], PioneerDDJFLX4.groovePadsFirstControl + 5, rollLed);

    // Pad 7: Drum Trans
    const transLed = transEnabled ? 0x7f : 0x00;
    midi.sendShortMsg(statuses[0], PioneerDDJFLX4.groovePadsFirstControl + 6, transLed);
    midi.sendShortMsg(statuses[1], PioneerDDJFLX4.groovePadsFirstControl + 6, transLed);

    // Pad 8: Drum Release
    const releaseLed = releaseEnabled ? 0x7f : 0x00;
    midi.sendShortMsg(statuses[0], PioneerDDJFLX4.groovePadsFirstControl + 7, releaseLed);
    midi.sendShortMsg(statuses[1], PioneerDDJFLX4.groovePadsFirstControl + 7, releaseLed);
};

//
// Shutdown
//

PioneerDDJFLX4.shutdown = function() {
    // reset vumeter
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.deck1.vuMeter, false);
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.deck2.vuMeter, false);

    // housekeeping
    // turn off all Sampler LEDs
    for (var i = 0; i <= 7; ++i) {
        midi.sendShortMsg(0x97, 0x30 + i, 0x00);    // Deck 1 pads
        midi.sendShortMsg(0x98, 0x30 + i, 0x00);    // Deck 1 pads with SHIFT
        midi.sendShortMsg(0x99, 0x30 + i, 0x00);    // Deck 2 pads
        midi.sendShortMsg(0x9A, 0x30 + i, 0x00);    // Deck 2 pads with SHIFT
    }
    // turn off all Hotcue LEDs
    for (i = 0; i <= 7; ++i) {
        midi.sendShortMsg(0x97, 0x00 + i, 0x00);    // Deck 1 pads
        midi.sendShortMsg(0x98, 0x00 + i, 0x00);    // Deck 1 pads with SHIFT
        midi.sendShortMsg(0x99, 0x00 + i, 0x00);    // Deck 2 pads
        midi.sendShortMsg(0x9A, 0x00 + i, 0x00);    // Deck 2 pads with SHIFT
    }
    // turn off all Drum Swap (PAD FX1), Stems (KEYBOARD), and AI Utility (PAD FX2) LEDs
    for (i = 0; i <= 7; ++i) {
        midi.sendShortMsg(0x97, 0x10 + i, 0x00);
        midi.sendShortMsg(0x98, 0x10 + i, 0x00);
        midi.sendShortMsg(0x99, 0x10 + i, 0x00);
        midi.sendShortMsg(0x9A, 0x10 + i, 0x00);
        midi.sendShortMsg(0x97, 0x40 + i, 0x00);
        midi.sendShortMsg(0x98, 0x40 + i, 0x00);
        midi.sendShortMsg(0x99, 0x40 + i, 0x00);
        midi.sendShortMsg(0x9A, 0x40 + i, 0x00);
        midi.sendShortMsg(0x97, 0x50 + i, 0x00);
        midi.sendShortMsg(0x98, 0x50 + i, 0x00);
        midi.sendShortMsg(0x99, 0x50 + i, 0x00);
        midi.sendShortMsg(0x9A, 0x50 + i, 0x00);
    }
    if (PioneerDDJFLX4.grooveBlinkTimer) {
        engine.stopTimer(PioneerDDJFLX4.grooveBlinkTimer);
        PioneerDDJFLX4.grooveBlinkTimer = 0;
    }

    // turn off loop in and out lights
    PioneerDDJFLX4.setLoopButtonLights(0x90, 0x00);
    PioneerDDJFLX4.setLoopButtonLights(0x91, 0x00);

    // turn off reloop lights
    PioneerDDJFLX4.setReloopLight(0x90, 0x00);
    PioneerDDJFLX4.setReloopLight(0x91, 0x00);

    // stop any flashing lights
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.beatFx, false);
    PioneerDDJFLX4.toggleLight(PioneerDDJFLX4.lights.shiftBeatFx, false);

    // stop the keepalive timer
    if (PioneerDDJFLX4.keepAliveTimer) {
        engine.stopTimer(PioneerDDJFLX4.keepAliveTimer);
        PioneerDDJFLX4.keepAliveTimer = 0;
    }
};
