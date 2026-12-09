/*
OBS RTX & Apple Silicon Super Resolution v2.1
Pure-C scaling, resolution validation, and pixel transfer helper utilities.
Supports:
  - Windows NVIDIA RTX: Maxine AI SuperRes, Maxine Upscale, Maxine AR, D3D11 RTX VSR + TrueHDR
  - Windows NVIDIA GTX & Universal: Edge-Adaptive Spatial Upscaler + RCAS Sharpening (NIS/FSR-style)
  - macOS Apple Silicon (M1-M5): Apple MetalFX Spatial Scaler + Edge-Adaptive Shader
*/

#ifndef RTX_SR_SCALE_UTILS_H
#define RTX_SR_SCALE_UTILS_H

#include <stdbool.h>
#include <stdint.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Filter backend types */
#define S_TYPE_NONE       0
#define S_TYPE_D3D11_VSR  1 /* Windows NVIDIA RTX: Native D3D11 VideoProcessor VSR + TrueHDR */
#define S_TYPE_SR         2 /* Windows NVIDIA RTX: Maxine AI Super Resolution (VFX SDK) */
#define S_TYPE_UP         3 /* Windows NVIDIA RTX: Maxine GPU Upscaling (VFX SDK) */
#define S_TYPE_NIS_SHADER 4 /* Cross-platform (GTX / RTX / Apple M): Edge-Adaptive + RCAS Shader */
#define S_TYPE_METALFX    5 /* macOS Apple Silicon (M1-M5): Apple MetalFX Spatial Scaler */

/* Scale / Output resolution modes */
#define S_SCALE_NONE        0 /* 1.0x (AR-only or TrueHDR-only) */
#define S_SCALE_133x        1 /* 1.333x (4/3) */
#define S_SCALE_15x         2 /* 1.5x */
#define S_SCALE_2x          3 /* 2.0x */
#define S_SCALE_3x          4 /* 3.0x */
#define S_SCALE_4x          5 /* 4.0x */
#define S_SCALE_TARGET_1080 6 /* Fit height to 1080p */
#define S_SCALE_TARGET_1440 7 /* Fit height to 1440p */
#define S_SCALE_TARGET_2160 8 /* Fit height to 2160p / 4K */
#define S_SCALE_CUSTOM      9 /* Custom output width x height */
#define S_SCALE_MAXINE_N    6 /* Number of Maxine scale entries [0..5] */

/* Maxine SDK input resolution bounds per scale factor: [min_w, min_h], [max_w, max_h] */
static const uint32_t nv_maxine_resolutions[S_SCALE_MAXINE_N][2][2] = {
	{{160, 90}, {1920, 1080}}, /* S_SCALE_NONE / Artifact Reduction */
	{{160, 90}, {3840, 2160}}, /* S_SCALE_133x */
	{{160, 90}, {3840, 2160}}, /* S_SCALE_15x */
	{{160, 90}, {3840, 2160}}, /* S_SCALE_2x */
	{{160, 90}, {1280, 720}},  /* S_SCALE_3x */
	{{160, 90}, {960, 540}}    /* S_SCALE_4x */
};

/* Flexible backend (D3D11 VSR / NIS Shader / MetalFX) practical resolution bounds */
#define FLEX_UPSCALE_MIN_WIDTH  64u
#define FLEX_UPSCALE_MIN_HEIGHT 64u
#define FLEX_UPSCALE_MAX_WIDTH  7680u
#define FLEX_UPSCALE_MAX_HEIGHT 4320u

static inline bool rtx_backend_supports_arbitrary_scale(int type)
{
	return (type == S_TYPE_D3D11_VSR || type == S_TYPE_NIS_SHADER || type == S_TYPE_METALFX);
}

static inline uint32_t rtx_align_even(uint32_t v)
{
	if (v < 2u)
		return 2u;
	return (v + 1u) & ~1u;
}

/*
 * Computes output dimensions for any backend and scale/target mode.
 */
