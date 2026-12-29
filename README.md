# kfilemetadata-ai-ocr

A `KFileMetaData::ExtractorPlugin` for **KDE Baloo**, **Dolphin**, and **KRunner** that indexes text inside images, screenshots, multi-page TIFFs, and scanned PDFs locally on NPU / GPU / CPU using [`libkde-inference`](../kde-inference).

## Features

- **Native Dolphin & KRunner integration with zero core patches:** works through KDE Frameworks' standard `KFileMetaData` plugin interface.
- **Vendor-neutral inference:** links only to `libkde-inference.so.0` (runs on OpenVINO NPU/GPU/CPU or ONNX Runtime CUDA/ROCm/CPU).
- **Dynamic multi-script OCR:** automatically discovers any installed OCR recognition packs under `~/.local/share/ai-models/ocr/` (Cyrillic, European Latin with full diacritics, CJK, and any additional packs dropped into `ocr/rec/<pack>/` without recompiling). Supports `Languages=auto` (reads all KDE `uiLanguages`), `Languages=all`, or an explicit comma-separated list.
- **Resource-friendly by design:**
  - Returns in `< 0.01 ms` when only `ExtractMetaData` is requested (never stalls Dolphin's Information panel).
  - Skips native-text PDFs immediately (avoids duplicating `kfilemetadata_popplerextractor`) and only OCRs individual scanned pages in mixed PDFs.
  - Composites transparent PNG/WebP onto white, applies EXIF auto-orientation, skips tiny icons (`< 96×96`), caches, symlinks into `.cache`, and caps PDF render DPI against OOM.
  - Requests a `background` priority lease from `npud` when running and unloads compiled sessions after idle timeout and on `aboutToQuit`.

## Build & Install

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$HOME/.local" -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build -j
ctest --test-dir build --output-on-failure
cmake --install build
```

## Enabling in Plasma Session

Ensure Qt/KF6 discovers user-installed plugins (`~/.config/environment.d/50-kde-inference.conf`):

```ini
QT_PLUGIN_PATH=${HOME}/.local/lib/qt6/plugins:/usr/lib/qt6/plugins
```

Optional configuration file `~/.config/kfilemetadata-ai-ocrrc`:

```ini
[General]
Enabled=true
Backend=auto
Device=auto
Languages=all

[PDF]
EnableScannedPdf=true
MaxPages=12

[Limits]
MaxFileSizeMb=32
MinImageSidePx=96
IdleUnloadSeconds=45
```

Test extraction on any image without modifying Baloo:

```bash
QT_PLUGIN_PATH="$HOME/.local/lib/qt6/plugins:/usr/lib/qt6/plugins" kfilemetadata_dump6 -f screenshot.png
```

## License

- Plugin sources: `LGPL-2.1-or-later`
- Build scripts: `BSD-3-Clause`
