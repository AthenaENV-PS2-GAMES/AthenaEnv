// 
// A Texture manager for Athena
// 
// ----------------------------------------------------------------------
// Original authors of the code took from gsKit:
// Copyright 2017 - Rick "Maximus32" Gaiser <rgaiser@gmail.com>
// Copyright 2004 - Chris "Neovanglist" Gilbert <Neovanglist@LainOS.org>
// Licenced under Academic Free License version 2.0
// 
// Changes to work with Athena multi-path DMA manager:
// 2025 - Daniel Santos
//

#include <stdio.h>
#include <malloc.h>
#include <kernel.h>
#include <string.h>

#include <athena/debug.h>
#include <athena/graphics.h>
#include <athena/graphics/owl_packet.h>

#include <debug.h>

#include <athena/graphics/texture_manager.h>
#include <athena/graphics/sync.h>

#if defined(ATHENA_MEMORY_DIAGNOSTICS) && ATHENA_MEMORY_DIAGNOSTICS
#define ATHENA_MEMORY_CATEGORY ATHENA_MEM_GRAPHICS
#include <athena/memory_tags.h>
#endif

#define VIF1_MARK_CLEAN 65535

#define TEXTURE_UPLOAD_QUEUE_SIZE 2048

//#define MAX_TEXTURE_PACKET_SIZE 640
#define MAX_TEXTURE_PACKET_SIZE 36864

volatile uint32_t *VIF1_MARK = (volatile uint32_t *)(0x10003C30);

struct SVramBlock {
	unsigned int iStart;
	unsigned int iSize;
	unsigned int iUseCount;
	unsigned int iUseCountPrev;
	unsigned int bLocked;
	/* PartialUpload textures: bands of rows already sent to this block. */
	uint32_t iBands;

	GSSURFACE * tex;
	struct SVramBlock * pNext;
	struct SVramBlock * pPrev;

};

static uint64_t vram_evictions, vram_failures;
static uint64_t frame_evictions, evictions_last_frame;
static bool vram_alloc_warned_frame = false;

#if ATHENA_MEMORY_DIAGNOSTICS
static unsigned vram_peak;
static uint64_t queue_cancellations;
static uint64_t linear_retirements, macroblock_retirements;
#define VRAM_COUNT(field) (++field)
#define VRAM_PEAK() do { unsigned live=texture_manager_used_memory(); if(live>vram_peak) vram_peak=live; } while(0)
#else
#define VRAM_COUNT(field) ((void)0)
#define VRAM_PEAK() ((void)0)
#endif

extern GSSURFACE draw_buffer;
extern GSSURFACE display_buffer;
extern GSSURFACE depth_buffer;

static struct SVramBlock * __head = NULL;
static int texture_upload_callback_id = -1;

static int texture_upload_queue_top = 0;

/* Bytes sent to VRAM during the current frame and during the last one. */
static volatile unsigned int uploaded_bytes = 0;
static unsigned int uploaded_bytes_last = 0;
static uint64_t partial_runs, partial_bands_reused;

GSSURFACE *texture_upload_queue[TEXTURE_UPLOAD_QUEUE_SIZE] = { NULL };

owl_packet* async_upload_packet = NULL;

owl_qword async_upload_packet_buffer[owl_packet_size(MAX_TEXTURE_PACKET_SIZE)] qw_aligned;

static inline unsigned int align_to_page(unsigned int addr) {
	return (addr + 8191) & ~8191;
}

void texture_send(uint32_t *mem, int width, int height, uint32_t tbp,
	int psm, uint32_t tbw, uint8_t clut)
{
	//int packet_size;
	int packets;
	int remain;
	int qwc;

	uint32_t tex_size = athena_surface_size(width, height, psm);

	qwc = (tex_size / 16) + (tex_size % 16? 1 : 0);

	packets = qwc / GS_GIF_BLOCKSIZE;
	remain  = qwc % GS_GIF_BLOCKSIZE;

	//if(clut == GS_CLUT_TEXTURE)
	//	packet_size = (6+(packets * 3)+remain);
	//else
	//	packet_size = (9+(packets * 3)+remain);

	//if(remain > 0)
	//	packet_size += 3;

	owl_add_cnt_tag_fill(async_upload_packet, 5);

	owl_add_tag(async_upload_packet, GIF_AD, GIFTAG(4, 0, 0, 0, 0, 1));

	owl_add_tag(async_upload_packet, GS_BITBLTBUF, GS_SETREG_BITBLTBUF(0, 0, 0, tbp/256, tbw, psm));
	owl_add_tag(async_upload_packet, GS_TRXPOS, GS_SETREG_TRXPOS(0, 0, 0, 0, 0));
	owl_add_tag(async_upload_packet, GS_TRXREG, GS_SETREG_TRXREG(width, height));
	owl_add_tag(async_upload_packet, GS_TRXDIR, GS_SETREG_TRXDIR(0));

	while (packets-- > 0)
	{
		owl_add_tag(async_upload_packet, 0, DMA_TAG( 1, 0, DMA_CNT, 0, 0, 0));
		owl_add_tag(async_upload_packet, 0, GIFTAG( GS_GIF_BLOCKSIZE, 0, 0, 0, GSKIT_GIF_FLG_IMAGE, 0 ));
		owl_add_tag(async_upload_packet, 0, DMA_TAG( GS_GIF_BLOCKSIZE, 0, DMA_REF, 0, (u32)mem, 0 ));

		mem += (GS_GIF_BLOCKSIZE * 4);
	}

	if (remain > 0) {
		owl_add_tag(async_upload_packet, 0, DMA_TAG( 1, 0, DMA_CNT, 0, 0, 0));
		owl_add_tag(async_upload_packet, 0, GIFTAG( remain, 0, 0, 0, GSKIT_GIF_FLG_IMAGE, 0 ));
		owl_add_tag(async_upload_packet, 0, DMA_TAG( remain, 0, DMA_REF, 0, (u32)mem, 0 ));
	}

	//if(clut != GS_CLUT_TEXTURE)
	//{
	//	owl_add_end_tag(custom_packet, 2);
	//	owl_add_tag(custom_packet, GIF_AD, GIFTAG(1, 1, 0, 0, 0, 1));
	//	owl_add_tag(custom_packet, GS_TEXFLUSH, 0);
	//} else {
	//	owl_add_end_tag(custom_packet, 0);
	//}
}

