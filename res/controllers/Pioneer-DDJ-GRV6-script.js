// Pioneer-DDJ-GRV6-script.js
// ****************************************************************************
// * Mixxx 4-deck MIDI mapping script for the AlphaTheta / Pioneer DDJ-GRV6
// * with full native Drum Swap integration over [Channel1..4_groove] and
// * [GrooveBank] (zero C++ controller-specific code required).
// *
// * Base 4-deck / Mixer / Beat FX MIDI map verified against joergbeyer/dj-controller
// * (mixxxdj/mixxx#15801) and GitHubuser5o5/mixxx-grv6-build.
// *
// * Drum Swap hardware note numbers are centralized in
// * `PioneerDDJGRV6.GROOVE_MIDI` below so any firmware/PDF revision can be
// * updated in one place alongside `Pioneer-DDJ-GRV6.midi.xml`.
// ****************************************************************************

/* global engine, script, midi */

var PioneerDDJGRV6 = {};

PioneerDDJGRV6.NUM_DECKS = 4;

// ----------------------------------------------------------------------------
// Centralized Drum Swap MIDI note table (per-deck channel 0x90..0x93)
// Match these note numbers with the Drum Swap section of
// Pioneer-DDJ-GRV6.midi.xml if aligning with AlphaTheta's MIDI Message List PDF.
// ----------------------------------------------------------------------------
PioneerDDJGRV6.GROOVE_MIDI = {
    drumSwapToggle: 0x70,      // Normal: toggle Swap; Shift: toggle AI Stems
    drumSwapPrev: 0x71,        // Normal: prev slot; Shift: rate mult down (2x->1x->0.5x)
    drumSwapNext: 0x72,        // Normal: next slot; Shift: rate mult up (0.5x->1x->2x)
    drumCapture: 0x73,         // Normal: trigger capture; Shift: cycle 1/2/4 bars
    drumRollQuarter: 0x74,     // Normal: momentary Roll 1/4; Shift: latch Roll 1/4
    drumRollEighth: 0x75,      // Normal: momentary Roll 1/8; Shift: latch Roll 1/8
    drumTransQuarter: 0x76,    // Normal: momentary Trans 1/4; Shift: latch Trans 1/4
    drumTransEighth: 0x77,     // Normal: momentary Trans 1/8; Shift: latch Trans 1/8
    drumReleaseFx: 0x78,       // Normal: momentary Release FX; Shift: cycle Echo/Brake/Backspin
    aiStemModeOrStorage: 0x79, // Normal: toggle 2S <-> 4S; Shift: toggle RAM <-> .STEM
    slotPadBase: 0x7A,         // 0x7A..0x7D -> Direct Slot 1..4 (Shift -> Slot 5..8)
    aiStemSavePermanent: 0x7E, // Normal: save .stem.mp4 on-demand; Shift: clear unpinned RAM cache
};

// Stems Performance Pads (KEYBOARD / Stems mode, notes 0x40..0x47 on 4 decks)
PioneerDDJGRV6.stemsPadsModesStatus = {
    "[Channel1]": [0x97, 0x98],
    "[Channel2]": [0x99, 0x9A],
    "[Channel3]": [0x9B, 0x9C],
    "[Channel4]": [0x9D, 0x9E],
};
PioneerDDJGRV6.stemMutePadsFirstControl = 0x40;
PioneerDDJGRV6.stemFxPadsFirstControl = 0x44;

// Jog wheel constants
PioneerDDJGRV6.vinylMode = true;
PioneerDDJGRV6.alpha = 1.0 / 8.0;
PioneerDDJGRV6.beta = PioneerDDJGRV6.alpha / 32.0;
PioneerDDJGRV6.fastSeekScale = 150;
PioneerDDJGRV6.bendScale = 0.25;
PioneerDDJGRV6.scratchIntervals = 720;

PioneerDDJGRV6.tempoRanges = [0.06, 0.10, 0.16, 0.25];
PioneerDDJGRV6.shiftButtonDown = [false, false, false, false];
PioneerDDJGRV6.loopAdjustIn = [false, false, false, false];
PioneerDDJGRV6.loopAdjustOut = [false, false, false, false];
PioneerDDJGRV6.loopAdjustMultiply = 50;
PioneerDDJGRV6.quickJumpSize = 32;

// Beat Jump pad values (notes 0x20..0x27)
PioneerDDJGRV6.beatjumpSizeForPad = {
    0x20: -1,
    0x21: 1,
    0x22: -2,
    0x23: 2,
    0x24: -4,
    0x25: 4,
    0x26: -8,
    0x27: 8,
};

// Beat Loop pad sizes (notes 0x60..0x67)
PioneerDDJGRV6.beatloopSizeForPad = {
    0x60: 0.25,
    0x61: 0.5,
    0x62: 1,
    0x63: 2,
    0x64: 4,
    0x65: 8,
    0x66: 16,
    0x67: 32,
};

// High-res MSB storage for tempo sliders and FX knobs
PioneerDDJGRV6.highResMSB = {
    "[Channel1]": {},
    "[Channel2]": {},
    "[Channel3]": {},
    "[Channel4]": {},
};

// Drum Swap momentary hold tracking per deck
PioneerDDJGRV6.grooveMomentaryHeld = {};
PioneerDDJGRV6.grooveBlinkTick = 0;
PioneerDDJGRV6.grooveBlinkTimer = 0;

