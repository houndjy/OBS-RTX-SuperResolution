/*
SPDX-License-Identifier: GPL-2.0-or-later
OBS RTX Super Resolution v2.x
Native Direct3D 11 Video Processor backend for:
  - NVIDIA RTX Video Super Resolution (VSR) via kNvidiaPPEInterfaceGUID
  - NVIDIA RTX Video HDR (TrueHDR) via kNvidiaTrueHDRInterfaceGUID

v2.0.1 Fixes:
  - Converts SDR RGB/BGRA input -> NV12 (DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709) on GPU
    before the VSR/TrueHDR VideoProcessorBlt pass, because NVIDIA's driver (nvppex.dll)
    requires semi-planar NV12 input to engage VSR/TrueHDR Tensor Core models.
  - Performs a real pixel-diff verification against bilinear scaling in d3d11_vsr_probe_caps()
    so the UI honestly reports whether NVIDIA App / Control Panel VSR is actually active vs
    silently falling back to bilinear.
*/

#ifndef RTX_SR_D3D11_VSR_H
#define RTX_SR_D3D11_VSR_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef _WIN32
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct d3d11_vsr_ctx d3d11_vsr_ctx_t;

typedef struct d3d11_vsr_caps {
	bool is_nvidia_gpu;
	bool video_device_supported;
	bool vsr_api_supported;     /* Driver accepts kNvidiaPPEInterfaceGUID */
	bool vsr_ai_verified;       /* True ONLY if pixel-diff vs bilinear proved AI VSR engaged */
	bool vsr_dll_loaded;        /* True if nvdlppx.dll / nvsvsr.dll / nvvitvsr.dll is loaded */
	double vsr_probe_l1;        /* Measured L1 pixel delta (0..255 scale) vs bilinear baseline */
	bool truehdr_api_supported; /* Driver accepts kNvidiaTrueHDRInterfaceGUID */
	bool truehdr_verified;      /* True if NV12 -> PQ TrueHDR output verified */
	char gpu_name[128];
} d3d11_vsr_caps_t;

typedef struct d3d11_vsr_params {
	uint32_t in_width;
	uint32_t in_height;
	uint32_t out_width;
	uint32_t out_height;
	bool enable_vsr;
	bool enable_truehdr;
	bool input_is_hdr_linear; /* true if input texture is RGBA16F linear Rec.709 */
} d3d11_vsr_params_t;

/*
 * Probes the default D3D11 adapter for NVIDIA RTX VSR and RTX TrueHDR support,
 * including a live NV12 pixel-diff check to detect whether VSR is turned ON in NVIDIA App.
 */
bool d3d11_vsr_probe_caps(d3d11_vsr_caps_t *out_caps);

/* Creates a D3D11 VSR processor bound to the same ID3D11Device that owns sample_tex. */
d3d11_vsr_ctx_t *d3d11_vsr_create_from_texture(ID3D11Texture2D *sample_tex);
d3d11_vsr_ctx_t *d3d11_vsr_create_from_device(ID3D11Device *device);

/* Destroys the processor and releases all COM references. */
void d3d11_vsr_destroy(d3d11_vsr_ctx_t *ctx);

/* Invalidates cached Input/Output views (call when OBS recreates textures). */
void d3d11_vsr_reset_views(d3d11_vsr_ctx_t *ctx);

/* Configures (or reconfigures on change) the VideoProcessor, NV12 converter, and extensions. */
bool d3d11_vsr_configure(d3d11_vsr_ctx_t *ctx, const d3d11_vsr_params_t *params);

/*
 * Executes zero-copy GPU VideoProcessorBlt from input_tex -> output_tex.
 * For SDR RGB/BGRA inputs, automatically converts BGRA -> NV12 on GPU before running VSR/TrueHDR.
 * output_tex MUST have D3D11_BIND_RENDER_TARGET (e.g. GS_RENDER_TARGET in OBS).
 */
bool d3d11_vsr_process(d3d11_vsr_ctx_t *ctx, ID3D11Texture2D *input_tex,
		       ID3D11Texture2D *output_tex);

/* Queries status / last error code for diagnostics */
HRESULT d3d11_vsr_last_hr(const d3d11_vsr_ctx_t *ctx);
const char *d3d11_vsr_last_stage(const d3d11_vsr_ctx_t *ctx);
bool d3d11_vsr_is_vsr_active(const d3d11_vsr_ctx_t *ctx);
bool d3d11_vsr_is_truehdr_active(const d3d11_vsr_ctx_t *ctx);
bool d3d11_vsr_is_nv12_pipeline(const d3d11_vsr_ctx_t *ctx);
bool d3d11_vsr_is_driver_dll_loaded(void);

#ifdef __cplusplus
}
#endif

#endif /* RTX_SR_D3D11_VSR_H */
