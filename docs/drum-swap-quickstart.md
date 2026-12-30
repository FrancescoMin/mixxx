# Drum Swap & AI Stems — Controller Quickstart & Hardware Tuning

> **Language / Lingua:** **English** · [Italiano](drum-swap-quickstart.it.md)

Compact reference for hardware controls (**Pioneer DDJ-FLX4** and **AlphaTheta / Pioneer DDJ-GRV6**), the **AI Stems (`2S` / `4S` / `.stem.mp4`)** workflow, and recommended Windows hardware profiles.

---

## 1. Pioneer DDJ-FLX4 (3 Dedicated Pad Modes)

### A. `PAD FX1` — Drum Swap (Swap, Capture & Drum FX)

| Pad | Normal Action | With `SHIFT` | LED Feedback |
| :--- | :--- | :--- | :--- |
| **Pad 1–4** | Select & toggle **Slot 1–4** (`Drum Swap`) | Select & toggle **Slot 5–8** (`Drum Swap`) | **Solid**: Swap active · **Slow blink**: Armed (downbeat) · **Double flash**: Waiting for AI chunk · **Pulse**: Captured loop idle |
| **Pad 5** | **Drum Capture** (captures Drums into the target slot) | Cycle capture length: `1B → 2B → 4B` | **Fast blink**: capture active |
| **Pad 6** | **Drum Roll** (momentary, hold) | **Drum Roll** (latch on/off) | **On**: Roll active |
| **Pad 7** | **Drum Trans** (momentary rhythmic gate) | **Drum Trans** (latch on/off) | **On**: Trans active |
| **Pad 8** | **Drum Release FX** (momentary) | Cycle Release mode: `Echo → Brake → Backspin` | **On**: Release FX active |

---

### B. `KEYBOARD` — 4-Stem Controls (`Drums / Bass / Other / Vocals`)

| Pad | Normal Action | With `SHIFT` | LED Feedback |
| :--- | :--- | :--- | :--- |
| **Pad 1** | Mute/Unmute **Stem 1 (Drums)** | **Smart Solo / Un-Solo** Stem 1 | **On**: Stem active · **Off**: Muted · **Double flash**: AI chunk preparing |
| **Pad 2** | Mute/Unmute **Stem 2 (Bass / Residual in 2S)** | **Smart Solo / Un-Solo** Stem 2 | *(same as above)* |
| **Pad 3** | Mute/Unmute **Stem 3 (Other)** *(4S / `.stem.mp4` only)* | **Smart Solo / Un-Solo** Stem 3 | Off in `2S` mode |
| **Pad 4** | Mute/Unmute **Stem 4 (Vocals)** *(4S / `.stem.mp4` only)* | **Smart Solo / Un-Solo** Stem 4 | Off in `2S` mode |
| **Pad 5–8** | Toggle **QuickEffect** on Stem 1–4 | Next **QuickEffect preset** on Stem 1–4 | **On**: QuickEffect active on stem |

> **Smart Solo**: pressing `SHIFT + Pad` on a stem isolates that stem; pressing `SHIFT + Pad` again on the same stem restores the full mix.

---

### C. `PAD FX2` — AI Stems & Cache Utility

| Pad | Normal Action | With `SHIFT` | LED Feedback |
| :--- | :--- | :--- | :--- |
| **Pad 1** | Toggle **AI Stems** on deck | *(same)* | **Solid**: Ready / `DISK` · **Slow blink**: Separating · **Off**: AI OFF |
| **Pad 2** | Global toggle **`2S ↔ 4S`** | *(same)* | **Off**: `2S` · **Solid**: `4S` · **Slow blink**: `4S*` fallback (4S model missing) |
| **Pad 3** | Global toggle **`RAM ↔ .STEM`** | *(same)* | **Off**: `RAM` · **Solid**: `.STEM` · **Slow blink**: `.STM*` fallback |
| **Pad 4** | **Save `.stem.mp4` on-demand** (even in `RAM` mode) | *(same)* | **Off**: RAM only · **Fast blink**: `SAV…` · **Solid**: `DISK` saved |
| **Pad 5** | **Clear unpinned RAM cache** (`CLR`) | *(same)* | **On**: RAM cache > 0 MB |
| **Pad 6** | **Unmute all stems** on deck | *(same)* | **On**: at least one stem is muted |
| **Pad 7** | **Swap Rate −** (`2× → 1× → ½×`) | **Reset Swap Rate `1×`** | **On**: `½×` active |
| **Pad 8** | **Swap Rate +** (`½× → 1× → 2×`) | **Reset Swap Rate `1×`** | **On**: `2×` active |

---

## 2. AlphaTheta / Pioneer DDJ-GRV6 (4 Decks + Drum Swap Controls)

