# Drum Swap & AI Stems — Guida Rapida Controller & Tuning Hardware

> **Language / Lingua:** [English](drum-swap-quickstart.md) · **Italiano**

Guida compatta ai controlli hardware (**Pioneer DDJ-FLX4** e **AlphaTheta / Pioneer DDJ-GRV6**), al workflow **AI Stems (`2S` / `4S` / `.stem.mp4`)** e alla configurazione consigliata in base all'hardware Windows.

---

## 1. Pioneer DDJ-FLX4 (3 Modalità Pad Dedicate)

### A. `PAD FX1` — Drum Swap (Swap, Capture & Drum FX)

| Pad | Azione Normale | Azione con `SHIFT` | Feedback LED |
| :--- | :--- | :--- | :--- |
| **Pad 1–4** | Seleziona & attiva/disattiva **Slot 1–4** (`Drum Swap`) | Seleziona & attiva/disattiva **Slot 5–8** (`Drum Swap`) | **Fisso**: Swap attivo · **Lento**: Armato (downbeat) · **Doppio lampo**: Attesa chunk AI · **Impulso**: Loop catturato inattivo |
| **Pad 5** | **Drum Capture** (cattura i Drums nello slot target) | Cicla lunghezza cattura: `1B → 2B → 4B` | **Lampeggio rapido**: cattura attiva |
| **Pad 6** | **Drum Roll** (momentaneo, tieni premuto) | **Drum Roll** (latch on/off) | **Acceso**: Roll attivo |
| **Pad 7** | **Drum Trans** (gate ritmico momentaneo) | **Drum Trans** (latch on/off) | **Acceso**: Trans attivo |
| **Pad 8** | **Drum Release FX** (momentaneo) | Cicla modalità Release: `Echo → Brake → Backspin` | **Acceso**: Release FX attivo |

---

### B. `KEYBOARD` — Stems 4-Stem (`Drums / Bass / Other / Vocals`)

| Pad | Azione Normale | Azione con `SHIFT` | Feedback LED |
| :--- | :--- | :--- | :--- |
| **Pad 1** | Mute/Unmute **Stem 1 (Drums)** | **Smart Solo / Un-Solo** Stem 1 | **Acceso**: Stem attivo · **Spento**: Muto · **Doppio lampo**: Chunk AI in preparazione |
| **Pad 2** | Mute/Unmute **Stem 2 (Bass / Residual in 2S)** | **Smart Solo / Un-Solo** Stem 2 | *(come sopra)* |
| **Pad 3** | Mute/Unmute **Stem 3 (Other)** *(solo 4S / `.stem.mp4`)* | **Smart Solo / Un-Solo** Stem 3 | Spento in modalità `2S` |
| **Pad 4** | Mute/Unmute **Stem 4 (Vocals)** *(solo 4S / `.stem.mp4`)* | **Smart Solo / Un-Solo** Stem 4 | Spento in modalità `2S` |
| **Pad 5–8** | Attiva/disattiva **QuickEffect** su Stem 1–4 | **Preset QuickEffect successivo** su Stem 1–4 | **Acceso**: QuickEffect attivo sullo stem |

> **Smart Solo**: premendo `SHIFT + Pad` su uno stem si isolano solo le sue frequenze; premendo di nuovo `SHIFT + Pad` sullo stesso stem si ripristina l'intero mix!

---

### C. `PAD FX2` — AI Stems & Cache Utility

| Pad | Azione Normale | Azione con `SHIFT` | Feedback LED |
| :--- | :--- | :--- | :--- |
| **Pad 1** | Attiva/disattiva **AI Stems** sul deck | *(uguale)* | **Fisso**: Pronto/`DISK` · **Lento**: Separazione in corso · **Spento**: AI OFF |
| **Pad 2** | Toggle globale **`2S ↔ 4S`** | *(uguale)* | **Spento**: `2S` · **Fisso**: `4S` · **Lento**: `4S*` fallback (modello 4S mancante) |
| **Pad 3** | Toggle globale **`RAM ↔ .STEM`** | *(uguale)* | **Spento**: `RAM` · **Fisso**: `.STEM` · **Lento**: `.STM*` fallback |
| **Pad 4** | **Salva `.stem.mp4` on-demand** (anche in modo `RAM`) | *(uguale)* | **Spento**: solo RAM · **Rapido**: `SAV…` · **Fisso**: `DISK` salvato |
| **Pad 5** | **Svuota cache RAM** unpinned (`CLR`) | *(uguale)* | **Acceso**: cache RAM > 0 MB |
| **Pad 6** | **Unmute tutti gli stem** del deck | *(uguale)* | **Acceso**: almeno uno stem è in mute |
| **Pad 7** | **Swap Rate −** (`2× → 1× → ½×`) | **Reset Swap Rate `1×`** | **Acceso**: attivo `½×` |
| **Pad 8** | **Swap Rate +** (`½× → 1× → 2×`) | **Reset Swap Rate `1×`** | **Acceso**: attivo `2×` |

---

## 2. AlphaTheta / Pioneer DDJ-GRV6 (4 Deck + Sezione Drum Swap)