/**
 * @brief Upload macroblock-formatted texture data to VRAM
 * Data is in 16x16 pixel block format (used by MPEG decoder)
 */
void texture_send_macroblock(uint32_t *mem, int width, int height,
	uint32_t tbp, int psm, uint32_t tbw)
{
	int mb_width = width >> 4;   // Number of macroblocks in width
	int mb_height = height >> 4; // Number of macroblocks in height
	u8* frame_ptr = (u8*)mem;
	
	// Process each macroblock
	for (int mb_y = 0; mb_y < mb_height; mb_y++) {
		for (int mb_x = 0; mb_x < mb_width; mb_x++) {
			int dest_x = mb_x * 16;
			int dest_y = mb_y * 16;
			
			// Setup transfer: CNT tag with 5 qwords of register data
			owl_add_cnt_tag_fill(async_upload_packet, 5);
			
			// GIF AD tag: 4 registers to set
			owl_add_tag(async_upload_packet, GIF_AD, GIFTAG(4, 0, 0, 0, 0, 1));
			
			// Set destination buffer (VRAM address, buffer width, pixel format)
			owl_add_tag(async_upload_packet, GS_BITBLTBUF, 
				GS_SETREG_BITBLTBUF(0, 0, 0, tbp / 256, tbw, psm));
			
			// Set transfer position in destination (x, y in VRAM)
			owl_add_tag(async_upload_packet, GS_TRXPOS, 
				GS_SETREG_TRXPOS(0, 0, dest_x, dest_y, 0));
			
			// Set transfer size (16x16 pixels)
			owl_add_tag(async_upload_packet, GS_TRXREG, 
				GS_SETREG_TRXREG(16, 16));
			
			// Set transfer direction (host to local = upload)
			owl_add_tag(async_upload_packet, GS_TRXDIR, 
				GS_SETREG_TRXDIR(0));
			
			// Send the actual pixel data for this macroblock
			// Each macroblock is 16x16 = 256 pixels * 4 bytes = 1024 bytes = 64 quadwords
			owl_add_tag(async_upload_packet, 0, DMA_TAG(1, 0, DMA_CNT, 0, 0, 0));
			owl_add_tag(async_upload_packet, 0, GIFTAG(64, 0, 0, 0, GSKIT_GIF_FLG_IMAGE, 0));
			owl_add_tag(async_upload_packet, 0, DMA_TAG(64, 0, DMA_REF, 0, (u32)frame_ptr, 0));
			
			// Move to next macroblock in source buffer
			frame_ptr += 1024;  // 16x16 * 4 bytes
		}
	}
}

/*
 * Uploads in the VIF1 stream, for linear textures (sprites, atlases, fonts,
 * tiles). The pixels reach the GS through PATH2, in order with the draws
 * queued around them: after the last draw that sampled the block's previous
 * texture, and before the first draw that samples this one. Macroblock
 * (video) textures keep the MARK upload on PATH3, which runs in parallel
 * with the draws.
 *
 * Every DIRECT is contained in one DMA tag: the VIFcodes travel in the upper
 * half of the tag (TTE) and the pixels come from a REF to the texture memory,
 * as unpack_list_append() does for UNPACK.
 *
 * The whole upload is one GIF packet: only TEXFLUSH, at its end, sets EOP.
 * PATH2 keeps the GIF from the registers to the last IMAGE quadword, so a
 * PATH3 transfer (video, started by the MARK interrupt) cannot set its own
 * TRXDIR between them and receive these pixels.
 */

/* Quadwords of `size` bytes, as texture_send() rounds them. */
static int stream_qwords(uint32_t size)
{
	return (size / 16) + (size % 16 ? 1 : 0);
}

/* Quadwords stream_send() emits for a texture of `qwc` quadwords. */
static int stream_send_size(int qwc)
{
	int chunks = (qwc + GS_GIF_BLOCKSIZE - 1) / GS_GIF_BLOCKSIZE;

	/* Transfer registers 6; per chunk, the IMAGE tag 2 and the REF 1. */
	return 6 + chunks * 3;
}

static void stream_direct_cnt(owl_packet *packet, int qwc)
{
	owl_add_cnt_tag(packet, qwc, owl_vif_code_double(
		VIF_CODE(qwc, 0, VIF_DIRECT, 0), VIF_CODE(0, 0, VIF_NOP, 0)));
}

static void stream_send(owl_packet *packet, uint32_t *mem, int width,
	int height, uint32_t tbp, int psm, uint32_t tbw, int row)
{
	int qwc = stream_qwords(athena_surface_size(width, height, psm));

	uploaded_bytes += qwc * 16;

	stream_direct_cnt(packet, 5);
	owl_add_tag(packet, GIF_AD, GIFTAG(4, 0, 0, 0, 0, 1));
	owl_add_tag(packet, GS_BITBLTBUF, GS_SETREG_BITBLTBUF(0, 0, 0, tbp/256, tbw, psm));
	owl_add_tag(packet, GS_TRXPOS, GS_SETREG_TRXPOS(0, 0, 0, row, 0));
	owl_add_tag(packet, GS_TRXREG, GS_SETREG_TRXREG(width, height));
	owl_add_tag(packet, GS_TRXDIR, GS_SETREG_TRXDIR(0));

	while (qwc > 0) {
		int chunk = qwc < GS_GIF_BLOCKSIZE ? qwc : GS_GIF_BLOCKSIZE;

		stream_direct_cnt(packet, 1);
		owl_add_tag(packet, 0, GIFTAG(chunk, 0, 0, 0, GSKIT_GIF_FLG_IMAGE, 0));
		owl_add_tag(packet, owl_vif_code_double(
			VIF_CODE(chunk, 0, VIF_DIRECT, 0), VIF_CODE(0, 0, VIF_NOP, 0)),
			DMA_TAG(chunk, 0, DMA_REF, 0, (u32)mem, 0));

		mem += chunk * 4;
		qwc -= chunk;
	}
}

/*
 * Partial uploads. A PartialUpload texture is split into at most 32 bands of
 * band_rows rows; its VRAM block remembers which bands were sent since the
 * block was allocated or the texture invalidated. Rows are linear in EE
 * memory, so band runs upload as plain sub-rectangles (full width, TRXPOS
 * row). 0 means the texture uploads whole.
 */