PioneerDDJGRV6.deckIndexFromGroup = function(group) {
    const m = group.match(/\[Channel(\d+)/);
    return m ? (Number(m[1]) - 1) : 0;
};

PioneerDDJGRV6.grooveGroupForDeck = function(group) {
    const idx = PioneerDDJGRV6.deckIndexFromGroup(group) + 1;
    return `[Channel${idx}_groove]`;
};

PioneerDDJGRV6.isShiftDown = function(deckIdx) {
    // Support left/right deck layer sharing (Deck 1/3 share left Shift, Deck 2/4 share right Shift)
    if (deckIdx === 0 || deckIdx === 2) {
        return PioneerDDJGRV6.shiftButtonDown[0] || PioneerDDJGRV6.shiftButtonDown[2];
    }
    return PioneerDDJGRV6.shiftButtonDown[1] || PioneerDDJGRV6.shiftButtonDown[3];
};

// ----------------------------------------------------------------------------
// Init & Shutdown
// ----------------------------------------------------------------------------

PioneerDDJGRV6.init = function() {
    if (engine.getValue("[App]", "num_decks") < PioneerDDJGRV6.NUM_DECKS) {
        engine.setValue("[App]", "num_decks", PioneerDDJGRV6.NUM_DECKS);
    }

    engine.setValue("[EffectRack1_EffectUnit1]", "show_focus", 1);

    for (let d = 1; d <= PioneerDDJGRV6.NUM_DECKS; d++) {
        const deckGroup = `[Channel${d}]`;
        const grooveGroup = `[Channel${d}_groove]`;

        PioneerDDJGRV6.grooveMomentaryHeld[deckGroup] = {
            roll: false,
            trans: false,
            release: false,
        };

        engine.softTakeover(deckGroup, "rate", true);
        engine.makeConnection(deckGroup, "vu_meter", PioneerDDJGRV6.vuMeterUpdate);
        engine.makeConnection(deckGroup, "play_indicator", PioneerDDJGRV6.playIndicatorUpdate);
        engine.makeConnection(deckGroup, "cue_indicator", PioneerDDJGRV6.cueIndicatorUpdate);
        engine.makeConnection(deckGroup, "loop_enabled", PioneerDDJGRV6.loopToggle);
        engine.makeConnection(deckGroup, "stem_count", PioneerDDJGRV6.grooveDeckStateChanged);

        // Drum Swap LED connections
        engine.makeConnection(grooveGroup, "drum_swap_enabled", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_slot", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_slot_loaded", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_armed", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_capture_active", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_roll_enabled", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_roll_size", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_trans_enabled", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_trans_size", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "drum_release_enabled", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_enabled", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_status", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_chunk_ready", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_active", PioneerDDJGRV6.grooveStateChanged);
        engine.makeConnection(grooveGroup, "ai_stem_disk_cached", PioneerDDJGRV6.grooveStateChanged);

        // Stems Pad LED connections (4 stems x 4 decks)
        for (let stem = 1; stem <= 4; stem++) {
            engine.makeConnection(`[Channel${d}_Stem${stem}]`, "mute", PioneerDDJGRV6.stemMuteChanged);
            engine.makeConnection(`[QuickEffectRack1_[Channel${d}_Stem${stem}]]`, "enabled", PioneerDDJGRV6.stemFxChanged);
        }

        midi.sendShortMsg(0xB0 + (d - 1), 0x02, 0x00);
        PioneerDDJGRV6.updateGrooveLights(deckGroup);
        PioneerDDJGRV6.updateStemPadLights(deckGroup);
    }

    engine.makeConnection("[DrumSwap]", "ai_stem_mode", PioneerDDJGRV6.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_stem_mode_display", PioneerDDJGRV6.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_stem_storage", PioneerDDJGRV6.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_stem_storage_display", PioneerDDJGRV6.aiGlobalStateChanged);
    engine.makeConnection("[DrumSwap]", "ai_cache_mb", PioneerDDJGRV6.aiGlobalStateChanged);

    for (let slot = 0; slot < 8; slot++) {
        engine.makeConnection("[GrooveBank]", `slot_${slot}_state`, PioneerDDJGRV6.grooveBankStateChanged);
    }

    engine.makeConnection("[EffectRack1_EffectUnit1]", "group_[Channel1]_enable", PioneerDDJGRV6.updateBeatFxLight);
    engine.makeConnection("[EffectRack1_EffectUnit1_Effect1]", "enabled", PioneerDDJGRV6.updateBeatFxLight);

    PioneerDDJGRV6.grooveBlinkTimer = engine.beginTimer(125, function() {
        PioneerDDJGRV6.grooveBlinkTick = (PioneerDDJGRV6.grooveBlinkTick + 1) & 0xff;
        let hasCaptured = false;
        for (let slot = 0; slot < 8; slot++) {
            if (Math.round(engine.getValue("[GrooveBank]", `slot_${slot}_state`)) === 2) {
                hasCaptured = true;
                break;
            }
        }
        const modeFallback = Math.round(engine.getValue("[DrumSwap]", "ai_stem_mode_display")) === 2;
        const storageFallback = Math.round(engine.getValue("[DrumSwap]", "ai_stem_storage_display")) === 2;
        for (let d = 1; d <= PioneerDDJGRV6.NUM_DECKS; d++) {
            const deckGroup = `[Channel${d}]`;
            const grooveGroup = `[Channel${d}_groove]`;
            const swapEnabled = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;
            const aiActive = engine.getValue(grooveGroup, "ai_stem_active") > 0.5;
            const aiChunkReady = engine.getValue(grooveGroup, "ai_stem_chunk_ready") > 0.5;
            const diskCached = Math.round(engine.getValue(grooveGroup, "ai_stem_disk_cached"));
            const needsBlink =
                engine.getValue(grooveGroup, "drum_swap_armed") > 0.5 ||
                engine.getValue(grooveGroup, "drum_capture_active") > 0.5 ||
                diskCached === 1 ||
                modeFallback ||
                storageFallback ||
                (!swapEnabled && hasCaptured);
            if (needsBlink) {
                PioneerDDJGRV6.updateGrooveLights(deckGroup);
            }
            if (aiActive && !aiChunkReady) {
                PioneerDDJGRV6.updateStemPadLights(deckGroup);
            }
        }
    });
};

PioneerDDJGRV6.shutdown = function() {
    if (PioneerDDJGRV6.grooveBlinkTimer) {
        engine.stopTimer(PioneerDDJGRV6.grooveBlinkTimer);
        PioneerDDJGRV6.grooveBlinkTimer = 0;
    }

    const gm = PioneerDDJGRV6.GROOVE_MIDI;
    for (let d = 0; d < PioneerDDJGRV6.NUM_DECKS; d++) {
        const noteStatus = 0x90 + d;
        midi.sendShortMsg(0xB0 + d, 0x02, 0x00); // VU meter off
        midi.sendShortMsg(noteStatus, 0x0B, 0x00); // Play off
        midi.sendShortMsg(noteStatus, 0x0C, 0x00); // Cue off
        midi.sendShortMsg(noteStatus, gm.drumSwapToggle, 0x00);
        midi.sendShortMsg(noteStatus, gm.drumCapture, 0x00);
        midi.sendShortMsg(noteStatus, gm.drumRollQuarter, 0x00);
        midi.sendShortMsg(noteStatus, gm.drumRollEighth, 0x00);
        midi.sendShortMsg(noteStatus, gm.drumTransQuarter, 0x00);
        midi.sendShortMsg(noteStatus, gm.drumTransEighth, 0x00);
        midi.sendShortMsg(noteStatus, gm.drumReleaseFx, 0x00);
        midi.sendShortMsg(noteStatus, gm.aiStemModeOrStorage, 0x00);
        midi.sendShortMsg(noteStatus, gm.aiStemSavePermanent, 0x00);
        for (let s = 0; s < 4; s++) {
            midi.sendShortMsg(noteStatus, gm.slotPadBase + s, 0x00);
        }
        const padStatuses = PioneerDDJGRV6.stemsPadsModesStatus[`[Channel${d + 1}]`];
        if (padStatuses) {
            for (let p = 0; p < 8; p++) {
                midi.sendShortMsg(padStatuses[0], PioneerDDJGRV6.stemMutePadsFirstControl + p, 0x00);
                midi.sendShortMsg(padStatuses[1], PioneerDDJGRV6.stemMutePadsFirstControl + p, 0x00);
            }
        }
    }
    midi.sendShortMsg(0x94, 0x47, 0x00);
};

// ----------------------------------------------------------------------------
// Transport, Shift, VU, Loops, Sync
// ----------------------------------------------------------------------------

PioneerDDJGRV6.shiftPressed = function(channel, _control, value) {
    if (channel >= 0 && channel < PioneerDDJGRV6.NUM_DECKS) {
        PioneerDDJGRV6.shiftButtonDown[channel] = (value === 0x7F);
    }
};

PioneerDDJGRV6.vuMeterUpdate = function(value, group) {
    const idx = PioneerDDJGRV6.deckIndexFromGroup(group);
    const level = Math.max(0, Math.min(127, Math.round(value * 127)));
    midi.sendShortMsg(0xB0 + idx, 0x02, level);
};

PioneerDDJGRV6.playIndicatorUpdate = function(value, group) {
    const idx = PioneerDDJGRV6.deckIndexFromGroup(group);
    midi.sendShortMsg(0x90 + idx, 0x0B, value > 0.5 ? 0x7F : 0x00);
};

PioneerDDJGRV6.cueIndicatorUpdate = function(value, group) {
    const idx = PioneerDDJGRV6.deckIndexFromGroup(group);
    midi.sendShortMsg(0x90 + idx, 0x0C, value > 0.5 ? 0x7F : 0x00);
};

PioneerDDJGRV6.loopToggle = function(value, group) {
    const idx = PioneerDDJGRV6.deckIndexFromGroup(group);
    const on = value > 0.5 ? 0x7F : 0x00;
    midi.sendShortMsg(0x90 + idx, 0x4D, on);
    midi.sendShortMsg(0x90 + idx, 0x50, on);
    if (!value) {
        PioneerDDJGRV6.loopAdjustIn[idx] = false;
        PioneerDDJGRV6.loopAdjustOut[idx] = false;
    }
};

PioneerDDJGRV6.toggleLoopAdjustIn = function(channel, _control, value, _status, group) {
    if (value === 0 || engine.getValue(group, "loop_enabled") === 0) {
        return;
    }
    PioneerDDJGRV6.loopAdjustIn[channel] = !PioneerDDJGRV6.loopAdjustIn[channel];
    PioneerDDJGRV6.loopAdjustOut[channel] = false;
};

PioneerDDJGRV6.toggleLoopAdjustOut = function(channel, _control, value, _status, group) {
    if (value === 0 || engine.getValue(group, "loop_enabled") === 0) {
        return;
    }
    PioneerDDJGRV6.loopAdjustOut[channel] = !PioneerDDJGRV6.loopAdjustOut[channel];
    PioneerDDJGRV6.loopAdjustIn[channel] = false;
};

PioneerDDJGRV6.beatSyncHandler = function(_channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    if (engine.getValue(group, "sync_enabled") > 0.5) {
        engine.setValue(group, "sync_enabled", 0);
    } else {
        engine.setValue(group, "beatsync", 1);
    }
};

PioneerDDJGRV6.beatSyncOff = function(_channel, _control, value, _status, group) {
    if (value > 0) {
        engine.setValue(group, "sync_enabled", 0);
    }
};

PioneerDDJGRV6.cycleTempoRange = function(_channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const curr = engine.getValue(group, "rateRange");
    let nextIdx = 0;
    for (let i = 0; i < PioneerDDJGRV6.tempoRanges.length; i++) {
        if (Math.abs(curr - PioneerDDJGRV6.tempoRanges[i]) < 0.005) {
            nextIdx = (i + 1) % PioneerDDJGRV6.tempoRanges.length;
            break;
        }
    }
    engine.setValue(group, "rateRange", PioneerDDJGRV6.tempoRanges[nextIdx]);
};

// ----------------------------------------------------------------------------
// Jog Wheels & Tempo Sliders (4 Decks)
// ----------------------------------------------------------------------------

PioneerDDJGRV6.jogTouch = function(channel, _control, value) {
    const deckNum = channel + 1;
    if (PioneerDDJGRV6.loopAdjustIn[channel] || PioneerDDJGRV6.loopAdjustOut[channel]) {
        return;
    }
    if (value !== 0 && PioneerDDJGRV6.vinylMode) {
        engine.scratchEnable(
            deckNum,
            PioneerDDJGRV6.scratchIntervals,
            33 + 1 / 3,
            PioneerDDJGRV6.alpha,
            PioneerDDJGRV6.beta
        );
    } else {
        engine.scratchDisable(deckNum);
    }
};

PioneerDDJGRV6.jogTurn = function(channel, _control, value, _status, group) {
    const deckNum = channel + 1;
    const delta = value - 64;

    if (engine.getValue(group, "loop_enabled") > 0) {
        if (PioneerDDJGRV6.loopAdjustIn[channel]) {
            const nextPos = delta * PioneerDDJGRV6.loopAdjustMultiply +
                engine.getValue(group, "loop_start_position");
            engine.setValue(group, "loop_start_position", nextPos);
            return;
        }
        if (PioneerDDJGRV6.loopAdjustOut[channel]) {
            const nextPos = delta * PioneerDDJGRV6.loopAdjustMultiply +
                engine.getValue(group, "loop_end_position");
            engine.setValue(group, "loop_end_position", nextPos);
            return;
        }
    }

    if (engine.isScratching(deckNum)) {
        engine.scratchTick(deckNum, delta);
    } else {
        engine.setValue(group, "jog", delta * PioneerDDJGRV6.bendScale);
    }
};

PioneerDDJGRV6.jogSearch = function(_channel, _control, value, _status, group) {
    engine.setValue(group, "jog", (value - 64) * PioneerDDJGRV6.fastSeekScale);
};

PioneerDDJGRV6.tempoSliderMSB = function(_channel, _control, value, _status, group) {
    PioneerDDJGRV6.highResMSB[group].tempoSlider = value;
};

PioneerDDJGRV6.tempoSliderLSB = function(_channel, _control, value, _status, group) {
    const msb = PioneerDDJGRV6.highResMSB[group].tempoSlider || 0;
    const fullValue = (msb << 7) + value;
    engine.setValue(group, "rate", 1 - (fullValue / 0x2000));
};

// ----------------------------------------------------------------------------
// Performance Pads (Beat Jump / Beat Loop)
// ----------------------------------------------------------------------------

PioneerDDJGRV6.beatjumpPadPressed = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const size = PioneerDDJGRV6.beatjumpSizeForPad[control];
    if (size !== undefined) {
        engine.setValue(group, "beatjump_size", Math.abs(size));
        engine.setValue(group, "beatjump", size);
    }
};

PioneerDDJGRV6.beatloopPadPressed = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const size = PioneerDDJGRV6.beatloopSizeForPad[control];
    if (size !== undefined) {
        engine.setValue(group, `beatloop_${size}_toggle`, 1);
    }
};

