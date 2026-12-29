/*
SPDX-License-Identifier: GPL-2.0-or-later
OBS RTX Super Resolution v2.x
Modern pure-C dynamic loader proxy for NVIDIA Maxine Video Effects SDK (NVVideoEffects.dll & NVCVImage.dll).

Upgrades over v1.2 (NVVideoEffectsProxy.cpp / nvCVImageProxy.cpp):
- Pure C (zero C++ runtime / libstdc++ dependency).
- Safe DLL loading using LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)
  instead of mutating process-global SetDllDirectory() which broke other OBS plugins.
- Proper GetEnvironmentVariableW return-value checking (fixes uninitialized stack buffer UB).
- Queries installed NVVideoEffects.dll file version for clear RTX 30/40/50 & OBS 31+ diagnostics.
*/

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wchar.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

#include "include/nvvfx.h"

/* Thread-safe one-time init state */
static INIT_ONCE g_sdk_dir_once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_vfx_init_once = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_cv_init_once = INIT_ONCE_STATIC_INIT;
static HMODULE g_vfx_lib = NULL;
static HMODULE g_cv_lib = NULL;
static wchar_t g_sdk_dir[MAX_PATH] = {0};
static bool g_sdk_dir_ok = false;
static char g_sdk_version_str[64] = "unknown";

static void query_dll_version(const wchar_t *dll_path, char *out_buf, size_t out_len)
{
	DWORD dummy = 0;
	DWORD ver_size = GetFileVersionInfoSizeW(dll_path, &dummy);
	if (ver_size == 0)
		return;

	void *ver_data = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ver_size);
	if (!ver_data)
		return;

	if (GetFileVersionInfoW(dll_path, 0, ver_size, ver_data)) {
		VS_FIXEDFILEINFO *ffi = NULL;
		UINT ffi_len = 0;
		if (VerQueryValueW(ver_data, L"\\", (LPVOID *)&ffi, &ffi_len) && ffi) {
			snprintf(out_buf, out_len, "%u.%u.%u.%u",
				 (unsigned)HIWORD(ffi->dwFileVersionMS),
				 (unsigned)LOWORD(ffi->dwFileVersionMS),
				 (unsigned)HIWORD(ffi->dwFileVersionLS),
				 (unsigned)LOWORD(ffi->dwFileVersionLS));
		}
	}

	HeapFree(GetProcessHeap(), 0, ver_data);
}

static BOOL CALLBACK init_sdk_dir_once(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	(void)once;
	(void)param;
	(void)ctx;

	wchar_t env_buf[MAX_PATH] = {0};
	DWORD n = GetEnvironmentVariableW(L"NV_VIDEO_EFFECTS_PATH", env_buf, MAX_PATH);
	if (n > 0 && n < MAX_PATH) {
		if (wcscmp(env_buf, L"USE_APP_PATH") == 0) {
			DWORD mod_len = GetModuleFileNameW(NULL, env_buf, MAX_PATH);
			if (mod_len > 0 && mod_len < MAX_PATH) {
				wchar_t *slash = wcsrchr(env_buf, L'\\');
				if (slash)
					*(slash + 1) = L'\0';
				wcsncpy(g_sdk_dir, env_buf, MAX_PATH - 1);
				g_sdk_dir[MAX_PATH - 1] = L'\0';
				g_sdk_dir_ok = true;
				return TRUE;
			}
		} else {
			size_t len = wcslen(env_buf);
			if (len > 0 && env_buf[len - 1] != L'\\' && len + 1 < MAX_PATH) {
				env_buf[len] = L'\\';
				env_buf[len + 1] = L'\0';
			}
			wcsncpy(g_sdk_dir, env_buf, MAX_PATH - 1);
			g_sdk_dir[MAX_PATH - 1] = L'\0';
			g_sdk_dir_ok = true;
			return TRUE;
		}
	}

	wchar_t pf[MAX_PATH] = {0};
	n = GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
	if (n > 0 && n < MAX_PATH) {
		_snwprintf(g_sdk_dir, MAX_PATH, L"%s\\NVIDIA Corporation\\NVIDIA Video Effects\\", pf);
		g_sdk_dir[MAX_PATH - 1] = L'\0';
		g_sdk_dir_ok = true;
	}
	return TRUE;
}