static unsigned partial_band_rows(const GSSURFACE *tex)
{
	unsigned rows;

	if (!tex->PartialUpload || tex->Macroblock || !tex->Mem || tex->Height < 64)
		return 0;
	rows = (tex->Height + 31) / 32;
	if (rows < 8)
		rows = 8;
	rows = (rows + 7) & ~7u;
	/* Each run must start on a quadword of the EE copy. */
	if (athena_surface_size(tex->Width, rows, tex->PSM) % 16)
		return 0;
	return rows;
}

static uint32_t partial_all(const GSSURFACE *tex, unsigned band_rows)
{
	unsigned bands = (tex->Height + band_rows - 1) / band_rows;

	return bands >= 32 ? 0xFFFFFFFFu : (1u << bands) - 1;
}

/* Bands holding rows [row0, row1), widened by one row for the filter. */
static uint32_t partial_need(const GSSURFACE *tex, unsigned band_rows,
	int row0, int row1)
{
	uint32_t all = partial_all(tex, band_rows);
	unsigned b0, b1;

	if (row0 >= row1)
		return all;
	row0 -= 1;
	row1 += 1;
	if (row0 < 0)
		row0 = 0;
	if (row1 > (int)tex->Height)
		row1 = tex->Height;
	if (row0 >= row1)
		return all;
	b0 = row0 / band_rows;
	b1 = (row1 - 1) / band_rows;
	if (b1 - b0 >= 31)
		return all;
	return (((1u << (b1 - b0 + 1)) - 1) << b0) & all;
}

/* Takes the lowest run of consecutive bands out of *mask. */
static bool partial_next_run(uint32_t *mask, unsigned *first, unsigned *count)
{
	uint32_t rest;

	if (!*mask)
		return false;
	*first = __builtin_ctz(*mask);
	rest = *mask >> *first;
	*count = rest == 0xFFFFFFFFu ? 32 : __builtin_ctz(~rest);
	*mask = *count >= 32 ? 0 : *mask & ~(((1u << *count) - 1) << *first);
	return true;
}

static unsigned partial_run_rows(const GSSURFACE *tex, unsigned band_rows,
	unsigned first, unsigned count)
{
	unsigned row = first * band_rows;
	unsigned rows = count * band_rows;

	return row + rows > tex->Height ? tex->Height - row : rows;
}

/*
 * Queues the upload of `tex` (its CLUT and/or pixels) in the VIF1 stream.
 * FLUSHA first: draws already queued, on PATH1 (VU1) or PATH2, and PATH3
 * uploads end before the block is overwritten. TEXFLUSH last, so the GS
 * does not sample the block's previous texture from its texture cache.
 */
static void texture_stream_upload(GSSURFACE *tex, bool texture, bool clut,
	int cwidth, int cheight, uint32_t bands, unsigned band_rows)
{
	owl_packet *packet;
	/* FLUSHA 1, TEXFLUSH 3. */
	int size = 1 + 3;
	unsigned first, count;

	if (clut)
		size += stream_send_size(stream_qwords(
			athena_surface_size(cwidth, cheight, tex->ClutPSM)));
	if (texture && band_rows) {
		uint32_t runs = bands;

		while (partial_next_run(&runs, &first, &count))
			size += stream_send_size(stream_qwords(athena_surface_size(tex->Width,
				partial_run_rows(tex, band_rows, first, count), tex->PSM)));
	} else if (texture)
		size += stream_send_size(stream_qwords(
			athena_surface_size(tex->Width, tex->Height, tex->PSM)));

	packet = owl_query_packet(CHANNEL_VIF1, size);
	/* Keep this on the surface: eviction/reset can remove the VRAM block
	 * before the CPU pixel owner is destroyed. Reserve first (may flush). */
	tex->UploadGeneration = owl_flush_generation();

	owl_add_cnt_tag(packet, 0, owl_vif_code_double(
		VIF_CODE(0, 0, VIF_NOP, 0), VIF_CODE(0, 0, VIF_FLUSHA, 0)));

	if (clut)
		stream_send(packet, tex->Clut, cwidth, cheight, tex->VramClut,
			tex->ClutPSM, 1, 0);
	if (texture && band_rows) {
		uint32_t runs = bands;

		while (partial_next_run(&runs, &first, &count)) {
			unsigned row = first * band_rows;
			unsigned rows = partial_run_rows(tex, band_rows, first, count);
			/* athena_surface_size() rejects 0 rows: the first band starts at Mem. */
			uint8_t *start = (uint8_t *)tex->Mem +
				(row ? athena_surface_size(tex->Width, row, tex->PSM) : 0);

			SyncDCache(start, start + athena_surface_size(tex->Width, rows, tex->PSM));
			stream_send(packet, (uint32_t *)start, tex->Width, rows, tex->Vram,
				tex->PSM, tex->TBW, row);
			partial_runs++;
		}
	} else if (texture)
		stream_send(packet, tex->Mem, tex->Width, tex->Height, tex->Vram,
			tex->PSM, tex->TBW, 0);

	stream_direct_cnt(packet, 2);
	owl_add_tag(packet, GIF_AD, GIFTAG(1, 1, 0, 0, 0, 1));
	owl_add_tag(packet, GS_TEXFLUSH, 0);
}