// ----------------------------------------------------------------------------
// Stems Performance Pads (4 Decks, notes 0x40..0x47)
//   Pads 1-4 (0x40..0x43): Mute (Shift: Smart Solo <-> Un-Solo)
//   Pads 5-8 (0x44..0x47): QuickEffect Enable (Shift: Next Chain Preset)
// ----------------------------------------------------------------------------

PioneerDDJGRV6.stemMutePadPressed = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const stemNum = control - PioneerDDJGRV6.stemMutePadsFirstControl + 1;
    if (stemNum < 1 || stemNum > stemCount) {
        return;
    }
    const prefix = group.substring(1, group.length - 1);
    const stemGroup = `[${prefix}_Stem${stemNum}]`;
    const isMuted = engine.getValue(stemGroup, "mute") > 0.5;
    engine.setValue(stemGroup, "mute", isMuted ? 0 : 1);
    PioneerDDJGRV6.updateStemPadLights(group);
};

PioneerDDJGRV6.stemMutePadShiftPressed = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const targetStem = control - PioneerDDJGRV6.stemMutePadsFirstControl + 1;
    if (targetStem < 1 || targetStem > stemCount) {
        return;
    }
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
        engine.setValue(stemGroup, "mute", alreadySoloed ? 0 : (stemIdx === targetStem ? 0 : 1));
    }
    PioneerDDJGRV6.updateStemPadLights(group);
};

