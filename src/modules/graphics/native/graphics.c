#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <malloc.h>
#include <math.h>
#include <fcntl.h>
#include <string.h>

#include <time.h>

#include <athena/graphics.h>
#include <athena/math.h>
#include <athena/debug.h>
#include <athena/graphics/owl_packet.h>

#include <athena/graphics/texture_manager.h>
#include <athena/graphics/sync.h>
#if defined(ATHENA_MEMORY_DIAGNOSTICS) && ATHENA_MEMORY_DIAGNOSTICS
#define ATHENA_MEMORY_CATEGORY ATHENA_MEM_GRAPHICS
#include <athena/memory_tags.h>
#endif


static const u64 BLACK_RGBAQ   = GS_SETREG_RGBAQ(0x00,0x00,0x00,0x80,0x00);

GSCONTEXT *gsGlobal = NULL;

GSSURFACE draw_buffer;
GSSURFACE display_buffer;
GSSURFACE depth_buffer;

GSSURFACE *cur_screen_buffer[3] = { NULL };
GSSURFACE *main_screen_buffer[3] = { NULL };

void (*flipScreen)();

static void set_tw_th_dimensions(int width, int height, int *tw, int *th)
{
    *tw = 0;
    while ((1 << *tw) < width && *tw < 31)
        (*tw)++;

    *th = 0;
    while ((1 << *th) < height && *th < 31)
        (*th)++;
}

void athena_set_tw_th(const GSSURFACE *Texture, int *tw, int *th)
{
    set_tw_th_dimensions(Texture->Width, Texture->Height, tw, th);
}

static bool vsync = true;
static bool async_flip;
static bool async_submitted;
static volatile int pending_framebuffer = -1;
static bool perf = false;
static int vsync_sema_id = -1;
static int vsync_handler_id = -1;
static volatile uint32_t vblank_count = 0;
static clock_t curtime = 0;
static float fps = 0.0f;

static int frames = 0;
static int frame_interval = -1;
static uint8_t saved_depth_method[2] = { DEPTH_ALWAYS, DEPTH_ALWAYS };
static bool saved_depth_method_valid[2] = { false, false };
static bool graphics_service_initialized;
static uint32_t graphics_vram_session = 0;
static AthenaBlendMode active_blend_mode = ATHENA_BLEND_ALPHA;
static AthenaRenderTarget *active_render_target = NULL;

struct AthenaRenderTarget {
	GSSURFACE surface;
	uint32_t vram_bytes;
	uint32_t session_id;
	bool preserve_alpha; /* FBMSK protects the alpha byte while drawing (CT32 only) */
};

#define RT_ALPHA_MASK 0xFF000000u

static GSSURFACE bake_alpha_clut;
static uint32_t bake_alpha_clut_session = 0;
static GSSURFACE desat_clut_r;
static GSSURFACE desat_clut_g;
static GSSURFACE desat_clut_b;
static GSSURFACE desat_src;
static GSSURFACE desat_scratch;
static uint32_t desat_resources_session = 0;

#ifndef ATHENA_OWL_PACKET_QWORDS
#define ATHENA_OWL_PACKET_QWORDS 2048
#endif
#define OWL_PACKET_BUFFER_SIZE ATHENA_OWL_PACKET_QWORDS

static owl_qword owl_packet_buffer[OWL_PACKET_BUFFER_SIZE] qw_aligned = { 0 };

uint64_t gs_reg_cache[GS_CACHE_SIZE];

const uint8_t gs_reg_map[] = {
	GS_REG_TEX0,
	GS_REG_TEX0_2,
	GS_REG_CLAMP,
	GS_REG_CLAMP_2,
	GS_REG_TEX1,
	GS_REG_TEX1_2,
	GS_REG_TEX2,
	GS_REG_TEX2_2,
	GS_REG_XYOFFSET,
	GS_REG_XYOFFSET_2,
	GS_REG_PRMODECONT,
	GS_REG_PRMODE,
	GS_REG_TEXCLUT,
	GS_REG_MIPTBP1,
	GS_REG_MIPTBP1_2,
	GS_REG_MIPTBP2,
	GS_REG_MIPTBP2_2,
	GS_REG_TEXA,
	GS_REG_SCISSOR,
	GS_REG_SCISSOR_2,
	GS_REG_ALPHA,
	GS_REG_ALPHA_2,
	GS_REG_DIMX,
	GS_REG_DTHE,
	GS_REG_COLCLAMP,
	GS_REG_TEST,
	GS_REG_TEST_2,
	GS_REG_PABE,
	GS_REG_FBA,
	GS_REG_FBA_2,
	GS_REG_FRAME,
	GS_REG_FRAME_2,
	GS_REG_ZBUF,
	GS_REG_ZBUF_2
};

// TODO: USE MMI INSTEAD!

static inline uint8_t
from8to5(uint8_t c, const int8_t dither)
{
	if((c+dither) > 255)
		return 255>>3;
	else if((c+dither) < 0)
		return 0;
	else
		return (c+dither)>>3;
}

static inline uint16_t
fromRGBto16(const int8_t dither, uint8_t r, uint8_t g, uint8_t b)
{
	// A1 B5 G5 R5
	return 0x8000 | (from8to5(b, dither)<<10) | (from8to5(g, dither)<<5) | from8to5(r, dither);
}

static inline uint16_t
from24to16(const int8_t dither, uint8_t *c)
{
	return fromRGBto16(dither, c[0], c[1], c[2]);
}

void athena_texture_optimize(GSSURFACE *Texture)
{
	int x, y;
	const int8_t dither_matrix[16] = {-4,2,-3,3,0,-2,1,-1,-3,3,-4,2,1,-1,0,-2};
	size_t size;
	uint16_t *pixels16;
	uint8_t  *pixels24;

	// Only 24bit to 16bit supported
	if (!Texture || !Texture->Mem || Texture->PSM != GS_PSM_CT24 ||
		graphics_surface_is_locked(Texture))
		return;

	uint32_t payload = athena_surface_size(Texture->Width, Texture->Height, GS_PSM_CT16S);
	if (payload == UINT32_MAX)
		return;
	size = ((size_t)payload + 15) & ~(size_t)15;
	pixels16 = (uint16_t*)memalign(128, size);
	if (!pixels16)
		return;
	memset(pixels16, 0, size);
	pixels24 = (uint8_t *)Texture->Mem;

	for(y=0; y < Texture->Height; y++) {
		for(x=0; x < Texture->Width; x++) {
			int i = y * Texture->Width + x;
			int8_t dither = dither_matrix[(y&3)*4+(x&3)];
			pixels16[i] = from24to16(dither, &pixels24[i*3]);
		}
	}

	graphics_surface_release(Texture);
	free(Texture->Mem);
	Texture->Mem = (void*)pixels16;
	Texture->PSM = GS_PSM_CT16S;
}

uint32_t athena_surface_size(int width, int height, int psm)
{
	/* CPU payload, not GS block/page storage. CT24 uploads packed RGB. */
	uint64_t pixels, bytes;
	if (width <= 0 || height <= 0)
		return UINT32_MAX;
	pixels = (uint64_t)width * (uint64_t)height;
	switch (psm) {
		case GS_PSM_CT32:  
		case GS_PSMZ_32:  
		case GS_PSMZ_24:
			bytes = pixels * 4; break;
		case GS_PSM_CT24:
			bytes = pixels * 3; break;
		case GS_PSM_CT16:  
		case GS_PSM_CT16S:
		case GS_PSMZ_16:  
		case GS_PSMZ_16S:
			bytes = pixels * 2; break;
		case GS_PSM_T8:    
			bytes = pixels; break;
		case GS_PSM_T4:    
			bytes = (pixels + 1) / 2; break;
		default:
			return UINT32_MAX;
	}
	return bytes < UINT32_MAX ? (uint32_t)bytes : UINT32_MAX;
}

uint32_t athena_vram_surface_size(int width, int height, int psm)
{
	int widthBlocks, heightBlocks;
	int widthAlign, heightAlign;
	/* Match the engine's screen dimension ceiling before signed rounding. */
	if (width <= 0 || height <= 0 || width > 2048 || height > 2048)
		return UINT32_MAX;

	// Calculate the number of blocks width and height
	// A block is 256 bytes in size
	switch (psm) {
		case GS_PSM_CT32:
		case GS_PSM_CT24:
		case GS_PSMZ_32:
		case GS_PSMZ_24:
			// 1 block = 8x8 pixels
			widthBlocks  = (width  + 7) / 8;
			heightBlocks = (height + 7) / 8;
			break;
		case GS_PSM_CT16:
		case GS_PSM_CT16S:
		case GS_PSMZ_16:
		case GS_PSMZ_16S:
			// 1 block = 16x8 pixels
			widthBlocks  = (width  + 15) / 16;
			heightBlocks = (height +  7) /  8;
			break;
		case GS_PSM_T8:
			// 1 block = 16x16 pixels
			widthBlocks  = (width  + 15) / 16;
			heightBlocks = (height + 15) / 16;
			break;
		case GS_PSM_T4:
			// 1 block = 32x16 pixels
			widthBlocks  = (width  + 31) / 32;
			heightBlocks = (height + 15) / 16;
			break;
		default:
			printf("gsKit: unsupported PSM %d\n", psm);
			return UINT32_MAX;
	}

	// Calculate the minimum block alignment
	if(psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSMZ_32 || psm == GS_PSMZ_24 || psm == GS_PSM_T8) {
		// 8x4 blocks in a page.
		// block traversing order:
		// 0145....
		// 2367....
		// ........
		// ........
		if(widthBlocks <= 2 && heightBlocks <= 1) {
			widthAlign = 1;
			heightAlign = 1;
		}
		else if(widthBlocks <= 4 && heightBlocks <= 2) {
			widthAlign = 2;
			heightAlign = 2;
		}
		else if(widthBlocks <= 8 && heightBlocks <= 4) {
			widthAlign = 4;
			heightAlign = 4;
		}
		else {
			widthAlign = 8;
			heightAlign = 4;
		}
	}
	else if(psm == GS_PSM_CT16 || psm == GS_PSMZ_16 || psm == GS_PSM_T4) {
		// 4x8 blocks in a page.
		// block traversing order:
		// 02..
		// 13..
		// 46..
		// 57..
		// ....
		// ....
		// ....
		// ....
		if(widthBlocks <= 1 && heightBlocks <= 2) {
			widthAlign = 1;
			heightAlign = 1;
		}
		else if(widthBlocks <= 2 && heightBlocks <= 4) {
			widthAlign = 2;
			heightAlign = 2;
		}
		else if(widthBlocks <= 4 && heightBlocks <= 8) {
			widthAlign = 4;
			heightAlign = 4;
		}
		else {
			widthAlign = 4;
			heightAlign = 8;
		}
	}
	else /* if(psm == GS_PSM_CT16S) */ {
		// 4x8 blocks in a page.
		// block traversing order:
		// 02..
		// 13..
		// ....
		// ....
		// 46..
		// 57..
		// ....
		// ....
		if(widthBlocks <= 1 && heightBlocks <= 2) {
			widthAlign = 1;
			heightAlign = 1;
		}
		else if(widthBlocks <= 2 && heightBlocks <= 2) {
			widthAlign = 2;
			heightAlign = 2;
		}
		else if(widthBlocks <= 2 && heightBlocks <= 8) {
			widthAlign = 2;
			heightAlign = 8;
		}
		else {
			widthAlign = 4;
			heightAlign = 8;
		}
	}

	widthBlocks  = (-widthAlign)  & (widthBlocks  + widthAlign  - 1);
	heightBlocks = (-heightAlign) & (heightBlocks + heightAlign - 1);

	return widthBlocks * heightBlocks * 256;
}

int graphics_surface_init(GSSURFACE *surface)
{
	if (!surface)
		return GRAPHICS_BIND_ERROR;

	memset(surface, 0, sizeof(*surface));
	surface->PSM = GS_PSM_CT32;
	surface->ClutPSM = GS_PSM_CT32;
	surface->Filter = GS_FILTER_NEAREST;
	surface->Delayed = true;
	return 0;
}

