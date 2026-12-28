# Licensing & Third-Party Attribution Audit (`docs/licensing.md`)

> Note: This document is a technical licensing inventory, not formal legal advice.

## 1. Combined Distribution Compatibility

| Component | Source / Author | License | Compatibility |
|---|---|---|---|
| **Upstream OBS Plugin Core** (`plugin-main.c`, `plugin-support.h`, `nvidia-superresolution-filter.c`) | Ben Jolley ([Bemjo/OBS-RTX-SuperResolution](https://github.com/Bemjo/OBS-RTX-SuperResolution) v1.2) | **GPL-2.0-or-later** (`version 2, or (at your option) any later version`, verified in original v1.2 source headers) | Compatible with GPL-3.0 |
| **v2.x New Modules & Shaders** (`d3d11-vsr.c/h`, `nv-sdk-proxy.c`, `scale-utils.h`, `metalfx-scaler.m/h`, `nis_upscale.effect`, `rtx_superresolution.effect`) | Antigravity AI Assistant & Contributors (2026) | **GPL-2.0-or-later** | Compatible with GPL-3.0 |
| **FSRCNNX Pretrained Weights (`FSRCNNX_x2_8-0-4-1` & `FSRCNNX_x2_16-0-4-1`)** (`data/fsrcnnx_upscale.effect`, `data/fsrcnnx16_upscale.effect`) | igv ([igv/FSRCNN-TensorFlow](https://github.com/igv/FSRCNN-TensorFlow), 2017–2021) | **LGPL-3.0-or-later** | Compatible with GPL-2.0-or-later when combined work is distributed under **GPL-3.0-or-later** |
| **ArtCNN Pretrained Weights (`ArtCNN_C4F16`)** (`data/artcnn_c4f16_upscale.effect`) | Joao Chrisostomo, Kacper Michajlow ([Artoriuz/ArtCNN](https://github.com/Artoriuz/ArtCNN), 2024) | **MIT** | Compatible with GPL-2.0 / GPL-3.0 |
| **NVIDIA Maxine VFX SDK Runtime DLLs** (`NVVideoEffects.dll`, `NVCVImage.dll`) | NVIDIA Corporation | **Not redistributed / Not bundled** | Dynamically loaded at runtime via `nv-sdk-proxy.c` only if installed separately by the user |
| **NVIDIA Maxine C Headers** (`src/include/nvCVImage.h`, `nvCVStatus.h`, `nvVideoEffects.h`) | NVIDIA Corporation | **MIT** | Compatible |

## 2. Distribution Summary

- Because `data/fsrcnnx_upscale.effect` and `data/fsrcnnx16_upscale.effect` incorporate pretrained weights under **LGPL-3.0-or-later** alongside **GPL-2.0-or-later** plugin source code, binary/source distributions containing them are effectively governed by **GNU GPL v3.0 or later** (permitted by upstream's *"or any later version"* clause).
- No proprietary NVIDIA binaries or SDK DLLs are bundled in any release archive.