int upload_texture_handler(int cause) {
	DIntr();

	if (cause == INTC_VIF1) {
		uint32_t tex_id = *VIF1_MARK;

		*VIF1_MARK = VIF1_MARK_CLEAN;

		if (tex_id < TEXTURE_UPLOAD_QUEUE_SIZE &&
			texture_upload_queue[tex_id]) {
			GSSURFACE *tex = texture_upload_queue[tex_id];
			texture_upload_queue[tex_id] = NULL;

			

			if ((tex->VramClut & TRANSFER_REQUEST_MASK) == TRANSFER_REQUEST_MASK) {
				tex->VramClut &= ~TRANSFER_REQUEST_MASK;

				uploaded_bytes += athena_surface_size(
					tex->PSM == GS_PSM_T8 ? 16 : 8,
					tex->PSM == GS_PSM_T8 ? 16 : 2, tex->ClutPSM);

				if (tex->PSM == GS_PSM_T8) {
					texture_send(tex->Clut, 16, 16, tex->VramClut, tex->ClutPSM, 1, GS_CLUT_PALLETE);

				} else if (tex->PSM == GS_PSM_T4) {
					texture_send(tex->Clut, 8,  2, tex->VramClut, tex->ClutPSM, 1, GS_CLUT_PALLETE);
				}
			}

			if ((tex->Vram & TRANSFER_REQUEST_MASK) == TRANSFER_REQUEST_MASK) {
				tex->Vram &= ~TRANSFER_REQUEST_MASK;

				athena_calculate_tbw(tex);
				uploaded_bytes += athena_surface_size(tex->Width,
					tex->Height, tex->PSM);

				// Select upload function based on data format
				if (tex->Macroblock) {
					texture_send_macroblock(tex->Mem, tex->Width, tex->Height, tex->Vram, tex->PSM, tex->TBW);
				} else {
					texture_send(tex->Mem, tex->Width, tex->Height, tex->Vram, tex->PSM, tex->TBW, (tex->Clut ? GS_CLUT_TEXTURE : GS_CLUT_NONE));
				}
			}

			owl_add_end_tag(async_upload_packet, 2);
			owl_add_tag(async_upload_packet, GIF_AD, GIFTAG(1, 1, 0, 0, 0, 1));
			owl_add_tag(async_upload_packet, GS_TEXFLUSH, 0);

			owl_send_packet(async_upload_packet);
		}

		*(volatile uint32_t *)(0x10003C10) = 8;
	}

	ExitHandler();	
	return 0;
}

#define VIF0_ERR        ((volatile uint32_t *)(0x10003820))
#define VIF1_ERR        ((volatile uint32_t *)(0x10003c20))
#define VIF0_ERR_ME0_M      (0x01<<1)
#define VIF1_ERR_ME0_M      (0x01<<1)

void add_texture_upload_handler(int (*upload_callback)(int))
{
	DIntr();

	texture_upload_callback_id = AddIntcHandler(INTC_VIF1, upload_callback, -1);
	*VIF0_ERR = VIF0_ERR_ME0_M;
	*VIF1_ERR = VIF1_ERR_ME0_M;
	EnableIntc(INTC_VIF1);

	EIntr();
}

void remove_texture_upload_handler()
{
	if (texture_upload_callback_id < 0)
		return;
	int enabled = DIntr();

	DisableIntc(INTC_VIF1);

	RemoveIntcHandler(INTC_VIF1, texture_upload_callback_id);
	texture_upload_callback_id = -1;
	if (enabled) EIntr();
}



void texture_upload(GSCONTEXT *gsGlobal, GSSURFACE *Texture)
{
	athena_calculate_tbw(Texture);

	if (Texture->PSM == GS_PSM_T8)
	{
		//texture_send(Texture->Mem, Texture->Width, Texture->Height, Texture->Vram, Texture->PSM, Texture->TBW, GS_CLUT_TEXTURE, NULL);
		//texture_send(Texture->Clut, 16, 16, Texture->VramClut, Texture->ClutPSM, 1, GS_CLUT_PALLETE, NULL);

	}
	else if (Texture->PSM == GS_PSM_T4)
	{
		//texture_send(Texture->Mem, Texture->Width, Texture->Height, Texture->Vram, Texture->PSM, Texture->TBW, GS_CLUT_TEXTURE, NULL);
		//texture_send(Texture->Clut, 8,  2, Texture->VramClut, Texture->ClutPSM, 1, GS_CLUT_PALLETE, NULL);
	}
	else
	{
		//texture_send(Texture->Mem, Texture->Width, Texture->Height, Texture->Vram, Texture->PSM, Texture->TBW, GS_CLUT_NONE, NULL);
	}
}

//---------------------------------------------------------------------------
// Private functions

//---------------------------------------------------------------------------
static inline struct SVramBlock *
_blockCreate(unsigned int start, unsigned int size)
{
	struct SVramBlock * block;


	block = malloc(sizeof(struct SVramBlock));
	if (!block)
		return NULL;
	
	block->iStart = start;
	block->iSize = size;
	block->iUseCount = 0;
	block->iUseCountPrev = 0;
	block->bLocked = 0;
	block->iBands = 0;

	block->tex = NULL;
	block->pNext = NULL;
	block->pPrev = NULL;

	return block;
}


//---------------------------------------------------------------------------
static inline void
_blockInsertAfter(struct SVramBlock * block, struct SVramBlock * next)
{
	next->pNext = block->pNext;
	next->pPrev = block;
	if(block->pNext != NULL) {
		block->pNext->pPrev = next;
	}
		
	block->pNext = next;
}

static inline struct SVramBlock *
_blockSplitFreeAligned(struct SVramBlock * block, unsigned int size, unsigned int aligned_start)
{
	struct SVramBlock * pNewBlock = NULL;
	struct SVramBlock * pAlignmentBlock = NULL;
	unsigned int padding = aligned_start - block->iStart;
	if (padding > block->iSize || size > block->iSize - padding)
		return NULL;
	/* Prepare both nodes before changing any address, size or link. */
	if (padding) {
		pAlignmentBlock = _blockCreate(block->iStart, padding);
		if (!pAlignmentBlock)
			return NULL;
	}
	if (block->iSize - padding > size) {
		pNewBlock = _blockCreate(aligned_start + size, block->iSize - padding - size);
		if (!pNewBlock) {
			free(pAlignmentBlock);
			return NULL;
		}
	}

	if (pAlignmentBlock) {
		pAlignmentBlock->pPrev = block->pPrev;
		pAlignmentBlock->pNext = block;
		if (block->pPrev != NULL)
			block->pPrev->pNext = pAlignmentBlock;
		else
			__head = pAlignmentBlock;
		block->pPrev = pAlignmentBlock;
		block->iStart = aligned_start;
		block->iSize -= padding;
	}

	if (pNewBlock) {
		_blockInsertAfter(block, pNewBlock);
	}
	block->iSize = size;

	return block;
}

//---------------------------------------------------------------------------
static inline struct SVramBlock *
_blockRemove(struct SVramBlock * block)
{
	struct SVramBlock * next = block->pNext;

	if(block->pPrev != NULL)
		block->pPrev->pNext = block->pNext;
	if(block->pNext != NULL)
		block->pNext->pPrev = block->pPrev;

	free(block);

	return next;
}

