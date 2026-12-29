/*
SPDX-License-Identifier: GPL-2.0-or-later
OBS RTX & Apple Silicon Super Resolution v2.x
Objective-C ARC implementation of Apple MetalFX Spatial Scaler (MTLFXSpatialScaler)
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
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/gl3.h>
#include <stdlib.h>
#include <string.h>

#include "metalfx-scaler.h"

/* Matches libobs graphics.h GS_DEVICE_* constants */
#define OBS_GS_DEVICE_OPENGL 1
#define OBS_GS_DEVICE_METAL  3

/* FourCC pixel format codes without multi-char literal warnings */
#define PIXFMT_32BGRA     0x42475241u /* 'BGRA' */
#define PIXFMT_64RGBAHALF 0x52476841u /* 'RGhA' */

@interface MetalFXContext : NSObject
@property (nonatomic, assign) int deviceType;
@property (nonatomic, strong) id<MTLDevice> device;
@property (nonatomic, strong) id<MTLCommandQueue> queue;
@property (nonatomic, strong) id<MTLFXSpatialScaler> scaler;
@property (nonatomic, strong) id<MTLTexture> mtlInTex;
@property (nonatomic, strong) id<MTLTexture> mtlOutTex;

@property (nonatomic, assign) IOSurfaceRef inSurface;
@property (nonatomic, assign) IOSurfaceRef outSurface;
@property (nonatomic, assign) GLuint glInRectTex;
@property (nonatomic, assign) GLuint glOutRectTex;
@property (nonatomic, assign) GLuint glFboRead;
@property (nonatomic, assign) GLuint glFboDraw;

@property (nonatomic, assign) uint32_t inW;
@property (nonatomic, assign) uint32_t inH;
@property (nonatomic, assign) uint32_t outW;
@property (nonatomic, assign) uint32_t outH;
@property (nonatomic, assign) BOOL isHdr;
@property (nonatomic, assign) MTLPixelFormat inPixFmt;
@property (nonatomic, assign) MTLPixelFormat outPixFmt;
@property (nonatomic, assign) BOOL configured;

- (void)releaseGLBridge;
@end

@implementation MetalFXContext

- (void)releaseGLBridge
{
	if (self.glInRectTex) {
		GLuint t = self.glInRectTex;
		glDeleteTextures(1, &t);
		self.glInRectTex = 0;
	}
	if (self.glOutRectTex) {
		GLuint t = self.glOutRectTex;
		glDeleteTextures(1, &t);
		self.glOutRectTex = 0;
	}
	if (self.glFboRead) {
		GLuint f = self.glFboRead;
		glDeleteFramebuffers(1, &f);
		self.glFboRead = 0;
	}
	if (self.glFboDraw) {
		GLuint f = self.glFboDraw;
		glDeleteFramebuffers(1, &f);
		self.glFboDraw = 0;
	}
	if (self.inSurface) {
		CFRelease(self.inSurface);
		self.inSurface = NULL;
	}
	if (self.outSurface) {
		CFRelease(self.outSurface);
		self.outSurface = NULL;
	}
}

- (void)dealloc
{
	[self releaseGLBridge];
}

@end

static IOSurfaceRef create_bgra_iosurface(uint32_t w, uint32_t h, bool is_fp16)
{
	uint32_t bpp = is_fp16 ? 8u : 4u;
	uint32_t bpr = (w * bpp + 15u) & ~15u;
	uint32_t alloc_size = bpr * h;
	uint32_t pix_fmt = is_fp16 ? PIXFMT_64RGBAHALF : PIXFMT_32BGRA;

	NSDictionary *props = @{
		(__bridge NSString *)kIOSurfaceWidth : @(w),
		(__bridge NSString *)kIOSurfaceHeight : @(h),
		(__bridge NSString *)kIOSurfaceBytesPerElement : @(bpp),
		(__bridge NSString *)kIOSurfaceBytesPerRow : @(bpr),
		(__bridge NSString *)kIOSurfaceAllocSize : @(alloc_size),
		(__bridge NSString *)kIOSurfacePixelFormat : @(pix_fmt),
	};
	return IOSurfaceCreate((__bridge CFDictionaryRef)props);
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

		out_caps->apple_silicon = [dev supportsFamily:MTLGPUFamilyApple7] ? true : false;
		out_caps->supported = [MTLFXSpatialScalerDescriptor supportsDevice:dev] ? true : false;
		return out_caps->supported;
	}
}

