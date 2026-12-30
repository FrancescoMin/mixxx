# Drum Swap & AI Stems (Mixxx Fork)

> Fork of [Mixxx](https://mixxx.org) (GPLv2) implementing **Drum Swap** real-time drum manipulation and **on-device AI Stems separation** (`2S` / `4S` in RAM or permanent `.stem.mp4` files) powered by ONNX Runtime and FFmpeg.

![Drum Swap & AI Stems UI in Mixxx LateNight](docs/images/drum-swap-ui.png)

## What This Fork Adds

- **Drum Swap Engine (`src/engine/groove/`)**
  - **Drum Swap** across an 8-slot `GrooveBank` (`½×` / `1×` / `2×` playback rate, quantized downbeat arming, and live keylock/pitch compatibility).
  - **Drum Capture** (`1B` / `2B` / `4B`) directly from a deck's separated drum stem into any target slot.
  - **Drum FX Bus** with momentary or latched **Roll**, rhythmic **Trans** gate, and selectable **Release FX** (`Echo`, `Brake`, `Backspin`).
- **AI Stems Pipeline (`src/engine/groove/ai/`)**
  - **`2S` mode** (fast Drums + Residual separation) and **`4S` mode** (full Drums / Bass / Other / Vocals separation) via ONNX Runtime (`Auto / DirectML / CPU` backend selection, configurable CPU threads, and persistent DirectML WDDM TDR fallback to CPU).
  - **Hybrid storage**: volatile **RAM ring/track cache** with automatic memory limit/eviction, or **permanent `.stem.mp4` export** via FFmpeg (`PermanentStemStore` + `StemMp4Writer`) with **0 ms / 0 MB shadow-load** on subsequent deck loads.
  - **In-app model downloader** (`AiModelDownloader`) and **Library batch pre-analysis queue** (right-click tracks → *AI Stems → Pre-generate AI Stems (`.stem.mp4`)*, tracked via the toolbar `Q N` status pill).
- **UI & Hardware Integration**
  - **LateNight** (including Classic & PaleMoon themes) `Groove` deck strip, right-click slot capture targeting, live slot name/BPM badge, toolbar batch queue pill, and dedicated **Preferences → Groove & AI Stems** panel.
  - **Controller mappings**: Pioneer **DDJ-FLX4**, AlphaTheta / Pioneer **DDJ-GRV6**, and Akai **MPD218**.

## Building with AI Stems (Windows x64)

1. Download the **`Microsoft.ML.OnnxRuntime.DirectML`** NuGet package (`.nupkg`), rename it to `.zip`, and extract it into `buildenv/onnxruntime-directml/` (so that `build/native/include/onnxruntime_cxx_api.h` and `runtimes/win-x64/native/onnxruntime.lib` exist), or pass `-DONNXRUNTIME_ROOT=<path>` to CMake.
2. Configure and build Mixxx as usual (`-DGROOVE_AI_STEMS=ON` is enabled by default). CMake automatically links ONNX Runtime and copies `onnxruntime.dll` / `onnxruntime_providers_shared.dll` (and `DirectML.dll`, if present) next to `mixxx.exe`.
3. If ONNX Runtime is not found at configure time, Mixxx still builds cleanly without the AI Stems backend.

## Quickstart & Notes

- **Controller Quickstart & Hardware Tuning**: [English](docs/drum-swap-quickstart.md) · [Italiano](docs/drum-swap-quickstart.it.md)
- **Optional E2E tests with reference audio**: set `MIXXX_GROOVE_TEST_WAV` (and optionally `MIXXX_GROOVE_E2E_OUT_DIR`) before running the tests; otherwise they are skipped automatically.
- **AI models & audio assets**: No AI model weights (`.onnx`) or third-party drum loops are bundled in this repository. Optional ONNX stem models (based on Meta's MIT-licensed **HTDemucs**, hosted on Hugging Face by `StemSplitio`) are downloaded on demand by the user via *Preferences → Groove & AI Stems* (or supplied locally) under their respective licenses.
- **Trademark & affiliation notice**: This is an independent community fork of Mixxx and is not affiliated with, endorsed by, or sponsored by AlphaTheta Corporation, Pioneer DJ, or Akai Professional. All product names, controller models, and trademarks belong to their respective owners and are used solely to describe hardware compatibility.

---

# Mixxx

[![GitHub latest tag](https://img.shields.io/github/tag/mixxxdj/mixxx.svg)](https://mixxx.org/download)
[![Packaging status](https://repology.org/badge/tiny-repos/mixxx.svg)](https://repology.org/metapackage/mixxx/versions)
[![Build status](https://github.com/mixxxdj/mixxx/actions/workflows/build.yml/badge.svg)](https://github.com/mixxxdj/mixxx/actions/workflows/build.yml)
[![Coverage status](https://coveralls.io/repos/github/mixxxdj/mixxx/badge.svg)](https://coveralls.io/github/mixxxdj/mixxx)
[![Zulip chat](https://img.shields.io/badge/zulip-join_chat-brightgreen.svg)](https://mixxx.zulipchat.com)
[![Donate](https://img.shields.io/opencollective/all/mixxx?label=Donate)](https://mixxx.org/donate)

[Mixxx] is Free DJ software that gives you everything you need to perform live
DJ mixes. Mixxx works on GNU/Linux, Windows, and macOS.

## Quick Start

To get started with Mixxx:

1. For live use, [download the latest stable version][download-stable].
2. For experimentation and testing, [download a development release][download-testing].
3. To live on the bleeding edge, clone the repo: `git clone https://github.com/mixxxdj/mixxx.git`

## Bug tracker

The Mixxx team uses [Github Issues][issues] to manage Mixxx development.

Have a bug or feature request? [File a bug on Github][fileabug].

Want to get involved in Mixxx development? Assign yourself a bug from the [easy
bug list][easybugs] and get started!

## Building Mixxx

Read [CONTRIBUTING.md](CONTRIBUTING.md) for build instructions, code style
guidelines, and how to open a pull request.

## Documentation

For help using Mixxx, there are a variety of options:

- [Mixxx manual][manual]
- [Mixxx wiki][wiki]
- [Hardware Compatibility]
- [Creating Skins]

## Translation

Help to spread Mixxx with translations into more languages, as well as to update and ensure the accuracy of existing translations.

- [Help translate content]
- [Mixxx i18n wiki]
- [Mixxx localization forum]
- [Mixxx glossary]

## Community

Mixxx is a vibrant community of hackers, DJs and artists. To keep track of
development and community news:

- Chat with us on [Zulip][zulip].
- Follow us on [Mastodon], [Bluesky] and [Facebook].
- Subscribe to the [Mixxx Blog][blog].
- Post on the [Mixxx forums][discourse].

## License

Mixxx is released under the GPLv2. See the LICENSE file for a full copy of the
license.

[mixxx]: https://mixxx.org
[download-stable]: https://mixxx.org/download/#stable
[download-testing]: https://mixxx.org/download/#testing
[issues]: https://github.com/mixxxdj/mixxx/issues
[fileabug]: https://github.com/mixxxdj/mixxx/issues/new/choose
[mastodon]: https://floss.social/@mixxx
[Bluesky]: https://bsky.app/profile/mixxx.bsky.social
[facebook]: https://www.facebook.com/pages/Mixxx-DJ-Software/21723485212
[blog]: https://mixxx.org/news/
[manual]: https://manual.mixxx.org/
[wiki]: https://github.com/mixxxdj/mixxx/wiki
[easybugs]: https://github.com/mixxxdj/mixxx/issues?q=is%3Aopen+is%3Aissue+label%3Aeasy
[creating skins]: https://mixxx.org/wiki/doku.php/Creating-Skins
[help translate content]: https://explore.transifex.com/mixxx-dj-software/
[Mixxx i18n wiki]: https://github.com/mixxxdj/mixxx/wiki/Internationalization
[Mixxx localization forum]: https://mixxx.discourse.group/c/translation/13
[hardware compatibility]: https://manual.mixxx.org/2.3/en/hardware/manuals.html
[zulip]: https://mixxx.zulipchat.com/
[discourse]: https://mixxx.discourse.group/
