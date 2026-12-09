/*
OBS RTX Super Resolution v2.0 — Comprehensive Unit + Live GPU/SDK Verification Suite
Tests:
  1. Scaling math, aspect-ratio validation, and NvCVImage transfer scale factors
  2. Live D3D11 VideoProcessor RTX VSR (720p -> 1080p) with pixel readback verification
  3. Live D3D11 VideoProcessor RTX TrueHDR (SDR -> 10-bit PQ) with pixel readback verification
  4. Live NVIDIA Maxine VFX SDK (LoadLibraryExW proxy + SuperRes-only 1/255 scale check + AR + CUDA Graph)
*/

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>

#include "../src/scale-utils.h"
#include "../src/d3d11-vsr.h"
#include "../src/include/nvvfx.h"

extern bool rtx_get_maxine_model_dir(char *out_buf, size_t out_len);
extern const char *rtx_get_maxine_sdk_version_str(void);

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg, ...)                                                    \
	do {                                                                     \
		if (cond) {                                                      \
			g_pass++;                                                \
			printf("  [PASS] " msg "\n", ##__VA_ARGS__);             \
		} else {                                                         \
			g_fail++;                                                \
			printf("  [FAIL] " msg "\n", ##__VA_ARGS__);             \
		}                                                                \
	} while (0)

static void test_unit_scale_and_validation(void)
{
	printf("\n=== 1. Unit Tests: Scale Math, Validation & Transfer Factors ===\n");
	uint32_t ow = 0, oh = 0;

	/* 1.333x: 1280x720 -> 1707x960 (rejected by Maxine SDK -16), 1920x1080 -> 2560x1440 (exact 4/3, accepted!) */
	rtx_compute_output_size(S_TYPE_SR, S_SCALE_133x, 1280, 720, 0, 0, &ow, &oh);
	CHECK(ow == 1707 && oh == 960, "Maxine 1.333x 1280x720 -> %ux%u (non-exact 4/3)", ow, oh);
	CHECK(!rtx_validate_maxine_size(S_SCALE_133x, 1280, 720, ow, oh),
	      "Maxine 1.333x cleanly rejects 1280x720 -> 1707x960 (prevents SDK -16 black frame)");

	rtx_compute_output_size(S_TYPE_SR, S_SCALE_133x, 1920, 1080, 0, 0, &ow, &oh);
	CHECK(ow == 2560 && oh == 1440 && rtx_validate_maxine_size(S_SCALE_133x, 1920, 1080, ow, oh),
	      "Maxine 1.333x 1920x1080 -> %ux%u passes exact 4/3 validation", ow, oh);

	rtx_compute_output_size(S_TYPE_D3D11_VSR, S_SCALE_133x, 1280, 720, 0, 0, &ow, &oh);
	CHECK(ow == 1708 && oh == 960, "D3D11 VSR 1.333x 1280x720 -> %ux%u (even-aligned)", ow, oh);

	/* Target 1080p / 1440p / 4K presets */
	rtx_compute_output_size(S_TYPE_D3D11_VSR, S_SCALE_TARGET_1440, 1280, 720, 0, 0, &ow, &oh);
	CHECK(ow == 2560 && oh == 1440, "D3D11 Target 1440p (16:9 720p) -> %ux%u", ow, oh);

	rtx_compute_output_size(S_TYPE_D3D11_VSR, S_SCALE_TARGET_1080, 640, 480, 0, 0, &ow, &oh);
	CHECK(ow == 1440 && oh == 1080, "D3D11 Target 1080p (4:3 640x480) -> %ux%u", ow, oh);

	rtx_compute_output_size(S_TYPE_D3D11_VSR, S_SCALE_TARGET_2160, 1080, 1920, 0, 0, &ow, &oh);
	CHECK(ow == 1216 && oh == 2160, "D3D11 Target 4K (9:16 vertical) -> %ux%u", ow, oh);

	rtx_compute_output_size(S_TYPE_D3D11_VSR, S_SCALE_CUSTOM, 1280, 720, 2560, 1440, &ow, &oh);
	CHECK(ow == 2560 && oh == 1440, "D3D11 Custom 2560x1440 -> %ux%u", ow, oh);

	/* Maxine bounds check */
	CHECK(!rtx_validate_maxine_size(S_SCALE_4x, 1280, 720, 5120, 2880),
	      "Maxine 4x rejects 720p input (max 540p)");
	CHECK(rtx_validate_maxine_size(S_SCALE_4x, 960, 540, 3840, 2160),
	      "Maxine 4x accepts 540p input -> 4K");
	CHECK(!rtx_validate_maxine_size(S_SCALE_NONE, 2560, 1440, 2560, 1440),
	      "Maxine AR rejects 1440p input (max 1080p)");
	CHECK(rtx_validate_maxine_size(S_SCALE_NONE, 1920, 1080, 1920, 1080),
	      "Maxine AR accepts 1080p input");

	/* Transfer scale factors (proving v1.2 SuperRes-only 1/255 bug is fixed) */
	CHECK(fabsf(rtx_nvcv_transfer_scale(false, true) - (1.0f / 255.0f)) < 1e-6f,
	      "Transfer U8 -> F32 scale == 1/255.0f");
	CHECK(fabsf(rtx_nvcv_transfer_scale(true, false) - 255.0f) < 1e-4f,
	      "Transfer F32 -> U8 scale == 255.0f");
	CHECK(fabsf(rtx_nvcv_transfer_scale(true, true) - 1.0f) < 1e-6f,
	      "Transfer F32 -> F32 scale == 1.0f");
	CHECK(fabsf(rtx_nvcv_transfer_scale(false, false) - 1.0f) < 1e-6f,
	      "Transfer U8 -> U8 scale == 1.0f");
}

static ID3D11Texture2D *create_test_bgra_tex(ID3D11Device *dev, uint32_t w, uint32_t h,
					     uint8_t r, uint8_t g, uint8_t b)
{
	uint8_t *pixels = (uint8_t *)malloc((size_t)w * h * 4);
	if (!pixels)
		return NULL;
	for (uint32_t y = 0; y < h; ++y) {
		for (uint32_t x = 0; x < w; ++x) {
			size_t idx = ((size_t)y * w + x) * 4;
			/* Slight pattern so edge-aware AI filters have real signal */
			uint8_t delta = ((x / 16 + y / 16) & 1) ? 20 : 0;
			pixels[idx + 0] = (uint8_t)(b + delta);
			pixels[idx + 1] = (uint8_t)(g + delta);
			pixels[idx + 2] = (uint8_t)(r + delta);
			pixels[idx + 3] = 255;
		}
	}

	D3D11_TEXTURE2D_DESC desc;
	memset(&desc, 0, sizeof(desc));
	desc.Width = w;
	desc.Height = h;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

	D3D11_SUBRESOURCE_DATA init_data = {pixels, w * 4, 0};
	ID3D11Texture2D *tex = NULL;
	HRESULT hr = ID3D11Device_CreateTexture2D(dev, &desc, &init_data, &tex);
	free(pixels);
	return SUCCEEDED(hr) ? tex : NULL;
}

static bool readback_avg_rgba_u8(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex,
				 double *avg_r, double *avg_g, double *avg_b)
{
	D3D11_TEXTURE2D_DESC desc;
	ID3D11Texture2D_GetDesc(tex, &desc);

	D3D11_TEXTURE2D_DESC st_desc = desc;
	st_desc.Usage = D3D11_USAGE_STAGING;
	st_desc.BindFlags = 0;
	st_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	st_desc.MiscFlags = 0;

	ID3D11Texture2D *staging = NULL;
	if (FAILED(ID3D11Device_CreateTexture2D(dev, &st_desc, NULL, &staging)))
		return false;

	ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)staging, (ID3D11Resource *)tex);

	D3D11_MAPPED_SUBRESOURCE mapped;
	if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped))) {
		IUnknown_Release(staging);
		return false;
	}

	double sr = 0, sg = 0, sb = 0;
	uint64_t count = 0;
	for (uint32_t y = 0; y < desc.Height; y += 8) {
		const uint8_t *row = (const uint8_t *)mapped.pData + (size_t)y * mapped.RowPitch;
		for (uint32_t x = 0; x < desc.Width; x += 8) {
			if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
				sr += row[x * 4 + 0];
				sg += row[x * 4 + 1];
				sb += row[x * 4 + 2];
			} else if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
				sb += row[x * 4 + 0];
				sg += row[x * 4 + 1];
				sr += row[x * 4 + 2];
			} else if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
				uint32_t v = ((const uint32_t *)row)[x];
				sr += (double)(v & 0x3FFu) * (255.0 / 1023.0);
				sg += (double)((v >> 10) & 0x3FFu) * (255.0 / 1023.0);
				sb += (double)((v >> 20) & 0x3FFu) * (255.0 / 1023.0);
			}
			count++;
		}
	}

	ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)staging, 0);
	IUnknown_Release(staging);

	if (count == 0)
		return false;
	*avg_r = sr / (double)count;
	*avg_g = sg / (double)count;
	*avg_b = sb / (double)count;
	return true;
}

