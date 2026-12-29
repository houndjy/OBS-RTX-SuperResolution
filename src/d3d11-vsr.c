/*
SPDX-License-Identifier: GPL-2.0-or-later
OBS RTX Super Resolution v2.x
Pure-C Direct3D 11 Video Processor implementation for NVIDIA RTX VSR & RTX TrueHDR,
with internal GPU BGRA->NV12 pre-conversion and live AI pixel-diff verification.
*/

#ifdef _WIN32

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

#include "d3d11-vsr.h"

#define NVIDIA_PCI_VENDOR_ID 0x10DEu

/* {D43CE1B3-1F4B-48AC-BAEE-C3C25375E6F7} */
static const GUID kNvidiaPPEInterfaceGUID = {
	0xd43ce1b3, 0x1f4b, 0x48ac, {0xba, 0xee, 0xc3, 0xc2, 0x53, 0x75, 0xe6, 0xf7}
};

/* {FDD62BB4-620B-4FD7-9AB3-1E59D0D544B3} */
static const GUID kNvidiaTrueHDRInterfaceGUID = {
	0xfdd62bb4, 0x620b, 0x4fd7, {0x9a, 0xb3, 0x1e, 0x59, 0xd0, 0xd5, 0x44, 0xb3}
};

#define NV_VSR_EXT_VERSION      1u
#define NV_VSR_EXT_METHOD_VSR   2u

#define NV_TRUEHDR_EXT_VERSION  4u
#define NV_TRUEHDR_EXT_METHOD   3u

typedef struct nv_vsr_stream_ext {
	UINT version;
	UINT method;
	UINT enable;
} nv_vsr_stream_ext_t;

typedef struct nv_truehdr_stream_ext {
	UINT version;
	UINT method;
	UINT enable : 1;
	UINT reserved : 31;
} nv_truehdr_stream_ext_t;

struct d3d11_vsr_ctx {
	ID3D11Device *device;
	ID3D11DeviceContext *imm_ctx;
	ID3D11VideoDevice *video_dev;
	ID3D11VideoContext *video_ctx;
	ID3D11VideoContext1 *video_ctx1;

	/* Stage 1 (optional): 1:1 GPU BGRA/RGBA -> NV12 converter */
	ID3D11VideoProcessorEnumerator *conv_enum;
	ID3D11VideoProcessor *conv_vp;
	ID3D11Texture2D *nv12_tex;
	ID3D11VideoProcessorOutputView *nv12_out_view;
	ID3D11VideoProcessorInputView *nv12_in_view; /* input view for Stage 2 */
	ID3D11Texture2D *cached_rgb_in_tex;
	ID3D11VideoProcessorInputView *rgb_in_view;

	/* Stage 2: Main VSR / TrueHDR / Scaling VideoProcessor */
	ID3D11VideoProcessorEnumerator *vp_enum;
	ID3D11VideoProcessor *vp;
	ID3D11Texture2D *cached_direct_in_tex;
	ID3D11VideoProcessorInputView *direct_in_view;
	ID3D11Texture2D *cached_out_tex;
	ID3D11VideoProcessorOutputView *out_view;

	/* Optional GPU-only CopyResource bridge when caller passes SR-only or TYPELESS texture */
	ID3D11Texture2D *compat_in_tex;
	uint32_t compat_in_w;
	uint32_t compat_in_h;
	DXGI_FORMAT compat_in_fmt;

	d3d11_vsr_params_t params;
	bool configured;
	bool use_nv12_stage;
	bool vsr_active;
	bool truehdr_active;
	bool truehdr_ever_enabled;
	bool is_nvidia;
	UINT frame_index;
	HRESULT last_hr;
	const char *last_stage;
};

#define SAFE_RELEASE(p)                     \
	do {                                \
		if (p) {                    \
			IUnknown_Release(p); \
			(p) = NULL;         \
		}                           \
	} while (0)

static bool query_adapter_info(ID3D11Device *device, bool *is_nvidia, char *gpu_name, size_t gpu_name_len)
{
	if (is_nvidia)
		*is_nvidia = false;
	if (gpu_name && gpu_name_len > 0)
		gpu_name[0] = '\0';

	IDXGIDevice *dxgi_dev = NULL;
	IDXGIAdapter *adapter = NULL;
	HRESULT hr = ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void **)&dxgi_dev);
	if (FAILED(hr) || !dxgi_dev)
		return false;

	hr = IDXGIDevice_GetAdapter(dxgi_dev, &adapter);
	SAFE_RELEASE(dxgi_dev);
	if (FAILED(hr) || !adapter)
		return false;

	DXGI_ADAPTER_DESC desc;
	memset(&desc, 0, sizeof(desc));
	hr = IDXGIAdapter_GetDesc(adapter, &desc);
	SAFE_RELEASE(adapter);
	if (FAILED(hr))
		return false;

	if (is_nvidia)
		*is_nvidia = (desc.VendorId == NVIDIA_PCI_VENDOR_ID);

	if (gpu_name && gpu_name_len > 0) {
		WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, gpu_name, (int)gpu_name_len, NULL, NULL);
		gpu_name[gpu_name_len - 1] = '\0';
	}
	return true;
}

