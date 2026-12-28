/*
SPDX-License-Identifier: GPL-2.0-or-later
OBS RTX & Apple Silicon Super Resolution v2.x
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
#define S_TYPE_FSRCNNX      6 /* Cross-platform (RTX / GTX / Apple M): FSRCNNX 8ch Lightweight CNN */
#define S_TYPE_FSRCNNX16    7 /* Cross-platform (RTX / GTX / Apple M): FSRCNNX 16ch High-Quality CNN */
#define S_TYPE_ARTCNN_C4F16 8 /* Cross-platform (RTX / GTX / Apple M): ArtCNN C4F16 Neural Upscaler */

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
	return (type == S_TYPE_D3D11_VSR || type == S_TYPE_NIS_SHADER ||
		type == S_TYPE_METALFX || type == S_TYPE_FSRCNNX ||
		type == S_TYPE_FSRCNNX16 || type == S_TYPE_ARTCNN_C4F16);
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
	case S_SCALE_TARGET_1440:
	case S_SCALE_TARGET_2160: {
		uint32_t target_h = (scale_mode == S_SCALE_TARGET_1080)
					    ? 1080u
					    : (scale_mode == S_SCALE_TARGET_1440 ? 1440u : 2160u);
		if (flex) {
			double aspect = (double)in_w / (double)in_h;
			*out_h = target_h;
			*out_w = rtx_align_even((uint32_t)(target_h * aspect + 0.5));
			return;
		}
		/* For Maxine, snap to exact supported ratio if target_h matches one (1x, 4/3, 1.5x, 2x, 3x, 4x) */
		if (target_h == in_h) {
			factor = 1.0;
		} else if (3u * target_h == 4u * in_h) {
			factor = 4.0 / 3.0;
		} else if (2u * target_h == 3u * in_h) {
			factor = 1.5;
		} else if (target_h == 2u * in_h) {
			factor = 2.0;
		} else if (target_h == 3u * in_h) {
			factor = 3.0;
		} else if (target_h == 4u * in_h) {
			factor = 4.0;
		} else {
			double aspect = (double)in_w / (double)in_h;
			*out_h = target_h;
			*out_w = (uint32_t)(target_h * aspect + 0.5);
			return;
		}
		break;
	}
	case S_SCALE_CUSTOM:
		if (custom_w >= FLEX_UPSCALE_MIN_WIDTH && custom_h >= FLEX_UPSCALE_MIN_HEIGHT) {
			*out_w = flex ? rtx_align_even(custom_w) : custom_w;
			*out_h = flex ? rtx_align_even(custom_h) : custom_h;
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

/* Infers Maxine scale bucket [0..5] from exact (x1,y1)->(x2,y2) ratio, or -1 if unsupported. */
static inline int rtx_infer_maxine_scale_bucket(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2)
{
	if (x1 == 0 || y1 == 0 || x2 == 0 || y2 == 0)
		return -1;
	if (x2 == x1 && y2 == y1)
		return S_SCALE_NONE;
	if (3ull * x2 == 4ull * x1 && 3ull * y2 == 4ull * y1)
		return S_SCALE_133x;
	if (2ull * x2 == 3ull * x1 && 2ull * y2 == 3ull * y1)
		return S_SCALE_15x;
	if (x2 == 2u * x1 && y2 == 2u * y1)
		return S_SCALE_2x;
	if (x2 == 3u * x1 && y2 == 3u * y1)
		return S_SCALE_3x;
	if (x2 == 4u * x1 && y2 == 4u * y1)
		return S_SCALE_4x;
	return -1;
}

/*
 * Validates Maxine AR or SR/Upscale source & output dimensions.
 * NVIDIA Maxine SDK enforces exact integer aspect ratio equality (x1*y2 == y1*x2)
 * and one of the exact supported scale factors (1x, 4/3x, 1.5x, 2x, 3x, 4x).
 */
static inline bool rtx_validate_maxine_size(int scale_mode, uint32_t x1, uint32_t y1,
					    uint32_t x2, uint32_t y2)
{
	if (x1 == 0 || y1 == 0 || x2 == 0 || y2 == 0)
		return false;

	if ((uint64_t)x1 * (uint64_t)y2 != (uint64_t)y1 * (uint64_t)x2)
		return false;

	int bucket = scale_mode;
	if (bucket < 0 || bucket >= S_SCALE_MAXINE_N) {
		bucket = rtx_infer_maxine_scale_bucket(x1, y1, x2, y2);
		if (bucket < 0)
			return false;
	}

	uint32_t min_w = nv_maxine_resolutions[bucket][0][0];
	uint32_t max_w = nv_maxine_resolutions[bucket][1][0];
	uint32_t min_h = nv_maxine_resolutions[bucket][0][1];
	uint32_t max_h = nv_maxine_resolutions[bucket][1][1];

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