//---------------------------------------------------------------------------
static inline struct SVramBlock *
_blockSplitFree(struct SVramBlock * block, unsigned int size)
{
	struct SVramBlock * pNewBlock;
	if (size > block->iSize)
		return NULL;
	if (size == block->iSize)
		return block;

	// Create second block with leftover size
	pNewBlock = _blockCreate(block->iStart + size, block->iSize - size);
	if (!pNewBlock)
		return NULL;
	// Shrink first block
	block->iSize = size;
	// Insert second block after first block
	_blockInsertAfter(block, pNewBlock);

	return block;
}

//---------------------------------------------------------------------------
static inline struct SVramBlock *
_blockMergeFree(struct SVramBlock * block)
{
	// Search backwards to the first free block
	while ((block->pPrev != NULL) && (block->pPrev->tex == NULL))
		block = block->pPrev;

	// Merge free blocks
	while((block->pNext != NULL) && (block->pNext->tex == NULL)) {
		block->iSize += block->pNext->iSize;
		_blockRemove(block->pNext);
	}

	return block;
}

//---------------------------------------------------------------------------
// How often is this vram block used, mainly based on predictions
static inline unsigned int
_blockGetWeight(struct SVramBlock * block)
{
	unsigned int weight = 0;

	if ((block != NULL) && (block->tex != NULL)) {
		if (block->bLocked) {
			return 0xFFFFFFFF;
		}

		if(block->iUseCount == block->iUseCountPrev) {
			// Prediction:
			// - This frame: done
			// - Next frame: needed
			weight += block->iUseCountPrev;
		}
		else if(block->iUseCount < block->iUseCountPrev) {
			// Prediction:
			// - This frame: needed
			weight += block->iUseCountPrev - block->iUseCount;
			// - Next frame: needed
			weight += block->iUseCountPrev;
		}
		else {
			// Prediction:
			// - This frame: unsure
			weight += 1;
			// - Next frame: needed
			weight += block->iUseCount;
		}
	}

	return weight;
}

static inline struct SVramBlock *
_blockSplitFreeTop(struct SVramBlock * block, unsigned int size, bool page_aligned)
{
	unsigned int end = block->iStart + block->iSize;
	unsigned int alloc_start;
	struct SVramBlock * pAlloc;
	struct SVramBlock * pTail = NULL;

	if (size > block->iSize)
		return NULL;
	alloc_start = end - size;
	if (page_aligned)
		alloc_start &= ~8191u;
	if (alloc_start < block->iStart)
		return NULL;

	if (alloc_start == block->iStart)
		return _blockSplitFree(block, size);

	pAlloc = _blockCreate(alloc_start, size);
	if (!pAlloc)
		return NULL;

	if (alloc_start + size < end) {
		pTail = _blockCreate(alloc_start + size, end - (alloc_start + size));
		if (!pTail) {
			free(pAlloc);
			return NULL;
		}
	}

	block->iSize = alloc_start - block->iStart;
	_blockInsertAfter(block, pAlloc);
	if (pTail)
		_blockInsertAfter(pAlloc, pTail);

	return pAlloc;
}

static inline bool
_blockFitsTop(const struct SVramBlock * block, unsigned int size, bool page_aligned)
{
	unsigned int end, alloc_start;
	if (block->iSize < size)
		return false;
	end = block->iStart + block->iSize;
	alloc_start = end - size;
	if (page_aligned)
		alloc_start &= ~8191u;
	return alloc_start >= block->iStart;
}

//---------------------------------------------------------------------------
// Simple block allocator
static inline struct SVramBlock *
_blockAllocEx(unsigned int size, bool page_aligned, bool from_top)
{
	struct SVramBlock * block = NULL;
	struct SVramBlock * tail = NULL;
	unsigned int weight = 0;
	unsigned int aligned_start;
	unsigned int required_size;

	if (from_top) {
		for (tail = __head; tail != NULL && tail->pNext != NULL; tail = tail->pNext)
			;
		for (block = tail; block != NULL; block = block->pPrev) {
			if (block->tex == NULL && _blockFitsTop(block, size, page_aligned))
				break;
		}
	} else {
		for (block = __head; block != NULL; block = block->pNext) {
			if (block->tex == NULL) {
				if (page_aligned) {
					aligned_start = align_to_page(block->iStart);
					required_size = size + (aligned_start - block->iStart);
					if (block->iSize >= required_size) {
						break;
					}
				} else if (block->iSize >= size) {
					break;
				}
			}
		}
	}

	/*
	 * Evict the least used textures first. Each pass jumps to the lowest
	 * weight left, and the search ends once no unlocked texture is left:
	 * stepping the weight by one up to 0xFFFFFFFF locked up the EE when the
	 * texture could not fit at all.
	 */
	while (block == NULL) {
		unsigned int next = 0xFFFFFFFF;

		if (from_top) {
			for (tail = __head; tail != NULL && tail->pNext != NULL; tail = tail->pNext)
				;
			for (block = tail; block != NULL; block = block->pPrev) {
				if ((block->tex != NULL) && !block->bLocked &&
					(_blockGetWeight(block) > weight)) {
					if (_blockGetWeight(block) < next)
						next = _blockGetWeight(block);
					continue;
				}
				if ((block->tex != NULL) && !block->bLocked) {
					++vram_evictions;
					block->tex = NULL;
					block = _blockMergeFree(block);
					if (_blockFitsTop(block, size, page_aligned))
						break;
				}
			}
		} else {
			for (block = __head; block != NULL; block = block->pNext) {
				if ((block->tex != NULL) && !block->bLocked &&
					(_blockGetWeight(block) > weight)) {
					if (_blockGetWeight(block) < next)
						next = _blockGetWeight(block);
					continue;
				}
				if ((block->tex != NULL) && !block->bLocked) {
					++vram_evictions;
					block->tex = NULL;
					block = _blockMergeFree(block);
					
					if (page_aligned) {
						aligned_start = align_to_page(block->iStart);
						required_size = size + (aligned_start - block->iStart);
						if (block->iSize >= required_size) {
							break;
						}
					} else if (block->iSize >= size) {
						break;
					}
				}
			}
		}
		if (block == NULL && next == 0xFFFFFFFF)
			break;
		weight = next;
	}

	if (block != NULL) {
		if (from_top) {
			block = _blockSplitFreeTop(block, size, page_aligned);
		} else if (page_aligned) {
			aligned_start = align_to_page(block->iStart);
			block = _blockSplitFreeAligned(block, size, aligned_start);
		} else {
			block = _blockSplitFree(block, size);
		}
	}

	return block;
}