static bool resolve_sdk_directory(wchar_t *out_dir, size_t out_chars)
{
	if (!out_dir || out_chars == 0)
		return false;
	InitOnceExecuteOnce(&g_sdk_dir_once, init_sdk_dir_once, NULL, NULL);
	if (!g_sdk_dir_ok || g_sdk_dir[0] == L'\0')
		return false;
	wcsncpy(out_dir, g_sdk_dir, out_chars - 1);
	out_dir[out_chars - 1] = L'\0';
	return true;
}

static HMODULE load_dll_from_dir(const wchar_t *dir, const wchar_t *dll_name)
{
	wchar_t full_path[MAX_PATH] = {0};
	_snwprintf(full_path, MAX_PATH, L"%s%s", dir, dll_name);
	full_path[MAX_PATH - 1] = L'\0';

	/* Prefer safe directory-scoped loading so we don't pollute process DLL search path */
	HMODULE mod = LoadLibraryExW(full_path, NULL,
				     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
					     LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	if (!mod) {
		/* Fallback for older loader configurations */
		mod = LoadLibraryExW(full_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	}
	return mod;
}

static BOOL CALLBACK init_vfx_lib_once(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	(void)once;
	(void)param;
	(void)ctx;

	wchar_t sdk_dir[MAX_PATH] = {0};
	if (resolve_sdk_directory(sdk_dir, MAX_PATH)) {
		wchar_t dll_path[MAX_PATH] = {0};
		_snwprintf(dll_path, MAX_PATH, L"%sNVVideoEffects.dll", sdk_dir);
		dll_path[MAX_PATH - 1] = L'\0';
		query_dll_version(dll_path, g_sdk_version_str, sizeof(g_sdk_version_str));
		g_vfx_lib = load_dll_from_dir(sdk_dir, L"NVVideoEffects.dll");
	}
	if (!g_vfx_lib) {
		g_vfx_lib = LoadLibraryW(L"NVVideoEffects.dll");
	}
	return TRUE;
}

static BOOL CALLBACK init_cv_lib_once(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	(void)once;
	(void)param;
	(void)ctx;

	wchar_t sdk_dir[MAX_PATH] = {0};
	if (resolve_sdk_directory(sdk_dir, MAX_PATH)) {
		g_cv_lib = load_dll_from_dir(sdk_dir, L"NVCVImage.dll");
	}
	if (!g_cv_lib) {
		/* Fallback: NVIDIA AR SDK directory */
		wchar_t pf[MAX_PATH] = {0};
		DWORD n = GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
		if (n > 0 && n < MAX_PATH) {
			wchar_t ar_dir[MAX_PATH] = {0};
			_snwprintf(ar_dir, MAX_PATH, L"%s\\NVIDIA Corporation\\NVIDIA AR SDK\\", pf);
			ar_dir[MAX_PATH - 1] = L'\0';
			g_cv_lib = load_dll_from_dir(ar_dir, L"NVCVImage.dll");
		}
	}
	if (!g_cv_lib) {
		g_cv_lib = LoadLibraryW(L"NVCVImage.dll");
	}
	return TRUE;
}

static HMODULE get_vfx_lib(void)
{
	InitOnceExecuteOnce(&g_vfx_init_once, init_vfx_lib_once, NULL, NULL);
	return g_vfx_lib;
}

static HMODULE get_cv_lib(void)
{
	InitOnceExecuteOnce(&g_cv_init_once, init_cv_lib_once, NULL, NULL);
	return g_cv_lib;
}

/* Helper exported to filter code for model directory & diagnostics */
bool rtx_get_maxine_model_dir(char *out_buf, size_t out_len)
{
	wchar_t sdk_dir[MAX_PATH] = {0};
	if (!resolve_sdk_directory(sdk_dir, MAX_PATH))
		return false;

	wchar_t model_dir[MAX_PATH] = {0};
	size_t len = wcslen(sdk_dir);
	if (len > 0 && sdk_dir[len - 1] == L'\\') {
		_snwprintf(model_dir, MAX_PATH, L"%smodels", sdk_dir);
	} else {
		_snwprintf(model_dir, MAX_PATH, L"%s\\models", sdk_dir);
	}
	model_dir[MAX_PATH - 1] = L'\0';

	int written = WideCharToMultiByte(CP_UTF8, 0, model_dir, -1, out_buf, (int)out_len, NULL, NULL);
	return written > 0;
}

const char *rtx_get_maxine_sdk_version_str(void)
{
	(void)get_vfx_lib();
	return g_sdk_version_str;
}

/* -------------------- NVVideoEffects.dll Proxies -------------------- */

/* Thread-safe atomic pointer cache helper */
static void *resolve_proc_atomic(void *volatile *slot, HMODULE lib, const char *proc_name)
{
	void *p = InterlockedCompareExchangePointer(slot, NULL, NULL);
	if (!p && lib) {
		void *loaded = (void *)GetProcAddress(lib, proc_name);
		if (loaded)
			InterlockedCompareExchangePointer(slot, loaded, NULL);
		p = loaded;
	}
	return p;
}

#define VFX_PROC(ret, name, params, args, err_ret)                                            \
	ret NvVFX_API name params                                                             \
	{                                                                                     \
		typedef ret(NvVFX_API * fn_t) params;                                         \
		static void *volatile fn_slot = NULL;                                         \
		fn_t fn = (fn_t)resolve_proc_atomic(&fn_slot, get_vfx_lib(), #name);          \
		if (!fn)                                                                      \
			return err_ret;                                                       \
		return fn args;                                                               \
	}

VFX_PROC(NvCV_Status, NvVFX_GetVersion, (unsigned int *version), (version), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_CreateEffect, (NvVFX_EffectSelector code, NvVFX_Handle *obj), (code, obj), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetU32, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, unsigned int val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetS32, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, int val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetF32, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, float val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetF64, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, double val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetU64, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, unsigned long long val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetImage, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, NvCVImage *im), (obj, paramName, im), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetObject, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, void *ptr), (obj, paramName, ptr), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetString, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, const char *str), (obj, paramName, str), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_SetCudaStream, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, CUstream stream), (obj, paramName, stream), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_GetU32, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, unsigned int *val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_GetS32, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, int *val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_GetF32, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, float *val), (obj, paramName, val), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_GetString, (NvVFX_Handle obj, NvVFX_ParameterSelector paramName, const char **str), (obj, paramName, str), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_Run, (NvVFX_Handle obj, int async), (obj, async), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_Load, (NvVFX_Handle obj), (obj), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_CudaStreamCreate, (CUstream *stream), (stream), NVCV_ERR_LIBRARY)
VFX_PROC(NvCV_Status, NvVFX_CudaStreamDestroy, (CUstream stream), (stream), NVCV_ERR_LIBRARY)