void graphics_surface_release(GSSURFACE *surface)
{
	if (!surface)
		return;

	texture_manager_free(surface);
	surface->Vram = 0;
	surface->VramClut = 0;
}

int graphics_surface_bind(GSSURFACE *surface, bool async)
{
	int result;

	if (!surface || surface->Width == 0 || surface->Height == 0)
		return GRAPHICS_BIND_ERROR;

	graphics_service_init();
	if (!graphics_service_initialized || !gsGlobal)
		return GRAPHICS_BIND_ERROR;
	result = texture_manager_bind(gsGlobal, surface, async);
	return result;
}

int graphics_surface_bind_rows(GSSURFACE *surface, bool async, float v0, float v1)
{
	int row0 = 0, row1 = 0;

	if (!surface || !surface->PartialUpload)
		return graphics_surface_bind(surface, async);
	if (v0 > v1) {
		float t = v0;
		v0 = v1;
		v1 = t;
	}
	/* Out of the texture (wrapping, or NaN): every row. */
	if (v0 >= -0.5f && v1 <= (float)surface->Height + 0.5f) {
		row0 = (int)floorf(v0);
		row1 = (int)ceilf(v1);
		if (row1 <= row0)
			row1 = row0 + 1;
	}
	if (surface->Width == 0 || surface->Height == 0)
		return GRAPHICS_BIND_ERROR;
	graphics_service_init();
	if (!graphics_service_initialized || !gsGlobal)
		return GRAPHICS_BIND_ERROR;
	return texture_manager_bind_rows(gsGlobal, surface, async, row0, row1);
}

int graphics_surface_bind_sync(GSSURFACE *surface)
{
	int result = graphics_surface_bind(surface, false);

	if (result >= 0)
		dmaKit_wait(DMA_CHANNEL_GIF, 0);

	return result;
}

int graphics_surface_lock_and_bind(GSSURFACE *surface, bool async)
{
	if (!surface || surface->Width == 0 || surface->Height == 0)
		return GRAPHICS_BIND_ERROR;

	graphics_service_init();
	if (!graphics_service_initialized || !gsGlobal)
		return GRAPHICS_BIND_ERROR;
	return texture_manager_lock_and_bind(gsGlobal, surface, async);
}

int graphics_surface_lock(GSSURFACE *surface)
{
	if (!surface)
		return 0;
	return texture_manager_lock(surface);
}

int graphics_surface_unlock(GSSURFACE *surface)
{
	if (!surface)
		return 0;
	return texture_manager_unlock(surface);
}

bool graphics_surface_is_locked(const GSSURFACE *surface)
{
	if (!surface)
		return false;
	return texture_manager_is_locked((GSSURFACE *)surface) != 0;
}

void graphics_surface_invalidate(GSSURFACE *surface)
{
	if (surface)
		texture_manager_invalidate(surface);
}

int graphics_surface_copy_block(
	GSSURFACE *source, int source_x, int source_y,
	GSSURFACE *destination, int destination_x, int destination_y)
{
	if (!source || !destination || source == destination ||
		source->Vram == 0 || destination->Vram == 0 ||
		source_x < 0 || source_y < 0 ||
		destination_x < 0 || destination_y < 0 ||
		destination->Width == 0 || destination->Height == 0 ||
		(uint32_t)source_x + destination->Width > source->Width ||
		(uint32_t)source_y + destination->Height > source->Height)
		return GRAPHICS_BIND_ERROR;

	/*
	 * A PartialUpload surface may hold only some bands. The source sends the
	 * rows the copy reads, and the destination all of its rows, so a later
	 * band upload cannot overwrite what the copy wrote. Both binds queue in
	 * the VIF1 stream ahead of the copy.
	 */
	if (source->PartialUpload &&
		texture_manager_bind_rows(gsGlobal, source, true, source_y,
			source_y + (int)destination->Height) == GRAPHICS_BIND_ERROR)
		return GRAPHICS_BIND_ERROR;
	if (destination->PartialUpload &&
		texture_manager_bind_rows(gsGlobal, destination, true, 0, 0) == GRAPHICS_BIND_ERROR)
		return GRAPHICS_BIND_ERROR;
	if (source->Vram == 0 || destination->Vram == 0)
		return GRAPHICS_BIND_ERROR;

	gs_copy_block(source, source_x, source_y, destination,
		destination_x, destination_y);
	return 0;
}

void athena_calculate_tbw(GSSURFACE *Texture)
{
	if(Texture->PSM == GS_PSM_T8 || Texture->PSM == GS_PSM_T4)
	{
		Texture->TBW = (-GS_VRAM_TBWALIGN_CLUT)&(Texture->Width+GS_VRAM_TBWALIGN_CLUT-1);
		if(Texture->TBW / 64 > 0)
			Texture->TBW = (Texture->TBW / 64);
		else
			Texture->TBW = 1;
	}
	else
	{
		Texture->TBW = (-GS_VRAM_TBWALIGN)&(Texture->Width+GS_VRAM_TBWALIGN-1);
		if(Texture->TBW / 64 > 0)
			Texture->TBW = (Texture->TBW / 64);
		else
			Texture->TBW = 1;
	}
}

void gs_copy_block(GSSURFACE *src, int src_x, int src_y, GSSURFACE *dst, int dst_x, int dst_y) {
	owl_packet *packet = owl_query_packet(CHANNEL_VIF1, 6);
 
	owl_add_cnt_tag(packet, 5, owl_vif_code_double(VIF_CODE(5, 0, VIF_DIRECT, 0), VIF_CODE(0, 0, VIF_NOP, 0)));

    owl_add_tag(packet, GIF_AD, GIFTAG(4, 1, 0, 0, 0, 1));
    
    owl_add_tag(packet, GS_BITBLTBUF, GS_SETREG_BITBLTBUF(src->Vram / 256, 
                                            src->TBW, 
                                            src->PSM, 
                                            dst->Vram / 256, 
                                            dst->TBW, 
                                            dst->PSM));

    owl_add_tag(packet, GS_TRXPOS, GS_SETREG_TRXPOS(src_x, src_y, dst_x, dst_y, 0)); 
    
    owl_add_tag(packet, GS_TRXREG, GS_SETREG_TRXREG(dst->Width, dst->Height)); 
    
    owl_add_tag(packet, GS_TRXDIR, 2); 
}

static void gs_channel_shuffle_blend(GSSURFACE *dst, uint32_t in, uint32_t out,
	uint32_t blockX, uint32_t blockY, GSSURFACE *source, uint32_t width,
	uint32_t height, GSSURFACE *pal, bool additive) {
    int tw, th;

	// For the BLUE and ALPHA channels, we need to offset our 'U's by 8 texels
	const uint32_t horz_block_offset = (in == CHANNEL_SHUFFLE_BLUE || in == CHANNEL_SHUFFLE_ALPHA);
	// For the GREEN and ALPHA channels, we need to offset our 'T's by 2 texels
	const uint32_t vert_block_offset = (in == CHANNEL_SHUFFLE_GREEN || in == CHANNEL_SHUFFLE_ALPHA);

	const uint32_t clamp_horz = horz_block_offset ? 8 : 0;
	const uint32_t clamp_vert = vert_block_offset ? 2 : 0;

    /* 1 CNT + 1 VIF header + (8 setup + 1 tag + 96*4 sprites + 6 restore) = 401 QWs */
    owl_packet *packet = owl_query_packet(CHANNEL_VIF1, 401);

	owl_add_cnt_tag(packet, 400, 0);

	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(399, 0, VIF_DIRECT, 0)); 

    owl_add_tag(packet, GIF_AD, GIF_SET_TAG(7, 1, 0, 0, 0, 1));

    owl_add_tag(packet, GS_XYOFFSET_1, GS_SETREG_XYOFFSET_1(0, 0));

    set_tw_th_dimensions(width, height, &tw, &th);

    owl_add_tag(packet, GS_TEX0_1, GS_SETREG_TEX0(source->Vram/256, source->TBW, GS_PSM_T8, tw, th, 1, COLOR_DECAL, pal->Vram/256, GS_PSM_CT32, 0, 0, 1));

    owl_add_tag(packet, GS_TEX1_1, GS_SETREG_TEX1(0, 0, 0, 0, 0, 0, 0));

    owl_add_tag(packet, GS_CLAMP_1, GS_SETREG_CLAMP(3, 3, 0xF7, clamp_horz, 0xFD, clamp_vert));

    owl_add_tag(packet, GS_TEXFLUSH, 1);

    owl_add_tag(packet, GS_FRAME_1, GS_SETREG_FRAME(dst->Vram/8192, dst->TBW, dst->PSM, ~out));

    owl_add_tag(packet, GS_ALPHA_1, additive
        ? ALPHA_EQUATION(SRC_RGB, ZERO_RGB, ALPHA_FIX, DST_RGB, 0x80)
        : gs_reg_cache[GS_CACHE_ALPHA]);

    owl_add_tag(packet, (GS_UV) | (GS_XYZ2 << 4) | (GS_UV << 8) | (GS_XYZ2 << 12), 
             GIF_SET_TAG(96, 1, 1, GS_SETREG_PRIM(GS_PRIM_SPRITE, 0, 1, 0, additive ? 1 : 0, 0, 1, 0, 0), 0, 4)
    );

    int y;
	for (y = 0; y < 32; y += 2)
	{
		if (((y % 4) == 0) ^ (vert_block_offset == 1)) // Even (4 16x2 sprites)
		{
            int x;
			for (x = 0; x < 64; x += 16)
			{
				// UV
                owl_add_tag(packet, 0, GS_SETREG_STQ(8 + ((8 + x * 2) << 4), 8 + ((y * 2) << 4)));
				// XYZ2
                owl_add_tag(packet, 1, (uint64_t)((x + blockX) << 4) | ((uint64_t)((y + blockY) << 4) << 32));
				// UV
                owl_add_tag(packet, 0, GS_SETREG_STQ(8 + ((24 + x * 2) << 4), 8 + ((2 + y * 2) << 4)));
				// XYZ2
                owl_add_tag(packet, 1, (uint64_t)((x + 16 + blockX) << 4) | ((uint64_t)((y + 2 + blockY) << 4) << 32));
			}
		}
		else // Odd (Eight 8x2 sprites)
		{
            int x;
			for (x = 0; x < 64; x += 8)
			{
				// UV
                owl_add_tag(packet, 0, GS_SETREG_STQ(8 + ((4 + x * 2) << 4), 8 + ((y * 2) << 4)));
				// XYZ2
                owl_add_tag(packet, 1, (uint64_t)((x + blockX) << 4) | ((uint64_t)((y + blockY) << 4) << 32));
				// UV
                owl_add_tag(packet, 0, GS_SETREG_STQ(8 + ((12 + x * 2) << 4), 8 + ((2 + y * 2) << 4)));
				// XYZ2
                owl_add_tag(packet, 1, (uint64_t)((x + 8 + blockX) << 4) | ((uint64_t)((y + 2 + blockY) << 4) << 32));
			}
		}
	}

    owl_add_tag(packet, GIF_AD, GIF_SET_TAG(5, 1, 0, 0, 0, 1));

    owl_add_tag(packet, GS_CLAMP_1, gs_reg_cache[GS_CACHE_CLAMP]);

    owl_add_tag(packet, GS_FRAME_1, gs_reg_cache[GS_CACHE_FRAME]);

    owl_add_tag(packet, GS_XYOFFSET_1, gs_reg_cache[GS_CACHE_XYOFFSET]);

    owl_add_tag(packet, GS_TEX1_1, gs_reg_cache[GS_CACHE_TEX1]);

    owl_add_tag(packet, GS_ALPHA_1, gs_reg_cache[GS_CACHE_ALPHA]);
}

