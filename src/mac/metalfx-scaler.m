/*
OBS RTX & Apple Silicon Super Resolution v2.1
Objective-C implementation of Apple MetalFX Spatial Scaler (MTLFXSpatialScaler)
for macOS 13+ Apple Silicon (M1 / M2 / M3 / M4 / M5).

Zero-Copy GPU pipelines:
  - OBS Metal Renderer (GS_DEVICE_METAL): direct id<MTLTexture> -> MTLFXSpatialScaler -> id<MTLTexture>
  - OBS OpenGL Renderer (GS_DEVICE_OPENGL): GL FBO -> IOSurface (shared UMA GPU memory) -> MetalFX -> IOSurface -> GL FBO
*/

#ifdef __APPLE__

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <IOSurface/IOSurface.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>
#include <stdlib.h>
#include <string.h>

#include "metalfx-scaler.h"

/* Matches libobs graphics.h GS_DEVICE_* constants */
#define OBS_GS_DEVICE_OPENGL 1
#define OBS_GS_DEVICE_METAL  3

struct metalfx_ctx {
	int device_type;
	id<MTLDevice> device;
	id<MTLCommandQueue> queue;

	/* MetalFX Spatial Scaler (macOS 13+) */
	id scaler; /* id<MTLFXSpatialScaler> stored untyped for macOS <13 header safety */

	/* Internal staging Metal textures (ensures required MTLTextureUsage & format) */
	id<MTLTexture> mtl_in_tex;
	id<MTLTexture> mtl_out_tex;

	/* OpenGL <-> Metal Zero-Copy IOSurface bridge (only used when OBS runs OpenGL) */
	IOSurfaceRef in_surface;
	IOSurfaceRef out_surface;
	GLuint gl_in_rect_tex;
	GLuint gl_out_rect_tex;
	GLuint gl_fbo_read;
	GLuint gl_fbo_draw;

	uint32_t in_w;
	uint32_t in_h;
	uint32_t out_w;
	uint32_t out_h;
	bool is_hdr;
	bool configured;
};

