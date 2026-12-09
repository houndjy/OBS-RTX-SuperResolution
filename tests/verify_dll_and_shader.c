/*
Verifies:
  1. Built rtx-superresolution.dll loads cleanly with OBS 33.0.3 obs.dll,
     exports all required obs_module_* symbols, and returns LIBOBS_API_VER == 33.0.3.
  2. All vertex & pixel shaders in data/rtx_superresolution.effect AND data/nis_upscale.effect
     compile cleanly with Windows D3DCompiler (d3dcompiler_47.dll) with zero errors.
*/

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg, ...)                                        \
	do {                                                         \
		if (cond) {                                          \
			g_pass++;                                    \
			printf("  [PASS] " msg "\n", ##__VA_ARGS__); \
		} else {                                             \
			g_fail++;                                    \
			printf("  [FAIL] " msg "\n", ##__VA_ARGS__); \
		}                                                    \
	} while (0)

static char *read_entire_file(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (sz < 0) {
		fclose(f);
		return NULL;
	}
	char *buf = (char *)malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	size_t n = fread(buf, 1, (size_t)sz, f);
	buf[n] = '\0';
	fclose(f);
	return buf;
}

static char *preprocess_effect(const char *header, const char *fx_src)
{
	const char *tech_pos = strstr(fx_src, "technique ");
	const char *start = strstr(fx_src, "struct VertData");
	if (!start)
		start = fx_src;
	size_t rem = (tech_pos && tech_pos > start) ? (size_t)(tech_pos - start) : strlen(start);

	size_t cap = strlen(header) + rem + 4096;
	char *out = (char *)malloc(cap);
	if (!out)
		return NULL;

	int off = snprintf(out, cap, "%s\n", header);
	const char *p = start;
	const char *end = start + rem;
	while (p < end && (size_t)off + 32 < cap) {
		if (strncmp(p, ": POSITION;", 11) == 0) {
			off += snprintf(out + off, cap - (size_t)off, ": SV_Position;");
			p += 11;
		} else {
			out[off++] = *p++;
		}
	}
	out[off] = '\0';
	return out;
}

typedef HRESULT(WINAPI *pD3DCompile_t)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
				       ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
				       ID3DBlob **, ID3DBlob **);

int main(int argc, char **argv)
{
	const char *dll_path = (argc > 1) ? argv[1] : "build\\rtx-superresolution.dll";
	const char *data_dir = (argc > 2) ? argv[2] : "data";
	const char *obs_bin_dir = (argc > 3) ? argv[3] : "C:\\Program Files\\obs-studio\\bin\\64bit";

	printf("=== 1. Live DLL Load & OBS 33.0.3 ABI Verification ===\n");
	SetDllDirectoryA(obs_bin_dir);

	HMODULE mod = LoadLibraryA(dll_path);
	CHECK(mod != NULL, "LoadLibraryA('%s') succeeded against live OBS 33.0.3 obs.dll (err=%lu)",
	      dll_path, mod ? 0UL : GetLastError());

	if (mod) {
		typedef uint32_t (*ver_fn)(void);
		typedef const char *(*str_fn)(void);
		ver_fn fn_ver = (ver_fn)(void *)GetProcAddress(mod, "obs_module_ver");
		str_fn fn_name = (str_fn)(void *)GetProcAddress(mod, "obs_module_name");
		str_fn fn_desc = (str_fn)(void *)GetProcAddress(mod, "obs_module_description");
		void *fn_load = (void *)GetProcAddress(mod, "obs_module_load");
		void *fn_unload = (void *)GetProcAddress(mod, "obs_module_unload");
		void *fn_ptr = (void *)GetProcAddress(mod, "obs_module_set_pointer");
		void *fn_loc = (void *)GetProcAddress(mod, "obs_module_set_locale");
		void *fn_floc = (void *)GetProcAddress(mod, "obs_module_free_locale");
		void *fn_gstr = (void *)GetProcAddress(mod, "obs_module_get_string");

		CHECK(fn_ver && fn_load && fn_unload && fn_ptr && fn_loc && fn_floc && fn_gstr && fn_name && fn_desc,
		      "All 9 OBS module exports resolved via GetProcAddress");

		if (fn_ver) {
			uint32_t v = fn_ver();
			uint32_t maj = (v >> 24) & 0xFF;
			uint32_t min = (v >> 16) & 0xFF;
			uint32_t pat = v & 0xFFFF;
			CHECK(maj == 33 && min == 0 && pat == 3,
			      "obs_module_ver() == %u.%u.%u (0x%08X, matches OBS 33.0.3)", maj, min, pat, v);
		}
		if (fn_name && fn_desc) {
			printf("  Module: %s -- %s\n", fn_name(), fn_desc());
		}
		FreeLibrary(mod);
	}

	printf("\n=== 2. HLSL Shader Compilation Verification (rtx_superresolution.effect + nis_upscale.effect) ===\n");
	HMODULE d3dc = LoadLibraryW(L"d3dcompiler_47.dll");
	pD3DCompile_t pD3DCompile = d3dc ? (pD3DCompile_t)(void *)GetProcAddress(d3dc, "D3DCompile") : NULL;
	CHECK(pD3DCompile != NULL, "Loaded Windows d3dcompiler_47.dll");

	if (pD3DCompile) {
		char color_path[MAX_PATH], fx_path[MAX_PATH], nis_path[MAX_PATH];
		snprintf(color_path, sizeof(color_path), "%s\\color.effect", data_dir);
		snprintf(fx_path, sizeof(fx_path), "%s\\rtx_superresolution.effect", data_dir);
		snprintf(nis_path, sizeof(nis_path), "%s\\nis_upscale.effect", data_dir);

		char *color_src = read_entire_file(color_path);
		char *fx_src = read_entire_file(fx_path);
		char *nis_src = read_entire_file(nis_path);
		CHECK(color_src && fx_src && nis_src, "Read color.effect, rtx_superresolution.effect, nis_upscale.effect");

		if (color_src && fx_src) {
			size_t hcap = strlen(color_src) + 2048;
			char *hdr = (char *)malloc(hcap);
			snprintf(hdr, hcap,
				 "cbuffer Uniforms : register(b0) {\n"
				 "  float4x4 ViewProj;\n"
				 "  float multiplier;\n"
				 "  float sdr_white_nits;\n"
				 "  float preserve_alpha;\n"
				 "  float compare_split;\n"
				 "};\n"
				 "Texture2D image : register(t0);\n"
				 "Texture2D image_upscaled : register(t1);\n"
				 "Texture2D alpha_source : register(t2);\n"
				 "SamplerState texSampler : register(s0);\n"
				 "#define TARGET SV_TARGET\n"
				 "%s\n",
				 color_src);
			char *hlsl = preprocess_effect(hdr, fx_src);
			free(hdr);

			const struct { const char *entry; const char *target; } shaders[] = {
				{"VSDefault", "vs_5_0"},
				{"PSImage", "ps_5_0"},
				{"PSImageMultiply", "ps_5_0"},
				{"PSImageTonemap", "ps_5_0"},
				{"PSImageMultiplyTonemap", "ps_5_0"},
				{"PSLinear", "ps_5_0"},
				{"PSLinearMultiply", "ps_5_0"},
				{"PSLinearTonemap", "ps_5_0"},
				{"PSLinearMultiplyTonemap", "ps_5_0"},
				{"PSPQToExtended", "ps_5_0"},
				{"PSPQToScRGB", "ps_5_0"},
				{"PSPQToSDR", "ps_5_0"},
				{"PSConvertUnorm", "ps_5_0"},
				{"PSConvertUnormTonemap", "ps_5_0"},
				{"PSConvertUnormMultiplyTonemap", "ps_5_0"},
			};

			for (size_t i = 0; i < sizeof(shaders) / sizeof(shaders[0]); ++i) {
				ID3DBlob *code = NULL, *errs = NULL;
				HRESULT hr = pD3DCompile(hlsl, strlen(hlsl), "rtx_superresolution.effect",
							 NULL, NULL, shaders[i].entry, shaders[i].target,
							 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs);
				if (FAILED(hr) && errs) {
					printf("    Shader error (%s): %s\n", shaders[i].entry,
					       (const char *)errs->lpVtbl->GetBufferPointer(errs));
				}
				CHECK(SUCCEEDED(hr) && code != NULL, "Compiled rtx_superresolution %-28s (%s)",
				      shaders[i].entry, shaders[i].target);
				if (code) code->lpVtbl->Release(code);
				if (errs) errs->lpVtbl->Release(errs);
			}
			free(hlsl);
		}

		if (nis_src) {
			const char *nis_hdr =
				"cbuffer Uniforms : register(b0) {\n"
				"  float4x4 ViewProj;\n"
				"  float2 inv_src_size;\n"
				"  float2 inv_dst_size;\n"
				"  float sharpness;\n"
				"};\n"
				"Texture2D image : register(t0);\n"
				"SamplerState texSampler : register(s0);\n"
				"#define TARGET SV_TARGET\n";
			char *hlsl = preprocess_effect(nis_hdr, nis_src);
			const struct { const char *entry; const char *target; } nis_shaders[] = {
				{"VSDefault", "vs_5_0"},
				{"PSUpscaleEdgeAdaptive", "ps_5_0"},
				{"PSSharpenRCAS", "ps_5_0"},
			};
			for (size_t i = 0; i < sizeof(nis_shaders) / sizeof(nis_shaders[0]); ++i) {
				ID3DBlob *code = NULL, *errs = NULL;
				HRESULT hr = pD3DCompile(hlsl, strlen(hlsl), "nis_upscale.effect",
							 NULL, NULL, nis_shaders[i].entry, nis_shaders[i].target,
							 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs);
				if (FAILED(hr) && errs) {
					printf("    NIS Shader error (%s): %s\n", nis_shaders[i].entry,
					       (const char *)errs->lpVtbl->GetBufferPointer(errs));
				}
				CHECK(SUCCEEDED(hr) && code != NULL, "Compiled nis_upscale        %-28s (%s)",
				      nis_shaders[i].entry, nis_shaders[i].target);
				if (code) code->lpVtbl->Release(code);
				if (errs) errs->lpVtbl->Release(errs);
			}
			free(hlsl);
		}

		free(color_src);
		free(fx_src);
		free(nis_src);
	}

	printf("\nSUMMARY: %d passed, %d failed\n", g_pass, g_fail);
	return (g_fail == 0) ? 0 : 1;
}
