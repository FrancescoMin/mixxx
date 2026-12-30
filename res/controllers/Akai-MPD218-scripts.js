// Akai MPD218 MIDI mapping script for Mixxx (Drum Swap + 4-Stem Isolator + Samplers)
// Custom Akai MPD218 MIDI mapping preserving hardware MIDI notes/CCs.

// eslint-disable-next-line no-var
var AkaiMPD218 = {};

AkaiMPD218.drumSwapBank = {
    "[Channel1_groove]": 0,
    "[Channel2_groove]": 0,
};

AkaiMPD218.drumSwapNotes = {
    "[Channel1_groove]": {
        pads: [0x40, 0x41, 0x42, 0x43],
        bankA: 0x38,
        bankB: 0x39,
    },
    "[Channel2_groove]": {
        pads: [0x3C, 0x3D, 0x3E, 0x3F],
        bankA: 0x34,
        bankB: 0x35,
    },
};

AkaiMPD218.samplerNotes = {
    "[Sampler1]": 0x30,
    "[Sampler2]": 0x31,
    "[Sampler3]": 0x32,
    "[Sampler4]": 0x33,
    "[Sampler5]": 0x2C,
};

AkaiMPD218.LED_ON = 0x7F;
AkaiMPD218.LED_DIM = 0x40;
AkaiMPD218.LED_OFF = 0x00;

AkaiMPD218.init = function() {
    for (const grooveGroup of Object.keys(AkaiMPD218.drumSwapNotes)) {
        engine.makeConnection(grooveGroup, "drum_swap_enabled", AkaiMPD218.onDrumSwapStateChanged);
        engine.makeConnection(grooveGroup, "drum_swap_slot", AkaiMPD218.onDrumSwapStateChanged);
        AkaiMPD218.updateDrumSwapLeds(grooveGroup);
    }

    for (const samplerGroup of Object.keys(AkaiMPD218.samplerNotes)) {
        engine.makeConnection(samplerGroup, "play", AkaiMPD218.onSamplerPlayChanged);
        AkaiMPD218.updateSamplerLed(samplerGroup);
    }
};

AkaiMPD218.shutdown = function() {
    for (const grooveGroup of Object.keys(AkaiMPD218.drumSwapNotes)) {
        const map = AkaiMPD218.drumSwapNotes[grooveGroup];
        for (const note of map.pads) {
            midi.sendShortMsg(0x99, note, AkaiMPD218.LED_OFF);
        }
        midi.sendShortMsg(0x99, map.bankA, AkaiMPD218.LED_OFF);
        midi.sendShortMsg(0x99, map.bankB, AkaiMPD218.LED_OFF);
    }

    for (const samplerGroup of Object.keys(AkaiMPD218.samplerNotes)) {
        midi.sendShortMsg(0x99, AkaiMPD218.samplerNotes[samplerGroup], AkaiMPD218.LED_OFF);
    }
};

AkaiMPD218.onDrumSwapStateChanged = function(_value, group) {
    AkaiMPD218.updateDrumSwapLeds(group);
};

AkaiMPD218.updateDrumSwapLeds = function(grooveGroup) {
    const map = AkaiMPD218.drumSwapNotes[grooveGroup];
    if (!map) {
        return;
    }

    const bank = AkaiMPD218.drumSwapBank[grooveGroup] || 0;
    const enabled = engine.getValue(grooveGroup, "drum_swap_enabled") > 0.5;
    const activeSlot = Math.round(engine.getValue(grooveGroup, "drum_swap_slot"));

    midi.sendShortMsg(0x99, map.bankA, bank === 0 ? AkaiMPD218.LED_ON : AkaiMPD218.LED_OFF);
    midi.sendShortMsg(0x99, map.bankB, bank === 1 ? AkaiMPD218.LED_ON : AkaiMPD218.LED_OFF);

    for (let i = 0; i < 4; i++) {
        const slotIndex = bank * 4 + i;
        const isActive = enabled && activeSlot === slotIndex;
        midi.sendShortMsg(0x99, map.pads[i], isActive ? AkaiMPD218.LED_ON : AkaiMPD218.LED_OFF);
    }
};

AkaiMPD218.onSamplerPlayChanged = function(_value, group) {
    AkaiMPD218.updateSamplerLed(group);
};

AkaiMPD218.updateSamplerLed = function(samplerGroup) {
    const note = AkaiMPD218.samplerNotes[samplerGroup];
    if (note === undefined) {
        return;
    }
    const isPlaying = engine.getValue(samplerGroup, "play") > 0.5;
    midi.sendShortMsg(0x99, note, isPlaying ? AkaiMPD218.LED_ON : AkaiMPD218.LED_OFF);
};

// Select Drum Swap Bank A (slots 0..3) or Bank B (slots 4..7) for a deck.
AkaiMPD218.drumSwapBankA = function(_channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    AkaiMPD218.drumSwapBank[group] = 0;
    AkaiMPD218.updateDrumSwapLeds(group);
};

AkaiMPD218.drumSwapBankB = function(_channel, _control, value, _status, group) {
    if (value === 0) {
        return;
    }
    AkaiMPD218.drumSwapBank[group] = 1;
    AkaiMPD218.updateDrumSwapLeds(group);
};

// Trigger/toggle one of the 4 Drum Swap pads in the currently active bank.
AkaiMPD218.drumSwapPad = function(_channel, control, value, _status, group) {
    if (value === 0) {
        return;
    }
    const map = AkaiMPD218.drumSwapNotes[group];
    if (!map) {
        return;
    }
    const padIndex = map.pads.indexOf(control);
    if (padIndex < 0) {
        return;
    }

    const bank = AkaiMPD218.drumSwapBank[group] || 0;
    const targetSlot = bank * 4 + padIndex;
    const isEnabled = engine.getValue(group, "drum_swap_enabled") > 0.5;
    const currentSlot = Math.round(engine.getValue(group, "drum_swap_slot"));

    if (isEnabled && currentSlot === targetSlot) {
        engine.setValue(group, "drum_swap_enabled", 0);
    } else {
        engine.setValue(group, "drum_swap_slot", targetSlot);
        engine.setValue(group, "drum_swap_enabled", 1);
    }
    AkaiMPD218.updateDrumSwapLeds(group);
};

// Drum Swap Gain (0..127 -> 0.0..2.0, matching ControlPotmeter range).
AkaiMPD218.drumSwapGain = function(_channel, _control, value, _status, group) {
    const gain = (value / 127.0) * 2.0;
    engine.setValue(group, "drum_swap_gain", gain);
};

// Combined Inst stem isolator: moves Bass (Stem2) and Other/Melodic (Stem3) together.
AkaiMPD218.stemInstVolume = function(_channel, _control, value, _status, group) {
    const norm = value / 127.0;
    // group is e.g. "[Channel1]" -> "[Channel1_Stem2]" & "[Channel1_Stem3]"
    const base = group.slice(1, -1);
    engine.setParameter(`[${base}_Stem2]`, "volume", norm);
    engine.setParameter(`[${base}_Stem3]`, "volume", norm);
};

// Global Sampler Gain knob: applies to Sampler 1..8 volume together.
AkaiMPD218.samplerGain = function(_channel, _control, value, _status, _group) {
    const norm = value / 127.0;
    for (let i = 1; i <= 8; i++) {
        engine.setParameter(`[Sampler${i}]`, "volume", norm);
    }
};