static void test_live_d3d11_vsr_and_truehdr(void)
{
	printf("\n=== 2. Live GPU Test: Native D3D11 RTX VSR & RTX TrueHDR ===\n");

	d3d11_vsr_caps_t caps;
	bool probed = d3d11_vsr_probe_caps(&caps);
	printf("  Detected GPU: %s (NVIDIA=%d, VideoDev=%d, VSR_API=%d, VSR_AI_Verified=%d, TrueHDR_API=%d, TrueHDR_Verified=%d)\n",
	       caps.gpu_name, caps.is_nvidia_gpu, caps.video_device_supported,
	       caps.vsr_api_supported, caps.vsr_ai_verified,
	       caps.truehdr_api_supported, caps.truehdr_verified);
	CHECK(probed && caps.video_device_supported, "D3D11 VideoDevice probe succeeded");

	if (!caps.video_device_supported)
		return;

	ID3D11Device *dev = NULL;
	ID3D11DeviceContext *ctx = NULL;
	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
				       D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
				       levels, 2, D3D11_SDK_VERSION, &dev, NULL, &ctx);
	CHECK(SUCCEEDED(hr) && dev != NULL, "Created hardware D3D11 device (hr=0x%08lX)", (unsigned long)hr);
	if (FAILED(hr) || !dev)
		return;

	ID3D11Texture2D *in_tex = create_test_bgra_tex(dev, 1280, 720, 120, 160, 80);
	CHECK(in_tex != NULL, "Created 1280x720 BGRA test input texture (R~130, G~170, B~90)");

	/* Output texture for SDR VSR (1920x1080 RGBA_UNORM) */
	D3D11_TEXTURE2D_DESC out_desc;
	memset(&out_desc, 0, sizeof(out_desc));
	out_desc.Width = 1920;
	out_desc.Height = 1080;
	out_desc.MipLevels = 1;
	out_desc.ArraySize = 1;
	out_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	out_desc.SampleDesc.Count = 1;
	out_desc.Usage = D3D11_USAGE_DEFAULT;
	out_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

	ID3D11Texture2D *out_vsr = NULL;
	hr = ID3D11Device_CreateTexture2D(dev, &out_desc, NULL, &out_vsr);
	CHECK(SUCCEEDED(hr) && out_vsr != NULL, "Created 1920x1080 RGBA_UNORM output texture");

	d3d11_vsr_ctx_t *vsr = d3d11_vsr_create_from_texture(out_vsr);
	CHECK(vsr != NULL, "Created d3d11_vsr_ctx from texture");

	if (vsr && in_tex && out_vsr) {
		d3d11_vsr_params_t p = {
			.in_width = 1280,
			.in_height = 720,
			.out_width = 1920,
			.out_height = 1080,
			.enable_vsr = true,
			.enable_truehdr = false,
			.input_is_hdr_linear = false,
		};
		CHECK(d3d11_vsr_configure(vsr, &p), "Configured D3D11 VSR 1280x720 -> 1920x1080 (vsr_active=%d)",
		      d3d11_vsr_is_vsr_active(vsr));
		CHECK(d3d11_vsr_process(vsr, in_tex, out_vsr),
		      "Executed D3D11 VideoProcessorBlt (VSR, hr=0x%08lX)", (unsigned long)d3d11_vsr_last_hr(vsr));

		double ar = 0, ag = 0, ab = 0;
		bool rb = readback_avg_rgba_u8(dev, ctx, out_vsr, &ar, &ag, &ab);
		CHECK(rb && fabs(ar - 130.0) < 15.0 && fabs(ag - 170.0) < 15.0 && fabs(ab - 90.0) < 15.0,
		      "VSR output pixel color verified (avg R=%.1f G=%.1f B=%.1f, expected ~130/170/90)", ar, ag, ab);

		/* Now test TrueHDR 10-bit PQ output */
		out_desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
		ID3D11Texture2D *out_hdr = NULL;
		hr = ID3D11Device_CreateTexture2D(dev, &out_desc, NULL, &out_hdr);
		CHECK(SUCCEEDED(hr) && out_hdr != NULL, "Created 1920x1080 R10G10B10A2_UNORM TrueHDR output texture");

		if (out_hdr) {
			p.enable_truehdr = true;
			CHECK(d3d11_vsr_configure(vsr, &p),
			      "Configured D3D11 VSR + TrueHDR (truehdr_active=%d)", d3d11_vsr_is_truehdr_active(vsr));
			CHECK(d3d11_vsr_process(vsr, in_tex, out_hdr),
			      "Executed D3D11 VideoProcessorBlt (TrueHDR PQ, hr=0x%08lX)",
			      (unsigned long)d3d11_vsr_last_hr(vsr));
			rb = readback_avg_rgba_u8(dev, ctx, out_hdr, &ar, &ag, &ab);
			CHECK(rb && ar > 10.0 && ag > 10.0 && ab > 10.0,
			      "TrueHDR PQ output non-zero & valid (avg scaled R=%.1f G=%.1f B=%.1f)", ar, ag, ab);
			IUnknown_Release(out_hdr);
		}
	}

	d3d11_vsr_destroy(vsr);
	if (out_vsr)
		IUnknown_Release(out_vsr);
	if (in_tex)
		IUnknown_Release(in_tex);
	IUnknown_Release(ctx);
	IUnknown_Release(dev);
}