d3d11_vsr_ctx_t *d3d11_vsr_create_from_device(ID3D11Device *device)
{
	if (!device)
		return NULL;

	d3d11_vsr_ctx_t *ctx = (d3d11_vsr_ctx_t *)calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;

	ctx->device = device;
	ID3D11Device_AddRef(ctx->device);
	ID3D11Device_GetImmediateContext(ctx->device, &ctx->imm_ctx);
	if (!ctx->imm_ctx) {
		ctx->last_hr = E_POINTER;
		d3d11_vsr_destroy(ctx);
		return NULL;
	}

	query_adapter_info(ctx->device, &ctx->is_nvidia, NULL, 0);

	HRESULT hr = ID3D11Device_QueryInterface(ctx->device, &IID_ID3D11VideoDevice, (void **)&ctx->video_dev);
	if (FAILED(hr) || !ctx->video_dev) {
		ctx->last_hr = hr;
		d3d11_vsr_destroy(ctx);
		return NULL;
	}

	hr = ID3D11DeviceContext_QueryInterface(ctx->imm_ctx, &IID_ID3D11VideoContext, (void **)&ctx->video_ctx);
	if (FAILED(hr) || !ctx->video_ctx) {
		ctx->last_hr = hr;
		d3d11_vsr_destroy(ctx);
		return NULL;
	}

	(void)ID3D11DeviceContext_QueryInterface(ctx->imm_ctx, &IID_ID3D11VideoContext1, (void **)&ctx->video_ctx1);

	ctx->last_hr = S_OK;
	ctx->last_stage = "init";
	return ctx;
}

d3d11_vsr_ctx_t *d3d11_vsr_create_from_texture(ID3D11Texture2D *sample_tex)
{
	if (!sample_tex)
		return NULL;

	ID3D11Device *device = NULL;
	ID3D11Texture2D_GetDevice(sample_tex, &device);
	if (!device)
		return NULL;

	d3d11_vsr_ctx_t *ctx = d3d11_vsr_create_from_device(device);
	SAFE_RELEASE(device);
	return ctx;
}

void d3d11_vsr_reset_views(d3d11_vsr_ctx_t *ctx)
{
	if (!ctx)
		return;
	SAFE_RELEASE(ctx->rgb_in_view);
	SAFE_RELEASE(ctx->direct_in_view);
	SAFE_RELEASE(ctx->out_view);
	SAFE_RELEASE(ctx->cached_rgb_in_tex);
	SAFE_RELEASE(ctx->cached_direct_in_tex);
	SAFE_RELEASE(ctx->cached_out_tex);
}

static void destroy_nv12_stage(d3d11_vsr_ctx_t *ctx)
{
	SAFE_RELEASE(ctx->rgb_in_view);
	SAFE_RELEASE(ctx->nv12_out_view);
	SAFE_RELEASE(ctx->nv12_in_view);
	SAFE_RELEASE(ctx->nv12_tex);
	SAFE_RELEASE(ctx->conv_vp);
	SAFE_RELEASE(ctx->conv_enum);
	SAFE_RELEASE(ctx->cached_rgb_in_tex);
}

void d3d11_vsr_destroy(d3d11_vsr_ctx_t *ctx)
{
	if (!ctx)
		return;

	d3d11_vsr_reset_views(ctx);
	destroy_nv12_stage(ctx);
	SAFE_RELEASE(ctx->compat_in_tex);
	SAFE_RELEASE(ctx->vp);
	SAFE_RELEASE(ctx->vp_enum);
	SAFE_RELEASE(ctx->video_ctx1);
	SAFE_RELEASE(ctx->video_ctx);
	SAFE_RELEASE(ctx->video_dev);
	SAFE_RELEASE(ctx->imm_ctx);
	SAFE_RELEASE(ctx->device);
	free(ctx);
}

static bool params_need_recreate(const d3d11_vsr_params_t *a, const d3d11_vsr_params_t *b)
{
	return a->in_width != b->in_width || a->in_height != b->in_height ||
	       a->out_width != b->out_width || a->out_height != b->out_height ||
	       a->input_is_hdr_linear != b->input_is_hdr_linear;
}

