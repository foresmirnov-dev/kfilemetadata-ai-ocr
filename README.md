# kfilemetadata-ai-ocr

A `KFileMetaData::ExtractorPlugin` for **KDE Baloo**, **Dolphin**, and **KRunner** that indexes text inside images, screenshots, multi-page TIFFs, and scanned PDFs locally on NPU / GPU / CPU using [`libkde-inference`](../kde-inference).

## Features

- **Native Dolphin & KRunner integration with zero core patches:** works through KDE Frameworks' standard `KFileMetaData` plugin interface.
- **Vendor-neutral inference:** links only to `libkde-inference.so.0` (runs on OpenVINO NPU/GPU/CPU or ONNX Runtime CUDA/ROCm/MIGraphX/XNNPACK/CPU).
- **Dynamic multi-script OCR:** automatically discovers any installed OCR recognition packs under `~/.local/share/ai-models/ocr/` (or `~/.local/share/ai-models/ocr/rec/<pack>/`) without recompiling.
  - `Languages=auto` (default) inspects **both** KDE/system `uiLanguages` and your configured KDE keyboard layouts from `~/.config/kxkbrc` (`[Layout] LayoutList`, e.g. `us,ru`).
  - Also supports `Languages=all` or an explicit comma-separated list of pack/locale IDs (e.g. `eslav,latin`).
- **Resource-friendly by design:**
  - Returns in `< 0.01 ms` when only `ExtractMetaData` is requested (never stalls Dolphin's Information panel).
  - Skips native-text PDFs immediately (avoids duplicating `kfilemetadata_popplerextractor`) and only OCRs individual scanned pages in mixed PDFs (with NaN MediaBox and render-DPI guards against OOM).
  - Composites transparent PNG/WebP onto white, applies EXIF auto-orientation, skips tiny icons (`< 96×96`), caches, symlinks into `.cache`, and enforces an `RssAnon + VmSwap` self-guard.
  - Requests an optional `background` priority lease from `npud` when running (safe no-op without `npud`) and unloads compiled sessions after idle timeout and on `aboutToQuit`.

## OCR Models

Nothing in `kfilemetadata-ai-ocr` downloads models automatically. Place the PaddleOCR ONNX models and character dictionaries under `${XDG_DATA_HOME:-$HOME/.local/share}/ai-models/ocr/`:

| File | Role | Scripts / Languages |
| :--- | :--- | :--- |
| `PP-OCRv6_det_small.onnx` | Text detector (required) | Language-agnostic line detection |
| `eslav_PP-OCRv5_mobile_rec.onnx` + `ppocrv5_eslav_dict.txt` | East Slavic recognizer (`eslav`) | Cyrillic + basic Latin (Russian, Ukrainian, Belarusian, English, etc.) |
| `latin_PP-OCRv5_mobile_rec.onnx` + `ppocrv5_latin_dict.txt` | European Latin recognizer (`latin`) | Latin with full diacritics (German, French, Spanish, Polish, Czech, etc.) |
| `PP-OCRv6_rec_small.onnx` + `ppocrv6_dict.txt` | General / CJK recognizer (`cjk` / default) | Chinese, Japanese, Korean, English, digits & punctuation |

Additional recognition packs can be dropped into `~/.local/share/ai-models/ocr/rec/<pack>/` (containing one `.onnx` recognizer and one `*dict*.txt` dictionary) and are discovered automatically at runtime.

## Build Dependencies

Requires a C++20 compiler, CMake >= 3.22, Qt 6 (`Core`, `Gui`), `KF6FileMetaData`, [`libkde-inference`](../kde-inference), OpenCV (`core`, `imgproc`), and optional `poppler-qt6` for scanned PDF support:

**Ubuntu / Debian:**
```bash
sudo apt install build-essential cmake pkg-config \
    qt6-base-dev libkf6filemetadata-dev libopencv-dev libpoppler-qt6-dev
```

**Fedora:**
```bash
sudo dnf install gcc-c++ cmake pkgconf-pkg-config \
    qt6-qtbase-devel kf6-kfilemetadata-devel opencv-devel poppler-qt6-devel
```

**Arch Linux / CachyOS:**
```bash
sudo pacman -S base-devel cmake pkgconf \
    qt6-base kfilemetadata opencv poppler-qt6
```

## Build & Install

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$HOME/.local" \
    -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build -j
ctest --test-dir build --output-on-failure
cmake --install build
```

> `ctest` runs plugin discovery and safety-filter unit tests even when OCR models are not installed, and automatically skips model-dependent integration tests cleanly when offline.

## Enabling in Plasma Session

Ensure Qt/KF6 discovers user-installed plugins (`~/.config/environment.d/50-kde-inference.conf`):

```ini
# On Fedora / 64-bit lib64 distros, also include /usr/lib64/qt6/plugins
QT_PLUGIN_PATH=${HOME}/.local/lib/qt6/plugins:/usr/lib/qt6/plugins
```

Optional configuration file `~/.config/kfilemetadata-ai-ocrrc` (shown with current defaults):

```ini
[General]
Enabled=true
Backend=auto
Device=auto
# "auto" reads KDE uiLanguages + ~/.config/kxkbrc keyboard layouts;
# or use "all" or a comma-separated list like "eslav,latin"
Languages=auto

[PDF]
EnableScannedPdf=true
MaxPages=50

[Limits]
MaxFileSizeMb=64
MinImageSidePx=96
IdleUnloadSeconds=45
```

### Recommended `systemd` Memory & I/O Guard for Baloo

To keep background OCR indexing invisible during desktop work, add a systemd user drop-in at `~/.config/systemd/user/kde-baloo.service.d/limits.conf`:

```ini
[Service]
MemoryHigh=1800M
MemoryMax=2600M
OOMScoreAdjust=500
Nice=15
IOSchedulingClass=idle
```

Reload and restart Baloo:

```bash
systemctl --user daemon-reload
systemctl --user restart kde-baloo.service
```

Test extraction on any image or scanned PDF without modifying the Baloo database:

```bash
QT_PLUGIN_PATH="$HOME/.local/lib/qt6/plugins:/usr/lib/qt6/plugins" kfilemetadata_dump6 -f screenshot.png
```

## Related Repositories

- **[`kde-inference`](https://github.com/foresmirnov-dev/kde-inference)** — Required cross-vendor inference plugin library (`OpenVINO` + `ONNX Runtime`, zero vendor lock-in).
- **[`kde-visual-search`](https://github.com/foresmirnov-dev/kde-visual-search)** — Optional local semantic media search (photos, graphics, videos, speech, audio, and hybrid documents) for Dolphin & KRunner.

## License

- **Plugin source code:** `LGPL-2.1-or-later` (`LICENSES/LGPL-2.1-or-later.txt`)
- **Build scripts:** `BSD-3-Clause` (`LICENSES/BSD-3-Clause.txt`)
- **Combined / distributed binaries:** when compiled with **`Poppler` (`GPL-2.0-or-later` / `GPL-3.0-or-later`)** and **`OpenCV` (`Apache-2.0`)**, the resulting plugin binary is distributed under **`GPL-3.0-or-later`** (see [`LICENSES/GPL-3.0-or-later.txt`](LICENSES/GPL-3.0-or-later.txt)).
