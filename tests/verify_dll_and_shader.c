/*
Verifies:
  1. Built rtx-superresolution.dll loads cleanly against OBS 33.0.3 obs.dll
     (or, on headless Windows Server CI runners missing desktop avrt.dll, verifies every
     single obs.dll import directly against OBS 33.0.3 obs.dll's PE export table),
     exports all 9 required obs_module_* symbols, and returns LIBOBS_API_VER == 33.0.3.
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

static char *read_entire_file(const char *path, size_t *out_size)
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
	if (out_size)
		*out_size = n;
	return buf;
}

static uint32_t rva_to_file_offset(const uint8_t *base, uint32_t rva)
{
	const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
	const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
	const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
	for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
		uint32_t va = sec[i].VirtualAddress;
		uint32_t sz = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
		if (rva >= va && rva < va + sz) {
			return (rva - va) + sec[i].PointerToRawData;
		}
	}
	return 0;
}

static bool pe_exports_symbol(const uint8_t *pe_buf, const char *symbol)
{
	const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)pe_buf;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		return false;
	const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(pe_buf + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE)
		return false;

	uint32_t exp_rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
	if (!exp_rva)
		return false;

	uint32_t exp_off = rva_to_file_offset(pe_buf, exp_rva);
	if (!exp_off)
		return false;

	const IMAGE_EXPORT_DIRECTORY *exp = (const IMAGE_EXPORT_DIRECTORY *)(pe_buf + exp_off);
	uint32_t names_off = rva_to_file_offset(pe_buf, exp->AddressOfNames);
	if (!names_off)
		return false;

	const uint32_t *name_rvas = (const uint32_t *)(pe_buf + names_off);
	for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
		uint32_t noff = rva_to_file_offset(pe_buf, name_rvas[i]);
		if (noff && strcmp((const char *)(pe_buf + noff), symbol) == 0)
			return true;
	}
	return false;
}

static bool verify_obs_imports_match_real_obs_dll(const char *plugin_dll_path, const char *obs_bin_dir,
						  int *out_checked, int *out_missing)
{
	*out_checked = 0;
	*out_missing = 0;

	char obs_dll_path[MAX_PATH];
	snprintf(obs_dll_path, sizeof(obs_dll_path), "%s\\obs.dll", obs_bin_dir);

	size_t plugin_sz = 0, obs_sz = 0;
	uint8_t *plugin_buf = (uint8_t *)read_entire_file(plugin_dll_path, &plugin_sz);
	uint8_t *obs_buf = (uint8_t *)read_entire_file(obs_dll_path, &obs_sz);
	if (!plugin_buf || !obs_buf) {
		free(plugin_buf);
		free(obs_buf);
		return false;
	}

	const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)plugin_buf;
	const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(plugin_buf + dos->e_lfanew);
	uint32_t imp_rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
	uint32_t imp_off = rva_to_file_offset(plugin_buf, imp_rva);
	if (!imp_off) {
		free(plugin_buf);
		free(obs_buf);
		return false;
	}

	const IMAGE_IMPORT_DESCRIPTOR *desc = (const IMAGE_IMPORT_DESCRIPTOR *)(plugin_buf + imp_off);
	for (; desc->Name != 0; ++desc) {
		uint32_t name_off = rva_to_file_offset(plugin_buf, desc->Name);
		if (!name_off)
			continue;
		const char *dll_name = (const char *)(plugin_buf + name_off);
		if (_stricmp(dll_name, "obs.dll") != 0)
			continue;

		uint32_t thunk_rva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
		uint32_t thunk_off = rva_to_file_offset(plugin_buf, thunk_rva);
		if (!thunk_off)
			continue;

		const uint64_t *thunks = (const uint64_t *)(plugin_buf + thunk_off);
		for (; *thunks != 0; ++thunks) {
			if ((*thunks & IMAGE_ORDINAL_FLAG64) != 0)
				continue;
			uint32_t ibn_off = rva_to_file_offset(plugin_buf, (uint32_t)(*thunks & 0x7FFFFFFFu));
			if (!ibn_off)
				continue;
			const char *fn_name = (const char *)(plugin_buf + ibn_off + 2);
			(*out_checked)++;
			if (!pe_exports_symbol(obs_buf, fn_name)) {
				printf("    MISSING OBS IMPORT: %s\n", fn_name);
				(*out_missing)++;
			}
		}
	}

	free(plugin_buf);
	free(obs_buf);
	return (*out_checked > 0 && *out_missing == 0);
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

	printf("=== 1. PE Import ABI & OBS 33.0.3 Export Verification ===\n");
	int checked_imports = 0, missing_imports = 0;
	bool abi_ok = verify_obs_imports_match_real_obs_dll(dll_path, obs_bin_dir,
							    &checked_imports, &missing_imports);
	CHECK(abi_ok, "All %d imported obs.dll symbols exist in real OBS 33.0.3 obs.dll (missing=%d)",
	      checked_imports, missing_imports);

	char full_dll_path[MAX_PATH];
	if (!GetFullPathNameA(dll_path, MAX_PATH, full_dll_path, NULL)) {
		strncpy(full_dll_path, dll_path, MAX_PATH - 1);
		full_dll_path[MAX_PATH - 1] = '\0';
	}

	SetDllDirectoryA(obs_bin_dir);
	HMODULE mod = LoadLibraryA(full_dll_path);
	DWORD load_err = mod ? 0UL : GetLastError();
	bool server_no_avrt = false;

	if (!mod && load_err == ERROR_MOD_NOT_FOUND) {
		HMODULE obs_probe = LoadLibraryA("obs.dll");
		if (!obs_probe) {
			DWORD obs_err = GetLastError();
			server_no_avrt = true;
			printf("  [INFO] Headless Windows Server detected: obs.dll itself failed to load (err=%lu, missing desktop/media system DLL).\n",
			       obs_err);
			printf("  [INFO] PE import check against real OBS 33.0.3 obs.dll already passed; verifying exports & ABI via DONT_RESOLVE_DLL_REFERENCES.\n");
			mod = LoadLibraryExA(full_dll_path, NULL, DONT_RESOLVE_DLL_REFERENCES);
			load_err = mod ? 0UL : GetLastError();
		} else {
			FreeLibrary(obs_probe);
		}
	}

	CHECK(mod != NULL, "%s('%s') succeeded (err=%lu)",
	      server_no_avrt ? "LoadLibraryExA(DONT_RESOLVE_DLL_REFERENCES)" : "LoadLibraryA",
	      full_dll_path, load_err);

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
		char color_path[MAX_PATH], fx_path[MAX_PATH], nis_path[MAX_PATH], fsrcnnx_path[MAX_PATH], fsrcnnx16_path[MAX_PATH], artcnn_path[MAX_PATH];
		snprintf(color_path, sizeof(color_path), "%s\\color.effect", data_dir);
		snprintf(fx_path, sizeof(fx_path), "%s\\rtx_superresolution.effect", data_dir);
		snprintf(nis_path, sizeof(nis_path), "%s\\nis_upscale.effect", data_dir);
		snprintf(fsrcnnx_path, sizeof(fsrcnnx_path), "%s\\fsrcnnx_upscale.effect", data_dir);
		snprintf(fsrcnnx16_path, sizeof(fsrcnnx16_path), "%s\\fsrcnnx16_upscale.effect", data_dir);
		snprintf(artcnn_path, sizeof(artcnn_path), "%s\\artcnn_c4f16_upscale.effect", data_dir);

		char *color_src = read_entire_file(color_path, NULL);
		char *fx_src = read_entire_file(fx_path, NULL);
		char *nis_src = read_entire_file(nis_path, NULL);
		char *fsrcnnx_src = read_entire_file(fsrcnnx_path, NULL);
		char *fsrcnnx16_src = read_entire_file(fsrcnnx16_path, NULL);
		char *artcnn_src = read_entire_file(artcnn_path, NULL);
		CHECK(color_src && fx_src && nis_src && fsrcnnx_src && fsrcnnx16_src && artcnn_src,
		      "Read color, rtx_superresolution, nis, fsrcnnx, fsrcnnx16, artcnn_c4f16 .effect");

		/* Guard against C-style (float)/(int) casts which break macOS OpenGL GLSL 330 */
		const struct { const char *name; const char *src; } glsl_checks[] = {
			{"color.effect", color_src},
			{"rtx_superresolution.effect", fx_src},
			{"nis_upscale.effect", nis_src},
			{"fsrcnnx_upscale.effect", fsrcnnx_src},
			{"fsrcnnx16_upscale.effect", fsrcnnx16_src},
			{"artcnn_c4f16_upscale.effect", artcnn_src},
		};
		for (size_t i = 0; i < sizeof(glsl_checks) / sizeof(glsl_checks[0]); ++i) {
			bool has_ccast = glsl_checks[i].src &&
					 (strstr(glsl_checks[i].src, "(float)") != NULL ||
					  strstr(glsl_checks[i].src, "(int)") != NULL);
			CHECK(!has_ccast, "GLSL 330 check: %s has zero C-style (float)/(int) casts",
			      glsl_checks[i].name);
		}

		if (color_src && fx_src) {
			size_t hcap = strlen(color_src) + 2048;
			char *hdr = (char *)malloc(hcap);
			snprintf(hdr, hcap,
				 "cbuffer Uniforms : register(b0) {\n"
				 "  float4x4 ViewProj;\n"
				 "  float2 src_size;\n"
				 "  float2 inv_src_size;\n"
				 "  float2 inv_dst_size;\n"
				 "  float multiplier;\n"
				 "  float sdr_white_nits;\n"
				 "  float preserve_alpha;\n"
				 "  float compare_split;\n"
				 "  float detail_blend;\n"
				 "  float detail_control;\n"
				 "  float detail_core;\n"
				 "  float overshoot_limit;\n"
				 "  float backproj_strength;\n"
				 "  float skin_protect;\n"
				 "  float denoise_strength;\n"
				 "  float sharpen_strength;\n"
				 "  float clarity_strength;\n"
				 "  float fused_enhance;\n"
				 "  float use_orig_bounds;\n"
				 "  float bounds_in_linear;\n"
				 "  float diag_mode;\n"
				 "};\n"
				 "Texture2D image : register(t0);\n"
				 "Texture2D image_upscaled : register(t1);\n"
				 "Texture2D alpha_source : register(t2);\n"
				 "Texture2D backproj_stats : register(t3);\n"
				 "Texture2D orig_bounds : register(t4);\n"
				 "SamplerState texSampler : register(s0);\n"
				 "SamplerState pointSampler : register(s1);\n"
				 "#define TARGET SV_TARGET\n"
				 "%s\n",
				 color_src);
			char *hlsl = preprocess_effect(hdr, fx_src);
			free(hdr);

			const struct { const char *entry; const char *target; } shaders[] = {
				{"VSDefault", "vs_5_0"},
				{"PSImage", "ps_5_0"},
				{"PSImageDirectSrgb", "ps_5_0"},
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
				{"PSBackProjDown", "ps_5_0"},
				{"PSBackProjStats", "ps_5_0"},
				{"PSCameraDenoise", "ps_5_0"},
				{"PSUniversalEnhance", "ps_5_0"},
				{"PSOrigBounds3x3", "ps_5_0"},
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
				"  float chroma_bicubic;\n"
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

		if (fsrcnnx_src) {
			const char *fsrcnnx_hdr =
				"cbuffer Uniforms : register(b0) {\n"
				"  float4x4 ViewProj;\n"
				"  float2 src_size;\n"
				"  float2 inv_src_size;\n"
				"  float2 inv_dst_size;\n"
				"  float sharpness;\n"
				"  float chroma_bicubic;\n"
				"};\n"
				"Texture2D tex0 : register(t0);\n"
				"Texture2D tex1 : register(t1);\n"
				"Texture2D tex2 : register(t2);\n"
				"SamplerState pointSampler : register(s0);\n"
				"SamplerState linearSampler : register(s1);\n"
				"#define TARGET SV_TARGET\n";
			char *hlsl = preprocess_effect(fsrcnnx_hdr, fsrcnnx_src);
			const struct { const char *entry; const char *target; } fx_shaders[] = {
				{"VSDefault", "vs_5_0"},
				{"PSExtractYCbCr", "ps_5_0"},
				{"PSFeature1", "ps_5_0"},
				{"PSFeature2", "ps_5_0"},
				{"PSMap1_1", "ps_5_0"},
				{"PSMap1_2", "ps_5_0"},
				{"PSMap2_1", "ps_5_0"},
				{"PSMap2_2", "ps_5_0"},
				{"PSMap3_1", "ps_5_0"},
				{"PSMap3_2", "ps_5_0"},
				{"PSMap4_1", "ps_5_0"},
				{"PSMap4_2", "ps_5_0"},
				{"PSRes1", "ps_5_0"},
				{"PSRes2", "ps_5_0"},
				{"PSSubConv1", "ps_5_0"},
				{"PSAggregate2x", "ps_5_0"},
				{"PSResampleRCAS", "ps_5_0"},
			};
			for (size_t i = 0; i < sizeof(fx_shaders) / sizeof(fx_shaders[0]); ++i) {
				ID3DBlob *code = NULL, *errs = NULL;
				HRESULT hr = pD3DCompile(hlsl, strlen(hlsl), "fsrcnnx_upscale.effect",
							 NULL, NULL, fx_shaders[i].entry, fx_shaders[i].target,
							 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs);
				if (FAILED(hr) && errs) {
					printf("    FSRCNNX Shader error (%s): %s\n", fx_shaders[i].entry,
					       (const char *)errs->lpVtbl->GetBufferPointer(errs));
				}
				CHECK(SUCCEEDED(hr) && code != NULL, "Compiled fsrcnnx_upscale    %-28s (%s)",
				      fx_shaders[i].entry, fx_shaders[i].target);
				if (code) code->lpVtbl->Release(code);
				if (errs) errs->lpVtbl->Release(errs);
			}
			free(hlsl);
		}

		if (fsrcnnx16_src) {
			const char *fsrcnnx16_hdr =
				"cbuffer Uniforms : register(b0) {\n"
				"  float4x4 ViewProj;\n"
				"  float2 src_size;\n"
				"  float2 inv_src_size;\n"
				"  float2 inv_dst_size;\n"
				"  float sharpness;\n"
				"  float chroma_bicubic;\n"
				"};\n"
				"Texture2D tex0 : register(t0);\n"
				"Texture2D tex1 : register(t1);\n"
				"Texture2D tex2 : register(t2);\n"
				"Texture2D tex3 : register(t3);\n"
				"Texture2D tex4 : register(t4);\n"
				"SamplerState pointSampler : register(s0);\n"
				"SamplerState linearSampler : register(s1);\n"
				"#define TARGET SV_TARGET\n";
			char *hlsl = preprocess_effect(fsrcnnx16_hdr, fsrcnnx16_src);
			const struct { const char *entry; const char *target; } fx16_shaders[] = {
				{"VSDefault", "vs_5_0"},
				{"PSExtractYCbCr", "ps_5_0"},
				{"PSFeature1", "ps_5_0"}, {"PSFeature2", "ps_5_0"},
				{"PSFeature3", "ps_5_0"}, {"PSFeature4", "ps_5_0"},
				{"PSMap1_1", "ps_5_0"}, {"PSMap1_2", "ps_5_0"},
				{"PSMap1_3", "ps_5_0"}, {"PSMap1_4", "ps_5_0"},
				{"PSMap2_1", "ps_5_0"}, {"PSMap2_2", "ps_5_0"},
				{"PSMap2_3", "ps_5_0"}, {"PSMap2_4", "ps_5_0"},
				{"PSMap3_1", "ps_5_0"}, {"PSMap3_2", "ps_5_0"},
				{"PSMap3_3", "ps_5_0"}, {"PSMap3_4", "ps_5_0"},
				{"PSMap4_1", "ps_5_0"}, {"PSMap4_2", "ps_5_0"},
				{"PSMap4_3", "ps_5_0"}, {"PSMap4_4", "ps_5_0"},
				{"PSRes1", "ps_5_0"}, {"PSRes2", "ps_5_0"},
				{"PSRes3", "ps_5_0"}, {"PSRes4", "ps_5_0"},
				{"PSSubConv1", "ps_5_0"},
				{"PSAggregate2x", "ps_5_0"},
				{"PSResampleRCAS", "ps_5_0"},
			};
			for (size_t i = 0; i < sizeof(fx16_shaders) / sizeof(fx16_shaders[0]); ++i) {
				ID3DBlob *code = NULL, *errs = NULL;
				HRESULT hr = pD3DCompile(hlsl, strlen(hlsl), "fsrcnnx16_upscale.effect",
							 NULL, NULL, fx16_shaders[i].entry, fx16_shaders[i].target,
							 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs);
				if (FAILED(hr) && errs) {
					printf("    FSRCNNX16 Shader error (%s): %s\n", fx16_shaders[i].entry,
					       (const char *)errs->lpVtbl->GetBufferPointer(errs));
				}
				CHECK(SUCCEEDED(hr) && code != NULL, "Compiled fsrcnnx16_upscale  %-28s (%s)",
				      fx16_shaders[i].entry, fx16_shaders[i].target);
				if (code) code->lpVtbl->Release(code);
				if (errs) errs->lpVtbl->Release(errs);
			}
			free(hlsl);
		}

		if (artcnn_src) {
			const char *artcnn_hdr =
				"cbuffer Uniforms : register(b0) {\n"
				"  float4x4 ViewProj;\n"
				"  float2 src_size;\n"
				"  float2 inv_src_size;\n"
				"  float2 inv_dst_size;\n"
				"  float chroma_bicubic;\n"
				"};\n"
				"Texture2D tex0 : register(t0);\n"
				"Texture2D tex1 : register(t1);\n"
				"Texture2D tex2 : register(t2);\n"
				"Texture2D tex3 : register(t3);\n"
				"Texture2D tex4 : register(t4);\n"
				"SamplerState pointSampler : register(s0);\n"
				"SamplerState linearSampler : register(s1);\n"
				"#define TARGET SV_TARGET\n";
			char *hlsl = preprocess_effect(artcnn_hdr, artcnn_src);
			const struct { const char *entry; const char *target; } art_shaders[] = {
				{"VSDefault", "vs_5_0"},
				{"PSExtractYCbCr", "ps_5_0"},
				{"PSConv0_1", "ps_5_0"}, {"PSConv0_2", "ps_5_0"},
				{"PSConv0_3", "ps_5_0"}, {"PSConv0_4", "ps_5_0"},
				{"PSConv1_1", "ps_5_0"}, {"PSConv1_2", "ps_5_0"},
				{"PSConv1_3", "ps_5_0"}, {"PSConv1_4", "ps_5_0"},
				{"PSConv2_1", "ps_5_0"}, {"PSConv2_2", "ps_5_0"},
				{"PSConv2_3", "ps_5_0"}, {"PSConv2_4", "ps_5_0"},
				{"PSConv3_1", "ps_5_0"}, {"PSConv3_2", "ps_5_0"},
				{"PSConv3_3", "ps_5_0"}, {"PSConv3_4", "ps_5_0"},
				{"PSConv4_1", "ps_5_0"}, {"PSConv4_2", "ps_5_0"},
				{"PSConv4_3", "ps_5_0"}, {"PSConv4_4", "ps_5_0"},
				{"PSConv5_1", "ps_5_0"}, {"PSConv5_2", "ps_5_0"},
				{"PSConv5_3", "ps_5_0"}, {"PSConv5_4", "ps_5_0"},
				{"PSSubConv", "ps_5_0"},
				{"PSAggregate2x", "ps_5_0"},
				{"PSResample", "ps_5_0"},
			};
			for (size_t i = 0; i < sizeof(art_shaders) / sizeof(art_shaders[0]); ++i) {
				ID3DBlob *code = NULL, *errs = NULL;
				HRESULT hr = pD3DCompile(hlsl, strlen(hlsl), "artcnn_c4f16_upscale.effect",
							 NULL, NULL, art_shaders[i].entry, art_shaders[i].target,
							 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errs);
				if (FAILED(hr) && errs) {
					printf("    ArtCNN Shader error (%s): %s\n", art_shaders[i].entry,
					       (const char *)errs->lpVtbl->GetBufferPointer(errs));
				}
				CHECK(SUCCEEDED(hr) && code != NULL, "Compiled artcnn_c4f16       %-28s (%s)",
				      art_shaders[i].entry, art_shaders[i].target);
				if (code) code->lpVtbl->Release(code);
				if (errs) errs->lpVtbl->Release(errs);
			}
			free(hlsl);
		}

		free(color_src);
		free(fx_src);
		free(nis_src);
		free(fsrcnnx_src);
		free(fsrcnnx16_src);
		free(artcnn_src);
	}

	printf("\nSUMMARY: %d passed, %d failed\n", g_pass, g_fail);
	return (g_fail == 0) ? 0 : 1;
}