metalfx_ctx_t *metalfx_create(int obs_device_type)
{
	@autoreleasepool {
		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		if (!dev || ![MTLFXSpatialScalerDescriptor supportsDevice:dev])
			return NULL;

		id<MTLCommandQueue> queue = [dev newCommandQueue];
		if (!queue)
			return NULL;

		MetalFXContext *ctx = [[MetalFXContext alloc] init];
		if (!ctx)
			return NULL;

		ctx.deviceType = obs_device_type;
		ctx.device = dev;
		ctx.queue = queue;
		return (metalfx_ctx_t *)(__bridge_retained void *)ctx;
	}
}

void metalfx_destroy(metalfx_ctx_t *raw_ctx)
{
	if (!raw_ctx)
		return;
	@autoreleasepool {
		MetalFXContext *ctx = (__bridge_transfer MetalFXContext *)(void *)raw_ctx;
		[ctx releaseGLBridge];
		ctx.scaler = nil;
		ctx.mtlInTex = nil;
		ctx.mtlOutTex = nil;
		ctx.queue = nil;
		ctx.device = nil;
	}
}

bool metalfx_configure(metalfx_ctx_t *raw_ctx, uint32_t in_w, uint32_t in_h,
		       uint32_t out_w, uint32_t out_h, bool is_hdr_linear)
{
	if (!raw_ctx || in_w == 0 || in_h == 0 || out_w == 0 || out_h == 0)
		return false;

	@autoreleasepool {
		MetalFXContext *ctx = (__bridge MetalFXContext *)(void *)raw_ctx;
		BOOL hdr = is_hdr_linear ? YES : NO;

		if (ctx.configured && ctx.inW == in_w && ctx.inH == in_h &&
		    ctx.outW == out_w && ctx.outH == out_h && ctx.isHdr == hdr) {
			return true;
		}

		[ctx releaseGLBridge];
		ctx.scaler = nil;
		ctx.mtlInTex = nil;
		ctx.mtlOutTex = nil;
		ctx.configured = NO;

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

		if (ctx.deviceType == OBS_GS_DEVICE_OPENGL) {
			CGLContextObj cgl = CGLGetCurrentContext();
			if (!cgl)
				return false;

			ctx.inSurface = create_bgra_iosurface(in_w, in_h, is_hdr_linear);
			ctx.outSurface = create_bgra_iosurface(out_w, out_h, is_hdr_linear);
			if (!ctx.inSurface || !ctx.outSurface) {
				[ctx releaseGLBridge];
				return false;
			}

			ctx.mtlInTex = [ctx.device newTextureWithDescriptor:in_desc
								  iosurface:ctx.inSurface
								      plane:0];
			ctx.mtlOutTex = [ctx.device newTextureWithDescriptor:out_desc
								   iosurface:ctx.outSurface
								       plane:0];
			if (!ctx.mtlInTex || !ctx.mtlOutTex) {
				ctx.mtlInTex = nil;
				ctx.mtlOutTex = nil;
				[ctx releaseGLBridge];
				return false;
			}

			GLenum gl_internal = is_hdr_linear ? GL_RGBA16F : GL_RGBA;
			GLenum gl_format = is_hdr_linear ? GL_RGBA : GL_BGRA;
			GLenum gl_type = is_hdr_linear ? GL_HALF_FLOAT : GL_UNSIGNED_INT_8_8_8_8_REV;

			GLint prev_rect_tex = 0;
			glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &prev_rect_tex);

			GLuint in_tex = 0, out_tex = 0, fbo_r = 0, fbo_d = 0;
			glGenTextures(1, &in_tex);
			glBindTexture(GL_TEXTURE_RECTANGLE, in_tex);
			CGLError err_in = CGLTexImageIOSurface2D(cgl, GL_TEXTURE_RECTANGLE, gl_internal,
								 (GLsizei)in_w, (GLsizei)in_h, gl_format, gl_type,
								 ctx.inSurface, 0);

			glGenTextures(1, &out_tex);
			glBindTexture(GL_TEXTURE_RECTANGLE, out_tex);
			CGLError err_out = CGLTexImageIOSurface2D(cgl, GL_TEXTURE_RECTANGLE, gl_internal,
								  (GLsizei)out_w, (GLsizei)out_h, gl_format, gl_type,
								  ctx.outSurface, 0);
			glBindTexture(GL_TEXTURE_RECTANGLE, (GLuint)prev_rect_tex);

			if (err_in != kCGLNoError || err_out != kCGLNoError) {
				glDeleteTextures(1, &in_tex);
				glDeleteTextures(1, &out_tex);
				ctx.mtlInTex = nil;
				ctx.mtlOutTex = nil;
				[ctx releaseGLBridge];
				return false;
			}

			glGenFramebuffers(1, &fbo_r);
			glGenFramebuffers(1, &fbo_d);

			ctx.glInRectTex = in_tex;
			ctx.glOutRectTex = out_tex;
			ctx.glFboRead = fbo_r;
			ctx.glFboDraw = fbo_d;
		} else {
			in_desc.storageMode = MTLStorageModePrivate;
			out_desc.storageMode = MTLStorageModePrivate;
			ctx.mtlInTex = [ctx.device newTextureWithDescriptor:in_desc];
			ctx.mtlOutTex = [ctx.device newTextureWithDescriptor:out_desc];
			if (!ctx.mtlInTex || !ctx.mtlOutTex) {
				ctx.mtlInTex = nil;
				ctx.mtlOutTex = nil;
				return false;
			}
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

		id<MTLFXSpatialScaler> scaler = [sd newSpatialScalerWithDevice:ctx.device];
		if (!scaler) {
			ctx.mtlInTex = nil;
			ctx.mtlOutTex = nil;
			[ctx releaseGLBridge];
			return false;
		}

		scaler.inputContentWidth = in_w;
		scaler.inputContentHeight = in_h;
		scaler.colorTexture = ctx.mtlInTex;
		scaler.outputTexture = ctx.mtlOutTex;

		ctx.scaler = scaler;
		ctx.inW = in_w;
		ctx.inH = in_h;
		ctx.outW = out_w;
		ctx.outH = out_h;
		ctx.isHdr = hdr;
		ctx.inPixFmt = pix_fmt;
		ctx.outPixFmt = pix_fmt;
		ctx.configured = YES;
		return true;
	}
}