//---------------------------------------------------------------------------
// Public functions

//---------------------------------------------------------------------------
int texture_manager_init(GSCONTEXT *gsGlobal)
{
	struct SVramBlock * block = __head;
	struct SVramBlock * initial = _blockCreate(0, 4*1024*1024);
	if (!initial)
		return -1;

	// Delete all blocks (if present)
	while(block != NULL)
		block = _blockRemove(block);

	// Allocate the initial free block
	__head = initial;
	texture_upload_queue_top = 0;
	memset(texture_upload_queue, 0, sizeof(texture_upload_queue));

	*VIF1_MARK = VIF1_MARK_CLEAN;

	if (texture_upload_callback_id == -1) {
		add_texture_upload_handler(upload_texture_handler);
	}

	async_upload_packet = owl_create_packet(CHANNEL_GIF, owl_packet_size(MAX_TEXTURE_PACKET_SIZE), async_upload_packet_buffer);
	return 0;
}

void texture_manager_shutdown(void)
{
	/* Initialization only allocated screen metadata (Mem/Clut are NULL).
	 * Pixel owners are released by their resource managers, not this list. */
	while (__head)
		__head = _blockRemove(__head);
	memset(texture_upload_queue, 0, sizeof(texture_upload_queue));
	texture_upload_queue_top = 0;
	remove_texture_upload_handler();
	async_upload_packet = NULL;
}

//---------------------------------------------------------------------------

int texture_manager_push(GSSURFACE *tex) {
	int id = texture_upload_queue_top;
	if (!tex || texture_upload_queue[id] != NULL)
		return GRAPHICS_BIND_ERROR;

	texture_upload_queue[id] = tex;

	texture_upload_queue_top = ( texture_upload_queue_top + 1 ) & (TEXTURE_UPLOAD_QUEUE_SIZE-1);

	return id;
}


int texture_manager_bind(GSCONTEXT *gsGlobal, GSSURFACE *tex, bool async) {
	return texture_manager_bind_rows(gsGlobal, tex, async, 0, 0);
}

static int texture_manager_bind_internal(GSCONTEXT *gsGlobal, GSSURFACE *tex,
	bool async, int row0, int row1, bool from_top) {
	struct SVramBlock * block;
	bool block_created = false;
	unsigned int ttransfer = 0;
	unsigned int ctransfer = 0;
	unsigned int tsize;
	unsigned int csize = 0;
	unsigned int cwidth = 16;
	unsigned int cheight = 16;
	/*
	 * A linear texture uploads in the VIF1 stream, so draws queued after
	 * the bind see the new pixels and draws queued before it the old ones.
	 * An asynchronous bind reports it resident. Video (macroblock) textures
	 * upload on PATH3: from the MARK interrupt, or now if synchronous.
	 */
	bool stream = !tex->Macroblock;
	unsigned band_rows = stream ? partial_band_rows(tex) : 0;
	uint32_t missing = 0;

	for (block = __head; block != NULL; block = block->pNext) {
		if(block->tex == tex)
			break;
	}

	tsize = athena_vram_surface_size(tex->Width, tex->Height, tex->PSM);
	if (tex->Clut != NULL) {
		cwidth  = (tex->PSM == GS_PSM_T8) ? 16 : 8;
		cheight = (tex->PSM == GS_PSM_T8) ? 16 : 2;
		csize   = athena_vram_surface_size(cwidth, cheight, tex->ClutPSM);
	}
	if (tsize == UINT32_MAX || csize == UINT32_MAX) {
        ++vram_failures;
        return GRAPHICS_BIND_ERROR;
    }

	if (block == NULL) {
		block = _blockAllocEx(tsize + csize, tex->PageAligned, from_top);
		if (block == NULL) {
            ++vram_failures;
            if (!vram_alloc_warned_frame) {
                vram_alloc_warned_frame = true;
                unsigned int largest = 0, locked_mem = 0;
                for (struct SVramBlock *b = __head; b != NULL; b = b->pNext) {
                    if (!b->tex && b->iSize > largest) largest = b->iSize;
                    if (b->tex && b->bLocked) locked_mem += b->iSize;
                }
                dbgprintf("vram: allocation failed (%ux%u psm=%u need=%uB aligned=%u largest=%uB locked=%uB)\n",
                    tex->Width, tex->Height, tex->PSM, tsize + csize,
                    (unsigned)tex->PageAligned, largest, locked_mem);
            }
            return GRAPHICS_BIND_ERROR;
        }
		block_created = true;
		block->tex = tex;
		block->iUseCount = 0;
		block->iUseCountPrev = 1;
		block->bLocked = 0;

		tex->Vram = 0;
		tex->VramClut = 0;
	}

	if (tex->Vram == 0) {
		ttransfer = 1;
		block->iBands = 0;
	}

	if (tex->Clut != NULL && tex->VramClut == 0)
		ctransfer = 1;

	if (ttransfer) {
		if (tex->PageAligned) {
			tex->Vram = align_to_page(block->iStart);
		} else {
			tex->Vram = block->iStart;
		}
		
		athena_calculate_tbw(tex);

		if (tex->Mem) {
			/* Partial uploads sync each run as they queue it. */
			if (!band_rows)
				SyncDCache(tex->Mem,
					(u8 *)(tex->Mem) + athena_surface_size(
						tex->Width, tex->Height, tex->PSM));

			if (stream) {
				/* Sent below, after the CLUT address is known. */
			} else if (!async) {
				tex->UploadGeneration = UINT64_MAX;
				uploaded_bytes += athena_surface_size(tex->Width,
					tex->Height, tex->PSM);
				texture_send_macroblock(tex->Mem, tex->Width, tex->Height, tex->Vram, tex->PSM, tex->TBW);
			} else {
				tex->Vram |= TRANSFER_REQUEST_MASK;
			}
		} else {
			ttransfer = 0;
		}
	}

	if (ctransfer) {
		if (tex->PageAligned) {
			tex->VramClut = align_to_page(block->iStart) + tsize;
		} else {
			tex->VramClut = block->iStart + tsize;
		}

		if (tex->Clut) {
			/* VRAM CLUT padding is not part of the CPU palette allocation. */
			SyncDCache(tex->Clut, (u8 *)(tex->Clut) +
				athena_surface_size(cwidth, cheight, tex->ClutPSM));

			if (stream) {
				/* Sent below, with the pixels. */
			} else if (!async) {
				tex->UploadGeneration = UINT64_MAX;
				uploaded_bytes += athena_surface_size(cwidth, cheight,
					tex->ClutPSM);
				texture_send(tex->Clut, cwidth, cheight, tex->VramClut,
					tex->ClutPSM, 1, GS_CLUT_PALLETE);
			} else {
				tex->VramClut |= TRANSFER_REQUEST_MASK;
			}
		} else {
			ctransfer = 0;
		}
	}

	if (band_rows) {
		uint32_t need = partial_need(tex, band_rows, row0, row1);

		missing = need & ~block->iBands;
		partial_bands_reused += __builtin_popcount(need & block->iBands);
		ttransfer = missing != 0;
	}

	VRAM_PEAK();
	block->iUseCount++;

	if (stream) {
		if (!(ttransfer || ctransfer))
			return async ? GRAPHICS_BIND_RESIDENT : 0;

		texture_stream_upload(tex, ttransfer, ctransfer, cwidth, cheight,
			missing, band_rows);
		block->iBands |= missing;
		if (async)
			return GRAPHICS_BIND_RESIDENT;

		/*
		 * A synchronous bind returns once the pixels were read, so the
		 * caller may free them: send the stream so far and wait for it.
		 */
		owl_flush_packet();
		dmaKit_wait(DMA_CHANNEL_VIF1, 0);
		return ttransfer | ctransfer;
	}

	if (!async && (ttransfer || ctransfer)) {
		owl_add_end_tag(async_upload_packet, 2);
		owl_add_tag(async_upload_packet, GIF_AD, GIFTAG(1, 1, 0, 0, 0, 1));
		owl_add_tag(async_upload_packet, GS_TEXFLUSH, 0);
		owl_send_packet(async_upload_packet);
	}

	if (async) {
		int upload_id;
		if (!(ttransfer || ctransfer))
			return GRAPHICS_BIND_RESIDENT;

		upload_id = texture_manager_push(tex);
		if (upload_id == GRAPHICS_BIND_ERROR) {
			if (ttransfer)
				tex->Vram = 0;
			if (ctransfer)
				tex->VramClut = 0;
			if (block_created)
				texture_manager_free(tex);
			return GRAPHICS_BIND_ERROR;
		}
		return upload_id;
	}

	return (ttransfer|ctransfer);
}