PioneerDDJGRV6.stemFxPadPressed = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const stemNum = control - PioneerDDJGRV6.stemFxPadsFirstControl + 1;
    if (stemNum < 1 || stemNum > stemCount) {
        return;
    }
    const prefix = group.substring(1, group.length - 1);
    const fxGroup = `[QuickEffectRack1_[${prefix}_Stem${stemNum}]]`;
    const enabled = engine.getValue(fxGroup, "enabled") > 0.5;
    engine.setValue(fxGroup, "enabled", enabled ? 0 : 1);
    PioneerDDJGRV6.updateStemPadLights(group);
};

PioneerDDJGRV6.stemFxPadShiftPressed = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const stemCount = Math.min(Math.round(engine.getValue(group, "stem_count")), 4);
    const stemNum = control - PioneerDDJGRV6.stemFxPadsFirstControl + 1;
    if (stemNum < 1 || stemNum > stemCount) {
        return;
    }
    const prefix = group.substring(1, group.length - 1);
    const fxGroup = `[QuickEffectRack1_[${prefix}_Stem${stemNum}]]`;
    engine.setValue(fxGroup, "next_chain_preset", 1);
};

PioneerDDJGRV6.stemMuteChanged = function(value, group) {
    const m = group.match(/\[Channel(\d+)_Stem(\d+)\]/);
    if (!m) {
        return;
    }
    const deck = Number(m[1]);
    const stem = Number(m[2]);
    const deckGroup = `[Channel${deck}]`;
    const statuses = PioneerDDJGRV6.stemsPadsModesStatus[deckGroup];
    if (!statuses || stem > 4) {
        return;
    }
    const stemCount = Math.min(Math.round(engine.getValue(deckGroup, "stem_count")), 4);
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(deckGroup);
    const aiActive = engine.getValue(grooveGroup, "ai_stem_active") > 0.5;
    const aiChunkReady = engine.getValue(grooveGroup, "ai_stem_chunk_ready") > 0.5;
    const diskCached = Math.round(engine.getValue(grooveGroup, "ai_stem_disk_cached"));
    const waitingAi = aiActive && !aiChunkReady && diskCached !== 2;
    const tick = PioneerDDJGRV6.grooveBlinkTick;
    const aiWaitBlinkOn = (tick % 8) === 0 || (tick % 8) === 2;

    let code = 0x00;
    if (stem <= stemCount && value <= 0.5) {
        code = waitingAi ? (aiWaitBlinkOn ? 0x7F : 0x00) : 0x7F;
    }
    midi.sendShortMsg(statuses[0], PioneerDDJGRV6.stemMutePadsFirstControl + stem - 1, code);
    midi.sendShortMsg(statuses[1], PioneerDDJGRV6.stemMutePadsFirstControl + stem - 1, code);
};