static BOOL rebuild_metal_textures_for_formats(MetalFXContext *ctx,
					       MTLPixelFormat in_fmt,
					       MTLPixelFormat out_fmt)
{
	MTLFXSpatialScalerDescriptor *sd = [[MTLFXSpatialScalerDescriptor alloc] init];
	sd.inputWidth = ctx.inW;
	sd.inputHeight = ctx.inH;
	sd.outputWidth = ctx.outW;
	sd.outputHeight = ctx.outH;
	sd.colorTextureFormat = in_fmt;
	sd.outputTextureFormat = out_fmt;
	sd.colorProcessingMode = ctx.isHdr
					 ? MTLFXSpatialScalerColorProcessingModeHDR
					 : MTLFXSpatialScalerColorProcessingModePerceptual;

	id<MTLFXSpatialScaler> new_scaler = [sd newSpatialScalerWithDevice:ctx.device];
	if (!new_scaler)
		return NO;

	MTLTextureDescriptor *in_desc =
		[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:in_fmt
								   width:ctx.inW
								  height:ctx.inH
							       mipmapped:NO];
	in_desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | new_scaler.colorTextureUsage;
	in_desc.storageMode = MTLStorageModePrivate;

	MTLTextureDescriptor *out_desc =
		[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:out_fmt
								   width:ctx.outW
								  height:ctx.outH
							       mipmapped:NO];
	out_desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | new_scaler.outputTextureUsage;
	out_desc.storageMode = MTLStorageModePrivate;

	id<MTLTexture> new_in = [ctx.device newTextureWithDescriptor:in_desc];
	id<MTLTexture> new_out = [ctx.device newTextureWithDescriptor:out_desc];
	if (!new_in || !new_out)
		return NO;

	new_scaler.inputContentWidth = ctx.inW;
	new_scaler.inputContentHeight = ctx.inH;
	new_scaler.colorTexture = new_in;
	new_scaler.outputTexture = new_out;

	ctx.mtlInTex = new_in;
	ctx.mtlOutTex = new_out;
	ctx.scaler = new_scaler;
	ctx.inPixFmt = in_fmt;
	ctx.outPixFmt = out_fmt;
	return YES;
}