### Dedicated Drum Control Section (`Channel 1–4`) — mapped to Drum Swap

| Control (MIDI Note) | Normal Action | With `SHIFT` | LED Feedback |
| :--- | :--- | :--- | :--- |
| **DRUM SWAP** (`0x70`) | Toggle **Drum Swap** | Toggle **AI Stems** on deck | Solid = active · Slow = armed downbeat · Double flash = waiting AI |
| **SWAP PREV / NEXT** (`0x71` / `0x72`) | Previous / next slot (`1..8`) | Rate `½× ↔ 1× ↔ 2×` | — |
| **CAPTURE** (`0x73`) | Start **Drum Capture** into active slot | Cycle length `1B → 2B → 4B` | Fast blink while capturing |
| **DRUM ROLL 1/4 · 1/8** (`0x74` / `0x75`) | Momentary roll (`1/4` or `1/8`) | Roll **latch** on/off | On when active |
| **DRUM TRANS 1/4 · 1/8** (`0x76` / `0x77`) | Momentary trans (`1/4` or `1/8`) | Trans **latch** on/off | On when active |
| **DRUM RELEASE FX** (`0x78`) | Momentary Release FX | Cycle `Echo → Brake → Backspin` | On when active |
| **AI MODE / STORAGE** (`0x79`) | Toggle **`2S ↔ 4S`** | Toggle **`RAM ↔ .STEM`** | Solid = `4S` · Slow = fallback `4S*`/`.STM*` |
| **SLOT PAD 1–4** (`0x7A–0x7D`) | Select/toggle **Slot 1–4** | Select/toggle **Slot 5–8** | Solid = active · Pulse = captured slot |
| **SAVE .STEM / CLR** (`0x7E`) | Save `.stem.mp4` on-demand | Clear unpinned RAM cache (`CLR`) | Fast = `SAV…` · Solid = `DISK` |

### `KEYBOARD` Performance Pads (4 Decks, Note `0x40–0x47`)
- **Pad 1–4**: Mute Stem 1–4 (`SHIFT` = Smart Solo / Un-Solo).
- **Pad 5–8**: QuickEffect Enable Stem 1–4 (`SHIFT` = Next preset).

---

## 3. `LateNight` UI Workflow & Library Batch Pre-Analysis

- **Preferences → Groove & AI Stems**: unified panel with hardware detection card, AI backend selector (`Auto / DirectML / CPU`), ONNX CPU threads, `2S`/`4S` model status and download management, RAM cache limit/clear, `.stem.mp4` output folder/codec/bitrate/quota, and `GrooveBank` 8-slot manager.
- **Right-click slots 1–8** in the `Groove` strip: sets the **target slot** for `CAP` (Left-click = select for `SWAP`). The badge next to the Gain knob displays the active slot **name and BPM** live.
- **Batch pre-analysis (Library)**: select 1 or more tracks → right-click → **AI Stems → Pre-generate AI Stems (`.stem.mp4`)**. The queue processes 1 track at a time at lower priority than loaded decks (avoiding RAM spikes), shows progress in the toolbar (`Q N` — click to cancel), and marks finished tracks with **`· .STEM`** in the `Filetype` column so they later shadow-load in **0 ms / 0 MB**.

---

## 4. Recommended Hardware Profiles (Windows)

| Hardware Configuration | Live AI Mode | Persistence | RAM Cache | Backend & CPU Threads | `Finish Unloaded` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **8 GB RAM + Intel Iris Xe / iGPU** | **`2S` Fast** for unprepared tracks | **`.STEM` (AAC 192 kbps)** + pre-gig batch analysis | **1024 MB** (or 512 MB with other apps open) | **`CPU`** (or `Auto` with persistent fallback) · **Auto (2–4 threads)** | **OFF** |
| **16 GB+ RAM + iGPU** | **`4S` Full** | **`.STEM` (AAC 192–256 kbps)** or **`RAM`** | **2048 MB** | **`CPU`** · **Auto (4–6 threads)** | **ON** (optional) |
| **16 GB+ RAM + Dedicated GPU (≥ 4 GB VRAM)** | **`4S` Full** | **`.STEM`** or **`RAM`** | **2048–4096 MB** | **`Auto (DirectML → CPU)`** | **ON** |

> **DirectML note on Intel Iris Xe**: if DirectML hits a WDDM TDR timeout (`0x887A0005`), Mixxx automatically persists the GPU+Driver fingerprint in `mixxx.cfg` and starts immediately on CPU in **0 ms** on subsequent launches (skipping the ~14 s wait). After a driver update, you can re-enable probing with **"Retry DirectML (Reset Fallback)"** in *Preferences → Groove & AI Stems*.
