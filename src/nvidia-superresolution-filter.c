/*
OBS RTX & Apple Silicon Super Resolution v2.1.0
Original upstream work: Copyright (C) 2023 Ben Jolley (https://github.com/Bemjo/OBS-RTX-SuperResolution)
v2.x Cross-Platform Modernization, Bug Fixes, D3D11 VSR/TrueHDR, GTX NIS/RCAS & Apple Silicon MetalFX:
Designed and developed with Google DeepMind's Antigravity AI Assistant (2026).

Licensed under the GNU General Public License v2.0 or later.
*/

#include <obs-module.h>
#include <math.h>
#include <string.h>
#include <stdio.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include "include/nvvfx.h"
#include "d3d11-vsr.h"

extern bool rtx_get_maxine_model_dir(char *out_buf, size_t out_len);
extern const char *rtx_get_maxine_sdk_version_str(void);

typedef volatile LONG rtx_atomic_flag_t;
static inline void rtx_atomic_set(rtx_atomic_flag_t *flag, bool val)
{
	InterlockedExchange(flag, val ? 1L : 0L);
}
static inline bool rtx_atomic_get(const rtx_atomic_flag_t *flag)
{
	return InterlockedCompareExchange((volatile LONG *)flag, 0L, 0L) != 0L;
}
static inline bool rtx_atomic_swap(rtx_atomic_flag_t *flag, bool val)
{
	return InterlockedExchange(flag, val ? 1L : 0L) != 0L;
}
typedef CRITICAL_SECTION rtx_mutex_t;
static inline void rtx_mutex_init(rtx_mutex_t *m) { InitializeCriticalSection(m); }
static inline void rtx_mutex_destroy(rtx_mutex_t *m) { DeleteCriticalSection(m); }
static inline void rtx_mutex_lock(rtx_mutex_t *m) { EnterCriticalSection(m); }
static inline void rtx_mutex_unlock(rtx_mutex_t *m) { LeaveCriticalSection(m); }
#else
#include <stdatomic.h>
#include <pthread.h>
typedef _Atomic bool rtx_atomic_flag_t;
static inline void rtx_atomic_set(rtx_atomic_flag_t *flag, bool val)
{
	atomic_store(flag, val);
}
static inline bool rtx_atomic_get(const rtx_atomic_flag_t *flag)
{
	return atomic_load((_Atomic bool *)flag);
}
static inline bool rtx_atomic_swap(rtx_atomic_flag_t *flag, bool val)
{
	return atomic_exchange(flag, val);
}
typedef pthread_mutex_t rtx_mutex_t;
static inline void rtx_mutex_init(rtx_mutex_t *m) { pthread_mutex_init(m, NULL); }
static inline void rtx_mutex_destroy(rtx_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void rtx_mutex_lock(rtx_mutex_t *m) { pthread_mutex_lock(m); }
static inline void rtx_mutex_unlock(rtx_mutex_t *m) { pthread_mutex_unlock(m); }
#endif

#ifdef __APPLE__
#include "mac/metalfx-scaler.h"
#endif

#include "plugin-support.h"
#include "scale-utils.h"

#define do_log(level, format, ...) obs_log(level, format, ##__VA_ARGS__)
#define warn(format, ...) do_log(LOG_WARNING, format, ##__VA_ARGS__)
#define info(format, ...) do_log(LOG_INFO, format, ##__VA_ARGS__)
#define error(format, ...) do_log(LOG_ERROR, format, ##__VA_ARGS__)

#if defined(_DEBUG) || defined(DEBUG)
#define debug(format, ...) do_log(LOG_DEBUG, format, ##__VA_ARGS__)
#else
#define debug(format, ...) ((void)0)
#endif

/* ---------------- Settings Keys ---------------- */

#define S_TYPE              "type"
#define S_PRESET            "preset"
#define S_PRESET_CUSTOM     0
#define S_PRESET_CAM_NAT    1
#define S_PRESET_CAM_CRISP  2
#define S_PRESET_CAM_LOWLT  3
#define S_PRESET_COMPRESSED 4
#define S_PRESET_GAME_UI    5
#define S_SHOW_ADVANCED     "show_advanced"
#define S_GRP_NOISE_CLARITY "grp_noise_clarity"
#define S_GRP_DETAIL        "grp_detail"
#define S_GRP_DIAG_BACKEND  "grp_diag_backend"
#define S_ENABLE_TRUEHDR    "truehdr"
#define S_PRESERVE_ALPHA    "preserve_alpha"
#define S_CAMERA_DENOISE    "camera_denoise"
#define S_CLARITY           "clarity"
#define S_DETAIL_CONTROL    "detail_control"
#define S_DETAIL_BLEND      "detail_blend"
#define S_DETAIL_CORE       "detail_core"
#define S_OVERSHOOT_LIMIT   "overshoot_limit"
#define S_BACKPROJ_STRENGTH "backproj_strength"
#define S_SKIN_PROTECT      "skin_protect"
#define S_CHROMA_BICUBIC    "chroma_bicubic"
#define S_COMPARE_SPLIT     "compare_split"
#define S_DIAG_MODE         "diag_mode"
#define S_DIAG_OFF          0
#define S_DIAG_DIFF5        1
#define S_DIAG_OVERSHOOT    2
#define S_DIAG_SKIN_MASK    3
#define S_ENABLE_AR         "ar"
#define S_MODE_AR           "ar_mode"
#define S_MODE_SR           "sr_mode"
#define S_MODE_WEAK         0
#define S_MODE_STRONG       1
#define S_MODE_DEFAULT      S_MODE_STRONG

#define S_SCALE             "scale"
#define S_SCALE_DEFAULT     S_SCALE_2x
#define S_CUSTOM_WIDTH      "custom_width"
#define S_CUSTOM_HEIGHT     "custom_height"

#define S_STRENGTH          "strength"
#define S_STRENGTH_DEFAULT  0.45f

#define S_VALID_TARGET       "target_valid"
#define S_VSR_INACTIVE_WARN  "warning_vsr_inactive"
#define S_INVALID_ERROR      "error_invalid"
#define S_INVALID_WARNING_AR "warning_ar"
#define S_INVALID_WARNING_SR "warning_sr"
#define S_PROPS_VERIFY       "verify"

/* ---------------- Localized Text ---------------- */

#define MT_ obs_module_text
#define TEXT_OBS_FILTER_NAME     MT_("NVIDIASuperResolutionFilter")
#define TEXT_FILTER              MT_("SuperResolution.Filter")
#define TEXT_FILTER_NONE         MT_("SuperResolution.Filter.None")
#define TEXT_FILTER_D3D11_VSR    MT_("SuperResolution.Filter.D3D11VSR")
#define TEXT_FILTER_SR           MT_("SuperResolution.Filter.SuperRes")
#define TEXT_FILTER_UP           MT_("SuperResolution.Filter.Upscaling")
#define TEXT_FILTER_NIS          MT_("SuperResolution.Filter.NISShader")
#define TEXT_FILTER_FSRCNNX      MT_("SuperResolution.Filter.FSRCNNX")
#define TEXT_FILTER_FSRCNNX16    MT_("SuperResolution.Filter.FSRCNNX16")
#define TEXT_FILTER_ARTCNN       MT_("SuperResolution.Filter.ArtCNN")
#define TEXT_FILTER_METALFX      MT_("SuperResolution.Filter.MetalFX")
#define TEXT_FILTER_DESC         MT_("SuperResolution.Filter.Desc")
#define TEXT_PRESET              MT_("SuperResolution.Preset")
#define TEXT_PRESET_DESC         MT_("SuperResolution.Preset.Desc")
#define TEXT_PRESET_CUSTOM       MT_("SuperResolution.Preset.Custom")
#define TEXT_PRESET_CAM_NAT      MT_("SuperResolution.Preset.CameraNatural")
#define TEXT_PRESET_CAM_CRISP    MT_("SuperResolution.Preset.CameraCrisp")
#define TEXT_PRESET_CAM_LOWLT    MT_("SuperResolution.Preset.CameraLowLight")
#define TEXT_PRESET_COMPRESSED   MT_("SuperResolution.Preset.Compressed")
#define TEXT_PRESET_GAME_UI      MT_("SuperResolution.Preset.GameUI")
#define TEXT_CAMERA_DENOISE      MT_("SuperResolution.CameraDenoise")
#define TEXT_CAMERA_DENOISE_DESC MT_("SuperResolution.CameraDenoise.Desc")
#define TEXT_CLARITY             MT_("SuperResolution.Clarity")
#define TEXT_CLARITY_DESC        MT_("SuperResolution.Clarity.Desc")
#define TEXT_SHOW_ADVANCED       MT_("SuperResolution.ShowAdvanced")
#define TEXT_SHOW_ADVANCED_DESC  MT_("SuperResolution.ShowAdvanced.Desc")
#define TEXT_GRP_NOISE_CLARITY   MT_("SuperResolution.Group.NoiseClarity")
#define TEXT_GRP_DETAIL          MT_("SuperResolution.Group.Detail")
#define TEXT_GRP_DIAG_BACKEND    MT_("SuperResolution.Group.DiagBackend")
#define TEXT_TRUEHDR             MT_("SuperResolution.TrueHDR")
#define TEXT_TRUEHDR_DESC        MT_("SuperResolution.TrueHDR.Desc")
#define TEXT_PRESERVE_ALPHA      MT_("SuperResolution.PreserveAlpha")
#define TEXT_PRESERVE_ALPHA_DESC MT_("SuperResolution.PreserveAlpha.Desc")
#define TEXT_DETAIL_CONTROL      MT_("SuperResolution.DetailControl")
#define TEXT_DETAIL_CONTROL_DESC MT_("SuperResolution.DetailControl.Desc")
#define TEXT_DETAIL_BLEND        MT_("SuperResolution.DetailBlend")
#define TEXT_DETAIL_BLEND_DESC   MT_("SuperResolution.DetailBlend.Desc")
#define TEXT_DETAIL_CORE         MT_("SuperResolution.DetailCore")
#define TEXT_DETAIL_CORE_DESC    MT_("SuperResolution.DetailCore.Desc")
#define TEXT_OVERSHOOT_LIMIT      MT_("SuperResolution.OvershootLimit")
#define TEXT_OVERSHOOT_LIMIT_DESC MT_("SuperResolution.OvershootLimit.Desc")
#define TEXT_BACKPROJ             MT_("SuperResolution.BackProj")
#define TEXT_BACKPROJ_DESC        MT_("SuperResolution.BackProj.Desc")
#define TEXT_SKIN_PROTECT         MT_("SuperResolution.SkinProtect")
#define TEXT_SKIN_PROTECT_DESC    MT_("SuperResolution.SkinProtect.Desc")
#define TEXT_CHROMA_BICUBIC       MT_("SuperResolution.ChromaBicubic")
#define TEXT_CHROMA_BICUBIC_DESC  MT_("SuperResolution.ChromaBicubic.Desc")
#define TEXT_COMPARE_SPLIT        MT_("SuperResolution.CompareSplit")
#define TEXT_COMPARE_SPLIT_DESC   MT_("SuperResolution.CompareSplit.Desc")
#define TEXT_DIAG_MODE            MT_("SuperResolution.DiagMode")
#define TEXT_DIAG_MODE_DESC       MT_("SuperResolution.DiagMode.Desc")
#define TEXT_DIAG_OFF             MT_("SuperResolution.DiagMode.Off")
#define TEXT_DIAG_DIFF5           MT_("SuperResolution.DiagMode.Diff5")
#define TEXT_DIAG_OVERSHOOT       MT_("SuperResolution.DiagMode.Overshoot")
#define TEXT_DIAG_SKIN_MASK       MT_("SuperResolution.DiagMode.SkinMask")
#define TEXT_VSR_INACTIVE_WARN   MT_("SuperResolution.VSRInactiveWarn")
#define TEXT_SR_MODE             MT_("SuperResolution.SRMode")
#define TEXT_SR_MODE_WEAK        MT_("SuperResolution.SRMode.Weak")
#define TEXT_SR_MODE_STRONG      MT_("SuperResolution.SRMode.Strong")
#define TEXT_SR_MODE_DESC        MT_("SuperResolution.SRMode.Desc")
#define TEXT_AR                  MT_("SuperResolution.AR")
#define TEXT_AR_DESC             MT_("SuperResolution.ARDesc")
#define TEXT_AR_MODE             MT_("SuperResolution.ARMode")
#define TEXT_AR_MODE_WEAK        MT_("SuperResolution.ARMode.Weak")
#define TEXT_AR_MODE_STRONG      MT_("SuperResolution.ARMode.Strong")
#define TEXT_AR_MODE_DESC        MT_("SuperResolution.ARMode.Desc")
#define TEXT_UP_STRENGTH         MT_("SuperResolution.Strength")
#define TEXT_SCALE               MT_("SuperResolution.Scale")
#define TEXT_SCALE_NONE          MT_("SuperResolution.Scale.None")
#define TEXT_SCALE_SIZE_133x     MT_("SuperResolution.Scale.133")
#define TEXT_SCALE_SIZE_15x      MT_("SuperResolution.Scale.15")
#define TEXT_SCALE_SIZE_2x       MT_("SuperResolution.Scale.2")
#define TEXT_SCALE_SIZE_3x       MT_("SuperResolution.Scale.3")
#define TEXT_SCALE_SIZE_4x       MT_("SuperResolution.Scale.4")
#define TEXT_SCALE_1080P         MT_("SuperResolution.Scale.1080p")
#define TEXT_SCALE_1440P         MT_("SuperResolution.Scale.1440p")
#define TEXT_SCALE_2160P         MT_("SuperResolution.Scale.2160p")
#define TEXT_SCALE_CUSTOM        MT_("SuperResolution.Scale.Custom")
#define TEXT_CUSTOM_WIDTH        MT_("SuperResolution.CustomWidth")
#define TEXT_CUSTOM_HEIGHT       MT_("SuperResolution.CustomHeight")
#define TEXT_VALID_TARGET        MT_("SuperResolution.Valid")
#define TEXT_INVALID_ERROR       MT_("SuperResolution.Invalid")
#define TEXT_INVALID_WARNING_AR  MT_("SuperResolution.InvalidAR")
#define TEXT_INVALID_WARNING_SR  MT_("SuperResolution.InvalidSR")
#define TEXT_BUTTON_VERIFY       MT_("SuperResolution.Verify")

/* ---------------- Global Module Capabilities ---------------- */

#ifdef _WIN32
static bool g_nvvfx_loaded = false;
static bool g_nvvfx_supports_up = false;
static rtx_atomic_flag_t g_d3d11_vsr_supported = 0;
#endif
static bool g_nvvfx_supports_ar = false;
static bool g_nvvfx_supports_sr = false;
static rtx_atomic_flag_t g_d3d11_vsr_ai_verified = 0;
static rtx_atomic_flag_t g_d3d11_truehdr_supported = 0;
#ifdef __APPLE__
static bool g_metalfx_supported = false;
#endif
static char g_gpu_name[128] = "Unknown GPU";

static inline float get_safe_sdr_white_level(void)
{
	float w = obs_get_video_sdr_white_level();
	return (w >= 80.0f) ? w : 80.0f;
}

static inline void unbind_obs_ps_textures(void)
{
	for (int i = 0; i < 8; ++i)
		gs_load_texture(NULL, i);
}

/* ---------------- Filter Instance Struct ---------------- */

enum output_tex_kind {
	OUT_TEX_UNORM_SRGB = 0, /* GS_RGBA_UNORM / GS_BGRA_UNORM (sRGB encoded) */
	OUT_TEX_HDR_LINEAR = 1, /* GS_RGBA16F (linear Rec.709 HDR passthrough) */
	OUT_TEX_HDR_PQ     = 2  /* GS_R10G10B10A2 (ST.2084 PQ Rec.2020 from TrueHDR) */
};

struct nv_sr_settings {
	int type;
	int preset;
	int scale;
	uint32_t custom_w;
	uint32_t custom_h;
	bool enable_truehdr;
	bool preserve_alpha;
	float camera_denoise;
	float clarity;
	bool detail_control;
	float detail_blend;
	float detail_core;
	float overshoot_limit;
	float backproj_strength;
	float skin_protect;
	bool chroma_bicubic;
	float compare_split;
	int diag_mode;
	bool apply_ar;
	int ar_mode;
	int sr_mode;
	float strength;
};

struct nv_superresolution_data {
	rtx_atomic_flag_t processing_stopped;
	rtx_atomic_flag_t got_new_frame;
	rtx_atomic_flag_t reactivated;
	rtx_atomic_flag_t vsr_live_active;
	rtx_atomic_flag_t ui_invalid_sr;
	rtx_atomic_flag_t ui_invalid_ar;
	rtx_mutex_t settings_mutex;
	struct nv_sr_settings pending;
	bool settings_dirty;
	bool post_params_dirty;
	obs_source_t *context;

	bool processed_frame;
	bool has_valid_output;
	bool done_initial_render;
	bool is_target_valid;
	bool invalid_ar_size;
	bool invalid_sr_size;
	bool show_size_error;
	bool are_images_allocated;
	bool destroying;
	uint32_t vsr_err_count;

	/* Active user settings (owned exclusively by graphics thread after sync_pending_settings) */
	int type;
	int preset;
	int scale;
	uint32_t custom_w;
	uint32_t custom_h;
	bool enable_truehdr;
	bool preserve_alpha;
	float camera_denoise;
	float clarity;
	bool detail_control;
	float detail_blend;
	float detail_core;
	float overshoot_limit;
	float backproj_strength;
	float skin_protect;
	bool chroma_bicubic;
	float compare_split;
	int diag_mode;
	bool apply_ar;
	int ar_mode;
	int sr_mode;
	float strength;

	/* Dirty / rebuild flags */
	bool destroy_ar;
	bool destroy_sr;
	bool reload_ar_fx;
	bool reload_sr_fx;
	bool reconfigure_hw_scaler;

	/* Dimensions */
	uint32_t target_width;
	uint32_t target_height;
	uint32_t width;
	uint32_t height;
	uint32_t out_width;
	uint32_t out_height;
	enum gs_color_space space;
	enum output_tex_kind out_tex_kind;

#ifdef _WIN32
	/* Native D3D11 VSR / TrueHDR backend */
	d3d11_vsr_ctx_t *d3d11_vsr;

	/* NVIDIA Maxine VFX SDK state */
	NvVFX_Handle sr_handle;
	NvVFX_Handle ar_handle;
	CUstream stream;

	NvCVImage *src_img;
	NvCVImage *ar_out_img;
	NvCVImage *dst_img;

	NvCVImage *gpu_ar_src_img;
	NvCVImage *gpu_ar_dst_img;
	NvCVImage *gpu_sr_src_img;
	NvCVImage *gpu_sr_dst_img;
	NvCVImage *gpu_staging_img;
	NvCVImage *gpu_dst_tmp_img;
#endif

#ifdef __APPLE__
	metalfx_ctx_t *metalfx;
#endif

	/* OBS Graphics Resources */
	gs_effect_t *effect;
	gs_effect_t *nis_effect;
	gs_effect_t *fsrcnnx_effect;
	gs_effect_t *fsrcnnx16_effect;
	gs_effect_t *artcnn_effect;
	bool tried_nis_effect;
	bool tried_fx_effect;
	bool tried_fx16_effect;
	bool tried_art_effect;

	gs_texrender_t *render;
	gs_texrender_t *render_unorm;
	gs_texrender_t *denoise_render;
	gs_texrender_t *enhance_render;
	bool enhance_valid;
	gs_texrender_t *nis_upscale_render;
	gs_texrender_t *nis_sharpen_render;
	gs_texrender_t *bp_down_render;
	gs_texrender_t *bp_stats_render;
	bool bp_valid;
	gs_texrender_t *orig_bounds_render;
	bool orig_bounds_valid;

	/* FSRCNNX 8ch / 16ch FP16 CNN ping-pong feature maps + 2x/final outputs */
	gs_texrender_t *fx_luma;
	gs_texrender_t *fx_feat1;
	gs_texrender_t *fx_feat2;
	gs_texrender_t *fx_feat3;
	gs_texrender_t *fx_feat4;
	gs_texrender_t *fx_m1;
	gs_texrender_t *fx_m2;
	gs_texrender_t *fx_m3;
	gs_texrender_t *fx_m4;
	gs_texrender_t *fx_m5;
	gs_texrender_t *fx_m6;
	gs_texrender_t *fx_m7;
	gs_texrender_t *fx_m8;
	gs_texrender_t *fx_out2x;
	gs_texrender_t *fx_final;
	bool fx_used_final;

	gs_texture_t *ar_texture;
	gs_texture_t *scaled_texture; /* Used by Maxine, D3D11 VSR, and MetalFX */

	gs_eparam_t *image_param;
	gs_eparam_t *upscaled_param;
	gs_eparam_t *alpha_source_param;
	gs_eparam_t *backproj_stats_param;
	gs_eparam_t *orig_bounds_param;
	gs_eparam_t *src_size_param;
	gs_eparam_t *inv_src_size_param;
	gs_eparam_t *inv_dst_size_param;
	gs_eparam_t *multiplier_param;
	gs_eparam_t *sdr_white_param;
	gs_eparam_t *preserve_alpha_param;
	gs_eparam_t *detail_blend_param;
	gs_eparam_t *detail_control_param;
	gs_eparam_t *detail_core_param;
	gs_eparam_t *overshoot_limit_param;
	gs_eparam_t *backproj_strength_param;
	gs_eparam_t *skin_protect_param;
	gs_eparam_t *denoise_strength_param;
	gs_eparam_t *sharpen_strength_param;
	gs_eparam_t *clarity_strength_param;
	gs_eparam_t *fused_enhance_param;
	gs_eparam_t *use_orig_bounds_param;
	gs_eparam_t *bounds_in_linear_param;
	gs_eparam_t *compare_split_param;
	gs_eparam_t *diag_mode_param;

	gs_eparam_t *nis_image_param;
	gs_eparam_t *nis_inv_src_param;
	gs_eparam_t *nis_inv_dst_param;
	gs_eparam_t *nis_sharpness_param;

	gs_eparam_t *fx_tex0_param;
	gs_eparam_t *fx_tex1_param;
	gs_eparam_t *fx_tex2_param;
	gs_eparam_t *fx_src_size_param;
	gs_eparam_t *fx_inv_src_param;
	gs_eparam_t *fx_inv_dst_param;
	gs_eparam_t *fx_sharpness_param;
	gs_eparam_t *fx_chroma_bicubic_param;

	gs_eparam_t *fx16_tex0_param;
	gs_eparam_t *fx16_tex1_param;
	gs_eparam_t *fx16_tex2_param;
	gs_eparam_t *fx16_tex3_param;
	gs_eparam_t *fx16_tex4_param;
	gs_eparam_t *fx16_src_size_param;
	gs_eparam_t *fx16_inv_src_param;
	gs_eparam_t *fx16_inv_dst_param;
	gs_eparam_t *fx16_sharpness_param;
	gs_eparam_t *fx16_chroma_bicubic_param;

	gs_eparam_t *art_tex0_param;
	gs_eparam_t *art_tex1_param;
	gs_eparam_t *art_tex2_param;
	gs_eparam_t *art_tex3_param;
	gs_eparam_t *art_tex4_param;
	gs_eparam_t *art_src_size_param;
	gs_eparam_t *art_inv_src_param;
	gs_eparam_t *art_inv_dst_param;
	gs_eparam_t *art_chroma_bicubic_param;
};

/* ---------------- Windows Maxine Helpers ---------------- */

#ifdef _WIN32

#define NV_CHECK(vfxErr, msg, filter, ...)                                                     \
	do {                                                                                   \
		if (NVCV_SUCCESS != (vfxErr)) {                                                \
			const char *_err = NvCV_GetErrorStringFromCode(vfxErr);                \
			error(msg, ##__VA_ARGS__);                                             \
			error("NvVFX Error %i: %s", (int)(vfxErr), _err ? _err : "unknown");   \
			rtx_atomic_set(&(filter)->processing_stopped, true);                   \
			return false;                                                          \
		}                                                                              \
	} while (0)

#define NV_CHECK_NR(vfxErr, msg, ...)                                                          \
	do {                                                                                   \
		if (NVCV_SUCCESS != (vfxErr)) {                                                \
			const char *_err = NvCV_GetErrorStringFromCode(vfxErr);                \
			warn(msg, ##__VA_ARGS__);                                              \
			warn("NvVFX Warning %i: %s", (int)(vfxErr), _err ? _err : "unknown");  \
		}                                                                              \
	} while (0)

static void destroy_d3d11_nvcv_wrapper(NvCVImage **img)
{
	if (img && *img) {
		NvCVImage_Dealloc(*img);
		bfree(*img);
		*img = NULL;
	}
}

static void destroy_gpu_nvcv_image(NvCVImage **img)
{
	if (img && *img) {
		NvCVImage_Destroy(*img);
		*img = NULL;
	}
}

static void destroy_nvfx_bundle(NvVFX_Handle *fx, NvCVImage **src, NvCVImage **dst)
{
	destroy_gpu_nvcv_image(src);
	destroy_gpu_nvcv_image(dst);
	if (fx && *fx) {
		NvVFX_DestroyEffect(*fx);
		*fx = NULL;
	}
}

static bool wrap_d3d11_texture(struct nv_superresolution_data *filter, NvCVImage **out_img,
			       gs_texture_t *texture)
{
	if (!texture)
		return false;

	ID3D11Texture2D *d11tex = (ID3D11Texture2D *)gs_texture_get_obj(texture);
	if (!d11tex) {
		error("Couldn't retrieve ID3D11Texture2D from gs_texture");
		return false;
	}

	destroy_d3d11_nvcv_wrapper(out_img);

	NvCVImage *im = (NvCVImage *)bzalloc(sizeof(NvCVImage));
	if (!im)
		return false;

	(void)NvCVImage_Alloc(im, 0, 0, NVCV_FORMAT_UNKNOWN, NVCV_TYPE_UNKNOWN, 0, 0, 0);

	NvCV_Status err = NvCVImage_InitFromD3D11Texture(im, d11tex);
	if (err != NVCV_SUCCESS) {
		bfree(im);
		NV_CHECK(err, "Error wrapping ID3D11Texture2D in NvCVImage", filter);
	}

	*out_img = im;
	return true;
}

static bool alloc_gpu_nvcv_image(struct nv_superresolution_data *filter, NvCVImage **buf,
				 uint32_t w, uint32_t h, uint32_t max_w, uint32_t max_h,
				 NvCVImage_PixelFormat fmt, NvCVImage_ComponentType comp,
				 unsigned layout, unsigned alignment)
{
	uint32_t alloc_w = (max_w > w) ? max_w : w;
	uint32_t alloc_h = (max_h > h) ? max_h : h;
	NvCV_Status err;

	if (*buf != NULL) {
		err = NvCVImage_Realloc(*buf, alloc_w, alloc_h, fmt, comp, layout, NVCV_GPU, alignment);
		NV_CHECK(err, "Failed to reallocate GPU NvCVImage (%ux%u)", filter, alloc_w, alloc_h);
	} else {
		err = NvCVImage_Create(alloc_w, alloc_h, fmt, comp, layout, NVCV_GPU, alignment, buf);
		NV_CHECK(err, "Failed to create GPU NvCVImage (%ux%u)", filter, alloc_w, alloc_h);
	}

	if (alloc_w != w || alloc_h != h) {
		err = NvCVImage_Realloc(*buf, w, h, fmt, comp, layout, NVCV_GPU, alignment);
		NV_CHECK(err, "Failed to shrink staging GPU NvCVImage (%ux%u)", filter, w, h);
	}

	return true;
}

static bool ensure_cuda_stream(struct nv_superresolution_data *filter)
{
	if (!g_nvvfx_loaded)
		return false;
	if (filter->stream)
		return true;

	NvCV_Status err = NvVFX_CudaStreamCreate(&filter->stream);
	NV_CHECK(err, "Failed to create NvVFX CUDA stream", filter);
	return true;
}

static bool create_nvfx_handle(struct nv_superresolution_data *filter, NvVFX_Handle *handle,
			       NvVFX_EffectSelector fx)
{
	if (!ensure_cuda_stream(filter))
		return false;

	if (*handle) {
		NvVFX_DestroyEffect(*handle);
		*handle = NULL;
	}

	NvCV_Status err = NvVFX_CreateEffect(fx, handle);
	NV_CHECK(err, "Error creating NvVFX effect '%s'", filter, fx);

	bool needs_model_dir = (strcmp(fx, NVVFX_FX_ARTIFACT_REDUCTION) == 0) ||
			       (strcmp(fx, NVVFX_FX_SUPER_RES) == 0);
	if (needs_model_dir) {
		char model_dir[MAX_PATH] = {0};
		if (!rtx_get_maxine_model_dir(model_dir, sizeof(model_dir))) {
			error("Failed to resolve NVIDIA Video Effects model directory");
			rtx_atomic_set(&filter->processing_stopped, true);
			return false;
		}
		err = NvVFX_SetString(*handle, NVVFX_MODEL_DIRECTORY, model_dir);
		NV_CHECK(err, "Error setting NvVFX model directory [%s]", filter, model_dir);
	}

	err = NvVFX_SetCudaStream(*handle, NVVFX_CUDA_STREAM, filter->stream);
	NV_CHECK(err, "Error setting NvVFX CUDA stream", filter);

	(void)NvVFX_SetU32(*handle, NVVFX_CUDA_GRAPH, 1);
	return true;
}

static bool load_ar_fx(struct nv_superresolution_data *filter)
{
	NvCV_Status err = NvVFX_SetU32(filter->ar_handle, NVVFX_MODE, (unsigned int)filter->ar_mode);
	NV_CHECK_NR(err, "Failed to set AR mode");

	err = NvVFX_SetImage(filter->ar_handle, NVVFX_INPUT_IMAGE, filter->gpu_ar_src_img);
	NV_CHECK(err, "Failed to set AR input image", filter);

	err = NvVFX_SetImage(filter->ar_handle, NVVFX_OUTPUT_IMAGE, filter->gpu_ar_dst_img);
	NV_CHECK(err, "Failed to set AR output image", filter);

	err = NvVFX_Load(filter->ar_handle);
	bool ok = (err == NVCV_SUCCESS);
	if (!ok && err != NVCV_ERR_RESOLUTION) {
		error("Failed to load NvVFX AR effect %i: %s", (int)err, NvCV_GetErrorStringFromCode(err));
		rtx_atomic_set(&filter->processing_stopped, true);
	}

	filter->invalid_ar_size = !ok;
	filter->reload_ar_fx = false;
	return ok;
}

static bool load_sr_fx(struct nv_superresolution_data *filter)
{
	NvCV_Status err;
	if (filter->type == S_TYPE_UP) {
		err = NvVFX_SetF32(filter->sr_handle, NVVFX_STRENGTH, filter->strength);
		NV_CHECK_NR(err, "Failed to set Maxine Upscale sharpening strength");
	} else if (filter->type == S_TYPE_SR) {
		err = NvVFX_SetU32(filter->sr_handle, NVVFX_MODE, (unsigned int)filter->sr_mode);
		NV_CHECK_NR(err, "Failed to set Maxine SR mode");
	}

	err = NvVFX_SetImage(filter->sr_handle, NVVFX_INPUT_IMAGE, filter->gpu_sr_src_img);
	NV_CHECK(err, "Failed to set Maxine SR/Upscale input image", filter);

	err = NvVFX_SetImage(filter->sr_handle, NVVFX_OUTPUT_IMAGE, filter->gpu_sr_dst_img);
	NV_CHECK(err, "Failed to set Maxine SR/Upscale output image", filter);

	err = NvVFX_Load(filter->sr_handle);
	bool ok = (err == NVCV_SUCCESS);
	if (!ok && err != NVCV_ERR_RESOLUTION) {
		error("Failed to load NvVFX SR/Upscale effect %i: %s", (int)err,
		      NvCV_GetErrorStringFromCode(err));
		rtx_atomic_set(&filter->processing_stopped, true);
	}

	filter->invalid_sr_size = !ok;
	filter->reload_sr_fx = false;
	return ok;
}

#endif /* _WIN32 */

#ifdef _WIN32
static bool use_maxine_upscaler(const struct nv_superresolution_data *filter)
{
	return (filter->type == S_TYPE_SR || filter->type == S_TYPE_UP);
}

static bool use_any_maxine(const struct nv_superresolution_data *filter)
{
	return g_nvvfx_loaded && (filter->apply_ar || use_maxine_upscaler(filter));
}
#endif

static bool initialize_fx(struct nv_superresolution_data *filter)
{
#ifdef _WIN32
	if (filter->apply_ar && g_nvvfx_supports_ar && !filter->ar_handle) {
		if (!create_nvfx_handle(filter, &filter->ar_handle, NVVFX_FX_ARTIFACT_REDUCTION))
			return false;
		filter->are_images_allocated = false;
		filter->reload_ar_fx = true;
	}

	if (use_maxine_upscaler(filter) && g_nvvfx_loaded && !filter->sr_handle) {
		NvVFX_EffectSelector sel =
			(filter->type == S_TYPE_SR) ? NVVFX_FX_SUPER_RES : NVVFX_FX_SR_UPSCALE;
		if (!create_nvfx_handle(filter, &filter->sr_handle, sel))
			return false;
		filter->are_images_allocated = false;
		filter->reload_sr_fx = true;
	}
#else
	UNUSED_PARAMETER(filter);
#endif
	return true;
}

/* ---------------- Texture & Buffer Allocation ---------------- */

static enum output_tex_kind decide_output_tex_kind(const struct nv_superresolution_data *filter)
{
	bool input_is_hdr = (filter->space == GS_CS_709_EXTENDED || filter->space == GS_CS_709_SCRGB);

	if (filter->type == S_TYPE_D3D11_VSR) {
		if (filter->enable_truehdr && rtx_atomic_get(&g_d3d11_truehdr_supported) && !input_is_hdr)
			return OUT_TEX_HDR_PQ;
		/*
		 * Note: NVIDIA D3D11 VideoProcessor does NOT support DXGI_FORMAT_R16G16B16A16_FLOAT
		 * as an input surface (CheckVideoProcessorFormat reports OUTPUT-only).
		 * Always feed concrete 8-bit UNORM sRGB (tonemapped via render_unorm if HDR) to D3D11 VSR.
		 */
		return OUT_TEX_UNORM_SRGB;
	} else if (filter->type == S_TYPE_NIS_SHADER || filter->type == S_TYPE_METALFX) {
		if (input_is_hdr && !filter->apply_ar)
			return OUT_TEX_HDR_LINEAR;
	}
	return OUT_TEX_UNORM_SRGB;
}

/* Clears all gs_effect texture params to NULL before destroying textures to prevent libobs UAF */
static void clear_effect_texture_params(struct nv_superresolution_data *filter)
{
	if (!filter)
		return;
	if (filter->image_param)
		gs_effect_set_texture(filter->image_param, NULL);
	if (filter->upscaled_param)
		gs_effect_set_texture(filter->upscaled_param, NULL);
	if (filter->alpha_source_param)
		gs_effect_set_texture(filter->alpha_source_param, NULL);
	if (filter->backproj_stats_param)
		gs_effect_set_texture(filter->backproj_stats_param, NULL);
	if (filter->orig_bounds_param)
		gs_effect_set_texture(filter->orig_bounds_param, NULL);

	if (filter->nis_image_param)
		gs_effect_set_texture(filter->nis_image_param, NULL);

	if (filter->fx_tex0_param)
		gs_effect_set_texture(filter->fx_tex0_param, NULL);
	if (filter->fx_tex1_param)
		gs_effect_set_texture(filter->fx_tex1_param, NULL);
	if (filter->fx_tex2_param)
		gs_effect_set_texture(filter->fx_tex2_param, NULL);

	if (filter->fx16_tex0_param)
		gs_effect_set_texture(filter->fx16_tex0_param, NULL);
	if (filter->fx16_tex1_param)
		gs_effect_set_texture(filter->fx16_tex1_param, NULL);
	if (filter->fx16_tex2_param)
		gs_effect_set_texture(filter->fx16_tex2_param, NULL);
	if (filter->fx16_tex3_param)
		gs_effect_set_texture(filter->fx16_tex3_param, NULL);
	if (filter->fx16_tex4_param)
		gs_effect_set_texture(filter->fx16_tex4_param, NULL);

	if (filter->art_tex0_param)
		gs_effect_set_texture(filter->art_tex0_param, NULL);
	if (filter->art_tex1_param)
		gs_effect_set_texture(filter->art_tex1_param, NULL);
	if (filter->art_tex2_param)
		gs_effect_set_texture(filter->art_tex2_param, NULL);
	if (filter->art_tex3_param)
		gs_effect_set_texture(filter->art_tex3_param, NULL);
	if (filter->art_tex4_param)
		gs_effect_set_texture(filter->art_tex4_param, NULL);

	unbind_obs_ps_textures();
}

static void destroy_fsrcnnx_texrenders(struct nv_superresolution_data *filter)
{
	gs_texrender_t **rts[] = {
		&filter->fx_luma,  &filter->fx_feat1, &filter->fx_feat2,
		&filter->fx_feat3, &filter->fx_feat4,
		&filter->fx_m1,    &filter->fx_m2,    &filter->fx_m3,
		&filter->fx_m4,    &filter->fx_m5,    &filter->fx_m6,
		&filter->fx_m7,    &filter->fx_m8,
		&filter->fx_out2x, &filter->fx_final,
	};
	for (size_t i = 0; i < OBS_COUNTOF(rts); ++i) {
		if (*rts[i]) {
			gs_texrender_destroy(*rts[i]);
			*rts[i] = NULL;
		}
	}
	filter->fx_used_final = false;
}

static bool alloc_obs_textures(struct nv_superresolution_data *filter)
{
	/* Clear effect texture bindings FIRST so libobs never dereferences freed gs_texture_t* */
	clear_effect_texture_params(filter);

#ifdef _WIN32
	/*
	 * CRITICAL CUDA-D3D11 ordering: unregister ALL NvCVImage D3D11 wrappers BEFORE destroying
	 * render_unorm, ar_texture, or scaled_texture!
	 */
	destroy_d3d11_nvcv_wrapper(&filter->src_img);
	destroy_d3d11_nvcv_wrapper(&filter->ar_out_img);
	destroy_d3d11_nvcv_wrapper(&filter->dst_img);

	/* Release D3D11 VSR context immediately when switching away (frees ~257MB & hardware VSR slot) */
	if (filter->d3d11_vsr) {
		if (filter->type != S_TYPE_D3D11_VSR) {
			d3d11_vsr_destroy(filter->d3d11_vsr);
			filter->d3d11_vsr = NULL;
			rtx_atomic_set(&filter->vsr_live_active, false);
		} else {
			d3d11_vsr_reset_views(filter->d3d11_vsr);
		}
	}

	/* Release Maxine VRAM & CUDA stream when no longer using any Maxine feature */
	if (g_nvvfx_loaded && !use_any_maxine(filter)) {
		destroy_nvfx_bundle(&filter->ar_handle, &filter->gpu_ar_src_img, &filter->gpu_ar_dst_img);
		destroy_nvfx_bundle(&filter->sr_handle, &filter->gpu_sr_src_img, &filter->gpu_sr_dst_img);
		destroy_gpu_nvcv_image(&filter->gpu_dst_tmp_img);
		destroy_gpu_nvcv_image(&filter->gpu_staging_img);
		if (filter->stream) {
			NvVFX_CudaStreamDestroy(filter->stream);
			filter->stream = NULL;
		}
	}
#endif

#ifdef __APPLE__
	if (filter->metalfx && filter->type != S_TYPE_METALFX) {
		metalfx_destroy(filter->metalfx);
		filter->metalfx = NULL;
	}
#endif

	if (filter->render) {
		gs_texrender_destroy(filter->render);
		filter->render = NULL;
	}
	filter->render = gs_texrender_create(gs_get_format_from_space(filter->space), GS_ZS_NONE);
	if (!filter->render) {
		error("Failed to create render texrender");
		rtx_atomic_set(&filter->processing_stopped, true);
		return false;
	}

	if (filter->render_unorm) {
		gs_texrender_destroy(filter->render_unorm);
		filter->render_unorm = NULL;
	}
	filter->render_unorm = gs_texrender_create(GS_BGRA_UNORM, GS_ZS_NONE);
	if (!filter->render_unorm) {
		error("Failed to create render_unorm texrender");
		rtx_atomic_set(&filter->processing_stopped, true);
		return false;
	}

	if (filter->denoise_render) {
		gs_texrender_destroy(filter->denoise_render);
		filter->denoise_render = NULL;
	}
	if (filter->enhance_render) {
		gs_texrender_destroy(filter->enhance_render);
		filter->enhance_render = NULL;
	}
	filter->enhance_valid = false;
	if (filter->nis_upscale_render) {
		gs_texrender_destroy(filter->nis_upscale_render);
		filter->nis_upscale_render = NULL;
	}
	if (filter->nis_sharpen_render) {
		gs_texrender_destroy(filter->nis_sharpen_render);
		filter->nis_sharpen_render = NULL;
	}
	if (filter->bp_down_render) {
		gs_texrender_destroy(filter->bp_down_render);
		filter->bp_down_render = NULL;
	}
	if (filter->bp_stats_render) {
		gs_texrender_destroy(filter->bp_stats_render);
		filter->bp_stats_render = NULL;
	}
	filter->bp_valid = false;
	if (filter->orig_bounds_render) {
		gs_texrender_destroy(filter->orig_bounds_render);
		filter->orig_bounds_render = NULL;
	}
	filter->orig_bounds_valid = false;
	destroy_fsrcnnx_texrenders(filter);

	if (filter->ar_texture) {
		gs_texture_destroy(filter->ar_texture);
		filter->ar_texture = NULL;
	}
	if (filter->scaled_texture) {
		gs_texture_destroy(filter->scaled_texture);
		filter->scaled_texture = NULL;
	}

#ifdef _WIN32
	if (filter->ar_handle && (filter->type == S_TYPE_D3D11_VSR ||
				  filter->type == S_TYPE_NIS_SHADER ||
				  filter->type == S_TYPE_FSRCNNX ||
				  filter->type == S_TYPE_FSRCNNX16 ||
				  filter->type == S_TYPE_ARTCNN_C4F16)) {
		uint32_t ar_flags = (filter->type == S_TYPE_D3D11_VSR) ? GS_RENDER_TARGET : 0;
		filter->ar_texture = gs_texture_create(filter->width, filter->height, GS_RGBA_UNORM, 1, NULL, ar_flags);
		if (!filter->ar_texture) {
			error("Failed to create intermediate AR output texture");
			rtx_atomic_set(&filter->processing_stopped, true);
			return false;
		}
		if (!wrap_d3d11_texture(filter, &filter->ar_out_img, filter->ar_texture))
			return false;
	}
#endif

	filter->out_tex_kind = decide_output_tex_kind(filter);

	if (filter->type == S_TYPE_NIS_SHADER) {
		enum gs_color_format nis_fmt =
			(filter->out_tex_kind == OUT_TEX_HDR_LINEAR) ? GS_RGBA16F : GS_RGBA_UNORM;
		filter->nis_upscale_render = gs_texrender_create(nis_fmt, GS_ZS_NONE);
		filter->nis_sharpen_render = gs_texrender_create(nis_fmt, GS_ZS_NONE);
		if (!filter->nis_upscale_render || !filter->nis_sharpen_render) {
			error("Failed to create NIS/RCAS shader texrenders");
			rtx_atomic_set(&filter->processing_stopped, true);
			return false;
		}
	} else if (filter->type == S_TYPE_FSRCNNX || filter->type == S_TYPE_FSRCNNX16 ||
		   filter->type == S_TYPE_ARTCNN_C4F16) {
		filter->fx_luma  = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		filter->fx_feat1 = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		filter->fx_feat2 = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		filter->fx_m1    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		filter->fx_m2    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		filter->fx_m3    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		filter->fx_m4    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
		filter->fx_out2x = gs_texrender_create(GS_RGBA_UNORM, GS_ZS_NONE);
		filter->fx_final = gs_texrender_create(GS_RGBA_UNORM, GS_ZS_NONE);
		bool ok = filter->fx_luma && filter->fx_feat1 && filter->fx_feat2 &&
			  filter->fx_m1 && filter->fx_m2 && filter->fx_m3 && filter->fx_m4 &&
			  filter->fx_out2x && filter->fx_final;
		if (ok && (filter->type == S_TYPE_FSRCNNX16 || filter->type == S_TYPE_ARTCNN_C4F16)) {
			filter->fx_feat3 = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
			filter->fx_feat4 = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
			filter->fx_m5    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
			filter->fx_m6    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
			filter->fx_m7    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
			filter->fx_m8    = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
			ok = filter->fx_feat3 && filter->fx_feat4 &&
			     filter->fx_m5 && filter->fx_m6 && filter->fx_m7 && filter->fx_m8;
		}
		if (!ok) {
			error("Failed to create FSRCNNX FP16 neural texrenders");
			destroy_fsrcnnx_texrenders(filter);
			rtx_atomic_set(&filter->processing_stopped, true);
			return false;
		}
	} else {
		enum gs_color_format out_fmt = GS_RGBA_UNORM;
		uint32_t out_flags = 0;

		if (filter->type == S_TYPE_D3D11_VSR) {
			out_flags = GS_RENDER_TARGET;
			if (filter->out_tex_kind == OUT_TEX_HDR_PQ)
				out_fmt = GS_R10G10B10A2;
			else if (filter->out_tex_kind == OUT_TEX_HDR_LINEAR)
				out_fmt = GS_RGBA16F;
			else
				out_fmt = GS_BGRA_UNORM;
		} else if (filter->type == S_TYPE_METALFX) {
			out_flags = GS_RENDER_TARGET;
			out_fmt = (filter->out_tex_kind == OUT_TEX_HDR_LINEAR) ? GS_RGBA16F : GS_BGRA_UNORM;
		} else {
			out_fmt = GS_RGBA_UNORM;
			out_flags = 0;
		}

		filter->scaled_texture = gs_texture_create(filter->out_width, filter->out_height,
							   out_fmt, 1, NULL, out_flags);
		if (!filter->scaled_texture) {
			error("Failed to create scaled_texture (%ux%u, fmt=%d)",
			      filter->out_width, filter->out_height, (int)out_fmt);
			rtx_atomic_set(&filter->processing_stopped, true);
			return false;
		}

#ifdef _WIN32
		if (filter->type != S_TYPE_D3D11_VSR && use_any_maxine(filter)) {
			if (!wrap_d3d11_texture(filter, &filter->dst_img, filter->scaled_texture))
				return false;
		}
#endif
	}

	filter->done_initial_render = false;
	filter->has_valid_output = false;
	filter->vsr_err_count = 0;
	return true;
}

static bool alloc_maxine_buffers(struct nv_superresolution_data *filter)
{
#ifdef _WIN32
	if (!use_any_maxine(filter))
		return true;

	uint32_t max_w = filter->width;
	uint32_t max_h = filter->height;
	bool need_f32_staging = false;

	if (filter->ar_handle) {
		need_f32_staging = true;
		if (!alloc_gpu_nvcv_image(filter, &filter->gpu_ar_src_img, filter->width, filter->height,
					  0, 0, NVCV_BGR, NVCV_F32, NVCV_PLANAR, 1))
			return false;
		if (!alloc_gpu_nvcv_image(filter, &filter->gpu_ar_dst_img, filter->width, filter->height,
					  0, 0, NVCV_BGR, NVCV_F32, NVCV_PLANAR, 1))
			return false;
		filter->reload_ar_fx = true;
	}

	if (filter->sr_handle) {
		if (filter->out_width > max_w)
			max_w = filter->out_width;
		if (filter->out_height > max_h)
			max_h = filter->out_height;

		NvCVImage_PixelFormat fmt = (filter->type == S_TYPE_SR) ? NVCV_BGR : NVCV_RGBA;
		NvCVImage_ComponentType comp = (filter->type == S_TYPE_SR) ? NVCV_F32 : NVCV_U8;
		unsigned layout = (filter->type == S_TYPE_SR) ? NVCV_PLANAR : NVCV_CHUNKY;
		unsigned align = (filter->type == S_TYPE_SR) ? 1u : 32u;

		if (filter->type == S_TYPE_SR)
			need_f32_staging = true;

		if (!alloc_gpu_nvcv_image(filter, &filter->gpu_sr_src_img, filter->width, filter->height,
					  0, 0, fmt, comp, layout, align))
			return false;
		if (!alloc_gpu_nvcv_image(filter, &filter->gpu_sr_dst_img, filter->out_width, filter->out_height,
					  0, 0, fmt, comp, layout, align))
			return false;
		filter->reload_sr_fx = true;
	}

	if (filter->ar_handle || filter->sr_handle) {
		NvCVImage_PixelFormat st_fmt = need_f32_staging ? NVCV_BGR : NVCV_RGBA;
		NvCVImage_ComponentType st_comp = need_f32_staging ? NVCV_F32 : NVCV_U8;
		unsigned st_layout = need_f32_staging ? NVCV_PLANAR : NVCV_CHUNKY;
		unsigned st_align = need_f32_staging ? 1u : 32u;

		if (!alloc_gpu_nvcv_image(filter, &filter->gpu_staging_img, filter->width, filter->height,
					  max_w, max_h, st_fmt, st_comp, st_layout, st_align))
			return false;
	}

	bool need_dst_tmp = (filter->type == S_TYPE_SR) ||
			    (filter->ar_handle && filter->type != S_TYPE_UP);

	if (need_dst_tmp) {
		uint32_t tmp_w = (filter->type == S_TYPE_SR) ? filter->out_width : filter->width;
		uint32_t tmp_h = (filter->type == S_TYPE_SR) ? filter->out_height : filter->height;
		if (!alloc_gpu_nvcv_image(filter, &filter->gpu_dst_tmp_img, tmp_w, tmp_h,
					  0, 0, NVCV_RGBA, NVCV_U8, NVCV_CHUNKY, 0))
			return false;
	} else {
		destroy_gpu_nvcv_image(&filter->gpu_dst_tmp_img);
	}
#else
	UNUSED_PARAMETER(filter);
#endif
	return true;
}

static bool init_all_resources(struct nv_superresolution_data *filter)
{
	if (!alloc_obs_textures(filter))
		return false;

	if (!alloc_maxine_buffers(filter))
		return false;

#ifdef _WIN32
	if (filter->type == S_TYPE_D3D11_VSR) {
		if (!filter->d3d11_vsr) {
			ID3D11Texture2D *d11tex = (ID3D11Texture2D *)gs_texture_get_obj(filter->scaled_texture);
			filter->d3d11_vsr = d3d11_vsr_create_from_texture(d11tex);
			if (!filter->d3d11_vsr) {
				error("Failed to create D3D11 VideoProcessor context from OBS device");
				rtx_atomic_set(&filter->processing_stopped, true);
				return false;
			}
		}
		filter->reconfigure_hw_scaler = true;
	}
#endif

#ifdef __APPLE__
	if (filter->type == S_TYPE_METALFX) {
		if (!filter->metalfx) {
			filter->metalfx = metalfx_create(gs_get_device_type());
			if (!filter->metalfx) {
				error("Failed to create Apple MetalFX Spatial Scaler context");
				rtx_atomic_set(&filter->processing_stopped, true);
				return false;
			}
		}
		filter->reconfigure_hw_scaler = true;
	}
#endif

	filter->are_images_allocated = true;
	rtx_atomic_set(&filter->got_new_frame, true);
	return true;
}

/* ---------------- Processing Pipelines ---------------- */

#ifdef _WIN32
static bool run_maxine_pipeline(struct nv_superresolution_data *filter, NvCVImage *d3d_dst_img)
{
	if (!filter->src_img || !d3d_dst_img)
		return false;

	/* Unbind OBS PS SRV slots before CUDA-D3D11 resource mapping */
	unbind_obs_ps_textures();

	NvCVImage *first_dst = NULL;
	bool first_dst_is_f32 = false;

	if (filter->ar_handle) {
		first_dst = filter->gpu_ar_src_img;
		first_dst_is_f32 = true;
	} else if (filter->sr_handle) {
		first_dst = filter->gpu_sr_src_img;
		first_dst_is_f32 = (filter->type == S_TYPE_SR);
	} else {
		return false;
	}

	NvCV_Status err = NvCVImage_MapResource(filter->src_img, filter->stream);
	NV_CHECK(err, "Error mapping source D3D11 texture", filter);

	float in_scale = rtx_nvcv_transfer_scale(false, first_dst_is_f32);
	err = NvCVImage_Transfer(filter->src_img, first_dst, in_scale, filter->stream, filter->gpu_staging_img);
	NvCV_Status unmap_err = NvCVImage_UnmapResource(filter->src_img, filter->stream);
	NV_CHECK(err, "Error transferring source texture to Maxine input", filter);
	NV_CHECK(unmap_err, "Error unmapping source D3D11 texture", filter);

	if (filter->ar_handle) {
		err = NvVFX_Run(filter->ar_handle, 0);
		NV_CHECK(err, "Error running Maxine Artifact Reduction", filter);

		if (filter->sr_handle) {
			bool sr_is_f32 = (filter->type == S_TYPE_SR);
			float mid_scale = rtx_nvcv_transfer_scale(true, sr_is_f32);
			err = NvCVImage_Transfer(filter->gpu_ar_dst_img, filter->gpu_sr_src_img,
						 mid_scale, filter->stream, filter->gpu_staging_img);
			NV_CHECK(err, "Error transferring AR output to SR/Upscale input", filter);
		} else {
			float out_scale = rtx_nvcv_transfer_scale(true, false);
			err = NvCVImage_Transfer(filter->gpu_ar_dst_img, filter->gpu_dst_tmp_img,
						 out_scale, filter->stream, filter->gpu_staging_img);
			NV_CHECK(err, "Error transferring AR output to tmp RGBA U8 buffer", filter);
		}
	}

	if (filter->sr_handle) {
		err = NvVFX_Run(filter->sr_handle, 0);
		NV_CHECK(err, "Error running Maxine SR/Upscale", filter);

		bool sr_is_f32 = (filter->type == S_TYPE_SR);
		if (filter->gpu_dst_tmp_img) {
			float out_scale = rtx_nvcv_transfer_scale(sr_is_f32, false);
			err = NvCVImage_Transfer(filter->gpu_sr_dst_img, filter->gpu_dst_tmp_img,
						 out_scale, filter->stream, filter->gpu_staging_img);
			NV_CHECK(err, "Error transferring SR output to tmp RGBA U8 buffer", filter);
		} else {
			err = NvCVImage_MapResource(d3d_dst_img, filter->stream);
			NV_CHECK(err, "Error mapping dst D3D11 texture", filter);

			err = NvCVImage_Transfer(filter->gpu_sr_dst_img, d3d_dst_img, 1.0f,
						 filter->stream, filter->gpu_staging_img);
			unmap_err = NvCVImage_UnmapResource(d3d_dst_img, filter->stream);
			NV_CHECK(err, "Error transferring Upscale output to dst D3D11 texture", filter);
			NV_CHECK(unmap_err, "Error unmapping dst D3D11 texture", filter);
		}
	}

	if (filter->gpu_dst_tmp_img && d3d_dst_img) {
		err = NvCVImage_MapResource(d3d_dst_img, filter->stream);
		NV_CHECK(err, "Error mapping dst D3D11 texture for final transfer", filter);

		err = NvCVImage_Transfer(filter->gpu_dst_tmp_img, d3d_dst_img, 1.0f,
					 filter->stream, filter->gpu_staging_img);
		unmap_err = NvCVImage_UnmapResource(d3d_dst_img, filter->stream);
		NV_CHECK(err, "Error transferring tmp buffer to dst D3D11 texture", filter);
		NV_CHECK(unmap_err, "Error unmapping dst D3D11 texture", filter);
	}

	return true;
}

static bool run_d3d11_vsr_pipeline(struct nv_superresolution_data *filter)
{
	if (!filter->d3d11_vsr)
		return false;

	gs_texture_t *src_gs_tex = NULL;
	if (filter->ar_handle && filter->ar_texture) {
		if (!run_maxine_pipeline(filter, filter->ar_out_img))
			return false;
		src_gs_tex = filter->ar_texture;
	} else if (filter->out_tex_kind == OUT_TEX_HDR_LINEAR) {
		src_gs_tex = gs_texrender_get_texture(filter->render);
	} else {
		src_gs_tex = gs_texrender_get_texture(filter->render_unorm);
	}

	if (!src_gs_tex || !filter->scaled_texture)
		return false;

	if (filter->reconfigure_hw_scaler) {
		d3d11_vsr_params_t vp_params = {
			.in_width = filter->width,
			.in_height = filter->height,
			.out_width = filter->out_width,
			.out_height = filter->out_height,
			.enable_vsr = rtx_atomic_get(&g_d3d11_vsr_supported),
			.enable_truehdr = (filter->out_tex_kind == OUT_TEX_HDR_PQ),
			.input_is_hdr_linear = (filter->out_tex_kind == OUT_TEX_HDR_LINEAR),
		};
		if (!d3d11_vsr_configure(filter->d3d11_vsr, &vp_params)) {
			error("D3D11 VideoProcessor configure failed (HRESULT 0x%08lX)",
			      (unsigned long)d3d11_vsr_last_hr(filter->d3d11_vsr));
			rtx_atomic_set(&filter->vsr_live_active, false);
			rtx_atomic_set(&filter->processing_stopped, true);
			return false;
		}
		rtx_atomic_set(&filter->vsr_live_active, d3d11_vsr_is_vsr_active(filter->d3d11_vsr));
		filter->reconfigure_hw_scaler = false;
	}

	ID3D11Texture2D *in_d11 = (ID3D11Texture2D *)gs_texture_get_obj(src_gs_tex);
	ID3D11Texture2D *out_d11 = (ID3D11Texture2D *)gs_texture_get_obj(filter->scaled_texture);
	if (!in_d11 || !out_d11)
		return false;

	/* Unbind OBS PS SRV slots so scaled_texture is never bound as SRV + VPOV simultaneously */
	unbind_obs_ps_textures();

	if (!d3d11_vsr_process(filter->d3d11_vsr, in_d11, out_d11)) {
		filter->vsr_err_count++;
		if (filter->vsr_err_count <= 3u || (filter->vsr_err_count % 300u) == 0u) {
			error("D3D11 VideoProcessorBlt failed at stage '%s' (HRESULT 0x%08lX, %ux%u -> %ux%u, count=%u)",
			      d3d11_vsr_last_stage(filter->d3d11_vsr),
			      (unsigned long)d3d11_vsr_last_hr(filter->d3d11_vsr),
			      filter->width, filter->height, filter->out_width, filter->out_height,
			      filter->vsr_err_count);
		}
		return false;
	}
	filter->vsr_err_count = 0;

	return true;
}
#endif /* _WIN32 */

#ifdef __APPLE__
static bool run_metalfx_pipeline(struct nv_superresolution_data *filter)
{
	if (!filter->metalfx || !filter->scaled_texture)
		return false;

	gs_texture_t *src_gs_tex = (filter->out_tex_kind == OUT_TEX_HDR_LINEAR)
					   ? gs_texrender_get_texture(filter->render)
					   : gs_texrender_get_texture(filter->render_unorm);
	if (!src_gs_tex)
		return false;

	if (filter->reconfigure_hw_scaler) {
		bool is_hdr = (filter->out_tex_kind == OUT_TEX_HDR_LINEAR);
		if (!metalfx_configure(filter->metalfx, filter->width, filter->height,
				       filter->out_width, filter->out_height, is_hdr)) {
			error("Apple MetalFX configure failed (%ux%u -> %ux%u)",
			      filter->width, filter->height, filter->out_width, filter->out_height);
			rtx_atomic_set(&filter->processing_stopped, true);
			return false;
		}
		filter->reconfigure_hw_scaler = false;
	}

	void *in_obj = gs_texture_get_obj(src_gs_tex);
	void *out_obj = gs_texture_get_obj(filter->scaled_texture);
	/* Flush OBS Metal/OpenGL command queue so src_gs_tex writes are visible to MetalFX */
	gs_flush();
	return metalfx_process(filter->metalfx, in_obj, out_obj);
}
#endif /* __APPLE__ */

/* Cross-platform GTX / RTX / Apple Silicon 2-pass Edge-Adaptive + RCAS Shader Pipeline */
static bool run_nis_shader_pipeline(struct nv_superresolution_data *filter)
{
	if (!filter->nis_effect || !filter->nis_upscale_render || !filter->nis_sharpen_render)
		return false;

	gs_texture_t *src_gs_tex = NULL;
#ifdef _WIN32
	if (filter->ar_handle && filter->ar_texture) {
		if (!run_maxine_pipeline(filter, filter->ar_out_img))
			return false;
		src_gs_tex = filter->ar_texture;
	} else
#endif
	if (filter->out_tex_kind == OUT_TEX_HDR_LINEAR) {
		src_gs_tex = gs_texrender_get_texture(filter->render);
	} else {
		src_gs_tex = gs_texrender_get_texture(filter->render_unorm);
	}

	if (!src_gs_tex)
		return false;

	struct vec2 inv_src, inv_dst;
	vec2_set(&inv_src, 1.0f / (float)filter->width, 1.0f / (float)filter->height);
	vec2_set(&inv_dst, 1.0f / (float)filter->out_width, 1.0f / (float)filter->out_height);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);

	/* Pass 1: Edge-Adaptive Spatial Upsampling (in_w x in_h -> out_w x out_h) */
	gs_texrender_reset(filter->nis_upscale_render);
	if (gs_texrender_begin(filter->nis_upscale_render, filter->out_width, filter->out_height)) {
		gs_ortho(0.0f, (float)filter->out_width, 0.0f, (float)filter->out_height, -100.0f, 100.0f);
		gs_effect_set_texture(filter->nis_image_param, src_gs_tex);
		gs_effect_set_vec2(filter->nis_inv_src_param, &inv_src);
		gs_effect_set_vec2(filter->nis_inv_dst_param, &inv_dst);
		gs_effect_set_float(filter->nis_sharpness_param, filter->strength);

		while (gs_effect_loop(filter->nis_effect, "UpscaleEdgeAdaptive")) {
			gs_draw_sprite(src_gs_tex, 0, filter->out_width, filter->out_height);
		}
		gs_texrender_end(filter->nis_upscale_render);
	}

	/* Pass 2: HDR-linear fallback RCAS (SDR UNORM uses the superior Universal 2-Radius Enhance pass) */
	gs_texture_t *pass1_tex = gs_texrender_get_texture(filter->nis_upscale_render);
	bool ok = (pass1_tex != NULL);
	if (ok && filter->out_tex_kind == OUT_TEX_HDR_LINEAR) {
		gs_texrender_reset(filter->nis_sharpen_render);
		if (gs_texrender_begin(filter->nis_sharpen_render, filter->out_width, filter->out_height)) {
			gs_ortho(0.0f, (float)filter->out_width, 0.0f, (float)filter->out_height, -100.0f, 100.0f);
			gs_effect_set_texture(filter->nis_image_param, pass1_tex);
			gs_effect_set_vec2(filter->nis_inv_src_param, &inv_src);
			gs_effect_set_vec2(filter->nis_inv_dst_param, &inv_dst);
			gs_effect_set_float(filter->nis_sharpness_param, filter->strength);

			while (gs_effect_loop(filter->nis_effect, "SharpenRCAS")) {
				gs_draw_sprite(pass1_tex, 0, filter->out_width, filter->out_height);
			}
			gs_texrender_end(filter->nis_sharpen_render);
		}
		ok = (gs_texrender_get_texture(filter->nis_sharpen_render) != NULL);
	}

	gs_enable_blending(true);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
	return ok;
}

static gs_texture_t *fsrcnnx_run_pass(struct nv_superresolution_data *filter,
				      gs_texrender_t *dst_rt, const char *tech,
				      uint32_t w, uint32_t h,
				      gs_texture_t *t0, gs_texture_t *t1, gs_texture_t *t2,
				      const struct vec2 *src_sz, const struct vec2 *inv_src,
				      const struct vec2 *inv_dst)
{
	if (!dst_rt || !t0)
		return NULL;
	gs_texrender_reset(dst_rt);
	if (!gs_texrender_begin(dst_rt, w, h))
		return NULL;

	gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
	gs_effect_set_texture(filter->fx_tex0_param, t0);
	if (filter->fx_tex1_param)
		gs_effect_set_texture(filter->fx_tex1_param, t1);
	if (filter->fx_tex2_param)
		gs_effect_set_texture(filter->fx_tex2_param, t2);
	gs_effect_set_vec2(filter->fx_src_size_param, src_sz);
	gs_effect_set_vec2(filter->fx_inv_src_param, inv_src);
	gs_effect_set_vec2(filter->fx_inv_dst_param, inv_dst);
	gs_effect_set_float(filter->fx_sharpness_param, 0.0f);
	if (filter->fx_chroma_bicubic_param)
		gs_effect_set_float(filter->fx_chroma_bicubic_param, filter->chroma_bicubic ? 1.0f : 0.0f);

	while (gs_effect_loop(filter->fsrcnnx_effect, tech)) {
		gs_draw_sprite(t0, 0, w, h);
	}
	gs_texrender_end(dst_rt);
	return gs_texrender_get_texture(dst_rt);
}

/* Cross-platform Pretrained FSRCNNX_x2_8-0-4-1 Neural CNN Upscaler + Optional RCAS */
static bool run_fsrcnnx_pipeline(struct nv_superresolution_data *filter)
{
	if (!filter->fsrcnnx_effect || !filter->fx_luma || !filter->fx_out2x)
		return false;

	gs_texture_t *src_gs_tex = NULL;
#ifdef _WIN32
	if (filter->ar_handle && filter->ar_texture) {
		if (!run_maxine_pipeline(filter, filter->ar_out_img))
			return false;
		src_gs_tex = filter->ar_texture;
	} else
#endif
	{
		src_gs_tex = gs_texrender_get_texture(filter->render_unorm);
	}
	if (!src_gs_tex)
		return false;

	const uint32_t iw = filter->width;
	const uint32_t ih = filter->height;
	const uint32_t w2 = iw * 2u;
	const uint32_t h2 = ih * 2u;

	struct vec2 src_sz, inv_src, inv_dst;
	vec2_set(&src_sz, (float)iw, (float)ih);
	vec2_set(&inv_src, 1.0f / (float)iw, 1.0f / (float)ih);
	vec2_set(&inv_dst, 1.0f / (float)filter->out_width, 1.0f / (float)filter->out_height);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);

	bool ok = false;
	filter->fx_used_final = false;

	/* Skip heavy 2x CNN when output is <= input size (e.g. Scale=None) */
	if (filter->out_width <= iw && filter->out_height <= ih) {
		gs_texture_t *fin = fsrcnnx_run_pass(filter, filter->fx_final, "ResampleRCAS",
						     filter->out_width, filter->out_height,
						     src_gs_tex, NULL, NULL, &src_sz, &inv_src, &inv_dst);
		ok = (fin != NULL);
		filter->fx_used_final = ok;
		goto done;
	}
	if (w2 > 5120u || h2 > 2880u)
		goto done;

	/* Pass 0: RGB -> BT.709 YCbCr+A */
	gs_texture_t *luma = fsrcnnx_run_pass(filter, filter->fx_luma, "ExtractYCbCr", iw, ih,
					      src_gs_tex, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	if (!luma)
		goto done;
	/* Passes 1-2: 5x5 Feature Extraction (8 channels) */
	gs_texture_t *f1 = fsrcnnx_run_pass(filter, filter->fx_feat1, "Feature1", iw, ih,
					    luma, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *f2 = fsrcnnx_run_pass(filter, filter->fx_feat2, "Feature2", iw, ih,
					    luma, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	if (!f1 || !f2)
		goto done;
	/* Passes 3-10: 4 Non-Linear Mapping Layers (3x3 Conv + PReLU, 8 channels ping-pong) */
	gs_texture_t *m1 = fsrcnnx_run_pass(filter, filter->fx_m1, "Map1_1", iw, ih,
					    f1, f2, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m2 = fsrcnnx_run_pass(filter, filter->fx_m2, "Map1_2", iw, ih,
					    f1, f2, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m1 || !m2)
		goto done;
	gs_texture_t *m3 = fsrcnnx_run_pass(filter, filter->fx_m3, "Map2_1", iw, ih,
					    m1, m2, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m4 = fsrcnnx_run_pass(filter, filter->fx_m4, "Map2_2", iw, ih,
					    m1, m2, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m3 || !m4)
		goto done;
	m1 = fsrcnnx_run_pass(filter, filter->fx_m1, "Map3_1", iw, ih,
			      m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	m2 = fsrcnnx_run_pass(filter, filter->fx_m2, "Map3_2", iw, ih,
			      m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m1 || !m2)
		goto done;
	m3 = fsrcnnx_run_pass(filter, filter->fx_m3, "Map4_1", iw, ih,
			      m1, m2, NULL, &src_sz, &inv_src, &inv_dst);
	m4 = fsrcnnx_run_pass(filter, filter->fx_m4, "Map4_2", iw, ih,
			      m1, m2, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m3 || !m4)
		goto done;
	/* Passes 11-12: Residual Skip Connections (+ Feature1 / Feature2) */
	gs_texture_t *r1 = fsrcnnx_run_pass(filter, filter->fx_m1, "Res1", iw, ih,
					    m3, m4, f1, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *r2 = fsrcnnx_run_pass(filter, filter->fx_m2, "Res2", iw, ih,
					    m3, m4, f2, &src_sz, &inv_src, &inv_dst);
	if (!r1 || !r2)
		goto done;
	/* Pass 13: Sub-Pixel Convolution (4 packed 2x2 sub-pixels) */
	gs_texture_t *sc = fsrcnnx_run_pass(filter, filter->fx_m3, "SubConv1", iw, ih,
					    r1, r2, NULL, &src_sz, &inv_src, &inv_dst);
	if (!sc)
		goto done;
	/* Pass 14: 2x Sub-Pixel Shuffle Aggregation + BT.709 Chroma Reconstruction */
	gs_texture_t *out2x = fsrcnnx_run_pass(filter, filter->fx_out2x, "Aggregate2x", w2, h2,
					       sc, luma, NULL, &src_sz, &inv_src, &inv_dst);

	ok = (out2x != NULL);

	/* Pass 15 (optional): Arbitrary non-2x scale resample (Universal Enhance handles sharpening) */
	if (ok && (filter->out_width != w2 || filter->out_height != h2)) {
		gs_texture_t *fin = fsrcnnx_run_pass(filter, filter->fx_final, "ResampleRCAS",
						     filter->out_width, filter->out_height,
						     out2x, NULL, NULL, &src_sz, &inv_src, &inv_dst);
		ok = (fin != NULL);
		filter->fx_used_final = ok;
	}

done:
	gs_enable_blending(true);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
	return ok;
}

static gs_texture_t *fsrcnnx16_run_pass(struct nv_superresolution_data *filter,
					gs_texrender_t *dst_rt, const char *tech,
					uint32_t w, uint32_t h,
					gs_texture_t *t0, gs_texture_t *t1,
					gs_texture_t *t2, gs_texture_t *t3, gs_texture_t *t4,
					const struct vec2 *src_sz, const struct vec2 *inv_src,
					const struct vec2 *inv_dst)
{
	if (!dst_rt || !t0)
		return NULL;
	gs_texrender_reset(dst_rt);
	if (!gs_texrender_begin(dst_rt, w, h))
		return NULL;

	gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
	gs_effect_set_texture(filter->fx16_tex0_param, t0);
	if (filter->fx16_tex1_param)
		gs_effect_set_texture(filter->fx16_tex1_param, t1);
	if (filter->fx16_tex2_param)
		gs_effect_set_texture(filter->fx16_tex2_param, t2);
	if (filter->fx16_tex3_param)
		gs_effect_set_texture(filter->fx16_tex3_param, t3);
	if (filter->fx16_tex4_param)
		gs_effect_set_texture(filter->fx16_tex4_param, t4);
	gs_effect_set_vec2(filter->fx16_src_size_param, src_sz);
	gs_effect_set_vec2(filter->fx16_inv_src_param, inv_src);
	gs_effect_set_vec2(filter->fx16_inv_dst_param, inv_dst);
	gs_effect_set_float(filter->fx16_sharpness_param, 0.0f);
	if (filter->fx16_chroma_bicubic_param)
		gs_effect_set_float(filter->fx16_chroma_bicubic_param, filter->chroma_bicubic ? 1.0f : 0.0f);

	while (gs_effect_loop(filter->fsrcnnx16_effect, tech)) {
		gs_draw_sprite(t0, 0, w, h);
	}
	gs_texrender_end(dst_rt);
	return gs_texrender_get_texture(dst_rt);
}

/* Cross-platform Pretrained FSRCNNX_x2_16-0-4-1 (16-Channel High-Quality CNN) + Optional RCAS */
static bool run_fsrcnnx16_pipeline(struct nv_superresolution_data *filter)
{
	if (!filter->fsrcnnx16_effect || !filter->fx_luma || !filter->fx_feat4 ||
	    !filter->fx_m8 || !filter->fx_out2x)
		return false;

	gs_texture_t *src_gs_tex = NULL;
#ifdef _WIN32
	if (filter->ar_handle && filter->ar_texture) {
		if (!run_maxine_pipeline(filter, filter->ar_out_img))
			return false;
		src_gs_tex = filter->ar_texture;
	} else
#endif
	{
		src_gs_tex = gs_texrender_get_texture(filter->render_unorm);
	}
	if (!src_gs_tex)
		return false;

	const uint32_t iw = filter->width;
	const uint32_t ih = filter->height;
	const uint32_t w2 = iw * 2u;
	const uint32_t h2 = ih * 2u;

	struct vec2 src_sz, inv_src, inv_dst;
	vec2_set(&src_sz, (float)iw, (float)ih);
	vec2_set(&inv_src, 1.0f / (float)iw, 1.0f / (float)ih);
	vec2_set(&inv_dst, 1.0f / (float)filter->out_width, 1.0f / (float)filter->out_height);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);

	bool ok = false;
	filter->fx_used_final = false;

	if (filter->out_width <= iw && filter->out_height <= ih) {
		gs_texture_t *fin = fsrcnnx16_run_pass(filter, filter->fx_final, "ResampleRCAS",
						       filter->out_width, filter->out_height,
						       src_gs_tex, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
		ok = (fin != NULL);
		filter->fx_used_final = ok;
		goto done;
	}
	if (w2 > 5120u || h2 > 2880u)
		goto done;

	/* Pass 0: RGB -> BT.709 YCbCr+A */
	gs_texture_t *luma = fsrcnnx16_run_pass(filter, filter->fx_luma, "ExtractYCbCr", iw, ih,
						src_gs_tex, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	if (!luma)
		goto done;
	/* Passes 1-4: 5x5 Feature Extraction (16 channels = 4x RGBA16F) */
	gs_texture_t *f1 = fsrcnnx16_run_pass(filter, filter->fx_feat1, "Feature1", iw, ih,
					      luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *f2 = fsrcnnx16_run_pass(filter, filter->fx_feat2, "Feature2", iw, ih,
					      luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *f3 = fsrcnnx16_run_pass(filter, filter->fx_feat3, "Feature3", iw, ih,
					      luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *f4 = fsrcnnx16_run_pass(filter, filter->fx_feat4, "Feature4", iw, ih,
					      luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	if (!f1 || !f2 || !f3 || !f4)
		goto done;
	/* Passes 5-20: 4 Non-Linear Mapping Layers (3x3 Conv + PReLU, 16 channels ping-pong) */
	gs_texture_t *m1 = fsrcnnx16_run_pass(filter, filter->fx_m1, "Map1_1", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m2 = fsrcnnx16_run_pass(filter, filter->fx_m2, "Map1_2", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m3 = fsrcnnx16_run_pass(filter, filter->fx_m3, "Map1_3", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m4 = fsrcnnx16_run_pass(filter, filter->fx_m4, "Map1_4", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m1 || !m2 || !m3 || !m4)
		goto done;

	gs_texture_t *m5 = fsrcnnx16_run_pass(filter, filter->fx_m5, "Map2_1", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m6 = fsrcnnx16_run_pass(filter, filter->fx_m6, "Map2_2", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m7 = fsrcnnx16_run_pass(filter, filter->fx_m7, "Map2_3", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m8 = fsrcnnx16_run_pass(filter, filter->fx_m8, "Map2_4", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m5 || !m6 || !m7 || !m8)
		goto done;

	m1 = fsrcnnx16_run_pass(filter, filter->fx_m1, "Map3_1", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	m2 = fsrcnnx16_run_pass(filter, filter->fx_m2, "Map3_2", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	m3 = fsrcnnx16_run_pass(filter, filter->fx_m3, "Map3_3", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	m4 = fsrcnnx16_run_pass(filter, filter->fx_m4, "Map3_4", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m1 || !m2 || !m3 || !m4)
		goto done;

	m5 = fsrcnnx16_run_pass(filter, filter->fx_m5, "Map4_1", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	m6 = fsrcnnx16_run_pass(filter, filter->fx_m6, "Map4_2", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	m7 = fsrcnnx16_run_pass(filter, filter->fx_m7, "Map4_3", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	m8 = fsrcnnx16_run_pass(filter, filter->fx_m8, "Map4_4", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m5 || !m6 || !m7 || !m8)
		goto done;

	/* Passes 21-24: Residual Skip Connections (+ Feature1..4) */
	gs_texture_t *r1 = fsrcnnx16_run_pass(filter, filter->fx_m1, "Res1", iw, ih, m5, m6, m7, m8, f1, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *r2 = fsrcnnx16_run_pass(filter, filter->fx_m2, "Res2", iw, ih, m5, m6, m7, m8, f2, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *r3 = fsrcnnx16_run_pass(filter, filter->fx_m3, "Res3", iw, ih, m5, m6, m7, m8, f3, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *r4 = fsrcnnx16_run_pass(filter, filter->fx_m4, "Res4", iw, ih, m5, m6, m7, m8, f4, &src_sz, &inv_src, &inv_dst);
	if (!r1 || !r2 || !r3 || !r4)
		goto done;

	/* Pass 25: Sub-Pixel Convolution (4 packed 2x2 sub-pixels) */
	gs_texture_t *sc = fsrcnnx16_run_pass(filter, filter->fx_m5, "SubConv1", iw, ih, r1, r2, r3, r4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!sc)
		goto done;

	/* Pass 26: 2x Sub-Pixel Shuffle Aggregation + BT.709 Chroma Reconstruction */
	gs_texture_t *out2x = fsrcnnx16_run_pass(filter, filter->fx_out2x, "Aggregate2x", w2, h2,
						 sc, luma, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);

	ok = (out2x != NULL);

	/* Pass 27 (optional): Arbitrary non-2x scale resample (Universal Enhance handles sharpening) */
	if (ok && (filter->out_width != w2 || filter->out_height != h2)) {
		gs_texture_t *fin = fsrcnnx16_run_pass(filter, filter->fx_final, "ResampleRCAS",
						       filter->out_width, filter->out_height,
						       out2x, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
		ok = (fin != NULL);
		filter->fx_used_final = ok;
	}

done:
	gs_enable_blending(true);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
	return ok;
}

static gs_texture_t *artcnn_run_pass(struct nv_superresolution_data *filter,
				     gs_texrender_t *dst_rt, const char *tech,
				     uint32_t w, uint32_t h,
				     gs_texture_t *t0, gs_texture_t *t1,
				     gs_texture_t *t2, gs_texture_t *t3, gs_texture_t *t4,
				     const struct vec2 *src_sz, const struct vec2 *inv_src,
				     const struct vec2 *inv_dst)
{
	if (!dst_rt || !t0)
		return NULL;
	gs_texrender_reset(dst_rt);
	if (!gs_texrender_begin(dst_rt, w, h))
		return NULL;

	gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
	gs_effect_set_texture(filter->art_tex0_param, t0);
	if (filter->art_tex1_param)
		gs_effect_set_texture(filter->art_tex1_param, t1);
	if (filter->art_tex2_param)
		gs_effect_set_texture(filter->art_tex2_param, t2);
	if (filter->art_tex3_param)
		gs_effect_set_texture(filter->art_tex3_param, t3);
	if (filter->art_tex4_param)
		gs_effect_set_texture(filter->art_tex4_param, t4);
	gs_effect_set_vec2(filter->art_src_size_param, src_sz);
	gs_effect_set_vec2(filter->art_inv_src_param, inv_src);
	gs_effect_set_vec2(filter->art_inv_dst_param, inv_dst);
	if (filter->art_chroma_bicubic_param)
		gs_effect_set_float(filter->art_chroma_bicubic_param, filter->chroma_bicubic ? 1.0f : 0.0f);

	while (gs_effect_loop(filter->artcnn_effect, tech)) {
		gs_draw_sprite(t0, 0, w, h);
	}
	gs_texrender_end(dst_rt);
	return gs_texrender_get_texture(dst_rt);
}

/* Cross-platform Pretrained ArtCNN C4F16 (MIT License) Crisp Neural Upscaler */
static bool run_artcnn_c4f16_pipeline(struct nv_superresolution_data *filter)
{
	if (!filter->artcnn_effect || !filter->fx_luma || !filter->fx_feat4 ||
	    !filter->fx_m8 || !filter->fx_out2x)
		return false;

	gs_texture_t *src_gs_tex = NULL;
#ifdef _WIN32
	if (filter->ar_handle && filter->ar_texture) {
		if (!run_maxine_pipeline(filter, filter->ar_out_img))
			return false;
		src_gs_tex = filter->ar_texture;
	} else
#endif
	{
		src_gs_tex = gs_texrender_get_texture(filter->render_unorm);
	}
	if (!src_gs_tex)
		return false;

	const uint32_t iw = filter->width;
	const uint32_t ih = filter->height;
	const uint32_t w2 = iw * 2u;
	const uint32_t h2 = ih * 2u;

	struct vec2 src_sz, inv_src, inv_dst;
	vec2_set(&src_sz, (float)iw, (float)ih);
	vec2_set(&inv_src, 1.0f / (float)iw, 1.0f / (float)ih);
	vec2_set(&inv_dst, 1.0f / (float)filter->out_width, 1.0f / (float)filter->out_height);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);

	bool ok = false;
	filter->fx_used_final = false;

	if (filter->out_width <= iw && filter->out_height <= ih) {
		gs_texture_t *fin = artcnn_run_pass(filter, filter->fx_final, "Resample",
						    filter->out_width, filter->out_height,
						    src_gs_tex, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
		ok = (fin != NULL);
		filter->fx_used_final = ok;
		goto done;
	}
	if (w2 > 5120u || h2 > 2880u)
		goto done;

	/* Pass 0: RGB -> BT.709 YCbCr+A */
	gs_texture_t *luma = artcnn_run_pass(filter, filter->fx_luma, "ExtractYCbCr", iw, ih,
					     src_gs_tex, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	if (!luma)
		goto done;
	/* Passes 1-4: Conv0 (3x3 Feature Extraction, 16ch, saved for long skip) */
	gs_texture_t *f1 = artcnn_run_pass(filter, filter->fx_feat1, "Conv0_1", iw, ih, luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *f2 = artcnn_run_pass(filter, filter->fx_feat2, "Conv0_2", iw, ih, luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *f3 = artcnn_run_pass(filter, filter->fx_feat3, "Conv0_3", iw, ih, luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *f4 = artcnn_run_pass(filter, filter->fx_feat4, "Conv0_4", iw, ih, luma, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
	if (!f1 || !f2 || !f3 || !f4)
		goto done;

	/* Passes 5-20: Conv1..Conv4 (3x3 Conv + ReLU, 16ch ping-pong) */
	gs_texture_t *m1 = artcnn_run_pass(filter, filter->fx_m1, "Conv1_1", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m2 = artcnn_run_pass(filter, filter->fx_m2, "Conv1_2", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m3 = artcnn_run_pass(filter, filter->fx_m3, "Conv1_3", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m4 = artcnn_run_pass(filter, filter->fx_m4, "Conv1_4", iw, ih, f1, f2, f3, f4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m1 || !m2 || !m3 || !m4)
		goto done;

	gs_texture_t *m5 = artcnn_run_pass(filter, filter->fx_m5, "Conv2_1", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m6 = artcnn_run_pass(filter, filter->fx_m6, "Conv2_2", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m7 = artcnn_run_pass(filter, filter->fx_m7, "Conv2_3", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	gs_texture_t *m8 = artcnn_run_pass(filter, filter->fx_m8, "Conv2_4", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m5 || !m6 || !m7 || !m8)
		goto done;

	m1 = artcnn_run_pass(filter, filter->fx_m1, "Conv3_1", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	m2 = artcnn_run_pass(filter, filter->fx_m2, "Conv3_2", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	m3 = artcnn_run_pass(filter, filter->fx_m3, "Conv3_3", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	m4 = artcnn_run_pass(filter, filter->fx_m4, "Conv3_4", iw, ih, m5, m6, m7, m8, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m1 || !m2 || !m3 || !m4)
		goto done;

	m5 = artcnn_run_pass(filter, filter->fx_m5, "Conv4_1", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	m6 = artcnn_run_pass(filter, filter->fx_m6, "Conv4_2", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	m7 = artcnn_run_pass(filter, filter->fx_m7, "Conv4_3", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	m8 = artcnn_run_pass(filter, filter->fx_m8, "Conv4_4", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!m5 || !m6 || !m7 || !m8)
		goto done;

	/* Passes 21-24: Conv5 + fused long skip (+ Conv0 via tex4) */
	m1 = artcnn_run_pass(filter, filter->fx_m1, "Conv5_1", iw, ih, m5, m6, m7, m8, f1, &src_sz, &inv_src, &inv_dst);
	m2 = artcnn_run_pass(filter, filter->fx_m2, "Conv5_2", iw, ih, m5, m6, m7, m8, f2, &src_sz, &inv_src, &inv_dst);
	m3 = artcnn_run_pass(filter, filter->fx_m3, "Conv5_3", iw, ih, m5, m6, m7, m8, f3, &src_sz, &inv_src, &inv_dst);
	m4 = artcnn_run_pass(filter, filter->fx_m4, "Conv5_4", iw, ih, m5, m6, m7, m8, f4, &src_sz, &inv_src, &inv_dst);
	if (!m1 || !m2 || !m3 || !m4)
		goto done;

	/* Pass 25: Sub-Pixel Convolution (4 packed 2x2 row-major sub-pixels) */
	gs_texture_t *sc = artcnn_run_pass(filter, filter->fx_m5, "SubConv", iw, ih, m1, m2, m3, m4, NULL, &src_sz, &inv_src, &inv_dst);
	if (!sc)
		goto done;

	/* Pass 26: Depth-To-Space 2x + BT.709 Chroma Reconstruction */
	gs_texture_t *out2x = artcnn_run_pass(filter, filter->fx_out2x, "Aggregate2x", w2, h2,
					      sc, luma, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);

	ok = (out2x != NULL);

	if (ok && (filter->out_width != w2 || filter->out_height != h2)) {
		gs_texture_t *fin = artcnn_run_pass(filter, filter->fx_final, "Resample",
						    filter->out_width, filter->out_height,
						    out2x, NULL, NULL, NULL, NULL, &src_sz, &inv_src, &inv_dst);
		ok = (fin != NULL);
		filter->fx_used_final = ok;
	}

done:
	gs_enable_blending(true);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
	return ok;
}

/* ---------------- Rendering & Color Space Drawing ---------------- */

static const char *select_draw_technique(struct nv_superresolution_data *filter,
					 enum gs_color_space current_space,
					 float *multiplier)
{
	*multiplier = 1.0f;

	if (filter->out_tex_kind == OUT_TEX_HDR_PQ) {
		if (current_space == GS_CS_709_SCRGB)
			return "DrawPQToScRGB";
		else if (current_space == GS_CS_709_EXTENDED)
			return "DrawPQToExtended";
		else
			return "DrawPQToSDR";
	}

	if (filter->out_tex_kind == OUT_TEX_HDR_LINEAR) {
		enum gs_color_space src_space = filter->space;
		const float sdr_white = get_safe_sdr_white_level();
		if (src_space == GS_CS_709_EXTENDED) {
			if (current_space == GS_CS_SRGB || current_space == GS_CS_SRGB_16F) {
				return "DrawLinearTonemap";
			} else if (current_space == GS_CS_709_SCRGB) {
				*multiplier = sdr_white / 80.0f;
				return "DrawLinearMultiply";
			}
			return "DrawLinear";
		} else if (src_space == GS_CS_709_SCRGB) {
			if (current_space == GS_CS_SRGB || current_space == GS_CS_SRGB_16F) {
				*multiplier = 80.0f / sdr_white;
				return "DrawLinearMultiplyTonemap";
			} else if (current_space == GS_CS_709_EXTENDED) {
				*multiplier = 80.0f / sdr_white;
				return "DrawLinearMultiply";
			}
			return "DrawLinear";
		}
		return "DrawLinear";
	}

	if (current_space == GS_CS_709_SCRGB) {
		*multiplier = get_safe_sdr_white_level() / 80.0f;
		return "DrawMultiply";
	}
	return "Draw";
}

static gs_texture_t *get_active_raw_upscaled_texture(const struct nv_superresolution_data *filter)
{
	if (filter->type == S_TYPE_NIS_SHADER) {
		if (filter->out_tex_kind == OUT_TEX_HDR_LINEAR && filter->nis_sharpen_render)
			return gs_texrender_get_texture(filter->nis_sharpen_render);
		if (filter->nis_upscale_render)
			return gs_texrender_get_texture(filter->nis_upscale_render);
	}
	if (filter->type == S_TYPE_FSRCNNX || filter->type == S_TYPE_FSRCNNX16 ||
	    filter->type == S_TYPE_ARTCNN_C4F16) {
		gs_texrender_t *fx_rt = filter->fx_used_final ? filter->fx_final : filter->fx_out2x;
		return fx_rt ? gs_texrender_get_texture(fx_rt) : NULL;
	}
	return filter->scaled_texture;
}

static gs_texture_t *get_active_upscaled_texture(const struct nv_superresolution_data *filter)
{
	if (filter->enhance_valid && filter->enhance_render) {
		gs_texture_t *enh = gs_texrender_get_texture(filter->enhance_render);
		if (enh)
			return enh;
	}
	return get_active_raw_upscaled_texture(filter);
}

static float get_universal_sharpen_amount(const struct nv_superresolution_data *filter)
{
	/* Maxine GPU Upscaling applies its own internal NVVFX_STRENGTH; avoid double-sharpening */
	if (filter->type == S_TYPE_UP)
		return 0.0f;
	return filter->strength;
}

static bool needs_universal_enhance(const struct nv_superresolution_data *filter)
{
	if (filter->out_tex_kind != OUT_TEX_UNORM_SRGB)
		return false;
	return (get_universal_sharpen_amount(filter) > 0.001f || filter->clarity > 0.001f);
}

static bool can_use_fused_enhance(const struct nv_superresolution_data *filter)
{
	/* Zero-RT fast-path: inline 2-Radius RCAS + Clarity inside final draw when BackProj is OFF (saves 33MB 4K RT) */
	return needs_universal_enhance(filter) && filter->backproj_strength <= 0.001f;
}

/* Runs standalone 4K Universal Enhance pass ONLY when BackProj > 0 needs to read the enhanced HR texture */
static void run_universal_enhance_pass(struct nv_superresolution_data *filter)
{
	filter->enhance_valid = false;
	if (!filter->effect || !needs_universal_enhance(filter) ||
	    can_use_fused_enhance(filter) ||
	    filter->out_width == 0 || filter->out_height == 0)
		return;

	gs_texture_t *raw_up = get_active_raw_upscaled_texture(filter);
	if (!raw_up)
		return;

	if (!filter->enhance_render)
		filter->enhance_render = gs_texrender_create(GS_RGBA_UNORM, GS_ZS_NONE);
	if (!filter->enhance_render)
		return;

	struct vec2 inv_dst;
	vec2_set(&inv_dst, 1.0f / (float)filter->out_width, 1.0f / (float)filter->out_height);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);

	gs_texrender_reset(filter->enhance_render);
	if (gs_texrender_begin(filter->enhance_render, filter->out_width, filter->out_height)) {
		gs_ortho(0.0f, (float)filter->out_width, 0.0f, (float)filter->out_height, -100.0f, 100.0f);
		gs_effect_set_texture(filter->image_param, raw_up);
		if (filter->inv_dst_size_param)
			gs_effect_set_vec2(filter->inv_dst_size_param, &inv_dst);
		if (filter->sharpen_strength_param)
			gs_effect_set_float(filter->sharpen_strength_param, get_universal_sharpen_amount(filter));
		if (filter->clarity_strength_param)
			gs_effect_set_float(filter->clarity_strength_param, filter->clarity);
		if (filter->detail_core_param)
			gs_effect_set_float(filter->detail_core_param, filter->detail_core);
		if (filter->skin_protect_param)
			gs_effect_set_float(filter->skin_protect_param, filter->skin_protect);

		while (gs_effect_loop(filter->effect, "UniversalEnhance")) {
			gs_draw_sprite(raw_up, 0, filter->out_width, filter->out_height);
		}
		gs_texrender_end(filter->enhance_render);
		filter->enhance_valid = (gs_texrender_get_texture(filter->enhance_render) != NULL);
	}

	gs_enable_blending(true);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
}

/* Runs SSimSuperRes-style 2-pass low-res structural back-projection stats (W_in x H_in) */
static void run_backproj_passes(struct nv_superresolution_data *filter)
{
	filter->bp_valid = false;
	if (!filter->effect || filter->backproj_strength <= 0.001f ||
	    filter->out_tex_kind != OUT_TEX_UNORM_SRGB ||
	    filter->width == 0 || filter->height == 0)
		return;

	gs_texture_t *orig_unorm = filter->render_unorm ? gs_texrender_get_texture(filter->render_unorm) : NULL;
	gs_texture_t *up_tex = get_active_upscaled_texture(filter);
	if (!orig_unorm || !up_tex)
		return;

	if (!filter->bp_down_render)
		filter->bp_down_render = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
	if (!filter->bp_stats_render)
		filter->bp_stats_render = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
	if (!filter->bp_down_render || !filter->bp_stats_render)
		return;

	struct vec2 inv_src;
	vec2_set(&inv_src, 1.0f / (float)filter->width, 1.0f / (float)filter->height);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);

	/* Pass 1: Area-consistent HR luma downscale + original LR luma */
	gs_texrender_reset(filter->bp_down_render);
	if (gs_texrender_begin(filter->bp_down_render, filter->width, filter->height)) {
		gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height, -100.0f, 100.0f);
		gs_effect_set_texture(filter->image_param, orig_unorm);
		gs_effect_set_texture(filter->upscaled_param, up_tex);
		gs_effect_set_vec2(filter->inv_src_size_param, &inv_src);
		while (gs_effect_loop(filter->effect, "BackProjDown")) {
			gs_draw_sprite(orig_unorm, 0, filter->width, filter->height);
		}
		gs_texrender_end(filter->bp_down_render);
	}

	/* Pass 2: 3x3 Gaussian SSIM mean/variance consistency solver */
	gs_texture_t *down_tex = gs_texrender_get_texture(filter->bp_down_render);
	gs_texrender_reset(filter->bp_stats_render);
	if (down_tex && gs_texrender_begin(filter->bp_stats_render, filter->width, filter->height)) {
		gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height, -100.0f, 100.0f);
		gs_effect_set_texture(filter->image_param, down_tex);
		gs_effect_set_vec2(filter->inv_src_size_param, &inv_src);
		while (gs_effect_loop(filter->effect, "BackProjStats")) {
			gs_draw_sprite(down_tex, 0, filter->width, filter->height);
		}
		gs_texrender_end(filter->bp_stats_render);
		filter->bp_valid = (gs_texrender_get_texture(filter->bp_stats_render) != NULL);
	}

	gs_enable_blending(true);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
}

/* Runs 1080p Original 3x3 Luma Min/Max Pre-Pass (1/4 the pixels of 4K) */
static void run_orig_bounds_pass(struct nv_superresolution_data *filter)
{
	filter->orig_bounds_valid = false;
	bool need_bounds = filter->detail_control || (filter->diag_mode == S_DIAG_OVERSHOOT);
	if (!filter->effect || !need_bounds || filter->space != GS_CS_SRGB ||
	    filter->width == 0 || filter->height == 0 || !filter->render)
		return;

	gs_texture_t *orig_tex = gs_texrender_get_texture(filter->render);
	if (!orig_tex)
		return;

	if (!filter->orig_bounds_render)
		filter->orig_bounds_render = gs_texrender_create(GS_RGBA16F, GS_ZS_NONE);
	if (!filter->orig_bounds_render)
		return;

	struct vec2 inv_src;
	vec2_set(&inv_src, 1.0f / (float)filter->width, 1.0f / (float)filter->height);

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_blend_state_push();
	gs_enable_blending(false);

	gs_texrender_reset(filter->orig_bounds_render);
	if (gs_texrender_begin(filter->orig_bounds_render, filter->width, filter->height)) {
		gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height, -100.0f, 100.0f);
		gs_effect_set_texture_srgb(filter->image_param, orig_tex);
		gs_effect_set_vec2(filter->inv_src_size_param, &inv_src);
		gs_effect_set_float(filter->multiplier_param, 1.0f);
		if (filter->bounds_in_linear_param)
			gs_effect_set_float(filter->bounds_in_linear_param, 1.0f);
		while (gs_effect_loop(filter->effect, "OrigBounds3x3")) {
			gs_draw_sprite(orig_tex, 0, filter->width, filter->height);
		}
		gs_texrender_end(filter->orig_bounds_render);
		filter->orig_bounds_valid = (gs_texrender_get_texture(filter->orig_bounds_render) != NULL);
	}

	gs_enable_blending(true);
	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
}

/* Frees optional lazy render targets when their features are disabled to reclaim VRAM immediately */
static void reclaim_unused_optional_rts(struct nv_superresolution_data *filter)
{
	bool need_clear = false;
	if (filter->camera_denoise <= 0.001f && filter->denoise_render) {
		need_clear = true;
	}
	if ((!needs_universal_enhance(filter) || can_use_fused_enhance(filter)) && filter->enhance_render) {
		need_clear = true;
	}
	if (filter->backproj_strength <= 0.001f && (filter->bp_down_render || filter->bp_stats_render)) {
		need_clear = true;
	}
	if (!(filter->detail_control || filter->diag_mode == S_DIAG_OVERSHOOT) && filter->orig_bounds_render) {
		need_clear = true;
	}
	if (!need_clear)
		return;

	clear_effect_texture_params(filter);

	if (filter->camera_denoise <= 0.001f && filter->denoise_render) {
		gs_texrender_destroy(filter->denoise_render);
		filter->denoise_render = NULL;
	}
	if ((!needs_universal_enhance(filter) || can_use_fused_enhance(filter)) && filter->enhance_render) {
		gs_texrender_destroy(filter->enhance_render);
		filter->enhance_render = NULL;
		filter->enhance_valid = false;
	}
	if (filter->backproj_strength <= 0.001f) {
		if (filter->bp_down_render) {
			gs_texrender_destroy(filter->bp_down_render);
			filter->bp_down_render = NULL;
		}
		if (filter->bp_stats_render) {
			gs_texrender_destroy(filter->bp_stats_render);
			filter->bp_stats_render = NULL;
		}
		filter->bp_valid = false;
	}
	if (!(filter->detail_control || filter->diag_mode == S_DIAG_OVERSHOOT) && filter->orig_bounds_render) {
		gs_texrender_destroy(filter->orig_bounds_render);
		filter->orig_bounds_render = NULL;
		filter->orig_bounds_valid = false;
	}
}

static void release_gpu_resources_for_passthrough(struct nv_superresolution_data *filter)
{
	if (!filter->are_images_allocated && !filter->render && !filter->render_unorm &&
	    !filter->scaled_texture && !filter->ar_texture && !filter->fx_luma &&
	    !filter->denoise_render && !filter->enhance_render && !filter->bp_down_render &&
	    !filter->orig_bounds_render
#ifdef _WIN32
	    && !filter->d3d11_vsr && !filter->ar_handle && !filter->sr_handle &&
	    !filter->gpu_staging_img && !filter->stream
#endif
#ifdef __APPLE__
	    && !filter->metalfx
#endif
	)
		return;

	clear_effect_texture_params(filter);

#ifdef _WIN32
	destroy_d3d11_nvcv_wrapper(&filter->src_img);
	destroy_d3d11_nvcv_wrapper(&filter->ar_out_img);
	destroy_d3d11_nvcv_wrapper(&filter->dst_img);
	if (filter->d3d11_vsr) {
		d3d11_vsr_destroy(filter->d3d11_vsr);
		filter->d3d11_vsr = NULL;
		rtx_atomic_set(&filter->vsr_live_active, false);
	}
	if (g_nvvfx_loaded) {
		destroy_nvfx_bundle(&filter->ar_handle, &filter->gpu_ar_src_img, &filter->gpu_ar_dst_img);
		destroy_nvfx_bundle(&filter->sr_handle, &filter->gpu_sr_src_img, &filter->gpu_sr_dst_img);
		destroy_gpu_nvcv_image(&filter->gpu_dst_tmp_img);
		destroy_gpu_nvcv_image(&filter->gpu_staging_img);
		if (filter->stream) {
			NvVFX_CudaStreamDestroy(filter->stream);
			filter->stream = NULL;
		}
	}
	filter->destroy_ar = false;
	filter->destroy_sr = false;
#endif
#ifdef __APPLE__
	if (filter->metalfx) {
		metalfx_destroy(filter->metalfx);
		filter->metalfx = NULL;
	}
#endif
	if (filter->ar_texture) { gs_texture_destroy(filter->ar_texture); filter->ar_texture = NULL; }
	if (filter->scaled_texture) { gs_texture_destroy(filter->scaled_texture); filter->scaled_texture = NULL; }
	if (filter->denoise_render) { gs_texrender_destroy(filter->denoise_render); filter->denoise_render = NULL; }
	if (filter->enhance_render) { gs_texrender_destroy(filter->enhance_render); filter->enhance_render = NULL; }
	if (filter->nis_upscale_render) { gs_texrender_destroy(filter->nis_upscale_render); filter->nis_upscale_render = NULL; }
	if (filter->nis_sharpen_render) { gs_texrender_destroy(filter->nis_sharpen_render); filter->nis_sharpen_render = NULL; }
	if (filter->bp_down_render) { gs_texrender_destroy(filter->bp_down_render); filter->bp_down_render = NULL; }
	if (filter->bp_stats_render) { gs_texrender_destroy(filter->bp_stats_render); filter->bp_stats_render = NULL; }
	if (filter->orig_bounds_render) { gs_texrender_destroy(filter->orig_bounds_render); filter->orig_bounds_render = NULL; }
	destroy_fsrcnnx_texrenders(filter);
	if (filter->render) { gs_texrender_destroy(filter->render); filter->render = NULL; }
	if (filter->render_unorm) { gs_texrender_destroy(filter->render_unorm); filter->render_unorm = NULL; }

	filter->are_images_allocated = false;
	filter->done_initial_render = false;
	filter->has_valid_output = false;
	filter->enhance_valid = false;
	filter->bp_valid = false;
	filter->orig_bounds_valid = false;
	filter->processed_frame = false;
}

static bool draw_superresolution(struct nv_superresolution_data *filter)
{
	gs_texture_t *final_tex = get_active_upscaled_texture(filter);
	if (!final_tex || !filter->render || !filter->effect)
		return false;

	gs_texture_t *orig_tex = gs_texrender_get_texture(filter->render);
	if (!orig_tex)
		return false;

	const enum gs_color_space current_space = gs_get_color_space();
	const bool caller_linear_srgb = gs_get_linear_srgb();
	const bool direct_srgb_out = (current_space == GS_CS_SRGB && !caller_linear_srgb &&
				      filter->out_tex_kind == OUT_TEX_UNORM_SRGB);

	float multiplier = 1.0f;
	const char *technique = direct_srgb_out
					? "DrawDirectSrgb"
					: select_draw_technique(filter, current_space, &multiplier);

	const bool prev_fb_srgb = gs_framebuffer_srgb_enabled();
	const bool prev_linear_srgb = gs_set_linear_srgb(!direct_srgb_out);
	gs_enable_framebuffer_srgb(!direct_srgb_out);

	gs_effect_set_texture(filter->upscaled_param, final_tex);
	if (!direct_srgb_out && filter->space == GS_CS_SRGB) {
		gs_effect_set_texture_srgb(filter->alpha_source_param, orig_tex);
	} else {
		gs_effect_set_texture(filter->alpha_source_param, orig_tex);
	}
	struct vec2 s_sz, inv_s, inv_d;
	vec2_set(&s_sz, (float)filter->width, (float)filter->height);
	vec2_set(&inv_s, 1.0f / (float)(filter->width ? filter->width : 1u),
		 1.0f / (float)(filter->height ? filter->height : 1u));
	vec2_set(&inv_d, 1.0f / (float)(filter->out_width ? filter->out_width : 1u),
		 1.0f / (float)(filter->out_height ? filter->out_height : 1u));
	gs_effect_set_vec2(filter->src_size_param, &s_sz);
	gs_effect_set_vec2(filter->inv_src_size_param, &inv_s);
	if (filter->inv_dst_size_param)
		gs_effect_set_vec2(filter->inv_dst_size_param, &inv_d);
	gs_effect_set_float(filter->multiplier_param, multiplier);
	gs_effect_set_float(filter->sdr_white_param, get_safe_sdr_white_level());
	gs_effect_set_float(filter->preserve_alpha_param, filter->preserve_alpha ? 1.0f : 0.0f);
	gs_effect_set_float(filter->detail_blend_param, filter->detail_blend);
	gs_effect_set_float(filter->detail_control_param, filter->detail_control ? 1.0f : 0.0f);
	gs_effect_set_float(filter->detail_core_param, filter->detail_core);
	gs_effect_set_float(filter->overshoot_limit_param, filter->overshoot_limit);
	gs_texture_t *bp_tex = (filter->bp_valid && filter->bp_stats_render)
				       ? gs_texrender_get_texture(filter->bp_stats_render)
				       : NULL;
	/* Always overwrite backproj_stats_param & orig_bounds_param so libobs never holds a freed gs_texture_t* */
	if (filter->backproj_stats_param)
		gs_effect_set_texture(filter->backproj_stats_param, bp_tex ? bp_tex : orig_tex);
	if (filter->backproj_strength_param)
		gs_effect_set_float(filter->backproj_strength_param,
				    (bp_tex && filter->out_tex_kind == OUT_TEX_UNORM_SRGB)
					    ? filter->backproj_strength
					    : 0.0f);
	gs_texture_t *bounds_tex = (filter->orig_bounds_valid && filter->orig_bounds_render &&
				    filter->space == GS_CS_SRGB && fabsf(multiplier - 1.0f) < 1e-4f)
					   ? gs_texrender_get_texture(filter->orig_bounds_render)
					   : NULL;
	if (filter->orig_bounds_param)
		gs_effect_set_texture(filter->orig_bounds_param, bounds_tex ? bounds_tex : orig_tex);
	if (filter->use_orig_bounds_param)
		gs_effect_set_float(filter->use_orig_bounds_param, bounds_tex ? 1.0f : 0.0f);
	const bool do_fused_enh = can_use_fused_enhance(filter) && !filter->enhance_valid;
	if (filter->fused_enhance_param)
		gs_effect_set_float(filter->fused_enhance_param, do_fused_enh ? 1.0f : 0.0f);
	if (filter->sharpen_strength_param)
		gs_effect_set_float(filter->sharpen_strength_param,
				    do_fused_enh ? get_universal_sharpen_amount(filter) : 0.0f);
	if (filter->clarity_strength_param)
		gs_effect_set_float(filter->clarity_strength_param, do_fused_enh ? filter->clarity : 0.0f);
	if (filter->skin_protect_param)
		gs_effect_set_float(filter->skin_protect_param, filter->skin_protect);
	gs_effect_set_float(filter->compare_split_param, filter->compare_split);
	gs_effect_set_float(filter->diag_mode_param, (float)filter->diag_mode);

	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	while (gs_effect_loop(filter->effect, technique)) {
		gs_draw_sprite(final_tex, 0, filter->out_width, filter->out_height);
	}

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_fb_srgb);
	gs_set_linear_srgb(prev_linear_srgb);
	return true;
}

static void skip_video_filter_preserve_srgb(struct nv_superresolution_data *filter)
{
	obs_source_t *target = obs_filter_get_target(filter->context);
	obs_source_t *parent = obs_filter_get_parent(filter->context);
	bool disable_srgb = false;

	if (target && target == parent) {
		const uint32_t pflags = obs_source_get_output_flags(parent);
		const bool custom_draw = (pflags & OBS_SOURCE_CUSTOM_DRAW) != 0;
		const bool async = (pflags & OBS_SOURCE_ASYNC) != 0;
		const bool srgb_aware = (pflags & OBS_SOURCE_SRGB) != 0;
		if (!custom_draw && !async && !srgb_aware)
			disable_srgb = true;
	}

	if (disable_srgb) {
		const bool prev_srgb = gs_set_linear_srgb(false);
		obs_source_skip_video_filter(filter->context);
		gs_set_linear_srgb(prev_srgb);
	} else {
		obs_source_skip_video_filter(filter->context);
	}
}

static void render_source_to_render_tex(struct nv_superresolution_data *filter,
					obs_source_t *const target, obs_source_t *const parent)
{
	const uint32_t target_flags = obs_source_get_output_flags(target);
	const bool custom_draw = (target_flags & OBS_SOURCE_CUSTOM_DRAW) != 0;
	const bool async = (target_flags & OBS_SOURCE_ASYNC) != 0;

	const enum gs_color_space preferred_spaces[] = {
		GS_CS_SRGB,
		GS_CS_SRGB_16F,
		GS_CS_709_EXTENDED,
		GS_CS_709_SCRGB,
	};
	const enum gs_color_space source_space =
		obs_source_get_color_space(target, OBS_COUNTOF(preferred_spaces), preferred_spaces);

	gs_texrender_reset(filter->render);
	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);

	if (gs_texrender_begin_with_color_space(filter->render, filter->width, filter->height, source_space)) {
		struct vec4 clear_color;
		vec4_zero(&clear_color);
		gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
		gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height, -100.0f, 100.0f);

		if (target == parent && !custom_draw && !async) {
			const bool srgb_aware = (target_flags & OBS_SOURCE_SRGB) != 0;
			if (!srgb_aware) {
				const bool prev_srgb = gs_set_linear_srgb(false);
				obs_source_default_render(target);
				gs_set_linear_srgb(prev_srgb);
			} else {
				obs_source_default_render(target);
			}
		} else {
			obs_source_video_render(target);
		}

		gs_texrender_end(filter->render);

		if (filter->out_tex_kind != OUT_TEX_HDR_LINEAR) {
			gs_texture_t *src_render_tex = gs_texrender_get_texture(filter->render);
			const bool do_denoise = (filter->camera_denoise > 0.001f);
			gs_texrender_t *conv_dst = filter->render_unorm;
			if (do_denoise) {
				if (!filter->denoise_render)
					filter->denoise_render = gs_texrender_create(GS_BGRA_UNORM, GS_ZS_NONE);
				if (filter->denoise_render)
					conv_dst = filter->denoise_render;
			}

			gs_texrender_reset(conv_dst);
			if (src_render_tex &&
			    gs_texrender_begin_with_color_space(conv_dst, filter->width,
								filter->height, GS_CS_SRGB)) {
				const bool prev_srgb = gs_framebuffer_srgb_enabled();
				gs_enable_framebuffer_srgb(false);
				gs_enable_blending(false);
				gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height, -100.0f, 100.0f);

				const char *tech_name = "ConvertUnorm";
				float multiplier = 1.0f;
				if (source_space == GS_CS_709_EXTENDED) {
					tech_name = "ConvertUnormTonemap";
				} else if (source_space == GS_CS_709_SCRGB) {
					tech_name = "ConvertUnormMultiplyTonemap";
					multiplier = 80.0f / get_safe_sdr_white_level();
				}

				gs_effect_set_texture_srgb(filter->image_param, src_render_tex);
				gs_effect_set_float(filter->multiplier_param, multiplier);

				while (gs_effect_loop(filter->effect, tech_name)) {
					gs_draw_sprite(src_render_tex, 0, filter->width, filter->height);
				}

				gs_texrender_end(conv_dst);

				/* Optional Camera Edge-Preserving Pre-Denoise into render_unorm (benefits ALL backends) */
				if (conv_dst == filter->denoise_render) {
					gs_texture_t *raw_unorm = gs_texrender_get_texture(filter->denoise_render);
					gs_texrender_reset(filter->render_unorm);
					if (raw_unorm &&
					    gs_texrender_begin_with_color_space(filter->render_unorm, filter->width,
										filter->height, GS_CS_SRGB)) {
						struct vec2 inv_s;
						vec2_set(&inv_s, 1.0f / (float)filter->width,
							 1.0f / (float)filter->height);
						gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height,
							 -100.0f, 100.0f);
						gs_effect_set_texture(filter->image_param, raw_unorm);
						gs_effect_set_vec2(filter->inv_src_size_param, &inv_s);
						if (filter->denoise_strength_param)
							gs_effect_set_float(filter->denoise_strength_param,
									    filter->camera_denoise);
						while (gs_effect_loop(filter->effect, "CameraDenoise")) {
							gs_draw_sprite(raw_unorm, 0, filter->width, filter->height);
						}
						gs_texrender_end(filter->render_unorm);
					}
				}

				gs_enable_blending(true);
				gs_enable_framebuffer_srgb(prev_srgb);
			}
		}
	}

	gs_blend_state_pop();

	if (!filter->done_initial_render) {
#ifdef _WIN32
		if (use_any_maxine(filter)) {
			gs_texture_t *unorm_tex = gs_texrender_get_texture(filter->render_unorm);
			filter->done_initial_render = wrap_d3d11_texture(filter, &filter->src_img, unorm_tex);
		} else
#endif
		{
			filter->done_initial_render = (gs_texrender_get_texture(filter->render) != NULL);
		}
	}
}

/* ---------------- OBS Filter Callbacks ---------------- */

static void nv_superres_filter_destroy(void *data)
{
	struct nv_superresolution_data *filter = (struct nv_superresolution_data *)data;
	if (!filter || filter->destroying)
		return;

	filter->destroying = true;
	rtx_atomic_set(&filter->processing_stopped, true);
	rtx_atomic_set(&filter->vsr_live_active, false);

	/*
	 * Destroy all GPU/D3D11/CUDA/MetalFX resources synchronously inside the OBS graphics
	 * context so shutdown never leaks or runs after plugin unload.
	 */
	obs_enter_graphics();
	clear_effect_texture_params(filter);

#ifdef _WIN32
	if (filter->d3d11_vsr) {
		d3d11_vsr_destroy(filter->d3d11_vsr);
		filter->d3d11_vsr = NULL;
	}

	if (g_nvvfx_loaded) {
		destroy_nvfx_bundle(&filter->ar_handle, &filter->gpu_ar_src_img, &filter->gpu_ar_dst_img);
		destroy_nvfx_bundle(&filter->sr_handle, &filter->gpu_sr_src_img, &filter->gpu_sr_dst_img);
		destroy_d3d11_nvcv_wrapper(&filter->src_img);
		destroy_d3d11_nvcv_wrapper(&filter->ar_out_img);
		destroy_d3d11_nvcv_wrapper(&filter->dst_img);
		destroy_gpu_nvcv_image(&filter->gpu_dst_tmp_img);
		destroy_gpu_nvcv_image(&filter->gpu_staging_img);

		if (filter->stream) {
			NvVFX_CudaStreamDestroy(filter->stream);
			filter->stream = NULL;
		}
	}
#endif

#ifdef __APPLE__
	if (filter->metalfx) {
		metalfx_destroy(filter->metalfx);
		filter->metalfx = NULL;
	}
#endif
	if (filter->ar_texture) {
		gs_texture_destroy(filter->ar_texture);
		filter->ar_texture = NULL;
	}
	if (filter->scaled_texture) {
		gs_texture_destroy(filter->scaled_texture);
		filter->scaled_texture = NULL;
	}
	if (filter->denoise_render) {
		gs_texrender_destroy(filter->denoise_render);
		filter->denoise_render = NULL;
	}
	if (filter->enhance_render) {
		gs_texrender_destroy(filter->enhance_render);
		filter->enhance_render = NULL;
	}
	filter->enhance_valid = false;
	if (filter->nis_upscale_render) {
		gs_texrender_destroy(filter->nis_upscale_render);
		filter->nis_upscale_render = NULL;
	}
	if (filter->nis_sharpen_render) {
		gs_texrender_destroy(filter->nis_sharpen_render);
		filter->nis_sharpen_render = NULL;
	}
	if (filter->bp_down_render) {
		gs_texrender_destroy(filter->bp_down_render);
		filter->bp_down_render = NULL;
	}
	if (filter->bp_stats_render) {
		gs_texrender_destroy(filter->bp_stats_render);
		filter->bp_stats_render = NULL;
	}
	filter->bp_valid = false;
	if (filter->orig_bounds_render) {
		gs_texrender_destroy(filter->orig_bounds_render);
		filter->orig_bounds_render = NULL;
	}
	filter->orig_bounds_valid = false;
	destroy_fsrcnnx_texrenders(filter);
	if (filter->render) {
		gs_texrender_destroy(filter->render);
		filter->render = NULL;
	}
	if (filter->render_unorm) {
		gs_texrender_destroy(filter->render_unorm);
		filter->render_unorm = NULL;
	}
	if (filter->artcnn_effect) {
		gs_effect_destroy(filter->artcnn_effect);
		filter->artcnn_effect = NULL;
	}
	if (filter->fsrcnnx16_effect) {
		gs_effect_destroy(filter->fsrcnnx16_effect);
		filter->fsrcnnx16_effect = NULL;
	}
	if (filter->fsrcnnx_effect) {
		gs_effect_destroy(filter->fsrcnnx_effect);
		filter->fsrcnnx_effect = NULL;
	}
	if (filter->nis_effect) {
		gs_effect_destroy(filter->nis_effect);
		filter->nis_effect = NULL;
	}
	if (filter->effect) {
		gs_effect_destroy(filter->effect);
		filter->effect = NULL;
	}
	obs_leave_graphics();

	rtx_mutex_destroy(&filter->settings_mutex);
	bfree(filter);
}

static uint32_t clamp_custom_dim(long long v, uint32_t max_v)
{
	if (v < 0)
		return 0;
	if ((uint64_t)v > (uint64_t)max_v)
		return max_v;
	return (uint32_t)v;
}

static void nv_superres_filter_update(void *data, obs_data_t *settings)
{
	struct nv_superresolution_data *filter = (struct nv_superresolution_data *)data;
	if (!filter || filter->destroying)
		return;

	struct nv_sr_settings s;
	s.type = (int)obs_data_get_int(settings, S_TYPE);
	s.preset = (int)obs_data_get_int(settings, S_PRESET);
	s.scale = (int)obs_data_get_int(settings, S_SCALE);
	s.custom_w = clamp_custom_dim(obs_data_get_int(settings, S_CUSTOM_WIDTH), FLEX_UPSCALE_MAX_WIDTH);
	s.custom_h = clamp_custom_dim(obs_data_get_int(settings, S_CUSTOM_HEIGHT), FLEX_UPSCALE_MAX_HEIGHT);
	s.enable_truehdr = obs_data_get_bool(settings, S_ENABLE_TRUEHDR);
	s.preserve_alpha = obs_data_get_bool(settings, S_PRESERVE_ALPHA);

	float camera_denoise = (float)obs_data_get_double(settings, S_CAMERA_DENOISE) / 100.0f;
	float clarity = (float)obs_data_get_double(settings, S_CLARITY) / 100.0f;
	float detail_blend = (float)obs_data_get_double(settings, S_DETAIL_BLEND) / 100.0f;
	float detail_core = (float)obs_data_get_double(settings, S_DETAIL_CORE);
	float overshoot_limit = (float)obs_data_get_double(settings, S_OVERSHOOT_LIMIT);
	float backproj_strength = (float)obs_data_get_double(settings, S_BACKPROJ_STRENGTH) / 100.0f;
	float skin_protect = (float)obs_data_get_double(settings, S_SKIN_PROTECT) / 100.0f;
	float compare_split = (float)obs_data_get_double(settings, S_COMPARE_SPLIT) / 100.0f;
	int diag_mode = (int)obs_data_get_int(settings, S_DIAG_MODE);

	s.camera_denoise = (camera_denoise < 0.0f) ? 0.0f : (camera_denoise > 1.0f ? 1.0f : camera_denoise);
	s.clarity = (clarity < 0.0f) ? 0.0f : (clarity > 1.0f ? 1.0f : clarity);
	s.detail_control = obs_data_get_bool(settings, S_DETAIL_CONTROL);
	s.detail_blend = (detail_blend < 0.0f) ? 0.0f : (detail_blend > 2.0f ? 2.0f : detail_blend);
	s.detail_core = (detail_core < 0.0f) ? 0.0f : (detail_core > 0.1f ? 0.1f : detail_core);
	s.overshoot_limit = (overshoot_limit < 0.0f) ? 0.0f : (overshoot_limit > 0.25f ? 0.25f : overshoot_limit);
	s.backproj_strength = (backproj_strength < 0.0f) ? 0.0f : (backproj_strength > 1.0f ? 1.0f : backproj_strength);
	s.skin_protect = (skin_protect < 0.0f) ? 0.0f : (skin_protect > 1.0f ? 1.0f : skin_protect);
	s.chroma_bicubic = obs_data_get_bool(settings, S_CHROMA_BICUBIC);
	s.compare_split = (compare_split < 0.0f) ? 0.0f : (compare_split > 1.0f ? 1.0f : compare_split);
	s.diag_mode = (diag_mode < 0 || diag_mode > S_DIAG_SKIN_MASK) ? S_DIAG_OFF : diag_mode;
	s.apply_ar = g_nvvfx_supports_ar && obs_data_get_bool(settings, S_ENABLE_AR);
	s.ar_mode = (int)obs_data_get_int(settings, S_MODE_AR);
	s.sr_mode = (int)obs_data_get_int(settings, S_MODE_SR);
	float strength = (float)obs_data_get_double(settings, S_STRENGTH);
	s.strength = (strength < 0.0f) ? 0.0f : (strength > 1.0f ? 1.0f : strength);

	rtx_mutex_lock(&filter->settings_mutex);
	filter->pending = s;
	filter->settings_dirty = true;
	rtx_mutex_unlock(&filter->settings_mutex);
}

/* Applies pending UI settings atomically on the OBS graphics thread (eliminates UI<->Graphics races) */
static void sync_pending_settings(struct nv_superresolution_data *filter)
{
	struct nv_sr_settings s;
	bool dirty = false;

	rtx_mutex_lock(&filter->settings_mutex);
	if (filter->settings_dirty) {
		s = filter->pending;
		filter->settings_dirty = false;
		dirty = true;
	}
	rtx_mutex_unlock(&filter->settings_mutex);

	if (!dirty)
		return;

	if (!filter->destroying && rtx_atomic_get(&filter->processing_stopped)) {
		rtx_atomic_set(&filter->processing_stopped, false);
		filter->are_images_allocated = false;
	}

	filter->preset = s.preset;

	if (filter->type != s.type) {
		filter->type = s.type;
		filter->destroy_sr = true;
		filter->reload_sr_fx = true;
		filter->are_images_allocated = false;
		filter->reconfigure_hw_scaler = true;
		filter->processed_frame = false;
	}

	if (filter->scale != s.scale || filter->custom_w != s.custom_w || filter->custom_h != s.custom_h) {
		filter->scale = s.scale;
		filter->custom_w = s.custom_w;
		filter->custom_h = s.custom_h;
		filter->are_images_allocated = false;
		filter->reconfigure_hw_scaler = true;
		filter->processed_frame = false;
	}

	if (filter->enable_truehdr != s.enable_truehdr) {
		filter->enable_truehdr = s.enable_truehdr;
		filter->are_images_allocated = false;
		filter->reconfigure_hw_scaler = true;
		filter->processed_frame = false;
	}

	bool pre_changed = (fabsf(filter->camera_denoise - s.camera_denoise) > 1e-4f) ||
			   (filter->chroma_bicubic != s.chroma_bicubic);

	filter->preserve_alpha = s.preserve_alpha;
	filter->camera_denoise = s.camera_denoise;
	filter->clarity = s.clarity;
	filter->detail_control = s.detail_control;
	filter->detail_blend = s.detail_blend;
	filter->detail_core = s.detail_core;
	filter->overshoot_limit = s.overshoot_limit;
	filter->backproj_strength = s.backproj_strength;
	filter->skin_protect = s.skin_protect;
	filter->chroma_bicubic = s.chroma_bicubic;
	filter->compare_split = s.compare_split;
	filter->diag_mode = s.diag_mode;
	filter->enhance_valid = false;
	filter->bp_valid = false;
	filter->post_params_dirty = true;
	if (pre_changed) {
		rtx_atomic_set(&filter->got_new_frame, true);
		filter->processed_frame = false;
	}

	if (filter->sr_mode != s.sr_mode) {
		filter->sr_mode = s.sr_mode;
		filter->reload_sr_fx = true;
		rtx_atomic_set(&filter->got_new_frame, true);
		filter->processed_frame = false;
	}

	if (filter->apply_ar != s.apply_ar) {
		filter->apply_ar = s.apply_ar;
		if (!s.apply_ar)
			filter->destroy_ar = true;
		filter->reload_ar_fx = true;
		filter->are_images_allocated = false;
		filter->reconfigure_hw_scaler = true;
		filter->processed_frame = false;
	}

	if (filter->apply_ar && filter->ar_mode != s.ar_mode) {
		filter->ar_mode = s.ar_mode;
		filter->reload_ar_fx = true;
		rtx_atomic_set(&filter->got_new_frame, true);
		filter->processed_frame = false;
	}

	if (fabsf(s.strength - filter->strength) > 1e-4f) {
		filter->strength = s.strength;
		if (filter->type == S_TYPE_UP) {
			filter->reload_sr_fx = true;
			rtx_atomic_set(&filter->got_new_frame, true);
			filter->processed_frame = false;
		} else if (filter->type == S_TYPE_NIS_SHADER && filter->out_tex_kind == OUT_TEX_HDR_LINEAR) {
			rtx_atomic_set(&filter->got_new_frame, true);
			filter->processed_frame = false;
		}
	}
}

/* Lazy-loads only the active backend's .effect on the graphics thread to avoid 99-shader compile spikes on add */
static void ensure_backend_effect_loaded(struct nv_superresolution_data *filter)
{
	if (filter->type == S_TYPE_NIS_SHADER && !filter->nis_effect && !filter->tried_nis_effect) {
		filter->tried_nis_effect = true;
		char *p = obs_module_file("nis_upscale.effect");
		char *err = NULL;
		if (p) {
			filter->nis_effect = gs_effect_create_from_file(p, &err);
			bfree(p);
		}
		if (err) {
			warn("nis_upscale.effect: %s", err);
			bfree(err);
		}
		if (filter->nis_effect) {
			filter->nis_image_param = gs_effect_get_param_by_name(filter->nis_effect, "image");
			filter->nis_inv_src_param = gs_effect_get_param_by_name(filter->nis_effect, "inv_src_size");
			filter->nis_inv_dst_param = gs_effect_get_param_by_name(filter->nis_effect, "inv_dst_size");
			filter->nis_sharpness_param = gs_effect_get_param_by_name(filter->nis_effect, "sharpness");
		}
	} else if (filter->type == S_TYPE_FSRCNNX && !filter->fsrcnnx_effect && !filter->tried_fx_effect) {
		filter->tried_fx_effect = true;
		char *p = obs_module_file("fsrcnnx_upscale.effect");
		char *err = NULL;
		if (p) {
			filter->fsrcnnx_effect = gs_effect_create_from_file(p, &err);
			bfree(p);
		}
		if (err) {
			warn("fsrcnnx_upscale.effect: %s", err);
			bfree(err);
		}
		if (filter->fsrcnnx_effect) {
			filter->fx_tex0_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "tex0");
			filter->fx_tex1_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "tex1");
			filter->fx_tex2_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "tex2");
			filter->fx_src_size_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "src_size");
			filter->fx_inv_src_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "inv_src_size");
			filter->fx_inv_dst_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "inv_dst_size");
			filter->fx_sharpness_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "sharpness");
			filter->fx_chroma_bicubic_param = gs_effect_get_param_by_name(filter->fsrcnnx_effect, "chroma_bicubic");
		}
	} else if (filter->type == S_TYPE_FSRCNNX16 && !filter->fsrcnnx16_effect && !filter->tried_fx16_effect) {
		filter->tried_fx16_effect = true;
		char *p = obs_module_file("fsrcnnx16_upscale.effect");
		char *err = NULL;
		if (p) {
			filter->fsrcnnx16_effect = gs_effect_create_from_file(p, &err);
			bfree(p);
		}
		if (err) {
			warn("fsrcnnx16_upscale.effect: %s", err);
			bfree(err);
		}
		if (filter->fsrcnnx16_effect) {
			filter->fx16_tex0_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "tex0");
			filter->fx16_tex1_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "tex1");
			filter->fx16_tex2_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "tex2");
			filter->fx16_tex3_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "tex3");
			filter->fx16_tex4_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "tex4");
			filter->fx16_src_size_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "src_size");
			filter->fx16_inv_src_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "inv_src_size");
			filter->fx16_inv_dst_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "inv_dst_size");
			filter->fx16_sharpness_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "sharpness");
			filter->fx16_chroma_bicubic_param = gs_effect_get_param_by_name(filter->fsrcnnx16_effect, "chroma_bicubic");
		}
	} else if (filter->type == S_TYPE_ARTCNN_C4F16 && !filter->artcnn_effect && !filter->tried_art_effect) {
		filter->tried_art_effect = true;
		char *p = obs_module_file("artcnn_c4f16_upscale.effect");
		char *err = NULL;
		if (p) {
			filter->artcnn_effect = gs_effect_create_from_file(p, &err);
			bfree(p);
		}
		if (err) {
			warn("artcnn_c4f16_upscale.effect: %s", err);
			bfree(err);
		}
		if (filter->artcnn_effect) {
			filter->art_tex0_param = gs_effect_get_param_by_name(filter->artcnn_effect, "tex0");
			filter->art_tex1_param = gs_effect_get_param_by_name(filter->artcnn_effect, "tex1");
			filter->art_tex2_param = gs_effect_get_param_by_name(filter->artcnn_effect, "tex2");
			filter->art_tex3_param = gs_effect_get_param_by_name(filter->artcnn_effect, "tex3");
			filter->art_tex4_param = gs_effect_get_param_by_name(filter->artcnn_effect, "tex4");
			filter->art_src_size_param = gs_effect_get_param_by_name(filter->artcnn_effect, "src_size");
			filter->art_inv_src_param = gs_effect_get_param_by_name(filter->artcnn_effect, "inv_src_size");
			filter->art_inv_dst_param = gs_effect_get_param_by_name(filter->artcnn_effect, "inv_dst_size");
			filter->art_chroma_bicubic_param = gs_effect_get_param_by_name(filter->artcnn_effect, "chroma_bicubic");
		}
	}
}

static bool is_backend_effect_ready(const struct nv_superresolution_data *filter)
{
	if (!filter->effect)
		return false;
	if (filter->type == S_TYPE_NIS_SHADER)
		return !filter->tried_nis_effect || filter->nis_effect != NULL;
	if (filter->type == S_TYPE_FSRCNNX)
		return !filter->tried_fx_effect || filter->fsrcnnx_effect != NULL;
	if (filter->type == S_TYPE_FSRCNNX16)
		return !filter->tried_fx16_effect || filter->fsrcnnx16_effect != NULL;
	if (filter->type == S_TYPE_ARTCNN_C4F16)
		return !filter->tried_art_effect || filter->artcnn_effect != NULL;
	return true;
}

static void refresh_target_dimensions(struct nv_superresolution_data *filter, obs_source_t *target)
{
	if (!target) {
		filter->target_width = 0;
		filter->target_height = 0;
		filter->is_target_valid = false;
		return;
	}

	const uint32_t cx = obs_source_get_base_width(target);
	const uint32_t cy = obs_source_get_base_height(target);
	filter->target_width = cx;
	filter->target_height = cy;

	filter->is_target_valid = (cx > 0 && cy > 0) && is_backend_effect_ready(filter);
	filter->invalid_ar_size = false;
	filter->invalid_sr_size = false;

	if (!filter->is_target_valid) {
		rtx_atomic_set(&filter->ui_invalid_ar, false);
		rtx_atomic_set(&filter->ui_invalid_sr, false);
		return;
	}

	uint32_t cx_out = cx;
	uint32_t cy_out = cy;

	if (filter->apply_ar) {
		bool ar_ok = rtx_validate_maxine_size(S_SCALE_NONE, cx, cy, cx, cy);
		filter->invalid_ar_size = !ar_ok;
		if (!ar_ok)
			filter->is_target_valid = false;
	}

	if (filter->is_target_valid && filter->type != S_TYPE_NONE) {
		rtx_compute_output_size(filter->type, filter->scale, cx, cy,
					filter->custom_w, filter->custom_h, &cx_out, &cy_out);
		bool sr_ok;
		if (rtx_backend_is_cnn(filter->type)) {
			sr_ok = rtx_validate_cnn_size(cx, cy, cx_out, cy_out);
		} else if (rtx_backend_supports_arbitrary_scale(filter->type)) {
			sr_ok = rtx_validate_d3d11_vsr_size(cx, cy, cx_out, cy_out);
		} else {
			sr_ok = rtx_validate_maxine_size(filter->scale, cx, cy, cx_out, cy_out);
		}
		filter->invalid_sr_size = !sr_ok;
		if (!sr_ok)
			filter->is_target_valid = false;
	}

	rtx_atomic_set(&filter->ui_invalid_ar, filter->invalid_ar_size);
	rtx_atomic_set(&filter->ui_invalid_sr, filter->invalid_sr_size);

	if (!filter->is_target_valid) {
		if (filter->show_size_error) {
			warn("Source resolution (%ux%u -> %ux%u) is outside valid bounds for selected mode.",
			     cx, cy, cx_out, cy_out);
			filter->show_size_error = false;
		}
		return;
	}
	filter->show_size_error = true;

	if (cx != filter->width || cy != filter->height ||
	    cx_out != filter->out_width || cy_out != filter->out_height) {
		filter->width = cx;
		filter->height = cy;
		filter->out_width = cx_out;
		filter->out_height = cy_out;
		filter->are_images_allocated = false;
		filter->reconfigure_hw_scaler = true;
	}
}

static int get_recommended_default_backend(void)
{
#ifdef __APPLE__
	if (g_metalfx_supported)
		return S_TYPE_METALFX;
	return S_TYPE_FSRCNNX16;
#else
	/* FSRCNNX 16ch + v2.4 Camera Pipeline runs deterministically on every RTX/GTX GPU with zero driver setup */
	return S_TYPE_FSRCNNX16;
#endif
}

static void *nv_superres_filter_create(obs_data_t *settings, obs_source_t *context)
{
	struct nv_superresolution_data *filter = (struct nv_superresolution_data *)bzalloc(sizeof(*filter));
	if (!filter)
		return NULL;

	filter->context = context;
	rtx_mutex_init(&filter->settings_mutex);
	filter->type = get_recommended_default_backend();
	filter->preset = S_PRESET_CAM_NAT;
	filter->scale = S_SCALE_DEFAULT;
	filter->sr_mode = S_MODE_DEFAULT;
	filter->ar_mode = S_MODE_DEFAULT;
	filter->strength = S_STRENGTH_DEFAULT;
	filter->preserve_alpha = true;
	filter->camera_denoise = 0.15f;
	filter->clarity = 0.20f;
	filter->detail_control = true;
	filter->detail_blend = 1.30f;
	filter->detail_core = 0.005f;
	filter->overshoot_limit = 0.035f;
	filter->backproj_strength = 0.0f;
	filter->skin_protect = 0.65f;
	filter->chroma_bicubic = true;
	filter->compare_split = 0.0f;
	filter->diag_mode = S_DIAG_OFF;
	filter->show_size_error = true;
	filter->custom_w = 1920;
	filter->custom_h = 1080;
	rtx_atomic_set(&filter->processing_stopped, false);
	rtx_atomic_set(&filter->got_new_frame, true);
	rtx_atomic_set(&filter->reactivated, false);
	rtx_atomic_set(&filter->vsr_live_active, false);
	rtx_atomic_set(&filter->ui_invalid_sr, false);
	rtx_atomic_set(&filter->ui_invalid_ar, false);

	/* Load only the lightweight composite shader at filter-create time; backend CNN shaders lazy-load on use */
	char *effect_path = obs_module_file("rtx_superresolution.effect");
	char *load_err = NULL;

	if (!effect_path) {
		error("obs_module_file('rtx_superresolution.effect') returned NULL — check plugin data/Resources directory");
	}

	obs_enter_graphics();
	if (effect_path)
		filter->effect = gs_effect_create_from_file(effect_path, &load_err);

	if (filter->effect) {
		filter->image_param = gs_effect_get_param_by_name(filter->effect, "image");
		filter->upscaled_param = gs_effect_get_param_by_name(filter->effect, "image_upscaled");
		filter->alpha_source_param = gs_effect_get_param_by_name(filter->effect, "alpha_source");
		filter->backproj_stats_param = gs_effect_get_param_by_name(filter->effect, "backproj_stats");
		filter->orig_bounds_param = gs_effect_get_param_by_name(filter->effect, "orig_bounds");
		filter->src_size_param = gs_effect_get_param_by_name(filter->effect, "src_size");
		filter->inv_src_size_param = gs_effect_get_param_by_name(filter->effect, "inv_src_size");
		filter->inv_dst_size_param = gs_effect_get_param_by_name(filter->effect, "inv_dst_size");
		filter->multiplier_param = gs_effect_get_param_by_name(filter->effect, "multiplier");
		filter->sdr_white_param = gs_effect_get_param_by_name(filter->effect, "sdr_white_nits");
		filter->preserve_alpha_param = gs_effect_get_param_by_name(filter->effect, "preserve_alpha");
		filter->detail_blend_param = gs_effect_get_param_by_name(filter->effect, "detail_blend");
		filter->detail_control_param = gs_effect_get_param_by_name(filter->effect, "detail_control");
		filter->detail_core_param = gs_effect_get_param_by_name(filter->effect, "detail_core");
		filter->overshoot_limit_param = gs_effect_get_param_by_name(filter->effect, "overshoot_limit");
		filter->backproj_strength_param = gs_effect_get_param_by_name(filter->effect, "backproj_strength");
		filter->skin_protect_param = gs_effect_get_param_by_name(filter->effect, "skin_protect");
		filter->denoise_strength_param = gs_effect_get_param_by_name(filter->effect, "denoise_strength");
		filter->sharpen_strength_param = gs_effect_get_param_by_name(filter->effect, "sharpen_strength");
		filter->clarity_strength_param = gs_effect_get_param_by_name(filter->effect, "clarity_strength");
		filter->fused_enhance_param = gs_effect_get_param_by_name(filter->effect, "fused_enhance");
		filter->use_orig_bounds_param = gs_effect_get_param_by_name(filter->effect, "use_orig_bounds");
		filter->bounds_in_linear_param = gs_effect_get_param_by_name(filter->effect, "bounds_in_linear");
		filter->compare_split_param = gs_effect_get_param_by_name(filter->effect, "compare_split");
		filter->diag_mode_param = gs_effect_get_param_by_name(filter->effect, "diag_mode");
	}
	obs_leave_graphics();

	bfree(effect_path);

	if (!filter->effect) {
		error("Failed to load rtx_superresolution.effect: %s", load_err ? load_err : "unknown");
		if (load_err)
			bfree(load_err);
		rtx_mutex_destroy(&filter->settings_mutex);
		bfree(filter);
		return NULL;
	}
	if (load_err) {
		warn("rtx_superresolution.effect warning: %s", load_err);
		bfree(load_err);
	}

	nv_superres_filter_update(filter, settings);
	sync_pending_settings(filter);
	return filter;
}

static struct obs_source_frame *nv_superres_filter_video(void *data, struct obs_source_frame *frame)
{
	struct nv_superresolution_data *filter = (struct nv_superresolution_data *)data;
	rtx_atomic_set(&filter->got_new_frame, true);
	return frame;
}

static void nv_superres_filter_tick(void *data, float t)
{
	UNUSED_PARAMETER(t);
	struct nv_superresolution_data *filter = (struct nv_superresolution_data *)data;

	sync_pending_settings(filter);

	obs_source_t *target = obs_filter_get_target(filter->context);
	if (!target) {
		filter->target_width = 0;
		filter->target_height = 0;
		filter->is_target_valid = false;
		return;
	}

	/* Always keep target_width / target_height fresh even when processing_stopped == true */
	if (rtx_atomic_get(&filter->processing_stopped)) {
		filter->target_width = obs_source_get_base_width(target);
		filter->target_height = obs_source_get_base_height(target);
		return;
	}

	refresh_target_dimensions(filter, target);
	filter->processed_frame = false;
}

static void nv_superres_filter_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct nv_superresolution_data *filter = (struct nv_superresolution_data *)data;

	sync_pending_settings(filter);

	if (rtx_atomic_swap(&filter->reactivated, false))
		filter->processed_frame = false;

	if (rtx_atomic_get(&filter->processing_stopped)) {
		skip_video_filter_preserve_srgb(filter);
		return;
	}

	obs_source_t *const target = obs_filter_get_target(filter->context);
	obs_source_t *const parent = obs_filter_get_parent(filter->context);

	if (!target || !parent) {
		skip_video_filter_preserve_srgb(filter);
		return;
	}

	/* Lazy-load only the active backend shader on graphics thread */
	ensure_backend_effect_loaded(filter);

	/* Ensure dimensions & validation reflect any settings applied since last tick */
	refresh_target_dimensions(filter, target);

	if (filter->type == S_TYPE_NONE && !filter->apply_ar) {
		release_gpu_resources_for_passthrough(filter);
		skip_video_filter_preserve_srgb(filter);
		return;
	}

	if (!filter->is_target_valid) {
		skip_video_filter_preserve_srgb(filter);
		return;
	}

	reclaim_unused_optional_rts(filter);

	if (filter->processed_frame && filter->has_valid_output && filter->are_images_allocated) {
		if (needs_universal_enhance(filter) && !can_use_fused_enhance(filter) && !filter->enhance_valid) {
			run_universal_enhance_pass(filter);
			filter->bp_valid = false;
		}
		if (filter->backproj_strength > 0.001f && !filter->bp_valid)
			run_backproj_passes(filter);
		if ((filter->detail_control || filter->diag_mode == S_DIAG_OVERSHOOT) && !filter->orig_bounds_valid)
			run_orig_bounds_pass(filter);
		filter->post_params_dirty = false;
		if (!draw_superresolution(filter))
			skip_video_filter_preserve_srgb(filter);
		return;
	}

#ifdef _WIN32
	if (filter->destroy_ar) {
		if (g_nvvfx_loaded)
			destroy_nvfx_bundle(&filter->ar_handle, &filter->gpu_ar_src_img, &filter->gpu_ar_dst_img);
		filter->destroy_ar = false;
	}

	if (filter->destroy_sr) {
		if (g_nvvfx_loaded) {
			destroy_gpu_nvcv_image(&filter->gpu_dst_tmp_img);
			destroy_nvfx_bundle(&filter->sr_handle, &filter->gpu_sr_src_img, &filter->gpu_sr_dst_img);
		}
		filter->destroy_sr = false;
	}
#endif

	if (!initialize_fx(filter)) {
		skip_video_filter_preserve_srgb(filter);
		return;
	}

	const enum gs_color_space preferred_spaces[] = {
		GS_CS_SRGB,
		GS_CS_SRGB_16F,
		GS_CS_709_EXTENDED,
		GS_CS_709_SCRGB,
	};
	const enum gs_color_space source_space =
		obs_source_get_color_space(target, OBS_COUNTOF(preferred_spaces), preferred_spaces);

	if (filter->space != source_space || !filter->are_images_allocated) {
		filter->space = source_space;
		if (!init_all_resources(filter)) {
			skip_video_filter_preserve_srgb(filter);
			return;
		}
	}

#ifdef _WIN32
	if (g_nvvfx_loaded) {
		if (filter->ar_handle && filter->reload_ar_fx && !load_ar_fx(filter)) {
			skip_video_filter_preserve_srgb(filter);
			return;
		}
		if (filter->sr_handle && filter->reload_sr_fx && !load_sr_fx(filter)) {
			skip_video_filter_preserve_srgb(filter);
			return;
		}
	}
#endif

	if (!filter->render) {
		skip_video_filter_preserve_srgb(filter);
		return;
	}

	const uint32_t target_flags = obs_source_get_output_flags(target);
	const bool async = (target_flags & OBS_SOURCE_ASYNC) != 0;
	const bool has_new = async ? rtx_atomic_swap(&filter->got_new_frame, false) : true;

	/*
	 * Fast-path for 30fps DeckLink / async cameras on a 60fps OBS canvas:
	 * when no new video frame arrived and we already hold a valid upscaled output,
	 * skip redundant input render / CameraDenoise / 4K post-passes and redraw directly.
	 */
	if (async && !has_new && filter->done_initial_render && filter->has_valid_output &&
	    filter->are_images_allocated) {
		if (filter->post_params_dirty) {
			if (needs_universal_enhance(filter) && !can_use_fused_enhance(filter) && !filter->enhance_valid) {
				run_universal_enhance_pass(filter);
				filter->bp_valid = false;
			}
			if (filter->backproj_strength > 0.001f && !filter->bp_valid)
				run_backproj_passes(filter);
			if ((filter->detail_control || filter->diag_mode == S_DIAG_OVERSHOOT) && !filter->orig_bounds_valid)
				run_orig_bounds_pass(filter);
			filter->post_params_dirty = false;
		}
		filter->processed_frame = true;
		if (!draw_superresolution(filter))
			skip_video_filter_preserve_srgb(filter);
		return;
	}

	render_source_to_render_tex(filter, target, parent);

	if (filter->done_initial_render && filter->are_images_allocated) {
		bool ok = filter->has_valid_output;
		if (!async || has_new || !filter->has_valid_output) {
			if (filter->type == S_TYPE_NIS_SHADER) {
				ok = run_nis_shader_pipeline(filter);
			} else if (filter->type == S_TYPE_FSRCNNX) {
				ok = run_fsrcnnx_pipeline(filter);
			} else if (filter->type == S_TYPE_FSRCNNX16) {
				ok = run_fsrcnnx16_pipeline(filter);
			} else if (filter->type == S_TYPE_ARTCNN_C4F16) {
				ok = run_artcnn_c4f16_pipeline(filter);
			}
#ifdef _WIN32
			else if (filter->type == S_TYPE_D3D11_VSR) {
				ok = run_d3d11_vsr_pipeline(filter);
			} else if (use_any_maxine(filter)) {
				ok = run_maxine_pipeline(filter, filter->dst_img);
			}
#endif
#ifdef __APPLE__
			else if (filter->type == S_TYPE_METALFX) {
				ok = run_metalfx_pipeline(filter);
			}
#endif
			else {
				ok = false;
			}
			filter->has_valid_output = ok;
		}

		if (ok && filter->has_valid_output) {
			filter->enhance_valid = false;
			if (needs_universal_enhance(filter) && !can_use_fused_enhance(filter))
				run_universal_enhance_pass(filter);
			filter->bp_valid = false;
			if (filter->backproj_strength > 0.001f)
				run_backproj_passes(filter);
			filter->orig_bounds_valid = false;
			if (filter->detail_control || filter->diag_mode == S_DIAG_OVERSHOOT)
				run_orig_bounds_pass(filter);
			filter->post_params_dirty = false;
			filter->processed_frame = true;
			if (!draw_superresolution(filter))
				skip_video_filter_preserve_srgb(filter);
		} else {
			skip_video_filter_preserve_srgb(filter);
		}
	} else {
		skip_video_filter_preserve_srgb(filter);
	}
}

static enum gs_color_space nv_superres_filter_get_color_space(void *data, size_t count,
							      const enum gs_color_space *preferred_spaces)
{
	struct nv_superresolution_data *const filter = (struct nv_superresolution_data *)data;
	obs_source_t *target = obs_filter_get_target(filter->context);

	/* Transparent passthrough: report exact target color space so OBS color pipeline is untouched */
	if ((filter->type == S_TYPE_NONE && !filter->apply_ar) || !filter->is_target_valid ||
	    rtx_atomic_get(&filter->processing_stopped)) {
		return target ? obs_source_get_color_space(target, count, preferred_spaces) : GS_CS_SRGB;
	}

	if (filter->type == S_TYPE_D3D11_VSR && filter->enable_truehdr &&
	    rtx_atomic_get(&g_d3d11_truehdr_supported)) {
		for (size_t i = 0; i < count; ++i) {
			if (preferred_spaces[i] == GS_CS_709_EXTENDED ||
			    preferred_spaces[i] == GS_CS_709_SCRGB) {
				return preferred_spaces[i];
			}
		}
		return GS_CS_709_EXTENDED;
	}

	const enum gs_color_space potential_spaces[] = {
		GS_CS_SRGB,
		GS_CS_SRGB_16F,
		GS_CS_709_EXTENDED,
		GS_CS_709_SCRGB,
	};
	const enum gs_color_space source_space =
		target ? obs_source_get_color_space(target, OBS_COUNTOF(potential_spaces), potential_spaces)
		       : GS_CS_SRGB;

	enum gs_color_space space = source_space;
	for (size_t i = 0; i < count; ++i) {
		space = preferred_spaces[i];
		if (space == source_space)
			break;
	}
	return space;
}

static uint32_t nv_superres_filter_width(void *data)
{
	struct nv_superresolution_data *const filter = (struct nv_superresolution_data *)data;
	return (filter->type != S_TYPE_NONE && filter->is_target_valid &&
		is_backend_effect_ready(filter) && !rtx_atomic_get(&filter->processing_stopped))
		       ? filter->out_width
		       : filter->target_width;
}

static uint32_t nv_superres_filter_height(void *data)
{
	struct nv_superresolution_data *const filter = (struct nv_superresolution_data *)data;
	return (filter->type != S_TYPE_NONE && filter->is_target_valid &&
		is_backend_effect_ready(filter) && !rtx_atomic_get(&filter->processing_stopped))
		       ? filter->out_height
		       : filter->target_height;
}

static void nv_superres_filter_activate(void *data)
{
	struct nv_superresolution_data *const filter = (struct nv_superresolution_data *)data;
	rtx_atomic_set(&filter->reactivated, true);
	rtx_atomic_set(&filter->got_new_frame, true);
}

/* ---------------- OBS Properties UI ---------------- */

/* Weak-source guarded properties context: prevents UAF if filter is removed while UI dialog is open */
struct nv_sr_prop_ctx {
	obs_weak_source_t *weak_src;
	struct nv_superresolution_data *filter;
};

static void nv_sr_prop_ctx_destroy(void *param)
{
	struct nv_sr_prop_ctx *pctx = (struct nv_sr_prop_ctx *)param;
	if (!pctx)
		return;
	if (pctx->weak_src)
		obs_weak_source_release(pctx->weak_src);
	bfree(pctx);
}

static void update_validation_messages(obs_properties_t *ppts, struct nv_superresolution_data *filter,
				       int current_type, bool current_ar)
{
	if (!ppts || !filter)
		return;

	bool sr_warn = (current_type != S_TYPE_NONE) && rtx_atomic_get(&filter->ui_invalid_sr);
	bool ar_warn = current_ar && rtx_atomic_get(&filter->ui_invalid_ar);
	bool vsr_inactive_warn = (current_type == S_TYPE_D3D11_VSR) && !rtx_atomic_get(&g_d3d11_vsr_ai_verified);
	bool valid = !sr_warn && !ar_warn && !vsr_inactive_warn;

	obs_property_set_visible(obs_properties_get(ppts, S_VALID_TARGET), valid);
	obs_property_set_visible(obs_properties_get(ppts, S_VSR_INACTIVE_WARN), vsr_inactive_warn);
	obs_property_set_visible(obs_properties_get(ppts, S_INVALID_ERROR), sr_warn || ar_warn);
	obs_property_set_visible(obs_properties_get(ppts, S_INVALID_WARNING_SR), sr_warn);
	obs_property_set_visible(obs_properties_get(ppts, S_INVALID_WARNING_AR), ar_warn);
}

static bool on_ui_settings_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	UNUSED_PARAMETER(p);
	int type = (int)obs_data_get_int(settings, S_TYPE);
	int scale = (int)obs_data_get_int(settings, S_SCALE);
	bool ar_on = obs_data_get_bool(settings, S_ENABLE_AR);
	bool dc_on = obs_data_get_bool(settings, S_DETAIL_CONTROL);
	bool show_adv = obs_data_get_bool(settings, S_SHOW_ADVANCED);

	bool is_flex = rtx_backend_supports_arbitrary_scale(type);
	bool is_custom = is_flex && (scale == S_SCALE_CUSTOM);

	obs_property_t *p_scale = obs_properties_get(ppts, S_SCALE);
	obs_property_t *p_cw = obs_properties_get(ppts, S_CUSTOM_WIDTH);
	obs_property_t *p_ch = obs_properties_get(ppts, S_CUSTOM_HEIGHT);
	obs_property_t *p_str = obs_properties_get(ppts, S_STRENGTH);
	obs_property_t *p_skin = obs_properties_get(ppts, S_SKIN_PROTECT);
	obs_property_t *p_grp1 = obs_properties_get(ppts, S_GRP_NOISE_CLARITY);
	obs_property_t *p_grp2 = obs_properties_get(ppts, S_GRP_DETAIL);
	obs_property_t *p_grp3 = obs_properties_get(ppts, S_GRP_DIAG_BACKEND);
	obs_property_t *p_hdr = obs_properties_get(ppts, S_ENABLE_TRUEHDR);
	obs_property_t *p_sr_mode = obs_properties_get(ppts, S_MODE_SR);
	obs_property_t *p_ar_mode = obs_properties_get(ppts, S_MODE_AR);
	obs_property_t *p_dcore = obs_properties_get(ppts, S_DETAIL_CORE);
	obs_property_t *p_olim = obs_properties_get(ppts, S_OVERSHOOT_LIMIT);
	obs_property_t *p_cbic = obs_properties_get(ppts, S_CHROMA_BICUBIC);

	if (p_scale)
		obs_property_set_visible(p_scale, type != S_TYPE_NONE);
	if (p_cw)
		obs_property_set_visible(p_cw, is_custom);
	if (p_ch)
		obs_property_set_visible(p_ch, is_custom);
	if (p_str)
		obs_property_set_visible(p_str, type != S_TYPE_NONE);
	if (p_skin)
		obs_property_set_visible(p_skin, type != S_TYPE_NONE);
	if (p_grp1)
		obs_property_set_visible(p_grp1, show_adv);
	if (p_grp2)
		obs_property_set_visible(p_grp2, show_adv);
	if (p_grp3)
		obs_property_set_visible(p_grp3, show_adv);
	if (p_hdr)
		obs_property_set_visible(p_hdr, type == S_TYPE_D3D11_VSR && rtx_atomic_get(&g_d3d11_truehdr_supported));
	if (p_sr_mode)
		obs_property_set_visible(p_sr_mode, type == S_TYPE_SR);
	if (p_ar_mode)
		obs_property_set_visible(p_ar_mode, ar_on);
	if (p_dcore)
		obs_property_set_visible(p_dcore, dc_on);
	if (p_olim)
		obs_property_set_visible(p_olim, dc_on);
	if (p_cbic)
		obs_property_set_visible(p_cbic, type == S_TYPE_FSRCNNX || type == S_TYPE_FSRCNNX16 ||
							type == S_TYPE_ARTCNN_C4F16);

	struct nv_sr_prop_ctx *pctx = (struct nv_sr_prop_ctx *)obs_properties_get_param(ppts);
	if (pctx && pctx->weak_src) {
		obs_source_t *src = obs_weak_source_get_source(pctx->weak_src);
		if (src) {
			update_validation_messages(ppts, pctx->filter, type, ar_on);
			obs_source_release(src);
		}
	}

	return true;
}

static bool on_preset_modified(obs_properties_t *ppts, obs_property_t *p, obs_data_t *settings)
{
	int preset = (int)obs_data_get_int(settings, S_PRESET);
	if (preset == S_PRESET_CAM_NAT) {
		obs_data_set_int(settings, S_SCALE, S_SCALE_2x);
		obs_data_set_double(settings, S_CAMERA_DENOISE, 15.0);
		obs_data_set_double(settings, S_STRENGTH, 0.45);
		obs_data_set_double(settings, S_CLARITY, 20.0);
		obs_data_set_bool(settings, S_DETAIL_CONTROL, true);
		obs_data_set_double(settings, S_DETAIL_BLEND, 130.0);
		obs_data_set_double(settings, S_DETAIL_CORE, 0.005);
		obs_data_set_double(settings, S_OVERSHOOT_LIMIT, 0.035);
		obs_data_set_double(settings, S_SKIN_PROTECT, 65.0);
		obs_data_set_double(settings, S_BACKPROJ_STRENGTH, 0.0);
		obs_data_set_bool(settings, S_CHROMA_BICUBIC, true);
		if (g_nvvfx_supports_ar)
			obs_data_set_bool(settings, S_ENABLE_AR, false);
	} else if (preset == S_PRESET_CAM_CRISP) {
		obs_data_set_int(settings, S_SCALE, S_SCALE_2x);
		obs_data_set_double(settings, S_CAMERA_DENOISE, 10.0);
		obs_data_set_double(settings, S_STRENGTH, 0.65);
		obs_data_set_double(settings, S_CLARITY, 35.0);
		obs_data_set_bool(settings, S_DETAIL_CONTROL, true);
		obs_data_set_double(settings, S_DETAIL_BLEND, 155.0);
		obs_data_set_double(settings, S_DETAIL_CORE, 0.004);
		obs_data_set_double(settings, S_OVERSHOOT_LIMIT, 0.045);
		obs_data_set_double(settings, S_SKIN_PROTECT, 55.0);
		obs_data_set_double(settings, S_BACKPROJ_STRENGTH, 45.0);
		obs_data_set_bool(settings, S_CHROMA_BICUBIC, true);
		if (g_nvvfx_supports_ar)
			obs_data_set_bool(settings, S_ENABLE_AR, false);
	} else if (preset == S_PRESET_CAM_LOWLT) {
		obs_data_set_int(settings, S_SCALE, S_SCALE_2x);
		obs_data_set_double(settings, S_CAMERA_DENOISE, 45.0);
		obs_data_set_double(settings, S_STRENGTH, 0.45);
		obs_data_set_double(settings, S_CLARITY, 20.0);
		obs_data_set_bool(settings, S_DETAIL_CONTROL, true);
		obs_data_set_double(settings, S_DETAIL_BLEND, 125.0);
		obs_data_set_double(settings, S_DETAIL_CORE, 0.010);
		obs_data_set_double(settings, S_OVERSHOOT_LIMIT, 0.030);
		obs_data_set_double(settings, S_SKIN_PROTECT, 75.0);
		obs_data_set_double(settings, S_BACKPROJ_STRENGTH, 30.0);
		obs_data_set_bool(settings, S_CHROMA_BICUBIC, true);
		if (g_nvvfx_supports_ar)
			obs_data_set_bool(settings, S_ENABLE_AR, false);
	} else if (preset == S_PRESET_COMPRESSED) {
		obs_data_set_int(settings, S_SCALE, S_SCALE_2x);
		obs_data_set_double(settings, S_CAMERA_DENOISE, 30.0);
		obs_data_set_double(settings, S_STRENGTH, 0.35);
		obs_data_set_double(settings, S_CLARITY, 15.0);
		obs_data_set_bool(settings, S_DETAIL_CONTROL, true);
		obs_data_set_double(settings, S_DETAIL_BLEND, 115.0);
		obs_data_set_double(settings, S_DETAIL_CORE, 0.008);
		obs_data_set_double(settings, S_OVERSHOOT_LIMIT, 0.025);
		obs_data_set_double(settings, S_SKIN_PROTECT, 40.0);
		obs_data_set_double(settings, S_BACKPROJ_STRENGTH, 25.0);
		obs_data_set_bool(settings, S_CHROMA_BICUBIC, true);
		if (g_nvvfx_supports_ar) {
			obs_data_set_bool(settings, S_ENABLE_AR, true);
			obs_data_set_int(settings, S_MODE_AR, S_MODE_WEAK);
		}
		if (g_nvvfx_supports_sr)
			obs_data_set_int(settings, S_MODE_SR, S_MODE_WEAK);
	} else if (preset == S_PRESET_GAME_UI) {
		obs_data_set_int(settings, S_SCALE, S_SCALE_2x);
		obs_data_set_double(settings, S_CAMERA_DENOISE, 0.0);
		obs_data_set_double(settings, S_STRENGTH, 0.55);
		obs_data_set_double(settings, S_CLARITY, 25.0);
		obs_data_set_bool(settings, S_DETAIL_CONTROL, true);
		obs_data_set_double(settings, S_DETAIL_BLEND, 140.0);
		obs_data_set_double(settings, S_DETAIL_CORE, 0.002);
		obs_data_set_double(settings, S_OVERSHOOT_LIMIT, 0.040);
		obs_data_set_double(settings, S_SKIN_PROTECT, 0.0);
		obs_data_set_double(settings, S_BACKPROJ_STRENGTH, 40.0);
		obs_data_set_bool(settings, S_CHROMA_BICUBIC, true);
		if (g_nvvfx_supports_ar)
			obs_data_set_bool(settings, S_ENABLE_AR, false);
	}

	return on_ui_settings_modified(ppts, p, settings);
}

static bool on_verify_clicked(obs_properties_t *ppts, obs_property_t *p, void *data)
{
	UNUSED_PARAMETER(p);
	UNUSED_PARAMETER(data);
	struct nv_sr_prop_ctx *pctx = (struct nv_sr_prop_ctx *)obs_properties_get_param(ppts);
	obs_source_t *src = (pctx && pctx->weak_src) ? obs_weak_source_get_source(pctx->weak_src) : NULL;
	struct nv_superresolution_data *filter = src ? pctx->filter : NULL;

#ifdef _WIN32
	/*
	 * NVIDIA's RTX VSR driver allows only a single active hardware VSR session per GPU.
	 * If this filter already has a live verified D3D11 VSR session running, skip spawning a
	 * competing probe D3D11 device (avoids UI hitch & driver contention during live broadcast).
	 */
	bool live_session_active = filter && rtx_atomic_get(&filter->vsr_live_active) &&
				   d3d11_vsr_is_driver_dll_loaded();
	if (live_session_active && rtx_atomic_get(&g_d3d11_vsr_ai_verified)) {
		info("D3D11 VSR status verified via active live session (skipped competing probe device)");
	} else {
		d3d11_vsr_caps_t caps;
		if (d3d11_vsr_probe_caps(&caps)) {
			rtx_atomic_set(&g_d3d11_vsr_supported, caps.vsr_api_supported);
			rtx_atomic_set(&g_d3d11_truehdr_supported, caps.truehdr_api_supported);

			if (caps.vsr_ai_verified) {
				rtx_atomic_set(&g_d3d11_vsr_ai_verified, true);
			} else if (rtx_atomic_get(&g_d3d11_vsr_ai_verified) && live_session_active) {
				info("D3D11 VSR re-probe skipped overwrite: live VSR session is already active (L1=%.2f, dll=%s)",
				     caps.vsr_probe_l1, caps.vsr_dll_loaded ? "loaded" : "none");
			} else {
				rtx_atomic_set(&g_d3d11_vsr_ai_verified, false);
			}

			info("D3D11 VSR status refreshed | GPU: %s | AI Active: %s (probe L1=%.2f, dll=%s) | TrueHDR: %s",
			     caps.gpu_name,
			     rtx_atomic_get(&g_d3d11_vsr_ai_verified) ? "YES" : "NO",
			     caps.vsr_probe_l1,
			     caps.vsr_dll_loaded ? "loaded" : "none",
			     rtx_atomic_get(&g_d3d11_truehdr_supported) ? "yes" : "no");
		}
	}
#endif
	if (filter) {
		rtx_mutex_lock(&filter->settings_mutex);
		int cur_type = filter->pending.type;
		bool cur_ar = filter->pending.apply_ar;
		rtx_mutex_unlock(&filter->settings_mutex);
		update_validation_messages(ppts, filter, cur_type, cur_ar);
	}
	if (src)
		obs_source_release(src);
	return true;
}

static obs_properties_t *nv_superres_filter_properties(void *data)
{
	struct nv_superresolution_data *filter = (struct nv_superresolution_data *)data;
	struct nv_sr_prop_ctx *pctx = NULL;
	if (filter && filter->context) {
		pctx = (struct nv_sr_prop_ctx *)bzalloc(sizeof(*pctx));
		if (pctx) {
			pctx->weak_src = obs_source_get_weak_source(filter->context);
			pctx->filter = filter;
		}
	}
	obs_properties_t *ppts = obs_properties_create_param(pctx, nv_sr_prop_ctx_destroy);

	/* ---------------- Basic View (7 Essential Controls) ---------------- */

	obs_property_t *preset = obs_properties_add_list(
		ppts, S_PRESET, TEXT_PRESET, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_set_long_description(preset, TEXT_PRESET_DESC);
	obs_property_list_add_int(preset, TEXT_PRESET_CAM_NAT, S_PRESET_CAM_NAT);
	obs_property_list_add_int(preset, TEXT_PRESET_CAM_CRISP, S_PRESET_CAM_CRISP);
	obs_property_list_add_int(preset, TEXT_PRESET_CAM_LOWLT, S_PRESET_CAM_LOWLT);
	obs_property_list_add_int(preset, TEXT_PRESET_COMPRESSED, S_PRESET_COMPRESSED);
	obs_property_list_add_int(preset, TEXT_PRESET_GAME_UI, S_PRESET_GAME_UI);
	obs_property_list_add_int(preset, TEXT_PRESET_CUSTOM, S_PRESET_CUSTOM);
	obs_property_set_modified_callback(preset, on_preset_modified);

	/* Engines ordered from highest quality/performance to lightest (macOS MetalFX separated) */
	obs_property_t *filter_type = obs_properties_add_list(
		ppts, S_TYPE, TEXT_FILTER, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_set_long_description(filter_type, TEXT_FILTER_DESC);
#ifdef __APPLE__
	if (g_metalfx_supported)
		obs_property_list_add_int(filter_type, TEXT_FILTER_METALFX, S_TYPE_METALFX);
#endif
	obs_property_list_add_int(filter_type, TEXT_FILTER_ARTCNN, S_TYPE_ARTCNN_C4F16);
	obs_property_list_add_int(filter_type, TEXT_FILTER_FSRCNNX16, S_TYPE_FSRCNNX16);
#ifdef _WIN32
	if (g_nvvfx_supports_sr)
		obs_property_list_add_int(filter_type, TEXT_FILTER_SR, S_TYPE_SR);
	if (rtx_atomic_get(&g_d3d11_vsr_supported))
		obs_property_list_add_int(filter_type, TEXT_FILTER_D3D11_VSR, S_TYPE_D3D11_VSR);
#endif
	obs_property_list_add_int(filter_type, TEXT_FILTER_FSRCNNX, S_TYPE_FSRCNNX);
#ifdef _WIN32
	if (g_nvvfx_supports_up)
		obs_property_list_add_int(filter_type, TEXT_FILTER_UP, S_TYPE_UP);
#endif
	obs_property_list_add_int(filter_type, TEXT_FILTER_NIS, S_TYPE_NIS_SHADER);
	obs_property_list_add_int(filter_type, TEXT_FILTER_NONE, S_TYPE_NONE);
	obs_property_set_modified_callback(filter_type, on_ui_settings_modified);

	obs_property_t *scale = obs_properties_add_list(
		ppts, S_SCALE, TEXT_SCALE, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(scale, TEXT_SCALE_NONE, S_SCALE_NONE);
	obs_property_list_add_int(scale, TEXT_SCALE_SIZE_133x, S_SCALE_133x);
	obs_property_list_add_int(scale, TEXT_SCALE_SIZE_15x, S_SCALE_15x);
	obs_property_list_add_int(scale, TEXT_SCALE_SIZE_2x, S_SCALE_2x);
	obs_property_list_add_int(scale, TEXT_SCALE_SIZE_3x, S_SCALE_3x);
	obs_property_list_add_int(scale, TEXT_SCALE_SIZE_4x, S_SCALE_4x);
	obs_property_list_add_int(scale, TEXT_SCALE_1080P, S_SCALE_TARGET_1080);
	obs_property_list_add_int(scale, TEXT_SCALE_1440P, S_SCALE_TARGET_1440);
	obs_property_list_add_int(scale, TEXT_SCALE_2160P, S_SCALE_TARGET_2160);
	obs_property_list_add_int(scale, TEXT_SCALE_CUSTOM, S_SCALE_CUSTOM);
	obs_property_set_modified_callback(scale, on_ui_settings_modified);

	obs_properties_add_int(ppts, S_CUSTOM_WIDTH, TEXT_CUSTOM_WIDTH, 64, 7680, 2);
	obs_properties_add_int(ppts, S_CUSTOM_HEIGHT, TEXT_CUSTOM_HEIGHT, 64, 4320, 2);

	/* Universal 2-Radius Adaptive RCAS Sharpening (applies to ALL active backends) */
	obs_properties_add_float_slider(ppts, S_STRENGTH, TEXT_UP_STRENGTH, 0.0, 1.0, 0.05);

	obs_property_t *skin = obs_properties_add_float_slider(
		ppts, S_SKIN_PROTECT, TEXT_SKIN_PROTECT, 0.0, 100.0, 5.0);
	obs_property_float_set_suffix(skin, "%");
	obs_property_set_long_description(skin, TEXT_SKIN_PROTECT_DESC);

	obs_property_t *cmp = obs_properties_add_float_slider(
		ppts, S_COMPARE_SPLIT, TEXT_COMPARE_SPLIT, 0.0, 100.0, 1.0);
	obs_property_float_set_suffix(cmp, "%");
	obs_property_set_long_description(cmp, TEXT_COMPARE_SPLIT_DESC);

	obs_property_t *adv = obs_properties_add_bool(ppts, S_SHOW_ADVANCED, TEXT_SHOW_ADVANCED);
	obs_property_set_long_description(adv, TEXT_SHOW_ADVANCED_DESC);
	obs_property_set_modified_callback(adv, on_ui_settings_modified);

	/* ---------------- Advanced Group 1: Noise & Clarity ---------------- */
	obs_properties_t *grp_nc = obs_properties_create();
	obs_property_t *denoise = obs_properties_add_float_slider(
		grp_nc, S_CAMERA_DENOISE, TEXT_CAMERA_DENOISE, 0.0, 100.0, 5.0);
	obs_property_float_set_suffix(denoise, "%");
	obs_property_set_long_description(denoise, TEXT_CAMERA_DENOISE_DESC);

	obs_property_t *clar = obs_properties_add_float_slider(
		grp_nc, S_CLARITY, TEXT_CLARITY, 0.0, 100.0, 5.0);
	obs_property_float_set_suffix(clar, "%");
	obs_property_set_long_description(clar, TEXT_CLARITY_DESC);

	obs_property_t *p_grp_nc = obs_properties_add_group(
		ppts, S_GRP_NOISE_CLARITY, TEXT_GRP_NOISE_CLARITY, OBS_GROUP_NORMAL, grp_nc);
	obs_property_set_visible(p_grp_nc, false);

	/* ---------------- Advanced Group 2: Detail & Halo Control ---------------- */
	obs_properties_t *grp_det = obs_properties_create();
	obs_property_t *dc = obs_properties_add_bool(grp_det, S_DETAIL_CONTROL, TEXT_DETAIL_CONTROL);
	obs_property_set_long_description(dc, TEXT_DETAIL_CONTROL_DESC);
	obs_property_set_modified_callback(dc, on_ui_settings_modified);

	obs_property_t *blend = obs_properties_add_float_slider(
		grp_det, S_DETAIL_BLEND, TEXT_DETAIL_BLEND, 0.0, 200.0, 5.0);
	obs_property_float_set_suffix(blend, "%");
	obs_property_set_long_description(blend, TEXT_DETAIL_BLEND_DESC);

	obs_property_t *dcore = obs_properties_add_float_slider(
		grp_det, S_DETAIL_CORE, TEXT_DETAIL_CORE, 0.0, 0.05, 0.001);
	obs_property_set_long_description(dcore, TEXT_DETAIL_CORE_DESC);

	obs_property_t *olim = obs_properties_add_float_slider(
		grp_det, S_OVERSHOOT_LIMIT, TEXT_OVERSHOOT_LIMIT, 0.0, 0.15, 0.005);
	obs_property_set_long_description(olim, TEXT_OVERSHOOT_LIMIT_DESC);

	obs_property_t *bp = obs_properties_add_float_slider(
		grp_det, S_BACKPROJ_STRENGTH, TEXT_BACKPROJ, 0.0, 100.0, 5.0);
	obs_property_float_set_suffix(bp, "%");
	obs_property_set_long_description(bp, TEXT_BACKPROJ_DESC);

	obs_property_t *cbic = obs_properties_add_bool(grp_det, S_CHROMA_BICUBIC, TEXT_CHROMA_BICUBIC);
	obs_property_set_long_description(cbic, TEXT_CHROMA_BICUBIC_DESC);

	obs_property_t *p_grp_det = obs_properties_add_group(
		ppts, S_GRP_DETAIL, TEXT_GRP_DETAIL, OBS_GROUP_NORMAL, grp_det);
	obs_property_set_visible(p_grp_det, false);

	/* ---------------- Advanced Group 3: Diagnostics & Backend Options ---------------- */
	obs_properties_t *grp_db = obs_properties_create();
	obs_property_t *diag = obs_properties_add_list(
		grp_db, S_DIAG_MODE, TEXT_DIAG_MODE, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(diag, TEXT_DIAG_OFF, S_DIAG_OFF);
	obs_property_list_add_int(diag, TEXT_DIAG_DIFF5, S_DIAG_DIFF5);
	obs_property_list_add_int(diag, TEXT_DIAG_OVERSHOOT, S_DIAG_OVERSHOOT);
	obs_property_list_add_int(diag, TEXT_DIAG_SKIN_MASK, S_DIAG_SKIN_MASK);
	obs_property_set_long_description(diag, TEXT_DIAG_MODE_DESC);

	obs_property_t *alpha = obs_properties_add_bool(grp_db, S_PRESERVE_ALPHA, TEXT_PRESERVE_ALPHA);
	obs_property_set_long_description(alpha, TEXT_PRESERVE_ALPHA_DESC);

	if (rtx_atomic_get(&g_d3d11_truehdr_supported)) {
		obs_property_t *hdr = obs_properties_add_bool(grp_db, S_ENABLE_TRUEHDR, TEXT_TRUEHDR);
		obs_property_set_long_description(hdr, TEXT_TRUEHDR_DESC);
	}

	if (g_nvvfx_supports_sr) {
		obs_property_t *sr_mode = obs_properties_add_list(
			grp_db, S_MODE_SR, TEXT_SR_MODE, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_list_add_int(sr_mode, TEXT_SR_MODE_WEAK, S_MODE_WEAK);
		obs_property_list_add_int(sr_mode, TEXT_SR_MODE_STRONG, S_MODE_STRONG);
		obs_property_set_long_description(sr_mode, TEXT_SR_MODE_DESC);
	}

	if (g_nvvfx_supports_ar) {
		obs_property_t *ar_pass = obs_properties_add_bool(grp_db, S_ENABLE_AR, TEXT_AR);
		obs_property_set_long_description(ar_pass, TEXT_AR_DESC);
		obs_property_set_modified_callback(ar_pass, on_ui_settings_modified);

		obs_property_t *ar_modes = obs_properties_add_list(
			grp_db, S_MODE_AR, TEXT_AR_MODE, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
		obs_property_set_long_description(ar_modes, TEXT_AR_MODE_DESC);
		obs_property_list_add_int(ar_modes, TEXT_AR_MODE_WEAK, S_MODE_WEAK);
		obs_property_list_add_int(ar_modes, TEXT_AR_MODE_STRONG, S_MODE_STRONG);
	}

	obs_properties_add_button2(grp_db, S_PROPS_VERIFY, TEXT_BUTTON_VERIFY, on_verify_clicked, NULL);

	obs_property_t *p_grp_db = obs_properties_add_group(
		ppts, S_GRP_DIAG_BACKEND, TEXT_GRP_DIAG_BACKEND, OBS_GROUP_NORMAL, grp_db);
	obs_property_set_visible(p_grp_db, false);

	/* ---------------- Status / Validation Footer ---------------- */
	obs_properties_add_text(ppts, S_VALID_TARGET, TEXT_VALID_TARGET, OBS_TEXT_INFO);

	obs_property_t *p_vsr_warn =
		obs_properties_add_text(ppts, S_VSR_INACTIVE_WARN, TEXT_VSR_INACTIVE_WARN, OBS_TEXT_INFO);
	obs_property_text_set_info_type(p_vsr_warn, OBS_TEXT_INFO_WARNING);

	obs_property_t *p_err = obs_properties_add_text(ppts, S_INVALID_ERROR, TEXT_INVALID_ERROR, OBS_TEXT_INFO);
	obs_property_text_set_info_type(p_err, OBS_TEXT_INFO_ERROR);

	obs_property_t *p_wsr = obs_properties_add_text(ppts, S_INVALID_WARNING_SR, TEXT_INVALID_WARNING_SR, OBS_TEXT_INFO);
	obs_property_text_set_info_type(p_wsr, OBS_TEXT_INFO_WARNING);

	obs_property_t *p_war = obs_properties_add_text(ppts, S_INVALID_WARNING_AR, TEXT_INVALID_WARNING_AR, OBS_TEXT_INFO);
	obs_property_text_set_info_type(p_war, OBS_TEXT_INFO_WARNING);

	if (filter) {
		rtx_mutex_lock(&filter->settings_mutex);
		int cur_type = filter->pending.type;
		bool cur_ar = filter->pending.apply_ar;
		rtx_mutex_unlock(&filter->settings_mutex);
		update_validation_messages(ppts, filter, cur_type, cur_ar);
	}
	return ppts;
}

static void nv_superres_filter_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, S_TYPE, get_recommended_default_backend());
	obs_data_set_default_int(settings, S_PRESET, S_PRESET_CAM_NAT);
	obs_data_set_default_bool(settings, S_SHOW_ADVANCED, false);
	obs_data_set_default_int(settings, S_SCALE, S_SCALE_DEFAULT);
	obs_data_set_default_int(settings, S_CUSTOM_WIDTH, 1920);
	obs_data_set_default_int(settings, S_CUSTOM_HEIGHT, 1080);
	obs_data_set_default_bool(settings, S_ENABLE_TRUEHDR, false);
	obs_data_set_default_bool(settings, S_PRESERVE_ALPHA, true);
	obs_data_set_default_double(settings, S_CAMERA_DENOISE, 15.0);
	obs_data_set_default_double(settings, S_STRENGTH, (double)S_STRENGTH_DEFAULT);
	obs_data_set_default_double(settings, S_CLARITY, 20.0);
	obs_data_set_default_bool(settings, S_DETAIL_CONTROL, true);
	obs_data_set_default_double(settings, S_DETAIL_BLEND, 130.0);
	obs_data_set_default_double(settings, S_DETAIL_CORE, 0.005);
	obs_data_set_default_double(settings, S_OVERSHOOT_LIMIT, 0.035);
	obs_data_set_default_double(settings, S_BACKPROJ_STRENGTH, 0.0);
	obs_data_set_default_double(settings, S_SKIN_PROTECT, 65.0);
	obs_data_set_default_bool(settings, S_CHROMA_BICUBIC, true);
	obs_data_set_default_double(settings, S_COMPARE_SPLIT, 0.0);
	obs_data_set_default_int(settings, S_DIAG_MODE, S_DIAG_OFF);

	if (g_nvvfx_supports_ar) {
		obs_data_set_default_bool(settings, S_ENABLE_AR, false);
		obs_data_set_default_int(settings, S_MODE_AR, S_MODE_DEFAULT);
	}
	if (g_nvvfx_supports_sr) {
		obs_data_set_default_int(settings, S_MODE_SR, S_MODE_DEFAULT);
	}
}

static const char *nv_superres_filter_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return TEXT_OBS_FILTER_NAME;
}

struct obs_source_info nvidia_superresolution_filter_info = {
	.id = "nv_superresolution_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name = nv_superres_filter_name,
	.create = nv_superres_filter_create,
	.destroy = nv_superres_filter_destroy,
	.get_defaults = nv_superres_filter_defaults,
	.get_properties = nv_superres_filter_properties,
	.update = nv_superres_filter_update,
	.filter_video = nv_superres_filter_video,
	.video_render = nv_superres_filter_render,
	.video_tick = nv_superres_filter_tick,
	.video_get_color_space = nv_superres_filter_get_color_space,
	.get_width = nv_superres_filter_width,
	.get_height = nv_superres_filter_height,
	.activate = nv_superres_filter_activate,
	.show = nv_superres_filter_activate,
};

/* ---------------- Module Capability Probe & Registration ---------------- */

bool load_nv_superresolution_filter(void)
{
#ifdef _WIN32
	d3d11_vsr_caps_t caps;
	if (d3d11_vsr_probe_caps(&caps)) {
		strncpy(g_gpu_name, caps.gpu_name, sizeof(g_gpu_name) - 1);
		g_gpu_name[sizeof(g_gpu_name) - 1] = '\0';
		rtx_atomic_set(&g_d3d11_vsr_supported, caps.vsr_api_supported);
		rtx_atomic_set(&g_d3d11_vsr_ai_verified, caps.vsr_ai_verified);
		rtx_atomic_set(&g_d3d11_truehdr_supported, caps.truehdr_api_supported);

		info("GPU detected: %s | D3D11 VSR API: %s (AI Active: %s, L1=%.2f, dll=%s) | RTX TrueHDR: %s",
		     g_gpu_name,
		     rtx_atomic_get(&g_d3d11_vsr_supported) ? "yes" : "no",
		     rtx_atomic_get(&g_d3d11_vsr_ai_verified) ? "YES - VERIFIED" : "NO - Enable Super Resolution in NVIDIA App!",
		     caps.vsr_probe_l1,
		     caps.vsr_dll_loaded ? "loaded" : "none",
		     rtx_atomic_get(&g_d3d11_truehdr_supported) ? "yes" : "no");
	}

	const char *cstr = NULL;
	NvCV_Status err = NvVFX_GetString(NULL, NVVFX_INFO, &cstr);
	g_nvvfx_loaded = (err == NVCV_SUCCESS);

	if (g_nvvfx_loaded) {
		if (cstr && cstr[0] != '\0') {
			g_nvvfx_supports_ar = strstr(cstr, NVVFX_FX_ARTIFACT_REDUCTION) != NULL;
			g_nvvfx_supports_sr = strstr(cstr, NVVFX_FX_SUPER_RES) != NULL;
			g_nvvfx_supports_up = strstr(cstr, NVVFX_FX_SR_UPSCALE) != NULL;
		}
		info("Maxine Video Effects SDK v%s loaded | AR: %s | SuperRes: %s | Upscale: %s",
		     rtx_get_maxine_sdk_version_str(),
		     g_nvvfx_supports_ar ? "yes" : "no",
		     g_nvvfx_supports_sr ? "yes" : "no",
		     g_nvvfx_supports_up ? "yes" : "no");
	} else {
		info("Maxine VFX SDK not available (err %i) — GTX/Universal Edge-Adaptive + RCAS shader remains available.",
		     (int)err);
	}
#endif

#ifdef __APPLE__
	metalfx_caps_t mcaps;
	if (metalfx_probe_caps(&mcaps)) {
		strncpy(g_gpu_name, mcaps.gpu_name, sizeof(g_gpu_name) - 1);
		g_gpu_name[sizeof(g_gpu_name) - 1] = '\0';
		g_metalfx_supported = mcaps.supported;
		info("macOS GPU detected: %s | Apple Silicon: %s | MetalFX Spatial Scaler: %s",
		     g_gpu_name, mcaps.apple_silicon ? "yes" : "no",
		     g_metalfx_supported ? "SUPPORTED" : "unavailable");
	}
#endif

	/* Always register filter: GTX / Apple Silicon / Universal Shader works on every supported GPU! */
	obs_register_source(&nvidia_superresolution_filter_info);
	return true;
}