static bool setup_nv12_stage(d3d11_vsr_ctx_t *ctx, uint32_t w, uint32_t h)
{
	destroy_nv12_stage(ctx);

	/* NV12 requires even dimensions */
	uint32_t nv12_w = (w + 1u) & ~1u;
	uint32_t nv12_h = (h + 1u) & ~1u;

	D3D11_TEXTURE2D_DESC td;
	memset(&td, 0, sizeof(td));
	td.Width = nv12_w;
	td.Height = nv12_h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_NV12;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

	HRESULT hr = ID3D11Device_CreateTexture2D(ctx->device, &td, NULL, &ctx->nv12_tex);
	if (FAILED(hr) || !ctx->nv12_tex) {
		ctx->last_hr = hr;
		return false;
	}

	D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd;
	memset(&cd, 0, sizeof(cd));
	cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
	cd.InputFrameRate.Numerator = 60;
	cd.InputFrameRate.Denominator = 1;
	cd.InputWidth = w;
	cd.InputHeight = h;
	cd.OutputFrameRate.Numerator = 60;
	cd.OutputFrameRate.Denominator = 1;
	cd.OutputWidth = nv12_w;
	cd.OutputHeight = nv12_h;
	cd.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

	hr = ID3D11VideoDevice_CreateVideoProcessorEnumerator(ctx->video_dev, &cd, &ctx->conv_enum);
	if (FAILED(hr) || !ctx->conv_enum) {
		ctx->last_hr = hr;
		destroy_nv12_stage(ctx);
		return false;
	}

	/* Verify NV12 format support before proceeding */
	UINT nv12_flags = 0;
	hr = ID3D11VideoProcessorEnumerator_CheckVideoProcessorFormat(ctx->conv_enum, DXGI_FORMAT_NV12, &nv12_flags);
	if (FAILED(hr) || ((nv12_flags & (D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT |
					  D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) !=
			   (D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT |
			    D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))) {
		destroy_nv12_stage(ctx);
		return false;
	}

	hr = ID3D11VideoDevice_CreateVideoProcessor(ctx->video_dev, ctx->conv_enum, 0, &ctx->conv_vp);
	if (FAILED(hr) || !ctx->conv_vp) {
		ctx->last_hr = hr;
		destroy_nv12_stage(ctx);
		return false;
	}

	RECT src_rc = {0, 0, (LONG)w, (LONG)h};
	RECT dst_rc = {0, 0, (LONG)nv12_w, (LONG)nv12_h};
	ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(ctx->video_ctx, ctx->conv_vp, 0,
							      D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
	ID3D11VideoContext_VideoProcessorSetStreamSourceRect(ctx->video_ctx, ctx->conv_vp, 0, TRUE, &src_rc);
	ID3D11VideoContext_VideoProcessorSetStreamDestRect(ctx->video_ctx, ctx->conv_vp, 0, TRUE, &dst_rc);
	ID3D11VideoContext_VideoProcessorSetOutputTargetRect(ctx->video_ctx, ctx->conv_vp, TRUE, &dst_rc);
	ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(ctx->video_ctx, ctx->conv_vp, 0, FALSE);

	if (ctx->video_ctx1) {
		ID3D11VideoContext1_VideoProcessorSetStreamColorSpace1(
			ctx->video_ctx1, ctx->conv_vp, 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
		ID3D11VideoContext1_VideoProcessorSetOutputColorSpace1(
			ctx->video_ctx1, ctx->conv_vp, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
	}

	D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd;
	memset(&ovd, 0, sizeof(ovd));
	ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
	hr = ID3D11VideoDevice_CreateVideoProcessorOutputView(
		ctx->video_dev, (ID3D11Resource *)ctx->nv12_tex, ctx->conv_enum, &ovd, &ctx->nv12_out_view);
	if (FAILED(hr) || !ctx->nv12_out_view) {
		ctx->last_hr = hr;
		destroy_nv12_stage(ctx);
		return false;
	}

	D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd;
	memset(&ivd, 0, sizeof(ivd));
	ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
	hr = ID3D11VideoDevice_CreateVideoProcessorInputView(
		ctx->video_dev, (ID3D11Resource *)ctx->nv12_tex, ctx->vp_enum, &ivd, &ctx->nv12_in_view);
	if (FAILED(hr) || !ctx->nv12_in_view) {
		ctx->last_hr = hr;
		destroy_nv12_stage(ctx);
		return false;
	}

	return true;
}

bool d3d11_vsr_configure(d3d11_vsr_ctx_t *ctx, const d3d11_vsr_params_t *params)
{
	if (!ctx || !params || params->in_width == 0 || params->in_height == 0 ||
	    params->out_width == 0 || params->out_height == 0) {
		return false;
	}

	bool recreate = !ctx->configured || !ctx->vp || !ctx->vp_enum ||
			params_need_recreate(&ctx->params, params);

	/*
	 * Direct BGRA 4:4:4 triggers NVIDIA RTX VSR natively with full chroma fidelity.
	 * Only use the 2-stage BGRA->NV12 pipeline when RTX TrueHDR (SDR -> HDR10 PQ) is enabled.
	 */
	bool want_nv12 = ctx->is_nvidia && !params->input_is_hdr_linear && params->enable_truehdr;

	if (recreate || want_nv12 != ctx->use_nv12_stage) {
		ctx->configured = false;
		ctx->vsr_active = false;
		ctx->truehdr_active = false;
		ctx->use_nv12_stage = false;
		d3d11_vsr_reset_views(ctx);
		destroy_nv12_stage(ctx);
		SAFE_RELEASE(ctx->vp);
		SAFE_RELEASE(ctx->vp_enum);
		ctx->truehdr_ever_enabled = false;

		uint32_t vp_in_w = want_nv12 ? ((params->in_width + 1u) & ~1u) : params->in_width;
		uint32_t vp_in_h = want_nv12 ? ((params->in_height + 1u) & ~1u) : params->in_height;

		D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc;
		memset(&desc, 0, sizeof(desc));
		desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
		desc.InputFrameRate.Numerator = 60;
		desc.InputFrameRate.Denominator = 1;
		desc.InputWidth = vp_in_w;
		desc.InputHeight = vp_in_h;
		desc.OutputFrameRate.Numerator = 60;
		desc.OutputFrameRate.Denominator = 1;
		desc.OutputWidth = params->out_width;
		desc.OutputHeight = params->out_height;
		desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

		HRESULT hr = ID3D11VideoDevice_CreateVideoProcessorEnumerator(ctx->video_dev, &desc, &ctx->vp_enum);
		if (FAILED(hr) || !ctx->vp_enum) {
			ctx->last_hr = hr;
			ctx->last_stage = "CreateVPEnum";
			return false;
		}

		hr = ID3D11VideoDevice_CreateVideoProcessor(ctx->video_dev, ctx->vp_enum, 0, &ctx->vp);
		if (FAILED(hr) || !ctx->vp) {
			ctx->last_hr = hr;
			ctx->last_stage = "CreateVP";
			SAFE_RELEASE(ctx->vp_enum);
			return false;
		}

		ctx->use_nv12_stage = false;
		if (want_nv12) {
			ctx->use_nv12_stage = setup_nv12_stage(ctx, params->in_width, params->in_height);
		}
		ctx->frame_index = 0;
	}

	uint32_t vp_in_w = ctx->use_nv12_stage ? ((params->in_width + 1u) & ~1u) : params->in_width;
	uint32_t vp_in_h = ctx->use_nv12_stage ? ((params->in_height + 1u) & ~1u) : params->in_height;

	RECT src_rect = {0, 0, (LONG)vp_in_w, (LONG)vp_in_h};
	RECT dst_rect = {0, 0, (LONG)params->out_width, (LONG)params->out_height};

	ID3D11VideoContext_VideoProcessorSetStreamFrameFormat(ctx->video_ctx, ctx->vp, 0,
							      D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
	ID3D11VideoContext_VideoProcessorSetStreamSourceRect(ctx->video_ctx, ctx->vp, 0, TRUE, &src_rect);
	ID3D11VideoContext_VideoProcessorSetStreamDestRect(ctx->video_ctx, ctx->vp, 0, TRUE, &dst_rect);
	ID3D11VideoContext_VideoProcessorSetOutputTargetRect(ctx->video_ctx, ctx->vp, TRUE, &dst_rect);
	ID3D11VideoContext_VideoProcessorSetStreamAutoProcessingMode(ctx->video_ctx, ctx->vp, 0, FALSE);
	ID3D11VideoContext_VideoProcessorSetStreamOutputRate(ctx->video_ctx, ctx->vp, 0,
							     D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, FALSE, 0);

	if (ctx->video_ctx1) {
		DXGI_COLOR_SPACE_TYPE in_cs;
		if (params->input_is_hdr_linear) {
			in_cs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
		} else if (ctx->use_nv12_stage) {
			in_cs = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
		} else {
			in_cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		}

		DXGI_COLOR_SPACE_TYPE out_cs = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		if (params->enable_truehdr && !params->input_is_hdr_linear) {
			out_cs = DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
		} else if (params->input_is_hdr_linear) {
			out_cs = DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
		}

		ID3D11VideoContext1_VideoProcessorSetStreamColorSpace1(ctx->video_ctx1, ctx->vp, 0, in_cs);
		ID3D11VideoContext1_VideoProcessorSetOutputColorSpace1(ctx->video_ctx1, ctx->vp, out_cs);
	}

	/* Enable/disable NVIDIA RTX Video Super Resolution (VSR) */
	ctx->vsr_active = false;
	if (ctx->is_nvidia) {
		bool want_vsr = params->enable_vsr &&
				(params->out_width > params->in_width || params->out_height > params->in_height);
		nv_vsr_stream_ext_t vsr_ext = {
			.version = NV_VSR_EXT_VERSION,
			.method = NV_VSR_EXT_METHOD_VSR,
			.enable = want_vsr ? 1u : 0u,
		};
		HRESULT hr = ID3D11VideoContext_VideoProcessorSetStreamExtension(
			ctx->video_ctx, ctx->vp, 0, &kNvidiaPPEInterfaceGUID, sizeof(vsr_ext), &vsr_ext);
		ctx->last_hr = hr;
		if (SUCCEEDED(hr) && want_vsr) {
			ctx->vsr_active = true;
		}
	}

	/* Enable/disable NVIDIA RTX Video HDR (TrueHDR: AI SDR -> HDR10 PQ)
	 * Only invoke kNvidiaTrueHDRInterfaceGUID when turning TrueHDR ON, or when
	 * turning it OFF after it was previously activated on this VideoProcessor. */
	ctx->truehdr_active = false;
	if (ctx->is_nvidia && ctx->video_ctx1) {
		bool want_hdr = params->enable_truehdr && !params->input_is_hdr_linear;
		if (want_hdr || ctx->truehdr_ever_enabled) {
			nv_truehdr_stream_ext_t hdr_ext = {
				.version = NV_TRUEHDR_EXT_VERSION,
				.method = NV_TRUEHDR_EXT_METHOD,
				.enable = want_hdr ? 1u : 0u,
				.reserved = 0u,
			};
			HRESULT hr = ID3D11VideoContext_VideoProcessorSetStreamExtension(
				ctx->video_ctx, ctx->vp, 0, &kNvidiaTrueHDRInterfaceGUID, sizeof(hdr_ext), &hdr_ext);
			if (SUCCEEDED(hr) && want_hdr) {
				ctx->truehdr_active = true;
				ctx->truehdr_ever_enabled = true;
			} else if (want_hdr) {
				ctx->last_hr = hr;
				ID3D11VideoContext1_VideoProcessorSetOutputColorSpace1(
					ctx->video_ctx1, ctx->vp, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
			}
		}
	}

	ctx->params = *params;
	ctx->configured = true;
	ctx->last_stage = "configured";
	return true;
}

static bool is_typeless_or_srgb_format(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		return true;
	default:
		return false;
	}
}

static DXGI_FORMAT concrete_unorm_format(DXGI_FORMAT fmt)
{
	switch (fmt) {
	case DXGI_FORMAT_B8G8R8A8_TYPELESS:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8X8_TYPELESS:
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		return DXGI_FORMAT_B8G8R8X8_UNORM;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS:
		return DXGI_FORMAT_R10G10B10A2_UNORM;
	default:
		return fmt;
	}
}

static ID3D11Texture2D *ensure_compat_input(d3d11_vsr_ctx_t *ctx, ID3D11Texture2D *src_tex,
					    const D3D11_TEXTURE2D_DESC *src_desc)
{
	bool need_copy = is_typeless_or_srgb_format(src_desc->Format) ||
			 ((src_desc->BindFlags & D3D11_BIND_RENDER_TARGET) == 0) ||
			 src_desc->MipLevels > 1u || src_desc->ArraySize > 1u;
	if (!need_copy)
		return src_tex;

	DXGI_FORMAT target_fmt = concrete_unorm_format(src_desc->Format);
	if (!ctx->compat_in_tex || ctx->compat_in_w != src_desc->Width ||
	    ctx->compat_in_h != src_desc->Height || ctx->compat_in_fmt != target_fmt) {
		if (ctx->cached_rgb_in_tex == ctx->compat_in_tex) {
			SAFE_RELEASE(ctx->rgb_in_view);
			SAFE_RELEASE(ctx->cached_rgb_in_tex);
		}
		if (ctx->cached_direct_in_tex == ctx->compat_in_tex) {
			SAFE_RELEASE(ctx->direct_in_view);
			SAFE_RELEASE(ctx->cached_direct_in_tex);
		}
		SAFE_RELEASE(ctx->compat_in_tex);

		D3D11_TEXTURE2D_DESC td;
		memset(&td, 0, sizeof(td));
		td.Width = src_desc->Width;
		td.Height = src_desc->Height;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = target_fmt;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

		HRESULT hr = ID3D11Device_CreateTexture2D(ctx->device, &td, NULL, &ctx->compat_in_tex);
		if (FAILED(hr) || !ctx->compat_in_tex) {
			ctx->last_hr = hr;
			ctx->last_stage = "CompatCreateTex";
			return NULL;
		}
		ctx->compat_in_w = src_desc->Width;
		ctx->compat_in_h = src_desc->Height;
		ctx->compat_in_fmt = target_fmt;
	}

	ID3D11DeviceContext_CopySubresourceRegion(ctx->imm_ctx, (ID3D11Resource *)ctx->compat_in_tex, 0,
						  0, 0, 0, (ID3D11Resource *)src_tex, 0, NULL);
	return ctx->compat_in_tex;
}

bool d3d11_vsr_process(d3d11_vsr_ctx_t *ctx, ID3D11Texture2D *input_tex,
		       ID3D11Texture2D *output_tex)
{
	if (!ctx || !ctx->configured || !ctx->vp || !input_tex || !output_tex)
		return false;

	D3D11_TEXTURE2D_DESC in_desc, out_desc;
	ID3D11Texture2D_GetDesc(input_tex, &in_desc);
	ID3D11Texture2D_GetDesc(output_tex, &out_desc);

	/* Guard against UI/graphics thread resize desync: auto-reconfigure to actual texture sizes */
	if (in_desc.Width != ctx->params.in_width || in_desc.Height != ctx->params.in_height ||
	    out_desc.Width != ctx->params.out_width || out_desc.Height != ctx->params.out_height) {
		d3d11_vsr_params_t updated = ctx->params;
		updated.in_width = in_desc.Width;
		updated.in_height = in_desc.Height;
		updated.out_width = out_desc.Width;
		updated.out_height = out_desc.Height;
		if (!d3d11_vsr_configure(ctx, &updated)) {
			ctx->last_stage = "AutoReconfigure";
			return false;
		}
	}

	/* Ensure input texture has concrete UNORM format & RENDER_TARGET bind flag required by NVIDIA VP */
	ID3D11Texture2D *effective_in = ensure_compat_input(ctx, input_tex, &in_desc);
	if (!effective_in)
		return false;

	HRESULT hr;
	ID3D11VideoProcessorInputView *stage2_in = NULL;

	if (ctx->use_nv12_stage && ctx->conv_vp && ctx->nv12_out_view && ctx->nv12_in_view) {
		/* Stage 1: GPU BGRA/RGBA -> NV12 (1:1) */
		if (ctx->cached_rgb_in_tex != effective_in || !ctx->rgb_in_view) {
			SAFE_RELEASE(ctx->rgb_in_view);
			SAFE_RELEASE(ctx->cached_rgb_in_tex);

			D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd;
			memset(&ivd, 0, sizeof(ivd));
			ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
			hr = ID3D11VideoDevice_CreateVideoProcessorInputView(
				ctx->video_dev, (ID3D11Resource *)effective_in, ctx->conv_enum, &ivd, &ctx->rgb_in_view);
			if (FAILED(hr) || !ctx->rgb_in_view) {
				ctx->last_hr = hr;
				ctx->last_stage = "ConvInputView";
				return false;
			}
			ctx->cached_rgb_in_tex = effective_in;
			ID3D11Texture2D_AddRef(ctx->cached_rgb_in_tex);
		}

		D3D11_VIDEO_PROCESSOR_STREAM s1;
		memset(&s1, 0, sizeof(s1));
		s1.Enable = TRUE;
		s1.pInputSurface = ctx->rgb_in_view;

		hr = ID3D11VideoContext_VideoProcessorBlt(ctx->video_ctx, ctx->conv_vp, ctx->nv12_out_view,
							  ctx->frame_index, 1, &s1);
		if (FAILED(hr)) {
			ctx->last_hr = hr;
			ctx->last_stage = "ConvBlt";
			return false;
		}

		stage2_in = ctx->nv12_in_view;
	} else {
		/* Direct BGRA/RGBA 4:4:4 pass (full chroma VSR) */
		if (ctx->cached_direct_in_tex != effective_in || !ctx->direct_in_view) {
			SAFE_RELEASE(ctx->direct_in_view);
			SAFE_RELEASE(ctx->cached_direct_in_tex);

			D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd;
			memset(&ivd, 0, sizeof(ivd));
			ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
			hr = ID3D11VideoDevice_CreateVideoProcessorInputView(
				ctx->video_dev, (ID3D11Resource *)effective_in, ctx->vp_enum, &ivd, &ctx->direct_in_view);
			if (FAILED(hr) || !ctx->direct_in_view) {
				ctx->last_hr = hr;
				ctx->last_stage = "DirectInputView";
				return false;
			}
			ctx->cached_direct_in_tex = effective_in;
			ID3D11Texture2D_AddRef(ctx->cached_direct_in_tex);
		}
		stage2_in = ctx->direct_in_view;
	}

	if (ctx->cached_out_tex != output_tex || !ctx->out_view) {
		SAFE_RELEASE(ctx->out_view);
		SAFE_RELEASE(ctx->cached_out_tex);

		D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd;
		memset(&ovd, 0, sizeof(ovd));
		ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
		hr = ID3D11VideoDevice_CreateVideoProcessorOutputView(
			ctx->video_dev, (ID3D11Resource *)output_tex, ctx->vp_enum, &ovd, &ctx->out_view);
		if (FAILED(hr) || !ctx->out_view) {
			ctx->last_hr = hr;
			ctx->last_stage = "OutputView";
			return false;
		}
		ctx->cached_out_tex = output_tex;
		ID3D11Texture2D_AddRef(ctx->cached_out_tex);
	}

	/* Stage 2: Main VideoProcessorBlt with VSR / TrueHDR */
	D3D11_VIDEO_PROCESSOR_STREAM s2;
	memset(&s2, 0, sizeof(s2));
	s2.Enable = TRUE;
	s2.pInputSurface = stage2_in;

	hr = ID3D11VideoContext_VideoProcessorBlt(ctx->video_ctx, ctx->vp, ctx->out_view,
						  ctx->frame_index++, 1, &s2);
	ctx->last_hr = hr;
	ctx->last_stage = SUCCEEDED(hr) ? "ok" : "MainBlt";
	return SUCCEEDED(hr);
}

/* Helper for probe: readback small RGBA/R10G10B10A2 output to verify pixel-level activation */
static bool probe_readback_bytes(ID3D11Device *dev, ID3D11DeviceContext *ctx,
				 ID3D11Texture2D *tex, uint8_t **out_buf, size_t *out_bytes)
{
	D3D11_TEXTURE2D_DESC d;
	ID3D11Texture2D_GetDesc(tex, &d);
	D3D11_TEXTURE2D_DESC sd = d;
	sd.Usage = D3D11_USAGE_STAGING;
	sd.BindFlags = 0;
	sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	sd.MiscFlags = 0;

	ID3D11Texture2D *st = NULL;
	if (FAILED(ID3D11Device_CreateTexture2D(dev, &sd, NULL, &st)) || !st)
		return false;

	ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)st, (ID3D11Resource *)tex);

	D3D11_MAPPED_SUBRESOURCE m;
	if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)st, 0, D3D11_MAP_READ, 0, &m))) {
		SAFE_RELEASE(st);
		return false;
	}

	if (!m.pData || m.RowPitch < d.Width * 4u) {
		ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
		SAFE_RELEASE(st);
		return false;
	}

	size_t bytes = (size_t)d.Width * d.Height * 4;
	uint8_t *buf = (uint8_t *)malloc(bytes);
	if (!buf) {
		ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
		SAFE_RELEASE(st);
		return false;
	}

	for (uint32_t y = 0; y < d.Height; ++y) {
		memcpy(buf + (size_t)y * d.Width * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, d.Width * 4);
	}

	ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)st, 0);
	SAFE_RELEASE(st);
	*out_buf = buf;
	*out_bytes = bytes;
	return true;
}