PioneerDDJGRV6.stemFxChanged = function(value, group) {
    const m = group.match(/\[QuickEffectRack1_\[Channel(\d+)_Stem(\d+)\]\]/);
    if (!m) {
        return;
    }
    const deck = Number(m[1]);
    const stem = Number(m[2]);
    const deckGroup = `[Channel${deck}]`;
    const statuses = PioneerDDJGRV6.stemsPadsModesStatus[deckGroup];
    if (!statuses || stem > 4) {
        return;
    }
    const stemCount = Math.min(Math.round(engine.getValue(deckGroup, "stem_count")), 4);
    const code = (stem <= stemCount && value > 0.5) ? 0x7F : 0x00;
    midi.sendShortMsg(statuses[0], PioneerDDJGRV6.stemFxPadsFirstControl + stem - 1, code);
    midi.sendShortMsg(statuses[1], PioneerDDJGRV6.stemFxPadsFirstControl + stem - 1, code);
};

PioneerDDJGRV6.updateStemPadLights = function(deckGroup) {
    const prefix = deckGroup.substring(1, deckGroup.length - 1);
    for (let stem = 1; stem <= 4; stem++) {
        PioneerDDJGRV6.stemMuteChanged(
            engine.getValue(`[${prefix}_Stem${stem}]`, "mute"),
            `[${prefix}_Stem${stem}]`
        );
        PioneerDDJGRV6.stemFxChanged(
            engine.getValue(`[QuickEffectRack1_[${prefix}_Stem${stem}]]`, "enabled"),
            `[QuickEffectRack1_[${prefix}_Stem${stem}]]`
        );
    }
};

// ----------------------------------------------------------------------------
// Browser & Beat FX
// ----------------------------------------------------------------------------