static IOSurfaceRef create_bgra_iosurface(uint32_t w, uint32_t h, bool is_fp16)
{
	uint32_t bpp = is_fp16 ? 8u : 4u;
	uint32_t bpr = (w * bpp + 15u) & ~15u;
	uint32_t alloc_size = bpr * h;
	OSType pix_fmt = is_fp16 ? 'RGhA' : 'BGRA'; /* kCVPixelFormatType_64RGBAHalf / 32BGRA */

	NSDictionary *props = @{
		(id)kIOSurfaceWidth : @(w),
		(id)kIOSurfaceHeight : @(h),
		(id)kIOSurfaceBytesPerElement : @(bpp),
		(id)kIOSurfaceBytesPerRow : @(bpr),
		(id)kIOSurfaceAllocSize : @(alloc_size),
		(id)kIOSurfacePixelFormat : @(pix_fmt),
	};
	return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static void release_gl_bridge(metalfx_ctx_t *ctx)
{
	if (!ctx)
		return;
	if (ctx->gl_in_rect_tex) {
		glDeleteTextures(1, &ctx->gl_in_rect_tex);
		ctx->gl_in_rect_tex = 0;
	}
	if (ctx->gl_out_rect_tex) {
		glDeleteTextures(1, &ctx->gl_out_rect_tex);
		ctx->gl_out_rect_tex = 0;
	}
	if (ctx->gl_fbo_read) {
		glDeleteFramebuffers(1, &ctx->gl_fbo_read);
		ctx->gl_fbo_read = 0;
	}
	if (ctx->gl_fbo_draw) {
		glDeleteFramebuffers(1, &ctx->gl_fbo_draw);
		ctx->gl_fbo_draw = 0;
	}
	if (ctx->in_surface) {
		CFRelease(ctx->in_surface);
		ctx->in_surface = NULL;
	}
	if (ctx->out_surface) {
		CFRelease(ctx->out_surface);
		ctx->out_surface = NULL;
	}
}

bool metalfx_probe_caps(metalfx_caps_t *out_caps)
{
	if (!out_caps)
		return false;
	memset(out_caps, 0, sizeof(*out_caps));

	@autoreleasepool {
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		if (!dev)
			return false;

		const char *name = [[dev name] UTF8String];
		if (name) {
			strncpy(out_caps->gpu_name, name, sizeof(out_caps->gpu_name) - 1);
			out_caps->gpu_name[sizeof(out_caps->gpu_name) - 1] = '\0';
		}

		out_caps->apple_silicon = [dev supportsFamily:MTLGPUFamilyApple7];

		if (@available(macOS 13.0, *)) {
			out_caps->supported = [MTLFXSpatialScalerDescriptor supportsDevice:dev];
		} else {
			out_caps->supported = false;
		}
		return out_caps->supported;
	}
}

metalfx_ctx_t *metalfx_create(int obs_device_type)
{
	@autoreleasepool {
		if (@available(macOS 13.0, *)) {
			id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
			if (!dev || ![MTLFXSpatialScalerDescriptor supportsDevice:dev])
				return NULL;

			id<MTLCommandQueue> queue = [dev newCommandQueue];
			if (!queue)
				return NULL;

			metalfx_ctx_t *ctx = (metalfx_ctx_t *)calloc(1, sizeof(*ctx));
			if (!ctx)
				return NULL;

			ctx->device_type = obs_device_type;
			ctx->device = dev;
			ctx->queue = queue;
			return ctx;
		}
		return NULL;
	}
}

void metalfx_destroy(metalfx_ctx_t *ctx)
{
	if (!ctx)
		return;
	@autoreleasepool {
		release_gl_bridge(ctx);
		ctx->scaler = nil;
		ctx->mtl_in_tex = nil;
		ctx->mtl_out_tex = nil;
		ctx->queue = nil;
		ctx->device = nil;
		free(ctx);
	}
}

bool metalfx_configure(metalfx_ctx_t *ctx, uint32_t in_w, uint32_t in_h,
		       uint32_t out_w, uint32_t out_h, bool is_hdr_linear)
{
	if (!ctx || in_w == 0 || in_h == 0 || out_w == 0 || out_h == 0)
		return false;

	if (ctx->configured && ctx->in_w == in_w && ctx->in_h == in_h &&
	    ctx->out_w == out_w && ctx->out_h == out_h && ctx->is_hdr == is_hdr_linear) {
		return true;
	}

	@autoreleasepool {
		if (@available(macOS 13.0, *)) {
			release_gl_bridge(ctx);
			ctx->scaler = nil;
			ctx->mtl_in_tex = nil;
			ctx->mtl_out_tex = nil;

			MTLPixelFormat pix_fmt = is_hdr_linear ? MTLPixelFormatRGBA16Float
							       : MTLPixelFormatBGRA8Unorm;

			MTLTextureDescriptor *in_desc =
				[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pix_fmt
										   width:in_w
										  height:in_h
									       mipmapped:NO];
			in_desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
			in_desc.storageMode = MTLStorageModeShared;

			MTLTextureDescriptor *out_desc =
				[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pix_fmt
										   width:out_w
										  height:out_h
									       mipmapped:NO];
			out_desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
					 MTLTextureUsageShaderWrite;
			out_desc.storageMode = MTLStorageModeShared;

			if (ctx->device_type == OBS_GS_DEVICE_OPENGL) {
				CGLContextObj cgl = CGLGetCurrentContext();
				if (!cgl)
					return false;

				ctx->in_surface = create_bgra_iosurface(in_w, in_h, is_hdr_linear);
				ctx->out_surface = create_bgra_iosurface(out_w, out_h, is_hdr_linear);
				if (!ctx->in_surface || !ctx->out_surface) {
					release_gl_bridge(ctx);
					return false;
				}

				ctx->mtl_in_tex = [ctx->device newTextureWithDescriptor:in_desc
									      iosurface:ctx->in_surface
										  plane:0];
				ctx->mtl_out_tex = [ctx->device newTextureWithDescriptor:out_desc
									       iosurface:ctx->out_surface
										   plane:0];
				if (!ctx->mtl_in_tex || !ctx->mtl_out_tex) {
					release_gl_bridge(ctx);
					return false;
				}

				GLenum gl_internal = is_hdr_linear ? GL_RGBA16F : GL_RGBA;
				GLenum gl_format = is_hdr_linear ? GL_RGBA : GL_BGRA;
				GLenum gl_type = is_hdr_linear ? GL_HALF_FLOAT : GL_UNSIGNED_INT_8_8_8_8_REV;

				glGenTextures(1, &ctx->gl_in_rect_tex);
				glBindTexture(GL_TEXTURE_RECTANGLE, ctx->gl_in_rect_tex);
				CGLTexImageIOSurface2D(cgl, GL_TEXTURE_RECTANGLE, gl_internal,
						       (GLsizei)in_w, (GLsizei)in_h, gl_format, gl_type,
						       ctx->in_surface, 0);

				glGenTextures(1, &ctx->gl_out_rect_tex);
				glBindTexture(GL_TEXTURE_RECTANGLE, ctx->gl_out_rect_tex);
				CGLTexImageIOSurface2D(cgl, GL_TEXTURE_RECTANGLE, gl_internal,
						       (GLsizei)out_w, (GLsizei)out_h, gl_format, gl_type,
						       ctx->out_surface, 0);
				glBindTexture(GL_TEXTURE_RECTANGLE, 0);

				glGenFramebuffers(1, &ctx->gl_fbo_read);
				glGenFramebuffers(1, &ctx->gl_fbo_draw);
			} else {
				/* Metal renderer: private GPU textures for fast blit interop with OBS MTLTexture */
				in_desc.storageMode = MTLStorageModePrivate;
				out_desc.storageMode = MTLStorageModePrivate;
				ctx->mtl_in_tex = [ctx->device newTextureWithDescriptor:in_desc];
				ctx->mtl_out_tex = [ctx->device newTextureWithDescriptor:out_desc];
				if (!ctx->mtl_in_tex || !ctx->mtl_out_tex)
					return false;
			}

			MTLFXSpatialScalerDescriptor *sd = [[MTLFXSpatialScalerDescriptor alloc] init];
			sd.inputWidth = in_w;
			sd.inputHeight = in_h;
			sd.outputWidth = out_w;
			sd.outputHeight = out_h;
			sd.colorTextureFormat = pix_fmt;
			sd.outputTextureFormat = pix_fmt;
			sd.colorProcessingMode = is_hdr_linear
							 ? MTLFXSpatialScalerColorProcessingModeHDR
							 : MTLFXSpatialScalerColorProcessingModePerceptual;

			id<MTLFXSpatialScaler> scaler = [sd newSpatialScalerWithDevice:ctx->device];
			if (!scaler) {
				release_gl_bridge(ctx);
				return false;
			}

			scaler.inputContentWidth = in_w;
			scaler.inputContentHeight = in_h;
			scaler.colorTexture = ctx->mtl_in_tex;
			scaler.outputTexture = ctx->mtl_out_tex;

			ctx->scaler = scaler;
			ctx->in_w = in_w;
			ctx->in_h = in_h;
			ctx->out_w = out_w;
			ctx->out_h = out_h;
			ctx->is_hdr = is_hdr_linear;
			ctx->configured = true;
			return true;
		}
		return false;
	}
}

bool metalfx_process(metalfx_ctx_t *ctx, void *in_tex_obj, void *out_tex_obj)
{
	if (!ctx || !ctx->configured || !ctx->scaler || !in_tex_obj || !out_tex_obj)
		return false;

	@autoreleasepool {
		if (@available(macOS 13.0, *)) {
			id<MTLFXSpatialScaler> scaler = (id<MTLFXSpatialScaler>)ctx->scaler;

			if (ctx->device_type == OBS_GS_DEVICE_OPENGL) {
				GLuint in_gl = *(GLuint *)in_tex_obj;
				GLuint out_gl = *(GLuint *)out_tex_obj;
				if (!in_gl || !out_gl)
					return false;

				GLint prev_read_fbo = 0, prev_draw_fbo = 0;
				glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
				glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw_fbo);

				/* Copy OBS GL_TEXTURE_2D -> shared IOSurface GL_TEXTURE_RECTANGLE */
				glBindFramebuffer(GL_READ_FRAMEBUFFER, ctx->gl_fbo_read);
				glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
						       GL_TEXTURE_2D, in_gl, 0);
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, ctx->gl_fbo_draw);
				glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
						       GL_TEXTURE_RECTANGLE, ctx->gl_in_rect_tex, 0);
				glBlitFramebuffer(0, 0, (GLint)ctx->in_w, (GLint)ctx->in_h,
						  0, 0, (GLint)ctx->in_w, (GLint)ctx->in_h,
						  GL_COLOR_BUFFER_BIT, GL_NEAREST);
				glFlush();

				/* Execute MetalFX Spatial Scaler on Apple Silicon GPU */
				id<MTLCommandBuffer> cmd = [ctx->queue commandBuffer];
				scaler.colorTexture = ctx->mtl_in_tex;
				scaler.outputTexture = ctx->mtl_out_tex;
				[scaler encodeToCommandBuffer:cmd];
				[cmd commit];
				[cmd waitUntilCompleted];

				/* Copy shared IOSurface output -> OBS GL_TEXTURE_2D */
				glBindFramebuffer(GL_READ_FRAMEBUFFER, ctx->gl_fbo_read);
				glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
						       GL_TEXTURE_RECTANGLE, ctx->gl_out_rect_tex, 0);
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, ctx->gl_fbo_draw);
				glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
						       GL_TEXTURE_2D, out_gl, 0);
				glBlitFramebuffer(0, 0, (GLint)ctx->out_w, (GLint)ctx->out_h,
						  0, 0, (GLint)ctx->out_w, (GLint)ctx->out_h,
						  GL_COLOR_BUFFER_BIT, GL_NEAREST);

				glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_read_fbo);
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)prev_draw_fbo);
				return true;
			} else if (ctx->device_type == OBS_GS_DEVICE_METAL) {
				id<MTLTexture> obs_in = (__bridge id<MTLTexture>)in_tex_obj;
				id<MTLTexture> obs_out = (__bridge id<MTLTexture>)out_tex_obj;
				if (!obs_in || !obs_out)
					return false;

				id<MTLCommandBuffer> cmd = [ctx->queue commandBuffer];

				/* Blit OBS texture into format-verified MetalFX input if formats/usage differ */
				id<MTLBlitCommandEncoder> blit_in = [cmd blitCommandEncoder];
				[blit_in copyFromTexture:obs_in
					     sourceSlice:0
					     sourceLevel:0
					    sourceOrigin:MTLOriginMake(0, 0, 0)
					      sourceSize:MTLSizeMake(ctx->in_w, ctx->in_h, 1)
					       toTexture:ctx->mtl_in_tex
					destinationSlice:0
					destinationLevel:0
				       destinationOrigin:MTLOriginMake(0, 0, 0)];
				[blit_in endEncoding];

				scaler.colorTexture = ctx->mtl_in_tex;
				scaler.outputTexture = ctx->mtl_out_tex;
				[scaler encodeToCommandBuffer:cmd];

				id<MTLBlitCommandEncoder> blit_out = [cmd blitCommandEncoder];
				[blit_out copyFromTexture:ctx->mtl_out_tex
					      sourceSlice:0
					      sourceLevel:0
					     sourceOrigin:MTLOriginMake(0, 0, 0)
					       sourceSize:MTLSizeMake(ctx->out_w, ctx->out_h, 1)
						toTexture:obs_out
					 destinationSlice:0
					 destinationLevel:0
					destinationOrigin:MTLOriginMake(0, 0, 0)];
				[blit_out endEncoding];

				[cmd commit];
				[cmd waitUntilCompleted];
				return true;
			}
		}
		return false;
	}
}

#endif /* __APPLE__ */