void gs_channel_shuffle_slow(GSSURFACE *dst, uint32_t in, uint32_t out, uint32_t blockX, uint32_t blockY, GSSURFACE *source, uint32_t width, uint32_t height, GSSURFACE *pal) {
	gs_channel_shuffle_blend(dst, in, out, blockX, blockY, source, width, height, pal, false);
}

static void gs_desat_blit_page(GSSURFACE *dst, uint32_t blockX, uint32_t blockY,
	GSSURFACE *src, uint32_t fix) {
	bool blend = (fix < 0x80u);

	/* 1 CNT + 1 VIF header + (8 setup + 5 sprite + 6 restore) = 21 QWs */
	owl_packet *packet = owl_query_packet(CHANNEL_VIF1, 21);

	owl_add_cnt_tag(packet, 20, 0);

	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(19, 0, VIF_DIRECT, 0));

	owl_add_tag(packet, GIF_AD, GIF_SET_TAG(7, 1, 0, 0, 0, 1));
	owl_add_tag(packet, GS_XYOFFSET_1, GS_SETREG_XYOFFSET_1(0, 0));
	owl_add_tag(packet, GS_TEX0_1,
		GS_SETREG_TEX0(src->Vram / 256, src->TBW, GS_PSM_CT32, 6, 5, 0, COLOR_DECAL, 0, 0, 0, 0, 0));
	owl_add_tag(packet, GS_TEX1_1, GS_SETREG_TEX1(0, 0, 0, 0, 0, 0, 0));
	owl_add_tag(packet, GS_CLAMP_1, GS_SETREG_CLAMP(1, 1, 0, 0, 0, 0));
	owl_add_tag(packet, GS_TEXFLUSH, 1);
	owl_add_tag(packet, GS_FRAME_1,
		GS_SETREG_FRAME(dst->Vram / 8192, dst->TBW, dst->PSM, 0xFF000000u));
	owl_add_tag(packet, GS_ALPHA_1, blend
		? ALPHA_EQUATION(SRC_RGB, DST_RGB, ALPHA_FIX, DST_RGB, fix)
		: gs_reg_cache[GS_CACHE_ALPHA]);

	owl_add_tag(packet, (GS_UV) | (GS_XYZ2 << 4) | (GS_UV << 8) | (GS_XYZ2 << 12),
		GIF_SET_TAG(1, 1, 1, GS_SETREG_PRIM(GS_PRIM_SPRITE, 0, 1, 0, blend ? 1 : 0, 0, 1, 0, 0), 0, 4));
	owl_add_tag(packet, 0, GS_SETREG_STQ(0, 0));
	owl_add_tag(packet, 1, (uint64_t)(blockX << 4) | ((uint64_t)(blockY << 4) << 32));
	owl_add_tag(packet, 0, GS_SETREG_STQ(64 << 4, 32 << 4));
	owl_add_tag(packet, 1, (uint64_t)((blockX + 64u) << 4) | ((uint64_t)((blockY + 32u) << 4) << 32));

	owl_add_tag(packet, GIF_AD, GIF_SET_TAG(5, 1, 0, 0, 0, 1));
	owl_add_tag(packet, GS_CLAMP_1, gs_reg_cache[GS_CACHE_CLAMP]);
	owl_add_tag(packet, GS_FRAME_1, gs_reg_cache[GS_CACHE_FRAME]);
	owl_add_tag(packet, GS_XYOFFSET_1, gs_reg_cache[GS_CACHE_XYOFFSET]);
	owl_add_tag(packet, GS_TEX1_1, gs_reg_cache[GS_CACHE_TEX1]);
	owl_add_tag(packet, GS_ALPHA_1, gs_reg_cache[GS_CACHE_ALPHA]);
}

void set_screen_buffer(eScreenBuffers id, GSSURFACE *buf, uint32_t mask) {
	buf->Mask = mask;
	switch (id) {
		case DRAW_BUFFER:
			set_register(GS_CACHE_FRAME+gsGlobal->PrimContext, GS_SETREG_FRAME_1( buf->Vram / 8192, buf->TBW, buf->PSM, buf->Mask ));
			break;
		case DISPLAY_BUFFER:
			break;
		case DEPTH_BUFFER:
			set_register(GS_CACHE_ZBUF+gsGlobal->PrimContext, GS_SETREG_ZBUF_1( buf->Vram / 8192, buf->PSM-0x30, buf->Mask ));
			break;
	}

	if (!gsGlobal->PrimContext) {
		cur_screen_buffer[id] = buf;
	}
}

int screen_switch_context() {
	gsGlobal->PrimContext ^= 1;
	return gsGlobal->PrimContext;
}

void set_screen_param(uint8_t param, uint64_t value) {
	test_reg test = { .data = get_register(GS_CACHE_TEST+gsGlobal->PrimContext) };

	switch (param) {
		case ALPHA_TEST_ENABLE:
			test.fields.alpha_test_enabled = (bool)value;
			break;
		case ALPHA_TEST_METHOD:
			test.fields.alpha_test_method = (int)value;
			break;
		case ALPHA_TEST_REF:
			test.fields.alpha_test_ref = (uint8_t)value;
			break;
		case ALPHA_TEST_FAIL:
			test.fields.alpha_fail_processing = (int)value;
			break;
		case DST_ALPHA_TEST_ENABLE:
			test.fields.dest_alpha_test_enabled = (bool)value;
			break;
		case DST_ALPHA_TEST_METHOD:
			test.fields.dest_alpha_test_method = (int)value;
			break;
		case DEPTH_TEST_ENABLE:
			/*
			 * The GS forbids ZTE=0, so "disabled" is ZTE=1 with ZTST=ALWAYS.
			 * Disabling keeps the real method to restore on enable; enabling
			 * without one uses GEQUAL, the gsKit default for z-buffering.
			 */
			if (value) {
				test.fields.depth_test_enabled = true;
				if (test.fields.depth_test_method == DEPTH_ALWAYS)
					test.fields.depth_test_method =
						saved_depth_method_valid[gsGlobal->PrimContext] ?
						saved_depth_method[gsGlobal->PrimContext] : DEPTH_GEQUAL;
			} else {
				if (test.fields.depth_test_method != DEPTH_ALWAYS) {
					saved_depth_method[gsGlobal->PrimContext] =
						test.fields.depth_test_method;
					saved_depth_method_valid[gsGlobal->PrimContext] = true;
				}
				test.fields.depth_test_enabled = true;
				test.fields.depth_test_method = DEPTH_ALWAYS;
			}
			break;
		case DEPTH_TEST_METHOD:
			test.fields.depth_test_method = (int)value;
			break;
		case ALPHA_BLEND_EQUATION: 
			set_register(GS_CACHE_ALPHA+gsGlobal->PrimContext, value);
			return;
		case SCISSOR_BOUNDS:
			set_register(GS_CACHE_SCISSOR+gsGlobal->PrimContext, value);
			return;
		case PIXEL_ALPHA_BLEND_ENABLE:
			set_register(GS_CACHE_PABE, value);
			return;
		case COLOR_CLAMP_MODE:
			set_register(GS_CACHE_COLCLAMP, value);
			return;
	}

	set_register(GS_CACHE_TEST+gsGlobal->PrimContext, test.data);
}

uint64_t get_screen_param(uint8_t param) {
	test_reg test = { .data = get_register(GS_CACHE_TEST+gsGlobal->PrimContext) };

	switch (param) {
		case ALPHA_TEST_ENABLE:
			return test.fields.alpha_test_enabled;
		case ALPHA_TEST_METHOD:
			return test.fields.alpha_test_method;
		case ALPHA_TEST_REF:
			return test.fields.alpha_test_ref;
		case ALPHA_TEST_FAIL:
			return test.fields.alpha_fail_processing;
		case DST_ALPHA_TEST_ENABLE:
			return test.fields.dest_alpha_test_enabled;
		case DST_ALPHA_TEST_METHOD:
			return test.fields.dest_alpha_test_method;
		case DEPTH_TEST_ENABLE:
			if (test.fields.depth_test_enabled && (test.fields.depth_test_method == DEPTH_ALWAYS)) {
				return false;
			}
			return test.fields.depth_test_enabled;
		case DEPTH_TEST_METHOD:
			return test.fields.depth_test_method;
		case ALPHA_BLEND_EQUATION:
			return get_register(GS_CACHE_ALPHA+gsGlobal->PrimContext);
		case SCISSOR_BOUNDS:
			return get_register(GS_CACHE_SCISSOR+gsGlobal->PrimContext);
		case PIXEL_ALPHA_BLEND_ENABLE:
			return get_register(GS_CACHE_PABE);
		case COLOR_CLAMP_MODE:
			return get_register(GS_CACHE_COLCLAMP);
	}
	return 0;
}

void set_finish()
{
    graphics_finish_begin();
	owl_packet *packet = owl_query_packet(CHANNEL_VIF1, 4);
 
	owl_add_cnt_tag(packet, 3, 0);

	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(2, 0, VIF_DIRECT, 0)); // 3 giftags

	owl_add_tag(packet, GIF_AD, VU_GS_GIFTAG(1, 1, NULL, 0, 0, 0, 1));

	owl_add_tag(packet, GS_FINISH, 0);
}

void set_register(int reg_id, uint64_t data) {
	if (gs_reg_cache[reg_id] == data) return;
	set_register_force(reg_id, data);
}

/* Direct texture writers (for example TileMap) can bypass the cache. */
void set_register_force(int reg_id, uint64_t data) {

	owl_packet *packet = owl_query_packet(CHANNEL_VIF1, 4);
 
	owl_add_cnt_tag(packet, 3, 0);

	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(2, 0, VIF_DIRECT, 0)); 

	owl_add_tag(packet, GIF_AD, VU_GS_GIFTAG(1, 1, NULL, 0, 0, 0, 1));

	owl_add_tag(packet, gs_reg_map[reg_id], data);

	gs_reg_cache[reg_id] = data;
}

void flush_gs_texcache() {
	owl_packet *packet = owl_query_packet(CHANNEL_VIF1, 4);
 
	owl_add_cnt_tag(packet, 3, 0);

	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(2, 0, VIF_DIRECT, 0)); 

	owl_add_tag(packet, GIF_AD, VU_GS_GIFTAG(1, 1, NULL, 0, 0, 0, 1));

	owl_add_tag(packet, GS_TEXFLUSH, 1);
}

uint64_t get_register(int reg_id) {
	return gs_reg_cache[reg_id];
}

#include "page_clear.h"


void page_clear(Color color) {
    owl_page_clear(gsGlobal, color,
        get_register(GS_CACHE_TEST + gsGlobal->PrimContext),
        get_register(GS_CACHE_XYOFFSET + gsGlobal->PrimContext));
}

void clearScreen(Color color)
{
	page_clear(color);
}

void athena_graphics_set_blend_mode(AthenaBlendMode mode)
{
	uint64_t equation;
	int alpha_enable = GS_SETTING_ON;

	if (!gsGlobal)
		return;

	switch (mode) {
		case ATHENA_BLEND_ALPHA:
			equation = GS_ALPHA_BLEND_NORMAL;
			alpha_enable = GS_SETTING_ON;
			break;
		case ATHENA_BLEND_ADDITIVE:
			equation = GS_ALPHA_BLEND_ADD;
			alpha_enable = GS_SETTING_ON;
			break;
		case ATHENA_BLEND_MULTIPLY:
			equation = GS_ALPHA_BLEND_MULTIPLY;
			alpha_enable = GS_SETTING_ON;
			break;
		case ATHENA_BLEND_REPLACE:
			equation = GS_ALPHA_BLEND_REPLACE;
			alpha_enable = GS_SETTING_OFF;
			break;
		default:
			return;
	}

	active_blend_mode = mode;
	gsGlobal->PrimAlphaEnable = alpha_enable;
	set_register(GS_CACHE_ALPHA + gsGlobal->PrimContext, equation);
}

AthenaBlendMode athena_graphics_get_blend_mode(void)
{
	return active_blend_mode;
}