PioneerDDJGRV6.waveformZoom = function(_channel, _control, value, _status, group) {
    if (value === 0x7F) {
        script.triggerControl(group, "waveform_zoom_up", 100);
    } else {
        script.triggerControl(group, "waveform_zoom_down", 100);
    }
};

PioneerDDJGRV6.ejectDeck = function(_channel, _control, value, _status, group) {
    if (value > 0) {
        engine.setValue(group, "eject", 1);
    }
};

PioneerDDJGRV6.beatFxOnOff = function(_channel, _control, value) {
    if (value === 0) {
        return;
    }
    const cur = engine.getValue("[EffectRack1_EffectUnit1_Effect1]", "enabled") > 0.5;
    engine.setValue("[EffectRack1_EffectUnit1_Effect1]", "enabled", cur ? 0 : 1);
};

PioneerDDJGRV6.updateBeatFxLight = function() {
    const active = engine.getValue("[EffectRack1_EffectUnit1_Effect1]", "enabled") > 0.5;
    midi.sendShortMsg(0x94, 0x47, active ? 0x7F : 0x00);
};

PioneerDDJGRV6.fxSelectAbsolute = function(_channel, control, value) {
    if (value === 0) {
        return;
    }
    const step = control - 0x20;
    if (step >= 0) {
        engine.setValue("[EffectRack1_EffectUnit1_Effect1]", "next_effect", 1);
    }
};

PioneerDDJGRV6.fxChannelAbsolute = function(_channel, control, value) {
    if (value === 0) {
        return;
    }
    const idx = control - 0x10;
    for (let d = 1; d <= PioneerDDJGRV6.NUM_DECKS; d++) {
        engine.setValue("[EffectRack1_EffectUnit1]", `group_[Channel${d}]_enable`, idx === (d - 1) ? 1 : 0);
    }
};

PioneerDDJGRV6.levelDepthDirect = function(_channel, _control, value) {
    engine.setParameter("[EffectRack1_EffectUnit1]", "mix", value / 0x3FFF);
};

PioneerDDJGRV6.fxArrow = function(_channel, control, value) {
    if (value === 0) {
        return;
    }
    const key = (control === 0x4A) ? "beatjump_backward" : "beatjump_forward";
    engine.setValue("[Channel1]", key, 1);
};

// ----------------------------------------------------------------------------
// DRUM SWAP SECTION (Pure XML/JS over [Channel1..4_groove] + [GrooveBank])
// ----------------------------------------------------------------------------

PioneerDDJGRV6.grooveSelectOrToggleSlot = function(group, slotIndex) {
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    const clamped = Math.max(0, Math.min(7, slotIndex));
    const currentSlot = Math.round(engine.getValue(grooveGroup, "drum_swap_slot"));
    const enabled = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;

    if (enabled && currentSlot === clamped) {
        engine.setValue(grooveGroup, "drum_swap_enabled", 0);
    } else {
        engine.setValue(grooveGroup, "drum_swap_slot", clamped);
        engine.setValue(grooveGroup, "drum_capture_target_slot", clamped);
        engine.setValue(grooveGroup, "drum_swap_enabled", 1);
    }
};