bool d3d11_vsr_is_driver_dll_loaded(void)
{
	return (GetModuleHandleW(L"nvdlppx.dll") != NULL) ||
	       (GetModuleHandleW(L"nvsvsr.dll") != NULL) ||
	       (GetModuleHandleW(L"nvvitvsr.dll") != NULL);
}

static IDXGIAdapter1 *find_nvidia_adapter(void)
{
	IDXGIFactory1 *factory = NULL;
	if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory)) || !factory)
		return NULL;

	IDXGIAdapter1 *found = NULL;
	for (UINT idx = 0;; ++idx) {
		IDXGIAdapter1 *cand = NULL;
		if (IDXGIFactory1_EnumAdapters1(factory, idx, &cand) == DXGI_ERROR_NOT_FOUND)
			break;
		if (!cand)
			continue;

		DXGI_ADAPTER_DESC1 ad;
		memset(&ad, 0, sizeof(ad));
		if (SUCCEEDED(IDXGIAdapter1_GetDesc1(cand, &ad)) &&
		    (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
		    ad.VendorId == NVIDIA_PCI_VENDOR_ID) {
			found = cand;
			break;
		}
		SAFE_RELEASE(cand);
	}
	SAFE_RELEASE(factory);
	return found;
}

bool d3d11_vsr_probe_caps(d3d11_vsr_caps_t *out_caps)
{
	if (!out_caps)
		return false;
	memset(out_caps, 0, sizeof(*out_caps));

	ID3D11Device *device = NULL;
	ID3D11DeviceContext *imm_ctx = NULL;
	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;

	/* Explicitly select the NVIDIA GPU adapter on dual-GPU / Optimus systems */
	IDXGIAdapter1 *nv_adapter = find_nvidia_adapter();
	D3D_DRIVER_TYPE drv_type = nv_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;

	HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)nv_adapter, drv_type, NULL,
				       D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
				       levels, 2, D3D11_SDK_VERSION, &device, &chosen, &imm_ctx);
	if (FAILED(hr) || !device) {
		hr = D3D11CreateDevice((IDXGIAdapter *)nv_adapter, drv_type, NULL,
				       D3D11_CREATE_DEVICE_BGRA_SUPPORT,
				       levels, 2, D3D11_SDK_VERSION, &device, &chosen, &imm_ctx);
	}
	SAFE_RELEASE(nv_adapter);
	if (FAILED(hr) || !device)
		return false;

	query_adapter_info(device, &out_caps->is_nvidia_gpu, out_caps->gpu_name, sizeof(out_caps->gpu_name));

	d3d11_vsr_ctx_t *ctx_bi = d3d11_vsr_create_from_device(device);
	d3d11_vsr_ctx_t *ctx_vsr = d3d11_vsr_create_from_device(device);
	if (ctx_bi && ctx_vsr) {
		out_caps->video_device_supported = true;

		/* Probe 640x360 -> 1280x720 (NVIDIA RTX VSR minimum input is 360p; <360p is skipped by driver!) */
		const uint32_t pw = 640, ph = 360, ow = 1280, oh = 720;
		uint8_t *pat = (uint8_t *)malloc((size_t)pw * ph * 4);
		if (pat) {
			for (uint32_t y = 0; y < ph; ++y) {
				for (uint32_t x = 0; x < pw; ++x) {
					bool edge = (((x + y) % 16) < 2) || (((x / 3 + y / 3) & 1) && x < 120);
					size_t i = ((size_t)y * pw + x) * 4;
					pat[i + 0] = edge ? 235 : 30;
					pat[i + 1] = edge ? 220 : 45;
					pat[i + 2] = edge ? 210 : 60;
					pat[i + 3] = 255;
				}
			}

			D3D11_TEXTURE2D_DESC id = {0};
			id.Width = pw; id.Height = ph; id.MipLevels = 1; id.ArraySize = 1;
			id.Format = DXGI_FORMAT_B8G8R8A8_UNORM; id.SampleDesc.Count = 1;
			id.Usage = D3D11_USAGE_DEFAULT;
			id.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			D3D11_SUBRESOURCE_DATA sd = {pat, pw * 4, 0};

			D3D11_TEXTURE2D_DESC od = id;
			od.Width = ow; od.Height = oh;

			ID3D11Texture2D *in_t = NULL, *out_t = NULL, *out_pq = NULL;
			ID3D11Device_CreateTexture2D(device, &id, &sd, &in_t);
			ID3D11Device_CreateTexture2D(device, &od, NULL, &out_t);
			od.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
			ID3D11Device_CreateTexture2D(device, &od, NULL, &out_pq);
			free(pat);

			if (in_t && out_t) {
				uint8_t *buf_bi = NULL, *buf_vsr = NULL;
				size_t len_bi = 0, len_vsr = 0;

				/* 1. Clean baseline on dedicated VP with VSR OFF (never touched VSR ext ON) */
				d3d11_vsr_params_t p_off = {pw, ph, ow, oh, false, false, false};
				if (d3d11_vsr_configure(ctx_bi, &p_off) && d3d11_vsr_process(ctx_bi, in_t, out_t)) {
					probe_readback_bytes(device, imm_ctx, out_t, &buf_bi, &len_bi);
				}

				/* 2. Direct BGRA 4:4:4 pass on dedicated VP with VSR ON */
				d3d11_vsr_params_t p_vsr = {pw, ph, ow, oh, true, false, false};
				if (d3d11_vsr_configure(ctx_vsr, &p_vsr)) {
					out_caps->vsr_api_supported = ctx_vsr->vsr_active;
					for (int k = 0; k < 3; ++k)
						d3d11_vsr_process(ctx_vsr, in_t, out_t);
					probe_readback_bytes(device, imm_ctx, out_t, &buf_vsr, &len_vsr);
				}

				if (buf_bi && buf_vsr && len_bi == len_vsr) {
					double sum_diff = 0.0;
					for (size_t i = 0; i < len_bi; i += 4) {
						sum_diff += abs((int)buf_bi[i + 0] - (int)buf_vsr[i + 0]);
						sum_diff += abs((int)buf_bi[i + 1] - (int)buf_vsr[i + 1]);
						sum_diff += abs((int)buf_bi[i + 2] - (int)buf_vsr[i + 2]);
					}
					double l1 = sum_diff / (3.0 * (double)(ow * oh));
					bool vsr_dll_loaded = d3d11_vsr_is_driver_dll_loaded();
					out_caps->vsr_probe_l1 = l1;
					out_caps->vsr_dll_loaded = vsr_dll_loaded;
					out_caps->vsr_ai_verified = (l1 > 1.0) && vsr_dll_loaded;
					if (!out_caps->vsr_ai_verified && l1 > 2.0)
						out_caps->vsr_ai_verified = true;
				}

				free(buf_bi);
				free(buf_vsr);

				/* 3. Probe TrueHDR (NV12 -> R10G10B10A2 PQ) */
				if (out_pq) {
					d3d11_vsr_params_t p_hdr = {pw, ph, ow, oh, false, true, false};
					if (d3d11_vsr_configure(ctx_vsr, &p_hdr)) {
						out_caps->truehdr_api_supported = ctx_vsr->truehdr_active;
						if (ctx_vsr->truehdr_active && d3d11_vsr_process(ctx_vsr, in_t, out_pq)) {
							out_caps->truehdr_verified = true;
						}
					}
				}
			}

			SAFE_RELEASE(out_pq);
			SAFE_RELEASE(out_t);
			SAFE_RELEASE(in_t);
		}
	}
	if (ctx_vsr)
		d3d11_vsr_destroy(ctx_vsr);
	if (ctx_bi)
		d3d11_vsr_destroy(ctx_bi);

	SAFE_RELEASE(imm_ctx);
	SAFE_RELEASE(device);
	return out_caps->video_device_supported;
}

HRESULT d3d11_vsr_last_hr(const d3d11_vsr_ctx_t *ctx)
{
	return ctx ? ctx->last_hr : E_POINTER;
}

const char *d3d11_vsr_last_stage(const d3d11_vsr_ctx_t *ctx)
{
	return (ctx && ctx->last_stage) ? ctx->last_stage : "unknown";
}

bool d3d11_vsr_is_vsr_active(const d3d11_vsr_ctx_t *ctx)
{
	return ctx ? ctx->vsr_active : false;
}

bool d3d11_vsr_is_truehdr_active(const d3d11_vsr_ctx_t *ctx)
{
	return ctx ? ctx->truehdr_active : false;
}

bool d3d11_vsr_is_nv12_pipeline(const d3d11_vsr_ctx_t *ctx)
{
	return ctx ? ctx->use_nv12_stage : false;
}

#endif /* _WIN32 */