static bool is_power_of_two(int v)
{
	return v > 0 && (v & (v - 1)) == 0;
}

AthenaRenderTarget *athena_render_target_create(int width, int height, int psm)
{
	AthenaRenderTarget *rt;
	uint32_t vram_bytes;

	if (!is_power_of_two(width) || !is_power_of_two(height) ||
		width < 64 || width > 1024 || height < 32 || height > 1024)
		return NULL;

	if (psm == 0)
		psm = GS_PSM_CT32;
	if (psm != GS_PSM_CT32 && psm != GS_PSM_CT24 &&
		psm != GS_PSM_CT16 && psm != GS_PSM_CT16S)
		return NULL;

	graphics_service_init();
	if (!graphics_service_initialized || !gsGlobal)
		return NULL;

	vram_bytes = athena_vram_surface_size(width, height, psm);
	if (vram_bytes == UINT32_MAX)
		return NULL;

	rt = calloc(1, sizeof(*rt));
	if (!rt)
		return NULL;

	graphics_surface_init(&rt->surface);
	rt->surface.Width = (uint32_t)width;
	rt->surface.Height = (uint32_t)height;
	rt->surface.PSM = (uint8_t)psm;
	rt->surface.PageAligned = true;
	rt->surface.Filter = GS_FILTER_LINEAR;
	rt->surface.Delayed = false;
	rt->surface.Mem = NULL;
	rt->surface.Clut = NULL;

	if (graphics_surface_lock_and_bind(&rt->surface, false) == GRAPHICS_BIND_ERROR ||
		rt->surface.Vram == 0) {
		graphics_surface_release(&rt->surface);
		free(rt);
		return NULL;
	}

	rt->vram_bytes = vram_bytes;
	rt->session_id = graphics_vram_session;
	return rt;
}

void athena_render_target_destroy(AthenaRenderTarget *rt)
{
	if (!rt)
		return;

	if (active_render_target == rt)
		athena_graphics_set_render_target(NULL);

	if (rt->session_id == graphics_vram_session && gsGlobal && rt->surface.Vram != 0) {
		graphics_wait_idle();
		graphics_surface_unlock(&rt->surface);
		graphics_surface_release(&rt->surface);
	}

	free(rt);
}

GSSURFACE *athena_render_target_surface(AthenaRenderTarget *rt)
{
	if (!rt || rt->session_id != graphics_vram_session || rt->surface.Vram == 0)
		return NULL;
	return &rt->surface;
}

int athena_render_target_width(const AthenaRenderTarget *rt)
{
	return rt ? (int)rt->surface.Width : 0;
}

int athena_render_target_height(const AthenaRenderTarget *rt)
{
	return rt ? (int)rt->surface.Height : 0;
}

int athena_render_target_psm(const AthenaRenderTarget *rt)
{
	return rt ? (int)rt->surface.PSM : 0;
}

uint32_t athena_render_target_vram_bytes(const AthenaRenderTarget *rt)
{
	return rt ? rt->vram_bytes : 0;
}

void athena_render_target_set_filter(AthenaRenderTarget *rt, uint32_t filter)
{
	if (!rt)
		return;
	rt->surface.Filter = (filter == GS_FILTER_LINEAR) ? GS_FILTER_LINEAR : GS_FILTER_NEAREST;
}

bool athena_render_target_set_preserve_alpha(AthenaRenderTarget *rt, bool enable)
{
	if (!rt)
		return false;
	if (enable && rt->surface.PSM != GS_PSM_CT32)
		return false; /* only CT32 has a real alpha byte */
	rt->preserve_alpha = enable;
	if (active_render_target == rt)
		athena_graphics_set_render_target(rt); /* re-emit FRAME with the new mask */
	return true;
}

bool athena_render_target_get_preserve_alpha(const AthenaRenderTarget *rt)
{
	return rt && rt->preserve_alpha;
}

uint32_t athena_render_target_get_filter(const AthenaRenderTarget *rt)
{
	return rt ? rt->surface.Filter : GS_FILTER_NEAREST;
}

static bool ensure_bake_alpha_clut(void)
{
	if (bake_alpha_clut_session == graphics_vram_session && bake_alpha_clut.Vram != 0)
		return true;

	uint32_t *mem = memalign(128, 256 * sizeof(uint32_t));
	if (!mem)
		return false;

	for (unsigned i = 0; i < 256; i++) {
		unsigned slot = (i & ~0x18u) | ((i & 8u) << 1) | ((i & 16u) >> 1);
		uint32_t a = (uint32_t)((i * 128u + 127u) / 255u);
		mem[slot] = (a << 24) | (i << 16) | (i << 8) | i;
	}

	graphics_surface_init(&bake_alpha_clut);
	bake_alpha_clut.Width = 16;
	bake_alpha_clut.Height = 16;
	bake_alpha_clut.PSM = GS_PSM_CT32;
	bake_alpha_clut.Delayed = false;
	bake_alpha_clut.Mem = mem;

	int res = graphics_surface_lock_and_bind(&bake_alpha_clut, false);
	if (res == GRAPHICS_BIND_ERROR) {
		graphics_surface_release(&bake_alpha_clut);
		free(mem);
		bake_alpha_clut.Mem = NULL;
		bake_alpha_clut.Vram = 0;
		return false;
	}
	graphics_wait_idle();

	free(mem);
	bake_alpha_clut.Mem = NULL;
	bake_alpha_clut_session = graphics_vram_session;
	return true;
}

bool athena_render_target_bake_alpha(AthenaRenderTarget *rt)
{
	uint64_t saved_scissor, saved_test;
	int pages_x, pages_y;

	if (!rt || !gsGlobal || rt->session_id != graphics_vram_session ||
		rt->surface.Vram == 0 || rt->surface.PSM != GS_PSM_CT32)
		return false;

	if (!ensure_bake_alpha_clut())
		return false;

	saved_scissor = get_register(GS_CACHE_SCISSOR);
	saved_test = get_register(GS_CACHE_TEST);

	set_register(GS_CACHE_SCISSOR,
		GS_SETREG_SCISSOR_1(0, rt->surface.Width - 1, 0, rt->surface.Height - 1));
	set_register(GS_CACHE_TEST, GS_SETREG_TEST(0, 0, 0, 0, 0, 0, 1, DEPTH_ALWAYS));

	pages_x = (int)(rt->surface.Width / 64);
	pages_y = (int)(rt->surface.Height / 32);

	for (int py = 0; py < pages_y; py++) {
		for (int px = 0; px < pages_x; px++) {
			GSSURFACE page_src;
			memset(&page_src, 0, sizeof(page_src));
			page_src.Width = 128;
			page_src.Height = 64;
			page_src.TBW = 2;
			page_src.PSM = GS_PSM_T8;
			page_src.Vram = rt->surface.Vram +
				(uint32_t)(py * pages_x + px) * 8192u;
			gs_channel_shuffle_slow(&rt->surface,
				CHANNEL_SHUFFLE_RED, CHANNEL_SHUFFLE_ALPHA,
				(uint32_t)(px * 64), (uint32_t)(py * 32),
				&page_src, 128, 64, &bake_alpha_clut);
		}
	}

	set_register(GS_CACHE_SCISSOR, saved_scissor);
	set_register(GS_CACHE_TEST, saved_test);
	flush_gs_texcache();
	return true;
}

static bool build_desat_clut(GSSURFACE *clut, uint32_t weight_256)
{
	uint32_t *mem = memalign(128, 256 * sizeof(uint32_t));
	if (!mem)
		return false;

	for (unsigned i = 0; i < 256; i++) {
		unsigned slot = (i & ~0x18u) | ((i & 8u) << 1) | ((i & 16u) >> 1);
		uint32_t v = (uint32_t)((i * weight_256 + 128u) >> 8);
		if (v > 255u)
			v = 255u;
		mem[slot] = (0x80u << 24) | (v << 16) | (v << 8) | v;
	}

	graphics_surface_init(clut);
	clut->Width = 16;
	clut->Height = 16;
	clut->PSM = GS_PSM_CT32;
	clut->Delayed = false;
	clut->Mem = mem;

	int res = graphics_surface_lock_and_bind(clut, false);
	if (res == GRAPHICS_BIND_ERROR) {
		graphics_surface_release(clut);
		free(mem);
		clut->Mem = NULL;
		clut->Vram = 0;
		return false;
	}
	graphics_wait_idle();

	free(mem);
	clut->Mem = NULL;
	return true;
}

static void release_desat_resources(void)
{
	if (desat_clut_r.Vram != 0) {
		graphics_surface_unlock(&desat_clut_r);
		graphics_surface_release(&desat_clut_r);
		desat_clut_r.Vram = 0;
	}
	if (desat_clut_g.Vram != 0) {
		graphics_surface_unlock(&desat_clut_g);
		graphics_surface_release(&desat_clut_g);
		desat_clut_g.Vram = 0;
	}
	if (desat_clut_b.Vram != 0) {
		graphics_surface_unlock(&desat_clut_b);
		graphics_surface_release(&desat_clut_b);
		desat_clut_b.Vram = 0;
	}
	if (desat_src.Vram != 0) {
		graphics_surface_unlock(&desat_src);
		graphics_surface_release(&desat_src);
		desat_src.Vram = 0;
	}
	if (desat_scratch.Vram != 0) {
		graphics_surface_unlock(&desat_scratch);
		graphics_surface_release(&desat_scratch);
		desat_scratch.Vram = 0;
	}
	desat_resources_session = 0;
}

static bool ensure_desat_resources(void)
{
	if (desat_resources_session == graphics_vram_session &&
		desat_clut_r.Vram != 0 && desat_clut_g.Vram != 0 &&
		desat_clut_b.Vram != 0 && desat_src.Vram != 0 &&
		desat_scratch.Vram != 0)
		return true;

	/* Rec.601 luminance weights: 77/256 (~0.301), 150/256 (~0.586), 29/256 (~0.113), sum = 256 */
	if (!build_desat_clut(&desat_clut_r, 77u) ||
		!build_desat_clut(&desat_clut_g, 150u) ||
		!build_desat_clut(&desat_clut_b, 29u)) {
		release_desat_resources();
		return false;
	}

	graphics_surface_init(&desat_src);
	desat_src.Width = 64;
	desat_src.Height = 32;
	desat_src.TBW = 1;
	desat_src.PSM = GS_PSM_CT32;
	desat_src.PageAligned = true;
	desat_src.Filter = GS_FILTER_NEAREST;
	desat_src.Delayed = false;
	desat_src.Mem = NULL;
	desat_src.Clut = NULL;

	if (graphics_surface_lock_and_bind(&desat_src, false) == GRAPHICS_BIND_ERROR ||
		desat_src.Vram == 0) {
		release_desat_resources();
		return false;
	}

	graphics_surface_init(&desat_scratch);
	desat_scratch.Width = 64;
	desat_scratch.Height = 32;
	desat_scratch.TBW = 1;
	desat_scratch.PSM = GS_PSM_CT32;
	desat_scratch.PageAligned = true;
	desat_scratch.Filter = GS_FILTER_NEAREST;
	desat_scratch.Delayed = false;
	desat_scratch.Mem = NULL;
	desat_scratch.Clut = NULL;

	if (graphics_surface_lock_and_bind(&desat_scratch, false) == GRAPHICS_BIND_ERROR ||
		desat_scratch.Vram == 0) {
		release_desat_resources();
		return false;
	}

	desat_resources_session = graphics_vram_session;
	return true;
}

