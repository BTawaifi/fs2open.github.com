/*
 * Copyright (C) Volition, Inc. 1999.  All rights reserved.
 *
 * All source code herein is the property of Volition, Inc. You may not sell 
 * or otherwise commercially exploit the source or things you created based on the 
 * source.
 *
*/ 


#ifndef _GRINTERNAL_H
#define _GRINTERNAL_H

#include "globalincs/globals.h" // just in case pstypes.h messed up
#include "globalincs/pstypes.h" // IAM_64BIT

#include "graphics/font.h"
#include "graphics/post_processing.h"

#include <functional>

extern ubyte Gr_original_palette[768];		// The palette 
extern ubyte Gr_current_palette[768];

extern char Gr_current_palette_name[128];

typedef struct color_gun {
	int	bits;
	int	shift;
	int	scale;
	int	mask;
} color_gun;

// screen format
extern color_gun Gr_red, Gr_green, Gr_blue, Gr_alpha;

// texture format
extern color_gun Gr_t_red, Gr_t_green, Gr_t_blue, Gr_t_alpha;

// alpha texture format
extern color_gun Gr_ta_red, Gr_ta_green, Gr_ta_blue, Gr_ta_alpha;

// CURRENT FORMAT - note - this is what bmpman uses when fiddling with pixels/colors. so be sure its properly set to one
// of the above values
extern color_gun *Gr_current_red, *Gr_current_green, *Gr_current_blue, *Gr_current_alpha;

extern float Gr_gamma;

extern bool Scene_framebuffer_in_frame;

#define TCACHE_TYPE_AABITMAP				0		// HUD bitmap.  All Alpha.
#define TCACHE_TYPE_NORMAL					1		// Normal bitmap. Alpha = 0.
#define TCACHE_TYPE_XPARENT					2		// Bitmap with 0,255,0 = transparent.  Alpha=0 if transparent, 1 if not.
#define TCACHE_TYPE_INTERFACE				3		// for graphics that are using in the interface (for special filtering or sizing)
#define TCACHE_TYPE_COMPRESSED				4		// Compressed bitmap type (DXT1, DXT3, DXT5)
#define TCACHE_TYPE_CUBEMAP					5
#define TCACHE_TYPE_3DTEX					6		// True 3D-Texture

#define NEBULA_COLORS 20

typedef enum gr_alpha_blend {
	ALPHA_BLEND_NONE,					// 1*SrcPixel + 0*DestPixel
	ALPHA_BLEND_ADDITIVE,				// 1*SrcPixel + 1*DestPixel
	ALPHA_BLEND_ALPHA_ADDITIVE,			// Alpha*SrcPixel + 1*DestPixel
	ALPHA_BLEND_ALPHA_BLEND_ALPHA,		// Alpha*SrcPixel + (1-Alpha)*DestPixel
	ALPHA_BLEND_ALPHA_BLEND_SRC_COLOR,	// Alpha*SrcPixel + (1-SrcPixel)*DestPixel
	ALPHA_BLEND_PREMULTIPLIED			// 1*SrcPixel + (1-Alpha)*DestPixel
} gr_alpha_blend;

typedef enum gr_zbuffer_type {
	ZBUFFER_TYPE_NONE,
	ZBUFFER_TYPE_READ,
	ZBUFFER_TYPE_WRITE,
	ZBUFFER_TYPE_FULL,
	ZBUFFER_TYPE_DEFAULT
} gr_zbuffer_type;

struct screen;
namespace os { class GraphicsOperations; }

namespace graphics {

namespace directx12 {
// Private bridge to the same screen sizing/color initialization used by gr_init.
// The returned action restores the previous screen after renderer teardown.
std::function<void()> initializeDevelopmentScreen(int width, int height, int depth, float centerAspectRatio);
#ifdef FSO_WITH_D3D12_DEVELOPMENT
std::function<void()> initializeDevelopmentDesktopUi(bool initializeFonts = true);
int runDevelopmentGameProbe(std::unique_ptr<os::GraphicsOperations> platform, bool warp);
#endif
void initializeDevelopmentUniforms();
void releaseDevelopmentUniforms() noexcept;
void initializeDevelopmentModelHeaps();
void releaseDevelopmentModelHeaps() noexcept;

// Missing non-optional desktop bootstrap/frame hooks. An empty list is
// necessary, not sufficient; backend services and behavior must be verified
// before an actual game entry point can take ownership.
SCP_vector<const char*> missingGameDispatch(const screen& dispatch);
}

extern std::unique_ptr<PostProcessingManager> Post_processing_manager;

}

#endif