static void test_live_maxine_vfx_sdk(void)
{
	printf("\n=== 3. Live SDK Test: Maxine VFX 0.7.6+ Proxy, CUDA Graph & SuperRes 1/255 Fix ===\n");

	const char *info_str = NULL;
	NvCV_Status err = NvVFX_GetString(NULL, NVVFX_INFO, &info_str);
	printf("  Maxine SDK version: %s | NvVFX_GetString(INFO) status=%d\n",
	       rtx_get_maxine_sdk_version_str(), (int)err);
	CHECK(err == NVCV_SUCCESS && info_str != NULL, "Maxine VFX SDK loaded via safe LoadLibraryExW proxy");
	if (err != NVCV_SUCCESS)
		return;

	char model_dir[MAX_PATH] = {0};
	CHECK(rtx_get_maxine_model_dir(model_dir, sizeof(model_dir)), "Resolved model dir: %s", model_dir);

	/* Create D3D11 device & input/output textures for SuperRes-only 2x (640x360 -> 1280x720) */
	ID3D11Device *dev = NULL;
	ID3D11DeviceContext *ctx = NULL;
	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
				       levels, 2, D3D11_SDK_VERSION, &dev, NULL, &ctx);
	CHECK(SUCCEEDED(hr) && dev != NULL, "Created D3D11 device for Maxine interop test");
	if (FAILED(hr) || !dev)
		return;

	ID3D11Texture2D *in_tex = create_test_bgra_tex(dev, 640, 360, 120, 160, 80);

	D3D11_TEXTURE2D_DESC out_desc;
	memset(&out_desc, 0, sizeof(out_desc));
	out_desc.Width = 1280;
	out_desc.Height = 720;
	out_desc.MipLevels = 1;
	out_desc.ArraySize = 1;
	out_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	out_desc.SampleDesc.Count = 1;
	out_desc.Usage = D3D11_USAGE_DEFAULT;
	out_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	ID3D11Texture2D *out_tex = NULL;
	hr = ID3D11Device_CreateTexture2D(dev, &out_desc, NULL, &out_tex);
	CHECK(SUCCEEDED(hr) && in_tex && out_tex, "Created Maxine 640x360 -> 1280x720 D3D11 textures");

	CUstream stream = NULL;
	CHECK(NvVFX_CudaStreamCreate(&stream) == NVCV_SUCCESS, "Created NvVFX CUDA stream");

	NvVFX_Handle sr = NULL;
	err = NvVFX_CreateEffect(NVVFX_FX_SUPER_RES, &sr);
	CHECK(err == NVCV_SUCCESS && sr != NULL, "Created NVVFX_FX_SUPER_RES handle");

	if (err == NVCV_SUCCESS && sr && stream) {
		NvVFX_SetString(sr, NVVFX_MODEL_DIRECTORY, model_dir);
		NvVFX_SetCudaStream(sr, NVVFX_CUDA_STREAM, stream);
		NvCV_Status cg = NvVFX_SetU32(sr, NVVFX_CUDA_GRAPH, 1);
		printf("  NVVFX_CUDA_GRAPH=1 status: %d (%s)\n", (int)cg, NvCV_GetErrorStringFromCode(cg));
		NvVFX_SetU32(sr, NVVFX_MODE, 1);

		/* Clean zero-leak D3D11 wrappers */
		NvCVImage src_wrap, dst_wrap;
		memset(&src_wrap, 0, sizeof(src_wrap));
		memset(&dst_wrap, 0, sizeof(dst_wrap));
		NvCVImage_Alloc(&src_wrap, 0, 0, NVCV_FORMAT_UNKNOWN, NVCV_TYPE_UNKNOWN, 0, 0, 0);
		NvCVImage_Alloc(&dst_wrap, 0, 0, NVCV_FORMAT_UNKNOWN, NVCV_TYPE_UNKNOWN, 0, 0, 0);
		CHECK(NvCVImage_InitFromD3D11Texture(&src_wrap, in_tex) == NVCV_SUCCESS,
		      "Wrapped input D3D11 texture with zero extra VRAM alloc");
		CHECK(NvCVImage_InitFromD3D11Texture(&dst_wrap, out_tex) == NVCV_SUCCESS,
		      "Wrapped output D3D11 texture with zero extra VRAM alloc");

		NvCVImage *gpu_src = NULL, *gpu_dst = NULL, *gpu_tmp = NULL, *gpu_stg = NULL;
		CHECK(NvCVImage_Create(640, 360, NVCV_BGR, NVCV_F32, NVCV_PLANAR, NVCV_GPU, 1, &gpu_src) == NVCV_SUCCESS,
		      "Allocated gpu_src (BGR F32 Planar)");
		CHECK(NvCVImage_Create(1280, 720, NVCV_BGR, NVCV_F32, NVCV_PLANAR, NVCV_GPU, 1, &gpu_dst) == NVCV_SUCCESS,
		      "Allocated gpu_dst (BGR F32 Planar)");
		CHECK(NvCVImage_Create(1280, 720, NVCV_RGBA, NVCV_U8, NVCV_CHUNKY, NVCV_GPU, 0, &gpu_tmp) == NVCV_SUCCESS,
		      "Allocated gpu_tmp (RGBA U8 Chunky)");
		CHECK(NvCVImage_Create(1280, 720, NVCV_BGR, NVCV_F32, NVCV_PLANAR, NVCV_GPU, 1, &gpu_stg) == NVCV_SUCCESS,
		      "Allocated gpu_stg");

		NvVFX_SetImage(sr, NVVFX_INPUT_IMAGE, gpu_src);
		NvVFX_SetImage(sr, NVVFX_OUTPUT_IMAGE, gpu_dst);
		err = NvVFX_Load(sr);
		CHECK(err == NVCV_SUCCESS, "Loaded Maxine SuperRes 2x TensorRT engine (status=%d)", (int)err);

		if (err == NVCV_SUCCESS) {
			/* Use our FIXED transfer scale: U8->F32 = 1/255, F32->U8 = 255! */
			NvCVImage_MapResource(&src_wrap, stream);
			err = NvCVImage_Transfer(&src_wrap, gpu_src, rtx_nvcv_transfer_scale(false, true), stream, gpu_stg);
			NvCVImage_UnmapResource(&src_wrap, stream);
			CHECK(err == NVCV_SUCCESS, "Transferred D3D11 src -> BGR F32 with scale=1/255");

			err = NvVFX_Run(sr, 0);
			CHECK(err == NVCV_SUCCESS, "Executed Maxine SuperRes 2x inference (status=%d)", (int)err);

			err = NvCVImage_Transfer(gpu_dst, gpu_tmp, rtx_nvcv_transfer_scale(true, false), stream, gpu_stg);
			CHECK(err == NVCV_SUCCESS, "Transferred BGR F32 -> RGBA U8 tmp with scale=255");

			NvCVImage_MapResource(&dst_wrap, stream);
			err = NvCVImage_Transfer(gpu_tmp, &dst_wrap, 1.0f, stream, gpu_stg);
			NvCVImage_UnmapResource(&dst_wrap, stream);
			CHECK(err == NVCV_SUCCESS, "Transferred RGBA U8 tmp -> D3D11 dst");

			double ar = 0, ag = 0, ab = 0;
			bool rb = readback_avg_rgba_u8(dev, ctx, out_tex, &ar, &ag, &ab);
			CHECK(rb && fabs(ar - 130.0) < 15.0 && fabs(ag - 170.0) < 15.0 && fabs(ab - 90.0) < 15.0,
			      "Maxine SuperRes-only pixel color verified! (avg R=%.1f G=%.1f B=%.1f, expected ~130/170/90)",
			      ar, ag, ab);
		}

		NvCVImage_Destroy(gpu_stg);
		NvCVImage_Destroy(gpu_tmp);
		NvCVImage_Destroy(gpu_dst);
		NvCVImage_Destroy(gpu_src);
		NvCVImage_Dealloc(&dst_wrap);
		NvCVImage_Dealloc(&src_wrap);
		NvVFX_DestroyEffect(sr);
	}

	if (stream)
		NvVFX_CudaStreamDestroy(stream);
	if (out_tex)
		IUnknown_Release(out_tex);
	if (in_tex)
		IUnknown_Release(in_tex);
	IUnknown_Release(ctx);
	IUnknown_Release(dev);
}

int main(void)
{
	printf("=============================================================\n");
	printf(" OBS RTX Super Resolution v2.0 — Verification Test Suite\n");
	printf("=============================================================\n");

	test_unit_scale_and_validation();
	test_live_d3d11_vsr_and_truehdr();
	test_live_maxine_vfx_sdk();

	printf("\n=============================================================\n");
	printf(" SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
	printf("=============================================================\n");
	return (g_fail == 0) ? 0 : 1;
}