static bool desaturate_surface(GSSURFACE *surface, float amount)
{
	uint64_t saved_scissor, saved_test;
	uint32_t fix;
	int pages_x, pages_y;
	const uint32_t rgb_mask = CHANNEL_SHUFFLE_RED | CHANNEL_SHUFFLE_GREEN | CHANNEL_SHUFFLE_BLUE;

	if (!surface || !gsGlobal)
		return false;
	if (surface->PSM != GS_PSM_CT32 && surface->PSM != GS_PSM_CT24)
		return false;
	if (isnan(amount))
		return false;
	if (amount <= 0.0f)
		return true;
	if (amount > 1.0f)
		amount = 1.0f;

	fix = (uint32_t)(amount * 128.0f + 0.5f);
	if (fix == 0)
		return true;
	if (fix > 0x80u)
		fix = 0x80u;

	if (!ensure_desat_resources())
		return false;

	saved_scissor = get_register(GS_CACHE_SCISSOR);
	saved_test = get_register(GS_CACHE_TEST);

	set_register(GS_CACHE_SCISSOR,
		GS_SETREG_SCISSOR_1(0, surface->Width - 1, 0, surface->Height - 1));
	set_register(GS_CACHE_TEST, GS_SETREG_TEST(0, 0, 0, 0, 0, 0, 1, DEPTH_ALWAYS));

	pages_x = (int)((surface->Width + 63u) / 64u);
	pages_y = (int)((surface->Height + 31u) / 32u);

	desat_src.PSM = surface->PSM;

	for (int py = 0; py < pages_y; py++) {
		for (int px = 0; px < pages_x; px++) {
			GSSURFACE page_src;
			gs_copy_block(surface, px * 64, py * 32, &desat_src, 0, 0);

			memset(&page_src, 0, sizeof(page_src));
			page_src.Width = 128;
			page_src.Height = 64;
			page_src.TBW = 2;
			page_src.PSM = GS_PSM_T8;
			page_src.Vram = desat_src.Vram;

			gs_channel_shuffle_blend(&desat_scratch,
				CHANNEL_SHUFFLE_RED, rgb_mask, 0, 0,
				&page_src, 128, 64, &desat_clut_r, false);
			gs_channel_shuffle_blend(&desat_scratch,
				CHANNEL_SHUFFLE_GREEN, rgb_mask, 0, 0,
				&page_src, 128, 64, &desat_clut_g, true);
			gs_channel_shuffle_blend(&desat_scratch,
				CHANNEL_SHUFFLE_BLUE, rgb_mask, 0, 0,
				&page_src, 128, 64, &desat_clut_b, true);

			gs_desat_blit_page(surface,
				(uint32_t)(px * 64), (uint32_t)(py * 32),
				&desat_scratch, fix);
		}
	}

	set_register(GS_CACHE_SCISSOR, saved_scissor);
	set_register(GS_CACHE_TEST, saved_test);
	flush_gs_texcache();
	return true;
}

bool athena_render_target_desaturate(AthenaRenderTarget *rt, float amount)
{
	if (!rt || rt->session_id != graphics_vram_session || rt->surface.Vram == 0)
		return false;
	return desaturate_surface(&rt->surface, amount);
}

bool athena_graphics_desaturate_screen(float amount)
{
	GSSURFACE fb;

	if (!gsGlobal)
		return false;
	if (active_render_target)
		return athena_render_target_desaturate(active_render_target, amount);

	memset(&fb, 0, sizeof(fb));
	fb.Width = (uint32_t)gsGlobal->Width;
	fb.Height = (uint32_t)gsGlobal->Height;
	fb.TBW = (uint32_t)(gsGlobal->Width / 64);
	fb.PSM = (uint8_t)gsGlobal->PSM;
	fb.Vram = gsGlobal->ScreenBuffer[gsGlobal->DoubleBuffering ? (gsGlobal->ActiveBuffer & 1) : 0];

	return desaturate_surface(&fb, amount);
}

void athena_graphics_set_render_target(AthenaRenderTarget *rt)
{
	if (!gsGlobal)
		return;

	if (rt) {
		if (rt->session_id != graphics_vram_session || rt->surface.Vram == 0)
			return;
		active_render_target = rt;
		set_register(GS_CACHE_FRAME + gsGlobal->PrimContext,
			GS_SETREG_FRAME_1(rt->surface.Vram / 8192, rt->surface.TBW, rt->surface.PSM,
				rt->preserve_alpha ? RT_ALPHA_MASK : 0));
		set_register(GS_CACHE_SCISSOR + gsGlobal->PrimContext,
			GS_SETREG_SCISSOR_1(0, rt->surface.Width - 1, 0, rt->surface.Height - 1));
		set_register(GS_CACHE_XYOFFSET + gsGlobal->PrimContext,
			GS_SETREG_XYOFFSET_1(gsGlobal->OffsetX, gsGlobal->OffsetY));
		if (!gsGlobal->PrimContext)
			cur_screen_buffer[DRAW_BUFFER] = &rt->surface;
		return;
	}

	bool was_offscreen = (active_render_target != NULL);
	active_render_target = NULL;
	if (was_offscreen)
		flush_gs_texcache();

	draw_buffer.Vram = gsGlobal->ScreenBuffer[gsGlobal->ActiveBuffer & 1];
	set_register(GS_CACHE_FRAME + gsGlobal->PrimContext,
		GS_SETREG_FRAME_1(draw_buffer.Vram / 8192, gsGlobal->Width / 64, gsGlobal->PSM, draw_buffer.Mask));
	set_register(GS_CACHE_SCISSOR + gsGlobal->PrimContext,
		GS_SETREG_SCISSOR_1(0, gsGlobal->Width - 1, 0, gsGlobal->Height - 1));
	set_register(GS_CACHE_XYOFFSET + gsGlobal->PrimContext,
		GS_SETREG_XYOFFSET_1(gsGlobal->OffsetX, gsGlobal->OffsetY));
	if (!gsGlobal->PrimContext)
		cur_screen_buffer[DRAW_BUFFER] = &draw_buffer;
}

AthenaRenderTarget *athena_graphics_get_render_target(void)
{
	return active_render_target;
}

void athena_graphics_get_target_size(int *width, int *height)
{
	if (active_render_target) {
		if (width) *width = (int)active_render_target->surface.Width;
		if (height) *height = (int)active_render_target->surface.Height;
		return;
	}
	if (width) *width = gsGlobal ? gsGlobal->Width : 640;
	if (height) *height = gsGlobal ? gsGlobal->Height : 448;
}

void athena_graphics_clear_target(Color color)
{
	int width, height;

	if (!gsGlobal)
		return;
	athena_graphics_get_target_size(&width, &height);
	/* clear() must write alpha even when the target protects it while drawing. */
	uint64_t saved_frame = get_register(GS_CACHE_FRAME + gsGlobal->PrimContext);
	bool unmask = active_render_target && active_render_target->preserve_alpha;
	if (unmask)
		set_register(GS_CACHE_FRAME + gsGlobal->PrimContext,
			GS_SETREG_FRAME_1(active_render_target->surface.Vram / 8192,
				active_render_target->surface.TBW, active_render_target->surface.PSM, 0));
	owl_page_clear_dims(gsGlobal, width, height, color,
		get_register(GS_CACHE_TEST + gsGlobal->PrimContext),
		get_register(GS_CACHE_XYOFFSET + gsGlobal->PrimContext));
	if (unmask)
		set_register(GS_CACHE_FRAME + gsGlobal->PrimContext, saved_frame);
}

float FPSCounter(int interval)
{
	frame_interval = interval;
	return fps;
}

int getFreeVRAM(int mode) {
	switch (mode) {
		case VRAM_SIZE:
			return 4*1024*1024;
		case VRAM_USED_TOTAL:
			return texture_manager_used_memory();
		case VRAM_USED_STATIC:
			return texture_manager_get_locked_memory();
		case VRAM_USED_DYNAMIC:
			return texture_manager_get_unlocked_memory();
		case VRAM_UPLOADED:
			return texture_manager_uploaded_memory();
	}

	return 0;
}

int GetInterlacedFrameMode()
{
    if ((gsGlobal->Interlace == GS_INTERLACED) && (gsGlobal->Field == GS_FRAME))
        return 1;

    return 0;
}
GSCONTEXT *getGSGLOBAL(){ return gsGlobal; }

static void switchFlipScreenFunction();

/* PRIVATE METHODS */
static int vsync_handler(int cause)
{
   (void)cause;
   int framebuffer = pending_framebuffer;
   if (framebuffer >= 0 && GS_CSR_FINISH) {
      GS_SET_DISPFB2(framebuffer, gsGlobal->Width / 64, gsGlobal->PSM, 0, 0);
      pending_framebuffer = -1;
   }
   vblank_count++;
   iSignalSema(vsync_sema_id);

   ExitHandler();
   return 0;
}

uint32_t graphicVblankCount(void) {
	return vblank_count;
}

void graphics_wait_vblank_pending(void)
{
	while (pending_framebuffer >= 0)
		WaitSema(vsync_sema_id);
}

void graphics_wait_present(void)
{
	if (!async_submitted)
		return;
	graphics_wait_vblank_pending();
	async_submitted = false;
	graphics_finish_wait();
	graphics_frame_finished();
}

void graphics_set_async_flip(bool enabled)
{
	graphics_wait_present();
	async_flip = enabled;
	switchFlipScreenFunction();
}

void setVSync(bool vsync_flag){
	graphics_wait_present();
	vsync = vsync_flag;
	switchFlipScreenFunction();
}

bool getVSync(void) {
	return vsync;
}


void toggleFrameCounter(bool enable){ 
	perf = enable;
	if (enable) {
		frames = 0;
		curtime = clock();
		fps = 0.0f;
	}
	switchFlipScreenFunction();
}

void setactive(GSCONTEXT *gsGlobal)
{
	owl_packet *packet = owl_query_packet(DMA_CHANNEL_VIF1, 7);

	owl_add_cnt_tag(packet, 6, 0);

	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(5, 0, VIF_DIRECT, 0));

	owl_add_tag(packet, GIF_AD, VU_GS_GIFTAG(4, 1, NULL, 0, 0, 0, 1));

	active_render_target = NULL;
	active_blend_mode = ATHENA_BLEND_ALPHA;
	gsGlobal->PrimAlphaEnable = GS_SETTING_ON;

	draw_buffer.Vram = gsGlobal->ScreenBuffer[gsGlobal->ActiveBuffer & 1];
	display_buffer.Vram = gsGlobal->ScreenBuffer[gsGlobal->ActiveBuffer];
	cur_screen_buffer[DRAW_BUFFER] = &draw_buffer;

	gs_reg_cache[GS_CACHE_SCISSOR] = GS_SETREG_SCISSOR_1( 0, gsGlobal->Width - 1, 0, gsGlobal->Height - 1 );
	gs_reg_cache[GS_CACHE_FRAME] = GS_SETREG_FRAME_1( draw_buffer.Vram / 8192, gsGlobal->Width / 64, gsGlobal->PSM, draw_buffer.Mask );
	gs_reg_cache[GS_CACHE_XYOFFSET] = GS_SETREG_XYOFFSET_1( gsGlobal->OffsetX, gsGlobal->OffsetY );
	gs_reg_cache[GS_CACHE_ALPHA] = GS_ALPHA_BLEND_NORMAL;

	// Context 1
	owl_add_tag(packet, GS_SCISSOR_1, gs_reg_cache[GS_CACHE_SCISSOR]);
	owl_add_tag(packet, GS_FRAME_1, gs_reg_cache[GS_CACHE_FRAME]);
	owl_add_tag(packet, GS_XYOFFSET_1, gs_reg_cache[GS_CACHE_XYOFFSET]);
	owl_add_tag(packet, GS_ALPHA_1, gs_reg_cache[GS_CACHE_ALPHA]);
}

/* Copy of sync_screen_flip, but without the 'flip' */
static void sync_screen(GSCONTEXT *gsGlobal)
{
   if (!gsGlobal->FirstFrame)
      graphicWaitVblankStart();
}

/* Copy of sync_screen_flip, but without the 'sync' */
static void flip_screen(GSCONTEXT *gsGlobal)
{
   if (!gsGlobal->FirstFrame)
   {
      if (gsGlobal->DoubleBuffering == GS_SETTING_ON)
      {
         GS_SET_DISPFB2( gsGlobal->ScreenBuffer[
               gsGlobal->ActiveBuffer & 1] / 8192,
               gsGlobal->Width / 64, gsGlobal->PSM, 0, 0 );

         gsGlobal->ActiveBuffer ^= 1;
      }

   }

   setactive(gsGlobal);
}

