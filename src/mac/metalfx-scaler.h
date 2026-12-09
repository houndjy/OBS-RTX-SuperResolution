/*
SPDX-License-Identifier: GPL-2.0-or-later
OBS RTX & Apple Silicon Super Resolution v2.x
Apple Silicon (M1/M2/M3/M4/M5) native MetalFX Spatial Scaler backend.
Supports both OBS Metal renderer (direct MTLTexture) and OBS OpenGL renderer
(Zero-Copy IOSurface <-> Metal bridge).
*/

#ifndef RTX_SR_METALFX_SCALER_H
#define RTX_SR_METALFX_SCALER_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct metalfx_ctx metalfx_ctx_t;

typedef struct metalfx_caps {
	bool supported;
	bool apple_silicon;
	char gpu_name[128];
} metalfx_caps_t;

/* Probes system Metal device for macOS 13+ MetalFX Spatial Scaler support */
bool metalfx_probe_caps(metalfx_caps_t *out_caps);

/* Creates a MetalFX scaler context (device_type: GS_DEVICE_METAL or GS_DEVICE_OPENGL) */
metalfx_ctx_t *metalfx_create(int obs_device_type);

/* Destroys the MetalFX context and releases all Metal/IOSurface/GL resources */
void metalfx_destroy(metalfx_ctx_t *ctx);

/* Configures input/output dimensions and HDR/SDR color processing mode */
bool metalfx_configure(metalfx_ctx_t *ctx, uint32_t in_w, uint32_t in_h,
		       uint32_t out_w, uint32_t out_h, bool is_hdr_linear);

/*
 * Runs MetalFX Spatial Scaler from OBS input texture obj -> OBS output texture obj.
 * - For GS_DEVICE_METAL: in_tex_obj / out_tex_obj are id<MTLTexture> pointers from gs_texture_get_obj().
 * - For GS_DEVICE_OPENGL: in_tex_obj / out_tex_obj are GLuint* pointers from gs_texture_get_obj().
 */
bool metalfx_process(metalfx_ctx_t *ctx, void *in_tex_obj, void *out_tex_obj);

#ifdef __cplusplus
}
#endif

#endif /* RTX_SR_METALFX_SCALER_H */