PioneerDDJGRV6.grooveDrumSwapToggle = function(channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    if (PioneerDDJGRV6.isShiftDown(channel)) {
        const aiOn = engine.getValue(grooveGroup, "ai_stem_enabled") > 0.5;
        engine.setValue(grooveGroup, "ai_stem_enabled", aiOn ? 0 : 1);
    } else {
        const swapOn = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;
        engine.setValue(grooveGroup, "drum_swap_enabled", swapOn ? 0 : 1);
    }
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.grooveStepSlotOrRate = function(channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    const delta = (control === PioneerDDJGRV6.GROOVE_MIDI.drumSwapNext) ? 1 : -1;

    if (PioneerDDJGRV6.isShiftDown(channel)) {
        // Shift + Prev/Next cycles rate multiplier: 0.5x <-> 1.0x <-> 2.0x
        const rates = [0.5, 1.0, 2.0];
        const cur = engine.getValue(grooveGroup, "drum_swap_rate_mult");
        let idx = 1;
        if (cur < 0.75) {
            idx = 0;
        } else if (cur > 1.5) {
            idx = 2;
        }
        const nextIdx = Math.max(0, Math.min(2, idx + delta));
        engine.setValue(grooveGroup, "drum_swap_rate_mult", rates[nextIdx]);
    } else {
        const curSlot = Math.round(engine.getValue(grooveGroup, "drum_swap_slot"));
        const nextSlot = (curSlot + delta + 8) % 8;
        engine.setValue(grooveGroup, "drum_swap_slot", nextSlot);
        engine.setValue(grooveGroup, "drum_capture_target_slot", nextSlot);
    }
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.grooveSlotPadPressed = function(channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const offset = control - PioneerDDJGRV6.GROOVE_MIDI.slotPadBase;
    if (offset < 0 || offset > 3) {
        return;
    }
    const slotIndex = PioneerDDJGRV6.isShiftDown(channel) ? (offset + 4) : offset;
    PioneerDDJGRV6.grooveSelectOrToggleSlot(group, slotIndex);
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.grooveDrumCapture = function(channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    if (PioneerDDJGRV6.isShiftDown(channel)) {
        const bars = Math.round(engine.getValue(grooveGroup, "drum_capture_bars"));
        const nextBars = bars < 2 ? 2 : (bars < 4 ? 4 : 1);
        engine.setValue(grooveGroup, "drum_capture_bars", nextBars);
    } else {
        const curSlot = Math.round(engine.getValue(grooveGroup, "drum_swap_slot"));
        engine.setValue(grooveGroup, "drum_capture_target_slot", curSlot);
        engine.setValue(grooveGroup, "drum_capture_trigger", 1);
    }
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.grooveDrumRoll = function(channel, control, value, _status, group) {
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    const held = PioneerDDJGRV6.grooveMomentaryHeld[group];
    const pressed = value === 0x7F;
    const size = (control === PioneerDDJGRV6.GROOVE_MIDI.drumRollEighth) ? 0.125 : 0.25;

    if (PioneerDDJGRV6.isShiftDown(channel)) {
        if (pressed) {
            if (held) {
                held.roll = false;
            }
            engine.setValue(grooveGroup, "drum_roll_size", size);
            const active = engine.getValue(grooveGroup, "drum_roll_enabled") > 0.5;
            engine.setValue(grooveGroup, "drum_roll_enabled", active ? 0 : 1);
        } else if (held && held.roll) {
            held.roll = false;
            engine.setValue(grooveGroup, "drum_roll_enabled", 0);
        }
        PioneerDDJGRV6.updateGrooveLights(group);
        return;
    }

    if (pressed) {
        if (held) {
            held.roll = true;
        }
        engine.setValue(grooveGroup, "drum_roll_size", size);
        engine.setValue(grooveGroup, "drum_roll_enabled", 1);
    } else if (!held || held.roll) {
        if (held) {
            held.roll = false;
        }
        engine.setValue(grooveGroup, "drum_roll_enabled", 0);
    }
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.grooveDrumTrans = function(channel, control, value, _status, group) {
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    const held = PioneerDDJGRV6.grooveMomentaryHeld[group];
    const pressed = value === 0x7F;
    const size = (control === PioneerDDJGRV6.GROOVE_MIDI.drumTransEighth) ? 0.125 : 0.25;

    if (PioneerDDJGRV6.isShiftDown(channel)) {
        if (pressed) {
            if (held) {
                held.trans = false;
            }
            engine.setValue(grooveGroup, "drum_trans_size", size);
            const active = engine.getValue(grooveGroup, "drum_trans_enabled") > 0.5;
            engine.setValue(grooveGroup, "drum_trans_enabled", active ? 0 : 1);
        } else if (held && held.trans) {
            held.trans = false;
            engine.setValue(grooveGroup, "drum_trans_enabled", 0);
        }
        PioneerDDJGRV6.updateGrooveLights(group);
        return;
    }

    if (pressed) {
        if (held) {
            held.trans = true;
        }
        engine.setValue(grooveGroup, "drum_trans_size", size);
        engine.setValue(grooveGroup, "drum_trans_enabled", 1);
    } else if (!held || held.trans) {
        if (held) {
            held.trans = false;
        }
        engine.setValue(grooveGroup, "drum_trans_enabled", 0);
    }
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.grooveDrumRelease = function(channel, _control, value, _status, group) {
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    const held = PioneerDDJGRV6.grooveMomentaryHeld[group];
    const pressed = value === 0x7F;

    if (PioneerDDJGRV6.isShiftDown(channel)) {
        if (pressed) {
            const mode = Math.round(engine.getValue(grooveGroup, "drum_release_mode"));
            engine.setValue(grooveGroup, "drum_release_mode", (mode + 1) % 3);
        } else if (held && held.release) {
            held.release = false;
            engine.setValue(grooveGroup, "drum_release_enabled", 0);
        }
        PioneerDDJGRV6.updateGrooveLights(group);
        return;
    }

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
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.grooveAiModeOrStorage = function(channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    if (PioneerDDJGRV6.isShiftDown(channel)) {
        const isDisk = engine.getValue("[DrumSwap]", "ai_stem_storage") > 0.5;
        engine.setValue("[DrumSwap]", "ai_stem_storage", isDisk ? 0 : 1);
    } else {
        const is4s = engine.getValue("[DrumSwap]", "ai_stem_mode") > 0.5;
        engine.setValue("[DrumSwap]", "ai_stem_mode", is4s ? 0 : 1);
    }
    PioneerDDJGRV6.aiGlobalStateChanged();
};

PioneerDDJGRV6.grooveAiSaveOrClear = function(channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(group);
    if (PioneerDDJGRV6.isShiftDown(channel)) {
        engine.setValue("[DrumSwap]", "ai_cache_clear", 1);
    } else {
        engine.setValue(grooveGroup, "ai_stem_save_permanent", 1);
    }
    PioneerDDJGRV6.updateGrooveLights(group);
};

PioneerDDJGRV6.aiGlobalStateChanged = function() {
    for (let d = 1; d <= PioneerDDJGRV6.NUM_DECKS; d++) {
        PioneerDDJGRV6.updateGrooveLights(`[Channel${d}]`);
    }
};

PioneerDDJGRV6.grooveBankStateChanged = function() {
    for (let d = 1; d <= PioneerDDJGRV6.NUM_DECKS; d++) {
        PioneerDDJGRV6.updateGrooveLights(`[Channel${d}]`);
    }
};

PioneerDDJGRV6.grooveDeckStateChanged = function(_value, group) {
    PioneerDDJGRV6.updateGrooveLights(group);
    PioneerDDJGRV6.updateStemPadLights(group);
};

PioneerDDJGRV6.grooveStateChanged = function(_value, group) {
    const m = group.match(/\[Channel(\d+)_groove\]/);
    if (!m) {
        return;
    }
    const deckGroup = `[Channel${m[1]}]`;
    PioneerDDJGRV6.updateGrooveLights(deckGroup);
    PioneerDDJGRV6.updateStemPadLights(deckGroup);
};

PioneerDDJGRV6.updateGrooveLights = function(deckGroup) {
    const idx = PioneerDDJGRV6.deckIndexFromGroup(deckGroup);
    if (idx < 0 || idx >= PioneerDDJGRV6.NUM_DECKS) {
        return;
    }
    const status = 0x90 + idx;
    const gm = PioneerDDJGRV6.GROOVE_MIDI;
    const grooveGroup = PioneerDDJGRV6.grooveGroupForDeck(deckGroup);

    const enabled = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;
    const armed = engine.getValue(grooveGroup, "drum_swap_armed") > 0.5;
    const slotLoaded = engine.getValue(grooveGroup, "drum_swap_slot_loaded") > 0.5;
    const activeSlot = Math.round(engine.getValue(grooveGroup, "drum_swap_slot"));
    const captureActive = engine.getValue(grooveGroup, "drum_capture_active") > 0.5;
    const rollEnabled = engine.getValue(grooveGroup, "drum_roll_enabled") > 0.5;
    const rollSize = engine.getValue(grooveGroup, "drum_roll_size");
    const transEnabled = engine.getValue(grooveGroup, "drum_trans_enabled") > 0.5;
    const transSize = engine.getValue(grooveGroup, "drum_trans_size");
    const releaseEnabled = engine.getValue(grooveGroup, "drum_release_enabled") > 0.5;

    const aiActive = engine.getValue(grooveGroup, "ai_stem_active") > 0.5;
    const diskCached = Math.round(engine.getValue(grooveGroup, "ai_stem_disk_cached"));
    const directStem = engine.getValue(deckGroup, "stem_count") > 0.5 && !aiActive;
    const aiChunkReady = engine.getValue(grooveGroup, "ai_stem_chunk_ready") > 0.5;
    const waitingAi = armed && !directStem && !aiChunkReady;
    const modeDisplay = Math.round(engine.getValue("[DrumSwap]", "ai_stem_mode_display"));
    const storageDisplay = Math.round(engine.getValue("[DrumSwap]", "ai_stem_storage_display"));

    const tick = PioneerDDJGRV6.grooveBlinkTick;
    const fastBlinkOn = (tick % 2) === 0;
    const slowBlinkOn = ((tick >> 1) % 2) === 0;
    const aiWaitBlinkOn = (tick % 8) === 0 || (tick % 8) === 2;
    const heartbeatOn = (tick % 8) === 0;

    let swapLed = 0x00;
    if (enabled || armed) {
        if (!armed) {
            swapLed = 0x7F;
        } else if (!slotLoaded) {
            swapLed = heartbeatOn ? 0x7F : 0x00;
        } else if (waitingAi) {
            swapLed = aiWaitBlinkOn ? 0x7F : 0x00;
        } else {
            swapLed = slowBlinkOn ? 0x7F : 0x00;
        }
    }

    const modeLed = (modeDisplay === 2 || storageDisplay === 2)
        ? (slowBlinkOn ? 0x7F : 0x00)
        : (modeDisplay === 1 ? 0x7F : 0x00);
    const saveLed = (diskCached === 2) ? 0x7F : (diskCached === 1 ? (fastBlinkOn ? 0x7F : 0x00) : 0x00);

    midi.sendShortMsg(status, gm.drumSwapToggle, swapLed);
    midi.sendShortMsg(status, gm.drumCapture, captureActive ? (fastBlinkOn ? 0x7F : 0x00) : 0x00);

    midi.sendShortMsg(status, gm.drumRollQuarter, (rollEnabled && rollSize >= 0.2) ? 0x7F : 0x00);
    midi.sendShortMsg(status, gm.drumRollEighth, (rollEnabled && rollSize < 0.2) ? 0x7F : 0x00);
    midi.sendShortMsg(status, gm.drumTransQuarter, (transEnabled && transSize >= 0.2) ? 0x7F : 0x00);
    midi.sendShortMsg(status, gm.drumTransEighth, (transEnabled && transSize < 0.2) ? 0x7F : 0x00);
    midi.sendShortMsg(status, gm.drumReleaseFx, releaseEnabled ? 0x7F : 0x00);
    midi.sendShortMsg(status, gm.aiStemModeOrStorage, modeLed);
    midi.sendShortMsg(status, gm.aiStemSavePermanent, saveLed);

    for (let s = 0; s < 4; s++) {
        const slotState = Math.round(engine.getValue("[GrooveBank]", `slot_${s}_state`));
        let led = 0x00;
        if ((enabled || armed) && (activeSlot === s || activeSlot === s + 4)) {
            led = swapLed;
        } else if (!enabled && !armed && slotState === 2) {
            led = heartbeatOn ? 0x7F : 0x00;
        }
        midi.sendShortMsg(status, gm.slotPadBase + s, led);
    }
};