static inline void rtx_compute_output_size(int type, int scale_mode, uint32_t in_w, uint32_t in_h,
					   uint32_t custom_w, uint32_t custom_h,
					   uint32_t *out_w, uint32_t *out_h)
{
	if (in_w == 0 || in_h == 0) {
		*out_w = 0;
		*out_h = 0;
		return;
	}

	if (type == S_TYPE_NONE) {
		*out_w = in_w;
		*out_h = in_h;
		return;
	}

	bool flex = rtx_backend_supports_arbitrary_scale(type);
	double factor = 1.0;

	switch (scale_mode) {
	case S_SCALE_NONE:
		*out_w = in_w;
		*out_h = in_h;
		return;
	case S_SCALE_133x:
		factor = 4.0 / 3.0;
		break;
	case S_SCALE_15x:
		factor = 1.5;
		break;
	case S_SCALE_2x:
		factor = 2.0;
		break;
	case S_SCALE_3x:
		factor = 3.0;
		break;
	case S_SCALE_4x:
		factor = 4.0;
		break;
	case S_SCALE_TARGET_1080:
		if (flex) {
			uint32_t target_h = 1080u;
			double aspect = (double)in_w / (double)in_h;
			*out_h = target_h;
			*out_w = rtx_align_even((uint32_t)(target_h * aspect + 0.5));
			return;
		}
		factor = 1.5;
		break;
	case S_SCALE_TARGET_1440:
		if (flex) {
			uint32_t target_h = 1440u;
			double aspect = (double)in_w / (double)in_h;
			*out_h = target_h;
			*out_w = rtx_align_even((uint32_t)(target_h * aspect + 0.5));
			return;
		}
		factor = 2.0;
		break;
	case S_SCALE_TARGET_2160:
		if (flex) {
			uint32_t target_h = 2160u;
			double aspect = (double)in_w / (double)in_h;
			*out_h = target_h;
			*out_w = rtx_align_even((uint32_t)(target_h * aspect + 0.5));
			return;
		}
		factor = 2.0;
		break;
	case S_SCALE_CUSTOM:
		if (flex && custom_w >= FLEX_UPSCALE_MIN_WIDTH && custom_h >= FLEX_UPSCALE_MIN_HEIGHT) {
			*out_w = rtx_align_even(custom_w);
			*out_h = rtx_align_even(custom_h);
			return;
		}
		*out_w = in_w;
		*out_h = in_h;
		return;
	default:
		*out_w = in_w;
		*out_h = in_h;
		return;
	}

	*out_w = (uint32_t)((double)in_w * factor + 0.5);
	*out_h = (uint32_t)((double)in_h * factor + 0.5);

	if (flex) {
		*out_w = rtx_align_even(*out_w);
		*out_h = rtx_align_even(*out_h);
	}
}

/*
 * Validates Maxine AR or SR/Upscale source & output dimensions.
 * NVIDIA Maxine SDK enforces exact integer aspect ratio equality (x1*y2 == y1*x2).
 */
static inline bool rtx_validate_maxine_size(int scale_mode, uint32_t x1, uint32_t y1,
					    uint32_t x2, uint32_t y2)
{
	if (scale_mode < 0 || scale_mode >= S_SCALE_MAXINE_N)
		return false;
	if (x1 == 0 || y1 == 0 || x2 == 0 || y2 == 0)
		return false;

	if ((uint64_t)x1 * (uint64_t)y2 != (uint64_t)y1 * (uint64_t)x2)
		return false;

	uint32_t min_w = nv_maxine_resolutions[scale_mode][0][0];
	uint32_t max_w = nv_maxine_resolutions[scale_mode][1][0];
	uint32_t min_h = nv_maxine_resolutions[scale_mode][0][1];
	uint32_t max_h = nv_maxine_resolutions[scale_mode][1][1];

	return (x1 >= min_w && x1 <= max_w && y1 >= min_h && y1 <= max_h);
}

/* Validates flexible backend (D3D11 VSR / NIS Shader / MetalFX) dimensions */
static inline bool rtx_validate_d3d11_vsr_size(uint32_t in_w, uint32_t in_h,
					       uint32_t out_w, uint32_t out_h)
{
	if (in_w < FLEX_UPSCALE_MIN_WIDTH || in_h < FLEX_UPSCALE_MIN_HEIGHT)
		return false;
	if (out_w < FLEX_UPSCALE_MIN_WIDTH || out_h < FLEX_UPSCALE_MIN_HEIGHT)
		return false;
	if (in_w > FLEX_UPSCALE_MAX_WIDTH || in_h > FLEX_UPSCALE_MAX_HEIGHT)
		return false;
	if (out_w > FLEX_UPSCALE_MAX_WIDTH || out_h > FLEX_UPSCALE_MAX_HEIGHT)
		return false;
	return true;
}

/* Computes exact NvCVImage_Transfer() scale factor between U8 [0..255] and F32 [0..1] */
static inline float rtx_nvcv_transfer_scale(bool src_is_f32, bool dst_is_f32)
{
	if (!src_is_f32 && dst_is_f32)
		return 1.0f / 255.0f;
	if (src_is_f32 && !dst_is_f32)
		return 255.0f;
	return 1.0f;
}

#ifdef __cplusplus
}
#endif

#endif /* RTX_SR_SCALE_UTILS_H */