### Sezione Controllo Drum (`Channel 1–4`) — mappata su Drum Swap

| Controllo (Note MIDI) | Azione Normale | Azione con `SHIFT` | Feedback LED |
| :--- | :--- | :--- | :--- |
| **DRUM SWAP** (`0x70`) | Attiva/disattiva **Drum Swap** | Attiva/disattiva **AI Stems** sul deck | Fisso = attivo · Lento = armato downbeat · Doppio lampo = attesa AI |
| **SWAP PREV / NEXT** (`0x71` / `0x72`) | Slot precedente / successivo (`1..8`) | Rate `½× ↔ 1× ↔ 2×` | — |
| **CAPTURE** (`0x73`) | Avvia **Drum Capture** nello slot attivo | Cicla durata `1B → 2B → 4B` | Lampeggio rapido durante cattura |
| **DRUM ROLL 1/4 · 1/8** (`0x74` / `0x75`) | Roll momentaneo (`1/4` o `1/8`) | Roll **latch** on/off | Acceso quando attivo |
| **DRUM TRANS 1/4 · 1/8** (`0x76` / `0x77`) | Trans momentaneo (`1/4` o `1/8`) | Trans **latch** on/off | Acceso quando attivo |
| **DRUM RELEASE FX** (`0x78`) | Release FX momentaneo | Cicla `Echo → Brake → Backspin` | Acceso quando attivo |
| **AI MODE / STORAGE** (`0x79`) | Toggle **`2S ↔ 4S`** | Toggle **`RAM ↔ .STEM`** | Fisso = `4S` · Lento = fallback `4S*`/`.STM*` |
| **SLOT PAD 1–4** (`0x7A–0x7D`) | Seleziona/toggle **Slot 1–4** | Seleziona/toggle **Slot 5–8** | Fisso = attivo · Impulso = slot catturato |
| **SAVE .STEM / CLR** (`0x7E`) | Salva `.stem.mp4` on-demand | Svuota cache RAM unpinned (`CLR`) | Rapido = `SAV…` · Fisso = `DISK` |

### Performance Pads `KEYBOARD` (4 Deck, Note `0x40–0x47`)
- **Pad 1–4**: Mute Stem 1–4 (`SHIFT` = Smart Solo / Un-Solo).
- **Pad 5–8**: QuickEffect Enable Stem 1–4 (`SHIFT` = Preset successivo).

---

## 3. Workflow UI `LateNight` & Pre-Analisi Libreria

- **Preferenze → Groove & AI Stems**: pannello unico con scheda di rilevamento hardware, selezione Backend AI (`Auto / DirectML / CPU`), thread CPU ONNX, stato modelli `2S`/`4S`, limite/svuotamento cache RAM, cartella/codec/bitrate/quota cache `.stem.mp4` e gestione degli 8 slot `GrooveBank`.
- **Click destro sugli slot 1–8** nella strip `Groove`: imposta lo **slot di destinazione** per `CAP` (Click sinistro = seleziona per `SWAP`). Il badge accanto al knob Gain mostra live **nome e BPM dello slot attivo**.
- **Pre-analisi Batch (Libreria)**: seleziona 1 o più tracce → Click destro → **AI Stems → Pre-genera AI Stems (`.stem.mp4`)**. La coda lavora 1 traccia alla volta a priorità inferiore ai deck caricati (zero picchi RAM), è visibile nella toolbar (`Q N` — click per annullare) e le tracce pronte mostrano **`· .STEM`** nella colonna `Filetype` caricandosi poi in **0 ms / 0 MB**.

---

## 4. Profili Consigliati per Hardware (Windows)

| Configurazione Hardware | Modalità AI Live | Persistenza | Cache RAM | Backend & Thread CPU | `Finish Unloaded` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **8 GB RAM + Intel Iris Xe / iGPU** | **`2S` Rapida** per tracce non preparate | **`.STEM` (AAC 192 kbps)** + pre-analisi batch pre-serata | **1024 MB** (o 512 MB se altre app aperte) | **`CPU`** (o `Auto` con fallback persistente) · **Auto (2–4 thread)** | **OFF** |
| **16 GB+ RAM + iGPU** | **`4S` Completa** | **`.STEM` (AAC 192–256 kbps)** o **`RAM`** | **2048 MB** | **`CPU`** · **Auto (4–6 thread)** | **ON** (opzionale) |
| **16 GB+ RAM + GPU Dedicata (≥ 4 GB VRAM)** | **`4S` Completa** | **`.STEM`** o **`RAM`** | **2048–4096 MB** | **`Auto (DirectML → CPU)`** | **ON** |

> **Nota DirectML su Intel Iris Xe**: se DirectML va in timeout WDDM TDR (`0x887A0005`), Mixxx salva automaticamente il fingerprint GPU+Driver in `mixxx.cfg` e ai riavvii successivi usa subito la CPU in **0 ms** (evitando l'attesa di ~14 s). Dopo un aggiornamento driver puoi riprovare la GPU cliccando **"Retry DirectML (Reset Fallback)"** in *Preferenze → Groove & AI Stems*.