int texture_manager_bind_rows(GSCONTEXT *gsGlobal, GSSURFACE *tex, bool async,
	int row0, int row1)
{
	return texture_manager_bind_internal(gsGlobal, tex, async, row0, row1, false);
}

//---------------------------------------------------------------------------
int texture_manager_lock(GSSURFACE *tex)
{
	struct SVramBlock * block;

	for (block = __head; block != NULL; block = block->pNext) {
		if(block->tex == tex) {
			block->bLocked = 1;
			return 1;  
		}
	}
	
	return 0;  
}

//---------------------------------------------------------------------------
int texture_manager_unlock(GSSURFACE *tex)
{
	struct SVramBlock * block;

	for (block = __head; block != NULL; block = block->pNext) {
		if(block->tex == tex) {
			block->bLocked = 0;
			return 1;
		}
	}
	
	return 0;  
}

int texture_manager_is_locked(GSSURFACE *tex)
{
	struct SVramBlock * block;

	for (block = __head; block != NULL; block = block->pNext) {
		if(block->tex == tex) {
			return block->bLocked;
		}
	}
	
	return 0;  
}

int texture_manager_lock_and_bind(GSCONTEXT *gsGlobal, GSSURFACE *tex, bool async)
{
	bool is_screen = (tex == &draw_buffer || tex == &display_buffer || tex == &depth_buffer);
	int result = texture_manager_bind_internal(gsGlobal, tex, async, 0, 0, !is_screen);
	
	if (result >= 0 || result == GRAPHICS_BIND_RESIDENT) {
		texture_manager_lock(tex);
	}
	
	return result;
}

int texture_manager_get_locked_count()
{
	struct SVramBlock * block;
	int count = 0;

	for (block = __head; block != NULL; block = block->pNext) {
		if ((block->tex != NULL) && block->bLocked) {
			count++;
		}
	}
	
	return count;
}

unsigned int texture_manager_get_locked_memory()
{
	struct SVramBlock * block;
	unsigned int total = 0;

	for (block = __head; block != NULL; block = block->pNext) {
		if ((block->tex != NULL) && block->bLocked) {
			total += block->iSize;
		}
	}
	
	return total;
}

unsigned int texture_manager_get_unlocked_memory()
{
	struct SVramBlock * block;
	unsigned int total = 0;

	for (block = __head; block != NULL; block = block->pNext) {
		if ((block->tex != NULL) && !block->bLocked) {
			total += block->iSize;
		}
	}
	
	return total;
}

unsigned int texture_manager_used_memory()
{
	struct SVramBlock * block;
	unsigned int total = 0;

	for (block = __head; block != NULL; block = block->pNext) {
		if (block->tex != NULL) {
			total += block->iSize;
		}
	}
	
	return total;
}

/* Main-thread retirement. Linear uploads need only their DMA-read ticket.
 * A marked/started macroblock upload uses standalone PATH3 packets and can
 * still be sampled by queued GS draws: drain those paths before recycling.
 * Unmarked queued uploads are cancelled by free without a global wait. */
static void texture_manager_wait_upload(GSSURFACE *tex)
{
	if (!tex || !tex->UploadGeneration)
		return;
	if (tex->Macroblock) {
        VRAM_COUNT(macroblock_retirements);
		graphics_wait_idle();
		dmaKit_wait(DMA_CHANNEL_GIF, 0);
	} else if (!owl_generation_read(tex->UploadGeneration)) {
        VRAM_COUNT(linear_retirements);
		owl_wait_generation(tex->UploadGeneration);
	}
	tex->UploadGeneration = 0;
}

void texture_manager_invalidate(GSSURFACE *tex)
{
	texture_manager_wait_upload(tex);
	tex->Vram = 0;
	tex->VramClut = 0;
}