void NvVFX_API NvVFX_DestroyEffect(NvVFX_Handle obj)
{
	typedef void(NvVFX_API * fn_t)(NvVFX_Handle);
	static void *volatile fn_slot = NULL;
	fn_t fn = (fn_t)resolve_proc_atomic(&fn_slot, get_vfx_lib(), "NvVFX_DestroyEffect");
	if (fn)
		fn(obj);
}

/* -------------------- NVCVImage.dll Proxies -------------------- */

#define CV_PROC(ret, name, params, args, err_ret)                                             \
	ret NvCV_API name params                                                              \
	{                                                                                     \
		typedef ret(NvCV_API * fn_t) params;                                          \
		static void *volatile fn_slot = NULL;                                         \
		fn_t fn = (fn_t)resolve_proc_atomic(&fn_slot, get_cv_lib(), #name);           \
		if (!fn)                                                                      \
			return err_ret;                                                       \
		return fn args;                                                               \
	}

CV_PROC(NvCV_Status, NvCVImage_Init,
	(NvCVImage *im, unsigned width, unsigned height, int pitch, void *pixels,
	 NvCVImage_PixelFormat format, NvCVImage_ComponentType type, unsigned isPlanar, unsigned onGPU),
	(im, width, height, pitch, pixels, format, type, isPlanar, onGPU), NVCV_ERR_LIBRARY)

CV_PROC(NvCV_Status, NvCVImage_Alloc,
	(NvCVImage *im, unsigned width, unsigned height, NvCVImage_PixelFormat format,
	 NvCVImage_ComponentType type, unsigned isPlanar, unsigned onGPU, unsigned alignment),
	(im, width, height, format, type, isPlanar, onGPU, alignment), NVCV_ERR_LIBRARY)

CV_PROC(NvCV_Status, NvCVImage_Realloc,
	(NvCVImage *im, unsigned width, unsigned height, NvCVImage_PixelFormat format,
	 NvCVImage_ComponentType type, unsigned isPlanar, unsigned onGPU, unsigned alignment),
	(im, width, height, format, type, isPlanar, onGPU, alignment), NVCV_ERR_LIBRARY)

CV_PROC(NvCV_Status, NvCVImage_Create,
	(unsigned width, unsigned height, NvCVImage_PixelFormat format,
	 NvCVImage_ComponentType type, unsigned isPlanar, unsigned onGPU,
	 unsigned alignment, NvCVImage **out),
	(width, height, format, type, isPlanar, onGPU, alignment, out), NVCV_ERR_LIBRARY)

CV_PROC(NvCV_Status, NvCVImage_Transfer,
	(const NvCVImage *src, NvCVImage *dst, float scale, struct CUstream_st *stream, NvCVImage *tmp),
	(src, dst, scale, stream, tmp), NVCV_ERR_LIBRARY)

CV_PROC(NvCV_Status, NvCVImage_MapResource,
	(NvCVImage *im, struct CUstream_st *stream),
	(im, stream), NVCV_ERR_LIBRARY)

CV_PROC(NvCV_Status, NvCVImage_UnmapResource,
	(NvCVImage *im, struct CUstream_st *stream),
	(im, stream), NVCV_ERR_LIBRARY)

CV_PROC(NvCV_Status, NvCVImage_InitFromD3D11Texture,
	(NvCVImage *im, struct ID3D11Texture2D *tx),
	(im, tx), NVCV_ERR_LIBRARY)

void NvCV_API NvCVImage_Dealloc(NvCVImage *im)
{
	typedef void(NvCV_API * fn_t)(NvCVImage *);
	static void *volatile fn_slot = NULL;
	fn_t fn = (fn_t)resolve_proc_atomic(&fn_slot, get_cv_lib(), "NvCVImage_Dealloc");
	if (fn)
		fn(im);
}

void NvCV_API NvCVImage_Destroy(NvCVImage *im)
{
	typedef void(NvCV_API * fn_t)(NvCVImage *);
	static void *volatile fn_slot = NULL;
	fn_t fn = (fn_t)resolve_proc_atomic(&fn_slot, get_cv_lib(), "NvCVImage_Destroy");
	if (fn)
		fn(im);
}

const char *NvCV_API NvCV_GetErrorStringFromCode(NvCV_Status code)
{
	typedef const char *(NvCV_API * fn_t)(NvCV_Status);
	static void *volatile fn_slot = NULL;
	fn_t fn = (fn_t)resolve_proc_atomic(&fn_slot, get_cv_lib(), "NvCV_GetErrorStringFromCode");
	if (!fn)
		return "Cannot find NVCVImage.dll or its dependencies";
	return fn(code);
}

#endif /* _WIN32 */