bool metalfx_process(metalfx_ctx_t *raw_ctx, void *in_tex_obj, void *out_tex_obj)
{
	if (!raw_ctx || !in_tex_obj || !out_tex_obj)
		return false;

	@autoreleasepool {
		MetalFXContext *ctx = (__bridge MetalFXContext *)(void *)raw_ctx;
		if (!ctx.configured || !ctx.scaler)
			return false;

		id<MTLFXSpatialScaler> scaler = ctx.scaler;

		if (ctx.deviceType == OBS_GS_DEVICE_OPENGL) {
			GLuint in_gl = *(GLuint *)in_tex_obj;
			GLuint out_gl = *(GLuint *)out_tex_obj;
			if (!in_gl || !out_gl)
				return false;

			GLint prev_read_fbo = 0, prev_draw_fbo = 0;
			GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
			glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
			glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw_fbo);
			if (prev_scissor)
				glDisable(GL_SCISSOR_TEST);

			glBindFramebuffer(GL_READ_FRAMEBUFFER, ctx.glFboRead);
			glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
					       GL_TEXTURE_2D, in_gl, 0);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, ctx.glFboDraw);
			glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
					       GL_TEXTURE_RECTANGLE, ctx.glInRectTex, 0);
			glBlitFramebuffer(0, 0, (GLint)ctx.inW, (GLint)ctx.inH,
					  0, 0, (GLint)ctx.inW, (GLint)ctx.inH,
					  GL_COLOR_BUFFER_BIT, GL_NEAREST);
			/* Ensure GL writes to shared IOSurface complete before MetalFX reads it */
			glFinish();

			id<MTLCommandBuffer> cmd = [ctx.queue commandBuffer];
			if (!cmd) {
				glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
				glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, 0, 0);
				glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_read_fbo);
				glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)prev_draw_fbo);
				if (prev_scissor)
					glEnable(GL_SCISSOR_TEST);
				return false;
			}
			scaler.colorTexture = ctx.mtlInTex;
			scaler.outputTexture = ctx.mtlOutTex;
			[scaler encodeToCommandBuffer:cmd];
			[cmd commit];
			[cmd waitUntilCompleted];

			glBindFramebuffer(GL_READ_FRAMEBUFFER, ctx.glFboRead);
			glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
					       GL_TEXTURE_RECTANGLE, ctx.glOutRectTex, 0);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, ctx.glFboDraw);
			glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
					       GL_TEXTURE_2D, out_gl, 0);
			glBlitFramebuffer(0, 0, (GLint)ctx.outW, (GLint)ctx.outH,
					  0, 0, (GLint)ctx.outW, (GLint)ctx.outH,
					  GL_COLOR_BUFFER_BIT, GL_NEAREST);

			/* Detach OBS textures from bridge FBOs before restoring previous bindings */
			glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, 0, 0);
			glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
			glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_read_fbo);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)prev_draw_fbo);
			if (prev_scissor)
				glEnable(GL_SCISSOR_TEST);
			return true;
		} else if (ctx.deviceType == OBS_GS_DEVICE_METAL) {
			id<MTLTexture> obs_in = (__bridge id<MTLTexture>)in_tex_obj;
			id<MTLTexture> obs_out = (__bridge id<MTLTexture>)out_tex_obj;
			if (!obs_in || !obs_out)
				return false;

			if (obs_in.width < ctx.inW || obs_in.height < ctx.inH ||
			    obs_out.width < ctx.outW || obs_out.height < ctx.outH)
				return false;

			/* Match actual OBS Metal texture pixel formats to prevent blit format mismatch crashes */
			if (ctx.inPixFmt != obs_in.pixelFormat || ctx.outPixFmt != obs_out.pixelFormat) {
				if (!rebuild_metal_textures_for_formats(ctx, obs_in.pixelFormat,
									obs_out.pixelFormat)) {
					return false;
				}
				scaler = ctx.scaler;
			}

			id<MTLCommandBuffer> cmd = [ctx.queue commandBuffer];
			if (!cmd)
				return false;

			id<MTLBlitCommandEncoder> blit_in = [cmd blitCommandEncoder];
			[blit_in copyFromTexture:obs_in
				     sourceSlice:0
				     sourceLevel:0
				    sourceOrigin:MTLOriginMake(0, 0, 0)
				      sourceSize:MTLSizeMake(ctx.inW, ctx.inH, 1)
				       toTexture:ctx.mtlInTex
				destinationSlice:0
				destinationLevel:0
			       destinationOrigin:MTLOriginMake(0, 0, 0)];
			[blit_in endEncoding];

			scaler.colorTexture = ctx.mtlInTex;
			scaler.outputTexture = ctx.mtlOutTex;
			[scaler encodeToCommandBuffer:cmd];

			id<MTLBlitCommandEncoder> blit_out = [cmd blitCommandEncoder];
			[blit_out copyFromTexture:ctx.mtlOutTex
				      sourceSlice:0
				      sourceLevel:0
				     sourceOrigin:MTLOriginMake(0, 0, 0)
				       sourceSize:MTLSizeMake(ctx.outW, ctx.outH, 1)
					toTexture:obs_out
				 destinationSlice:0
				 destinationLevel:0
				destinationOrigin:MTLOriginMake(0, 0, 0)];
			[blit_out endEncoding];

			[cmd commit];
			[cmd waitUntilCompleted];
			return true;
		}
		return false;
	}
}

#endif /* __APPLE__ */