static inline void processFrameCounter()
{
	if (frame_interval > 0 && frames >= frame_interval) {
		clock_t prevtime = curtime;
		curtime = clock();

		fps = ((float)(frame_interval)) / (((float)(curtime - prevtime)) / ((float)CLOCKS_PER_SEC));

		frames = 0;
	}
	frames++;
}

static void flipScreenSingleBuffering()
{
	owl_flush_packet();
	//gsKit_set_finish(gsGlobal);
	sync_screen(gsGlobal);
	//gsKit_queue_exec(gsGlobal);

	dmaKit_wait(DMA_CHANNEL_VIF1, 0);

	dmaKit_wait(DMA_CHANNEL_GIF, 0);

	gsGlobal->FirstFrame = GS_SETTING_OFF;
	texture_manager_nextFrame(gsGlobal);
	if (active_render_target)
		athena_graphics_set_render_target(NULL);
	if (active_blend_mode != ATHENA_BLEND_ALPHA)
		athena_graphics_set_blend_mode(ATHENA_BLEND_ALPHA);
}

static void flipScreenSingleBufferingPerf()
{
	owl_flush_packet();

	//gsKit_set_finish(gsGlobal);
	sync_screen(gsGlobal);

	//gsKit_queue_exec(gsGlobal);

	dmaKit_wait(DMA_CHANNEL_VIF1, 0);

	dmaKit_wait(DMA_CHANNEL_GIF, 0);

	gsGlobal->FirstFrame = GS_SETTING_OFF;
	texture_manager_nextFrame(gsGlobal);
	if (active_render_target)
		athena_graphics_set_render_target(NULL);
	if (active_blend_mode != ATHENA_BLEND_ALPHA)
		athena_graphics_set_blend_mode(ATHENA_BLEND_ALPHA);

	processFrameCounter();
}

static void flipScreenDoubleBuffering()
{	
	dmaKit_wait(DMA_CHANNEL_GIF, 0);
	dmaKit_wait(DMA_CHANNEL_VIF1, 0);
	
	set_finish();

	owl_flush_packet();

	sync_screen(gsGlobal);

    graphics_finish_wait();
	graphics_frame_finished();

	gsGlobal->FirstFrame = GS_SETTING_OFF;

	flip_screen(gsGlobal);
	//gsKit_queue_exec(gsGlobal);
	
	texture_manager_nextFrame(gsGlobal);
}

static void flipScreenDoubleBufferingPerf()
{	
	sync_screen(gsGlobal);

	dmaKit_wait(DMA_CHANNEL_GIF, 0);
	dmaKit_wait(DMA_CHANNEL_VIF1, 0);
	
	set_finish();

	owl_flush_packet();

    graphics_finish_wait();
	graphics_frame_finished();

	gsGlobal->FirstFrame = GS_SETTING_OFF;

	flip_screen(gsGlobal);
	//gsKit_queue_exec(gsGlobal);
	
	texture_manager_nextFrame(gsGlobal);

	processFrameCounter();
}

//////////////////////////////////////////////////////////////////////////////////////////////

static void flipScreenSingleBufferingNoVSync()
{
	//gsKit_queue_exec(gsGlobal);

	owl_flush_packet();

	dmaKit_wait(DMA_CHANNEL_VIF1, 0);

	dmaKit_wait(DMA_CHANNEL_GIF, 0);

	gsGlobal->FirstFrame = GS_SETTING_OFF;
	texture_manager_nextFrame(gsGlobal);
	if (active_render_target)
		athena_graphics_set_render_target(NULL);
	if (active_blend_mode != ATHENA_BLEND_ALPHA)
		athena_graphics_set_blend_mode(ATHENA_BLEND_ALPHA);
}

static void flipScreenSingleBufferingPerfNoVSync()
{
	//gsKit_queue_exec(gsGlobal);
	owl_flush_packet();

	dmaKit_wait(DMA_CHANNEL_VIF1, 0);

	dmaKit_wait(DMA_CHANNEL_GIF, 0);

	gsGlobal->FirstFrame = GS_SETTING_OFF;
	texture_manager_nextFrame(gsGlobal);
	if (active_render_target)
		athena_graphics_set_render_target(NULL);
	if (active_blend_mode != ATHENA_BLEND_ALPHA)
		athena_graphics_set_blend_mode(ATHENA_BLEND_ALPHA);

	processFrameCounter();
}

static void flipScreenDoubleBufferingNoVSync()
{	
	dmaKit_wait(DMA_CHANNEL_VIF1, 0);
	dmaKit_wait(DMA_CHANNEL_GIF, 0);

	set_finish();
	owl_flush_packet();

    graphics_finish_wait();
	graphics_frame_finished();

	gsGlobal->FirstFrame = GS_SETTING_OFF;
	flip_screen(gsGlobal);
	//gsKit_queue_exec(gsGlobal);	

	texture_manager_nextFrame(gsGlobal);
}

static void flipScreenDoubleBufferingPerfNoVSync()
{	
	dmaKit_wait(DMA_CHANNEL_GIF, 0);
	dmaKit_wait(DMA_CHANNEL_VIF1, 0);
	
	set_finish();

	owl_flush_packet();

    graphics_finish_wait();
	graphics_frame_finished();

	gsGlobal->FirstFrame = GS_SETTING_OFF;

	flip_screen(gsGlobal);
	//gsKit_queue_exec(gsGlobal);
	
	texture_manager_nextFrame(gsGlobal);

	processFrameCounter();
}

//////////////////////////////////////////////////////////////////////////////////////////////

static void flip_screen_async(void)
{
	graphics_wait_present();

	/* Order all GIF paths before FINISH. The vblank ISR leaves the frame
	 * queued if rasterization is still in progress. */
	owl_packet *packet = owl_query_packet(CHANNEL_VIF1, 1);
	owl_add_cnt_tag(packet, 0, owl_vif_code_double(
		VIF_CODE(0, 0, VIF_FLUSHA, 0), VIF_CODE(0, 0, VIF_NOP, 0)));
	set_finish();
	owl_flush_packet();

	int framebuffer = gsGlobal->ScreenBuffer[gsGlobal->ActiveBuffer & 1] / 8192;
	gsGlobal->ActiveBuffer ^= 1;
	gsGlobal->FirstFrame = GS_SETTING_OFF;
	setactive(gsGlobal);
	async_submitted = true;
	pending_framebuffer = framebuffer;

	texture_manager_nextFrame(gsGlobal);
	if (perf)
		processFrameCounter();
}

static void switchFlipScreenFunction()
{
	if (!gsGlobal)
		return;
	if (async_flip && vsync && gsGlobal->DoubleBuffering && vsync_handler_id >= 0) {
		flipScreen = flip_screen_async;
		return;
	}
	{
		if (vsync) {
			if (gsGlobal->DoubleBuffering == GS_SETTING_OFF) {
				if(perf) {
					flipScreen = flipScreenSingleBufferingPerf;
				} else {
					flipScreen = flipScreenSingleBuffering;
				}
			} else {
				if(perf) {
					flipScreen = flipScreenDoubleBufferingPerf;
				} else {
					flipScreen = flipScreenDoubleBuffering;
				}
			}

		} else {
			if (gsGlobal->DoubleBuffering == GS_SETTING_OFF) {
				if(perf) {
					flipScreen = flipScreenSingleBufferingPerfNoVSync;
				} else {
					flipScreen = flipScreenSingleBufferingNoVSync;
				}
			} else {
				if(perf) {
					flipScreen = flipScreenDoubleBufferingPerfNoVSync;
				} else {
					flipScreen = flipScreenDoubleBufferingNoVSync;
				}
			}

		}
	}
}

short int check_rom(void)
{
	return GS_MODE_NTSC;
}

static void set_buffer_attributes(GSCONTEXT *gsGlobal)
{
	int gs_DX, gs_DY, gs_DW, gs_DH;

	gsGlobal->StartXOffset = 0;
	gsGlobal->StartYOffset = 0;

	switch (gsGlobal->Mode) {
		case GS_MODE_NTSC:
			gsGlobal->StartX = 492;
			gsGlobal->StartY = 34;
			gsGlobal->DW = 2880;
			gsGlobal->DH = 480;
			break;
		case GS_MODE_PAL:
			gsGlobal->StartX = 520;
			gsGlobal->StartY = 40;
			gsGlobal->DW = 2880;
			gsGlobal->DH = 576;
			break;
		case GS_MODE_VGA_640_60:
			gsGlobal->StartX = 280;
			gsGlobal->StartY = 18;
			gsGlobal->DW = 1280;
			gsGlobal->DH = 480;
			break;
		case GS_MODE_VGA_640_72:
			gsGlobal->StartX = 330;
			gsGlobal->StartY = 18;
			gsGlobal->DW = 1280;
			gsGlobal->DH = 480;
			break;
		case GS_MODE_VGA_640_75:
			gsGlobal->StartX = 360;
			gsGlobal->StartY = 18;
			gsGlobal->DW = 1280;
			gsGlobal->DH = 480;
			break;
		case GS_MODE_VGA_640_85:
			gsGlobal->StartX = 260;
			gsGlobal->StartY = 18;
			gsGlobal->DW = 1280;
			gsGlobal->DH = 480;
			break;
		case GS_MODE_VGA_800_56:
			gsGlobal->StartX = 450;
			gsGlobal->StartY = 25;
			gsGlobal->DW = 1600;
			gsGlobal->DH = 600;
			break;
		case GS_MODE_VGA_800_60:
		case GS_MODE_VGA_800_72:
			gsGlobal->StartX = 465;
			gsGlobal->StartY = 25;
			gsGlobal->DW = 1600;
			gsGlobal->DH = 600;
			break;
		case GS_MODE_VGA_800_75:
			gsGlobal->StartX = 510;
			gsGlobal->StartY = 25;
			gsGlobal->DW = 1600;
			gsGlobal->DH = 600;
			break;
		case GS_MODE_VGA_800_85:
			gsGlobal->StartX = 500;
			gsGlobal->StartY = 25;
			gsGlobal->DW = 1600;
			gsGlobal->DH = 600;
			break;
		case GS_MODE_VGA_1024_60:
			gsGlobal->StartX = 580;
			gsGlobal->StartY = 30;
			gsGlobal->DW = 2048; // does this really need doubling? can't test
			gsGlobal->DH = 768;
			break;
		case GS_MODE_VGA_1024_70:
			gsGlobal->StartX = 266;
			gsGlobal->StartY = 30;
			gsGlobal->DW = 1024;
			gsGlobal->DH = 768;
			break;
		case GS_MODE_VGA_1024_75:
			gsGlobal->StartX = 260;
			gsGlobal->StartY = 30;
			gsGlobal->DW = 1024;
			gsGlobal->DH = 768;
			break;
		case GS_MODE_VGA_1024_85:
			gsGlobal->StartX = 290;
			gsGlobal->StartY = 30;
			gsGlobal->DW = 1024;
			gsGlobal->DH = 768;
			break;
		case GS_MODE_VGA_1280_60:
		case GS_MODE_VGA_1280_75:
			gsGlobal->StartX = 350;
			gsGlobal->StartY = 40;
			gsGlobal->DW = 1280;
			gsGlobal->DH = 1024;
			break;
		case GS_MODE_DTV_480P:
			gsGlobal->StartX = 232;
			gsGlobal->StartY = 35;
			gsGlobal->DW = 1440;
			gsGlobal->DH = 480; // though rare there are tv's that can handle an interlaced 480p source
			break;
		case GS_MODE_DTV_576P:
			gsGlobal->StartX = 255;
			gsGlobal->StartY = 44;
			gsGlobal->DW = 1440;
			gsGlobal->DH = 576;
			break;
		case GS_MODE_DTV_720P:
			gsGlobal->StartX = 306;
			gsGlobal->StartY = 24;
			gsGlobal->DW = 1280;
			gsGlobal->DH = 720;
			break;
		case GS_MODE_DTV_1080I:
			gsGlobal->StartX = 236;
			gsGlobal->StartY = 38;
			gsGlobal->DW = 1920;
			gsGlobal->DH = 1080;
			break;
	}

	if((gsGlobal->Mode == GS_MODE_NTSC || gsGlobal->Mode == GS_MODE_PAL) && (gsGlobal->Interlace == GS_NONINTERLACED)) {
		// NTSC 240p instead of 480i
		// PAL  288p instead of 576i
		gsGlobal->StartY /= 2;
		gsGlobal->DH /= 2;
	}

	gsGlobal->MagH = (gsGlobal->DW / gsGlobal->Width) - 1; // gsGlobal->DW should be a multiple of the screen width
	gsGlobal->MagV = (gsGlobal->DH / gsGlobal->Height) - 1; // gsGlobal->DH should be a multiple of the screen height

	// For other video modes, other than NTSC and PAL: if this model supports the GetGsDxDy syscall, get the board-specific offsets.
	if(gsGlobal->Mode != GS_MODE_NTSC && gsGlobal->Mode != GS_MODE_PAL)
	{
		(void)gs_DX;
		(void)gs_DY;
		(void)gs_DW;
		(void)gs_DH;
	}

	// Keep the framebuffer in the center of the screen
	gsGlobal->StartX += (gsGlobal->DW - ((gsGlobal->MagH + 1) * gsGlobal->Width )) / 2;
	gsGlobal->StartY += (gsGlobal->DH - ((gsGlobal->MagV + 1) * gsGlobal->Height)) / 2;

	if (gsGlobal->Interlace == GS_INTERLACED) {
		// Do not change odd/even start position in interlaced mode
		gsGlobal->StartY &= ~1;
	}

	// Calculate the actual display width and height
	gsGlobal->DW = (gsGlobal->MagH + 1) * gsGlobal->Width;
	gsGlobal->DH = (gsGlobal->MagV + 1) * gsGlobal->Height;

	if ((gsGlobal->Interlace == GS_INTERLACED) && (gsGlobal->Field == GS_FRAME)) {
		gsGlobal->MagV--;
	}
}