//---------------------------------------------------------------------------
void texture_manager_free(GSSURFACE * tex)
{
	struct SVramBlock * block;
	if (!tex)
		return;
	texture_manager_wait_upload(tex);
	/* A surface may already have been evicted: cancel descriptor references
	 * independently of allocator membership. */
	for (int i = 0; i < TEXTURE_UPLOAD_QUEUE_SIZE; i++) {
		if (texture_upload_queue[i] == tex) {
            VRAM_COUNT(queue_cancellations);
			texture_upload_queue[i] = NULL;
        }
	}

	// Locate texture
	for (block = __head; block != NULL; block = block->pNext) {
		if(block->tex == tex) {
			// Free block
			block->tex = NULL;
			block->bLocked = 0;
			_blockMergeFree(block);
			tex->Vram = 0;
			tex->VramClut = 0;
			break;
		}
	}
}

//---------------------------------------------------------------------------
unsigned int texture_manager_uploaded_memory()
{
	return uploaded_bytes_last;
}

/*
 * The VIF MARK that makes the interrupt upload a video texture: the 4
 * quadwords go inside a CNT tag the caller counts (TEXTURE_MARK_QWC).
 */
void texture_manager_add_mark(owl_packet *packet, int texture_id)
{
	if ((unsigned)texture_id < TEXTURE_UPLOAD_QUEUE_SIZE &&
		texture_upload_queue[texture_id])
		texture_upload_queue[texture_id]->UploadGeneration = owl_flush_generation();
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_FLUSH, 0));
	owl_add_uint(packet, VIF_CODE(2, 0, VIF_DIRECT, 0));

	owl_add_tag(packet, GIF_AD, GIFTAG(1, 1, 0, 0, 0, 1));
	owl_add_tag(packet, GIF_NOP, 0);

	owl_add_uint(packet, VIF_CODE(0, 0, VIF_FLUSHA, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 0));
	owl_add_uint(packet, VIF_CODE(texture_id, 0, VIF_MARK, 0));
	owl_add_uint(packet, VIF_CODE(0, 0, VIF_NOP, 1));
}

void texture_manager_nextFrame(GSCONTEXT * gsGlobal)
{
	struct SVramBlock * block;

	int interrupts = DIntr();
	uploaded_bytes_last = uploaded_bytes;
	uploaded_bytes = 0;
	if (interrupts) EIntr();
	evictions_last_frame = vram_evictions - frame_evictions;
	frame_evictions = vram_evictions;
	vram_alloc_warned_frame = false;

	// Register use count
	for(block = __head; block != NULL; block = block->pNext) {
		if(block->tex != NULL) {
			block->iUseCountPrev = block->iUseCount;
			block->iUseCount = 0;
		}
	}
}

void texture_manager_stats_read(AthenaVramStats *out)
{
    if(!out) return;
    memset(out,0,sizeof(*out));
    out->total=4u*1024u*1024u;
    out->initialized=__head!=NULL;
    out->uploaded_bytes_last_frame = uploaded_bytes_last;
    out->partial_runs = partial_runs;
    out->partial_bands_reused = partial_bands_reused;
    out->evictions = vram_evictions;
    out->allocation_failures = vram_failures;
    out->evictions_last_frame = evictions_last_frame;
#if ATHENA_MEMORY_DIAGNOSTICS
    out->diagnostics_enabled=1; out->peak_used=vram_peak;
    out->queue_cancellations=queue_cancellations;
    out->linear_retirements=linear_retirements;
    out->macroblock_retirements=macroblock_retirements;
#endif
    for(struct SVramBlock *b=__head;b;b=b->pNext) {
        out->nodes++;
        GSSURFACE *t=b->tex;
        if(!t) {
            out->free+=b->iSize; out->free_intervals++;
            if(b->iSize>out->largest_block) out->largest_block=b->iSize;
            unsigned pad=align_to_page(b->iStart)-b->iStart;
            unsigned available=pad<=b->iSize?b->iSize-pad:0;
            if(available>out->largest_page_block) out->largest_page_block=available;
            if(out->interval_count<ATHENA_VRAM_INTERVALS)
                out->intervals[out->interval_count++]=(AthenaVramInterval){b->iStart,b->iSize};
            continue;
        }
        bool pending = (t->Vram | t->VramClut) & TRANSFER_REQUEST_MASK;
        pending |= t->UploadGeneration &&
            (t->Macroblock || !owl_generation_read(t->UploadGeneration));
        out->used+=b->iSize;
        if(b->bLocked) out->locked+=b->iSize;
        if(t==main_screen_buffer[DRAW_BUFFER]||t==main_screen_buffer[DISPLAY_BUFFER])
            out->framebuffer+=b->iSize;
        else if(t==main_screen_buffer[DEPTH_BUFFER]) out->depth+=b->iSize;
        else {
            unsigned c=0;
            if(t->Clut) c=athena_vram_surface_size(t->PSM==GS_PSM_T8?16:8,
                t->PSM==GS_PSM_T8?16:2,t->ClutPSM);
            /* Allocator size is authoritative even after mutable dimensions. */
            if(c>b->iSize) c=0;
            out->clut+=c;
            if(!t->Mem && t->PageAligned) out->target+=b->iSize-c;
            else {
                out->texture += b->iSize - c;
                out->allocated_textures++;
                out->resident_textures += !pending;
            }
        }
        if(pending) {
            out->pending_surfaces++;
            void *pointers[2]={t->Mem,t->Clut};
            for(unsigned i=0;i<2;i++) {
                if(!pointers[i] || (i && pointers[i]==pointers[0])) continue;
                int seen=0;
                for(struct SVramBlock *prior=__head;prior!=b;prior=prior->pNext) {
                    GSSURFACE *other=prior->tex;
                    if(other && other->UploadGeneration &&
                       (other->Macroblock || !owl_generation_read(other->UploadGeneration)) &&
                       (pointers[i]==other->Mem || pointers[i]==other->Clut)) { seen=1; break; }
                }
                if(!seen) out->pending_cpu_payload+=i?athena_surface_size(t->PSM==GS_PSM_T8?16:8,
                    t->PSM==GS_PSM_T8?16:2,t->ClutPSM):athena_surface_size(t->Width,t->Height,t->PSM);
            }
        }
    }
    /* IRQ only removes entries; scan without following its borrowed pointer. */
    int enabled=DIntr();
    for(unsigned i=0;i<TEXTURE_UPLOAD_QUEUE_SIZE;i++)
        if(texture_upload_queue[i]) out->queued_uploads++;
    if(enabled) EIntr();
}