void init_screen(GSCONTEXT *gsGlobal)
{
	int size = 19;

    set_buffer_attributes(gsGlobal);

    GS_RESET();

    __asm__("sync.p; nop;");

    *GS_CSR = 0x00000000; // Clean CSR registers

    GsPutIMR(0x00007F00); // Masks all interrupts

	SetGsCrt(gsGlobal->Interlace, gsGlobal->Mode, gsGlobal->Field);

	// Fix 1080i frame mode
	if ((gsGlobal->Mode == GS_MODE_DTV_1080I) && (gsGlobal->Field == GS_FRAME))
		GS_SET_SMODE2(1, 1, 0);

	gsGlobal->FirstFrame = GS_SETTING_ON;

	DIntr(); // disable interrupts

	GS_SET_PMODE(	0,		// Read Circuit 1
			1,		// Read Circuit 2
			0,		// Use ALP Register for Alpha Blending
			1,		// Alpha Value of Read Circuit 2 for Output Selection
			0,		// Blend Alpha with output of Read Circuit 2
			0x80);		// Alpha Value = 1.0

	GS_SET_DISPFB1(	0,			// Frame Buffer Base Pointer (Address/2048)
			gsGlobal->Width / 64,	// Buffer Width (Address/64)
			gsGlobal->PSM,		// Pixel Storage Format
			0,			// Upper Left X in Buffer
			0);

	GS_SET_DISPFB2(	0,			// Frame Buffer Base Pointer (Address/2048)
			gsGlobal->Width / 64,	// Buffer Width (Address/64)
			gsGlobal->PSM,		// Pixel Storage Format
			0,			// Upper Left X in Buffer
			0);			// Upper Left Y in Buffer

	GS_SET_DISPLAY1(
			gsGlobal->StartX + gsGlobal->StartXOffset,	// X position in the display area (in VCK unit
			gsGlobal->StartY + gsGlobal->StartYOffset,	// Y position in the display area (in Raster u
			gsGlobal->MagH,			// Horizontal Magnification
			gsGlobal->MagV,			// Vertical Magnification
			gsGlobal->DW - 1,	// Display area width
			gsGlobal->DH - 1);		// Display area height

	GS_SET_DISPLAY2(
			gsGlobal->StartX + gsGlobal->StartXOffset,	// X position in the display area (in VCK units)
			gsGlobal->StartY + gsGlobal->StartYOffset,	// Y position in the display area (in Raster units)
			gsGlobal->MagH,			// Horizontal Magnification
			gsGlobal->MagV,			// Vertical Magnification
			gsGlobal->DW - 1,	// Display area width
			gsGlobal->DH - 1);		// Display area height

	GS_SET_BGCOLOR(0, 0, 0);

    EIntr(); //enable interrupts

	owl_packet *packet = owl_query_packet(CHANNEL_GIF, size+2);

	owl_add_cnt_tag(packet, size+1, 0);

	owl_add_tag(packet, GIF_AD, GIFTAG( size, 1, 0, 0, 0, 1 ));

	owl_add_tag(packet, GS_PRMODECONT, 1);

	gs_reg_cache[GS_CACHE_FRAME] = GS_SETREG_FRAME_1( gsGlobal->ScreenBuffer[0] / 8192, gsGlobal->Width / 64, gsGlobal->PSM, 0 );
	owl_add_tag(packet, GS_FRAME, gs_reg_cache[GS_CACHE_FRAME]);

	gs_reg_cache[GS_CACHE_XYOFFSET] = GS_SETREG_XYOFFSET_1( gsGlobal->OffsetX, gsGlobal->OffsetY);
	owl_add_tag(packet, GS_XYOFFSET_1, gs_reg_cache[GS_CACHE_XYOFFSET]);

	gs_reg_cache[GS_CACHE_SCISSOR] = GS_SETREG_SCISSOR_1( 0, gsGlobal->Width - 1, 0, gsGlobal->Height - 1 );
	owl_add_tag(packet, GS_SCISSOR_1, gs_reg_cache[GS_CACHE_SCISSOR]);

	gs_reg_cache[GS_CACHE_TEST] = GS_SETREG_TEST(0, 1, 0x80, 0, 0, 0, 1, DEPTH_ALWAYS);
	owl_add_tag(packet, GS_TEST_1, gs_reg_cache[GS_CACHE_TEST]);

	gs_reg_cache[GS_CACHE_CLAMP] = GS_SETREG_CLAMP(GS_CMODE_REPEAT, GS_CMODE_REPEAT, 0, 0, 0, 0);
	owl_add_tag(packet, GS_CLAMP_1, gs_reg_cache[GS_CACHE_CLAMP]);

	if(gsGlobal->ZBuffering == GS_SETTING_ON)
	{
	    if((gsGlobal->PSM == GS_PSM_CT16) && (gsGlobal->PSMZ != GS_ZBUF_16))
            gsGlobal->PSMZ = GS_ZBUF_16; // seems only non-S 16-bit z depth works with this mode
        if((gsGlobal->PSM != GS_PSM_CT16) && (gsGlobal->PSMZ == GS_ZBUF_16))
            gsGlobal->PSMZ = GS_ZBUF_16S; // other depths don't seem to work with 16-bit non-S z depth

		gs_reg_cache[GS_CACHE_ZBUF] = GS_SETREG_ZBUF_1( gsGlobal->ZBuffer / 8192, gsGlobal->PSMZ, 0 );
	} else {
		gs_reg_cache[GS_CACHE_ZBUF] = GS_SETREG_ZBUF_1( 0, gsGlobal->PSM, 1 );
	}
	owl_add_tag(packet, GS_ZBUF_1, gs_reg_cache[GS_CACHE_ZBUF]);

	gs_reg_cache[GS_CACHE_COLCLAMP] = GS_SETREG_COLCLAMP( 255 );
	owl_add_tag(packet, GS_COLCLAMP, gs_reg_cache[GS_CACHE_COLCLAMP]);

	gs_reg_cache[GS_CACHE_FRAME_2] = GS_SETREG_FRAME_1( gsGlobal->ScreenBuffer[1] / 8192, gsGlobal->Width / 64, gsGlobal->PSM, 0 );
	owl_add_tag(packet, GS_FRAME_2, gs_reg_cache[GS_CACHE_FRAME_2]);

	gs_reg_cache[GS_CACHE_XYOFFSET_2] = gs_reg_cache[GS_CACHE_XYOFFSET];
	owl_add_tag(packet, GS_XYOFFSET_2, gs_reg_cache[GS_CACHE_XYOFFSET_2]);

	gs_reg_cache[GS_CACHE_SCISSOR_2] = gs_reg_cache[GS_CACHE_SCISSOR];
	owl_add_tag(packet, GS_SCISSOR_2, gs_reg_cache[GS_CACHE_SCISSOR_2]);

	gs_reg_cache[GS_CACHE_TEST_2] = gs_reg_cache[GS_CACHE_TEST];
	owl_add_tag(packet, GS_TEST_2, gs_reg_cache[GS_CACHE_TEST_2]);

	gs_reg_cache[GS_CACHE_CLAMP_2] = gs_reg_cache[GS_CACHE_CLAMP];
	owl_add_tag(packet, GS_CLAMP_2, gs_reg_cache[GS_CACHE_CLAMP_2]);

	gs_reg_cache[GS_CACHE_ZBUF_2] = gs_reg_cache[GS_CACHE_ZBUF];
	owl_add_tag(packet, GS_ZBUF_2, gs_reg_cache[GS_CACHE_ZBUF_2]);

	gs_reg_cache[GS_CACHE_ALPHA] = GS_ALPHA_BLEND_NORMAL;
	owl_add_tag(packet, GS_ALPHA_1, gs_reg_cache[GS_CACHE_ALPHA]);

	gs_reg_cache[GS_CACHE_ALPHA_2] = gs_reg_cache[GS_CACHE_ALPHA];
	owl_add_tag(packet, GS_ALPHA_2, gs_reg_cache[GS_CACHE_ALPHA_2]);

	owl_add_tag(packet, GS_DIMX, 
		GS_SETREG_DIMX(gsGlobal->DitherMatrix[0],gsGlobal->DitherMatrix[1],
                gsGlobal->DitherMatrix[2],gsGlobal->DitherMatrix[3],gsGlobal->DitherMatrix[4],
                gsGlobal->DitherMatrix[5],gsGlobal->DitherMatrix[6],gsGlobal->DitherMatrix[7],
                gsGlobal->DitherMatrix[8],gsGlobal->DitherMatrix[9],gsGlobal->DitherMatrix[10],
                gsGlobal->DitherMatrix[11],gsGlobal->DitherMatrix[12],gsGlobal->DitherMatrix[13],
                gsGlobal->DitherMatrix[14],gsGlobal->DitherMatrix[15]));

	owl_add_tag(packet, GS_TEXA, GS_SETREG_TEXA(0x80, 0, 0x80));

	gs_reg_cache[GS_CACHE_DTHE] = gsGlobal->Dithering == GS_SETTING_ON;
	owl_add_tag(packet, GS_DTHE, gs_reg_cache[GS_CACHE_DTHE]);

	owl_flush_packet();

}

GSCONTEXT *temp_init_global()
{
    //int8_t dither_matrix[16] = {-4,2,-3,3,0,-2,1,-1,-3,3,-4,2,1,-1,0,-2};
    int8_t dither_matrix[16] = {4,2,5,3,0,6,1,7,5,3,4,2,1,7,0,6}; //different matrix
    int i = 0;

	GSCONTEXT *gsGlobal = calloc(1,sizeof(GSCONTEXT));
	if (!gsGlobal)
		return NULL;

	/* Generic Values */
	gsGlobal->Aspect = GS_ASPECT_4_3;

    gsGlobal->PSM = GS_PSM_CT24;
    gsGlobal->PSMZ = GS_ZBUF_32;

    gsGlobal->Dithering = GS_SETTING_OFF;
    gsGlobal->DoubleBuffering = GS_SETTING_ON;
    gsGlobal->ZBuffering = GS_SETTING_ON;

    // Setup a mode automatically
    gsGlobal->Mode = check_rom();
    gsGlobal->Interlace = GS_INTERLACED;
	gsGlobal->Field = GS_FIELD;
    gsGlobal->Width = 640;

    if(gsGlobal->Mode == GS_MODE_PAL) gsGlobal->Height = 512;
    else gsGlobal->Height = 448;

	gsGlobal->DrawOrder = GS_PER_OS;

	gsGlobal->EvenOrOdd = 0;

	gsGlobal->OffsetX = (int)(2048.0f * 16.0f);
	gsGlobal->OffsetY = (int)(2048.0f * 16.0f);
	gsGlobal->ActiveBuffer = 1;
	gsGlobal->PrimFogEnable = GS_SETTING_OFF;
	gsGlobal->PrimAAEnable = GS_SETTING_OFF;
	gsGlobal->PrimContext = 0;
	gsGlobal->FirstFrame = GS_SETTING_ON;

	for(i = 0; i < 16; i++) {
	    gsGlobal->DitherMatrix[i] = dither_matrix[i];
	}


	return gsGlobal;
}

void set_display_offset(GSCONTEXT *gsGlobal, int x, int y)
{
	gsGlobal->StartXOffset = x;
	gsGlobal->StartYOffset = y;

	if (gsGlobal->Interlace == GS_INTERLACED) {
		// Do not change odd/even start position in interlaced mode
		gsGlobal->StartYOffset &= ~1;
	}

	GS_SET_DISPLAY1(
			gsGlobal->StartX + gsGlobal->StartXOffset,	// X position in the display area (in VCK unit
			gsGlobal->StartY + gsGlobal->StartYOffset,	// Y position in the display area (in Raster u
			gsGlobal->MagH,			// Horizontal Magnification
			gsGlobal->MagV,			// Vertical Magnification
			gsGlobal->DW - 1,	// Display area width
			gsGlobal->DH - 1);		// Display area height

	GS_SET_DISPLAY2(
			gsGlobal->StartX + gsGlobal->StartXOffset,	// X position in the display area (in VCK units)
			gsGlobal->StartY + gsGlobal->StartYOffset,	// Y position in the display area (in Raster units)
			gsGlobal->MagH,			// Horizontal Magnification
			gsGlobal->MagV,			// Vertical Magnification
			gsGlobal->DW - 1,	// Display area width
			gsGlobal->DH - 1);		// Display area height
}

int setup_buffer_textures() {
   	draw_buffer.Width = gsGlobal->Width;
	draw_buffer.Height = gsGlobal->Height;
	draw_buffer.PSM = gsGlobal->PSM;
    draw_buffer.ClutPSM = GS_PSM_CT32;

	draw_buffer.Mem = NULL;
	draw_buffer.Clut = NULL;
	draw_buffer.Vram = 0;
	draw_buffer.VramClut = 0;
	draw_buffer.PageAligned = true;
	draw_buffer.Filter = GS_FILTER_NEAREST;

	if (graphics_surface_lock_and_bind(&draw_buffer, false) < 0)
		goto fail;

   	display_buffer.Width = gsGlobal->Width;
	display_buffer.Height = gsGlobal->Height;
	display_buffer.PSM = gsGlobal->PSM;
    display_buffer.ClutPSM = GS_PSM_CT32;

	display_buffer.Mem = NULL;
	display_buffer.Clut = NULL;
	display_buffer.Vram = 0;
	display_buffer.VramClut = 0;
	display_buffer.PageAligned = true;
	display_buffer.Filter = GS_FILTER_NEAREST;

	if (gsGlobal->DoubleBuffering) {
		if (graphics_surface_lock_and_bind(&display_buffer, false) < 0)
			goto fail;
	}

   	depth_buffer.Width = gsGlobal->Width;
	depth_buffer.Height = gsGlobal->Height;
	depth_buffer.PSM = gsGlobal->PSMZ+0x30;
    depth_buffer.ClutPSM = GS_PSM_CT32;

	depth_buffer.Mem = NULL;
	depth_buffer.Clut = NULL;
	depth_buffer.Vram = 0;
	depth_buffer.VramClut = 0;
	depth_buffer.PageAligned = true;
	depth_buffer.Filter = GS_FILTER_NEAREST;

	if (gsGlobal->ZBuffering) {
		if (graphics_surface_lock_and_bind(&depth_buffer, false) < 0)
			goto fail;
	}

	gsGlobal->ScreenBuffer[0] = draw_buffer.Vram;
	gsGlobal->ScreenBuffer[1] = display_buffer.Vram;
	gsGlobal->ZBuffer = depth_buffer.Vram;
	return 0;

fail:
	graphics_surface_release(&draw_buffer);
	graphics_surface_release(&display_buffer);
	graphics_surface_release(&depth_buffer);
	memset(&draw_buffer, 0, sizeof(draw_buffer));
	memset(&display_buffer, 0, sizeof(display_buffer));
	memset(&depth_buffer, 0, sizeof(depth_buffer));
	return -1;
}

int setVideoMode(s16 mode, int width, int height, int psm, s16 interlace, s16 field, bool zbuffering, int psmz, bool double_buffering, uint8_t pass_count) {
    graphics_wait_present();
    if(draw_buffer.Width) graphics_wait_idle();
	gsGlobal->Mode = mode;
	gsGlobal->Width = width;
	if ((interlace == GS_INTERLACED) && (field == GS_FRAME))
		gsGlobal->Height = height / 2;
	else
		gsGlobal->Height = height;

	gsGlobal->PSM = psm;
	gsGlobal->PSMZ = psmz;

	gsGlobal->ZBuffering = zbuffering;
	gsGlobal->DoubleBuffering = double_buffering;
	gsGlobal->Dithering = (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
		? GS_SETTING_ON : GS_SETTING_OFF;

	gsGlobal->Interlace = interlace;
	gsGlobal->Field = field;

	dbgprintf("\nGraphics: created video surface of (%d, %d)\n",
		gsGlobal->Width, gsGlobal->Height);

	if (texture_manager_init(gsGlobal) < 0)
		return -1;
	graphics_vram_session++;
	active_render_target = NULL;
	active_blend_mode = ATHENA_BLEND_ALPHA;
	gsGlobal->PrimAlphaEnable = GS_SETTING_ON;
	bake_alpha_clut_session = 0;
	bake_alpha_clut.Vram = 0;
	desat_resources_session = 0;
	desat_clut_r.Vram = 0;
	desat_clut_g.Vram = 0;
	desat_clut_b.Vram = 0;
	desat_src.Vram = 0;
	desat_scratch.Vram = 0;

	if (setup_buffer_textures() < 0)
		return -1;

	init_screen(gsGlobal);

	cur_screen_buffer[DRAW_BUFFER] = &draw_buffer;
	cur_screen_buffer[DISPLAY_BUFFER] = &display_buffer;
	cur_screen_buffer[DEPTH_BUFFER] = &depth_buffer;

	main_screen_buffer[DRAW_BUFFER] = &draw_buffer;
	main_screen_buffer[DISPLAY_BUFFER] = &display_buffer;
	main_screen_buffer[DEPTH_BUFFER] = &depth_buffer;

	switchFlipScreenFunction();
	
	set_display_offset(gsGlobal, 0, 0);
	return 0;
}
 
void init_graphics() {
	if (graphics_service_initialized)
		return;
	graphics_service_initialized = true;

	dmaKit_init(D_CTRL_RELE_OFF, D_CTRL_MFD_OFF, D_CTRL_STS_UNSPEC, D_CTRL_STD_OFF, D_CTRL_RCYC_8, 1 << DMA_CHANNEL_GIF);
	dmaKit_chan_init(DMA_CHANNEL_GIF);
	dmaKit_chan_init(DMA_CHANNEL_VIF0);
	dmaKit_chan_init(DMA_CHANNEL_VIF1);
	dmaKit_wait(DMA_CHANNEL_GIF, 0);
	dmaKit_wait(DMA_CHANNEL_VIF0, 0);
	dmaKit_wait(DMA_CHANNEL_VIF1, 0);

	ee_sema_t sema; 
    sema.init_count = 0;
    sema.max_count = 1;
    sema.option = 0;
    vsync_sema_id = CreateSema(&sema);
	if (vsync_sema_id < 0)
		goto fail;

	owl_init(owl_packet_buffer, OWL_PACKET_BUFFER_SIZE);

	gsGlobal = temp_init_global();
	if (!gsGlobal)
		goto fail;

	//gsGlobal->OffsetX = (int)((2048.0f-(gsGlobal->Width/2)) * 16.0f);
	//gsGlobal->OffsetY = (int)((2048.0f-(gsGlobal->Height/2)) * 16.0f);

	gsGlobal->PSM  = GS_PSM_CT24;
	gsGlobal->PSMZ = GS_ZBUF_16S;
	gsGlobal->ZBuffering = GS_SETTING_OFF;
	gsGlobal->DoubleBuffering = GS_SETTING_ON;
	gsGlobal->PrimAlphaEnable = GS_SETTING_ON;
	gsGlobal->Dithering = GS_SETTING_OFF;

	flipScreen = flipScreenDoubleBuffering;

	dbgprintf("\nGraphics: created %ix%i video surface\n",
		gsGlobal->Width, gsGlobal->Height);

	if (texture_manager_init(gsGlobal) < 0)
		goto fail;
	graphics_vram_session++;
	active_render_target = NULL;
	active_blend_mode = ATHENA_BLEND_ALPHA;
	bake_alpha_clut_session = 0;
	bake_alpha_clut.Vram = 0;
	desat_resources_session = 0;
	desat_clut_r.Vram = 0;
	desat_clut_g.Vram = 0;
	desat_clut_b.Vram = 0;
	desat_src.Vram = 0;
	desat_scratch.Vram = 0;

	if (setup_buffer_textures() < 0) {
		goto fail;
	}

	init_screen(gsGlobal);

	cur_screen_buffer[DRAW_BUFFER] = &draw_buffer;
	cur_screen_buffer[DISPLAY_BUFFER] = &display_buffer;
	cur_screen_buffer[DEPTH_BUFFER] = &depth_buffer;

	main_screen_buffer[DRAW_BUFFER] = &draw_buffer;
	main_screen_buffer[DISPLAY_BUFFER] = &display_buffer;
	main_screen_buffer[DEPTH_BUFFER] = &depth_buffer;

	DIntr();
	vsync_handler_id = AddIntcHandler(INTC_VBLANK_S, vsync_handler, 0);
	EnableIntc(INTC_VBLANK_S);
	// Unmask VSync interrupt
	GsPutIMR(GsGetIMR() & ~0x0800);
	EIntr();

	for (int i = 0; i < 2; i++) {
    	clearScreen(BLACK_RGBAQ);	
		flipScreen();
	}
	return;
fail:
	texture_manager_shutdown();
	if (vsync_sema_id >= 0) {
		DeleteSema(vsync_sema_id);
		vsync_sema_id = -1;
	}
	free(gsGlobal);
	gsGlobal = NULL;
	flipScreen = NULL;
	graphics_service_initialized = false;
}

void graphics_service_init()
{
	init_graphics();
}

void graphicWaitVblankStart(){
	/*
	 * Block on the vblank interrupt so lower-priority threads, such as the
	 * ImageList decoder, run while the frame waits. A vblank signalled
	 * earlier is dropped first so the wait always ends on the next one.
	 */
	if (vsync_sema_id >= 0 && vsync_handler_id >= 0) {
		while (PollSema(vsync_sema_id) >= 0);
		WaitSema(vsync_sema_id);
		return;
	}
	*GS_CSR = *GS_CSR & 8;
	while(!(*GS_CSR & 8));
}
