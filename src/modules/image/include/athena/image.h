#ifndef ATHENA_IMAGE_NATIVE_H
#define ATHENA_IMAGE_NATIVE_H

#include <stdbool.h>
#include <stdint.h>

#include <athena/graphics.h>
#include <athena/page_archive.h>

typedef enum AthenaImageStatus {
	ATHENA_IMAGE_STATUS_QUEUED,
	ATHENA_IMAGE_STATUS_LOADING,
	ATHENA_IMAGE_STATUS_DECODED,
	ATHENA_IMAGE_STATUS_UPLOAD_PENDING,
	ATHENA_IMAGE_STATUS_READY,
	ATHENA_IMAGE_STATUS_FAILED,
	ATHENA_IMAGE_STATUS_CANCELLED,
} AthenaImageStatus;

typedef struct AthenaImage {
	char *path;
	GSSURFACE *surface;
	bool delayed;
	bool loaded;
	bool loading;
	bool failed;
	AthenaImageStatus status;
	AthenaImageLoadError error_code;
	char error_stage[16];
	char error_message[96];
	bool owns_surface;
	bool borrowed_pixels;
	void *pixel_owner;
	void (*release_pixel_owner)(void *);
	Color color;
	float width;
	float height;
	float startx;
	float starty;
	float endx;
	float endy;
	float angle;
} AthenaImage;

/*
 * CPU-side result of decoding an image file. Producing one touches only file
 * I/O and heap memory: no QuickJS, texture manager, VRAM or GS state. It is
 * therefore safe to build on a worker thread and hand to the main thread.
 */
typedef struct AthenaImageBuffer {
	uint32_t width;
	uint32_t height;
	uint32_t tbw;
	uint32_t filter;
	uint8_t psm;
	uint8_t clut_psm;
	uint8_t clut_storage_mode;
	uint32_t *mem;
	uint32_t *clut;
	uint32_t bytes;
	AthenaImageLoadError error;
} AthenaImageBuffer;

/* Thread-safe: decodes `path` into CPU memory owned by `buffer`. */
int athena_image_decode(const char *path, AthenaImageBuffer *buffer);
/* Thread-safe: decodes PNG/JPEG/BMP bytes (borrowed for the call, e.g. an
 * image embedded in a .glb) like athena_image_decode(). */
int athena_image_decode_memory(const void *data, size_t size,
	AthenaImageBuffer *buffer);
/* Thread-safe: frees CPU memory still owned by `buffer`. */
void athena_image_buffer_release(AthenaImageBuffer *buffer);
/*
 * Main thread only: moves a decoded buffer into `image`, replacing its
 * surface. Consumes the buffer on success and failure. A failed buffer marks
 * the image as failed without creating a partially initialized surface.
 */
int athena_image_apply_buffer(AthenaImage *image, const char *path,
	AthenaImageBuffer *buffer);
void athena_image_set_failed(AthenaImage *image, const char *path,
	AthenaImageLoadError code);
const char *athena_image_error_code_name(AthenaImageLoadError code);

AthenaImage *athena_image_create(const char *path, bool delayed);
AthenaImage *athena_image_create_ex(const char *path, bool delayed,
	AthenaImageLoadError *error_out, uint32_t *width_out, uint32_t *height_out);
AthenaImage *athena_image_create_empty(bool delayed);
int athena_image_load_path(AthenaImage *image, const char *path);
AthenaImage *athena_image_wrap(GSSURFACE *surface, bool delayed);
/*
 * Wraps an AthenaRenderTarget's VRAM surface as an AthenaImage so it can be
 * drawn with athena_image_draw(), athena_image_draw_list(), etc. The returned
 * image does not own the render target's VRAM: destroy the image before or
 * independently of athena_render_target_destroy().
 */
AthenaImage *athena_image_from_render_target(AthenaRenderTarget *rt);
/*
 * Main thread. T4 packs the low nibble first; T8 uses GS CSM1 palette order.
 * CLUT entries are CT32 RGBA with GS alpha in 0..128. Both pointers must be
 * 128-byte aligned. Pixel capacity includes padding to a 16-byte DMA unit.
 * Failure leaves both buffers with the caller. On success they must stay
 * alive and immutable until destroy, or until begin_update returns for edits
 * in place. Destroy drains any DMA references before returning.
 */
AthenaImage *athena_image_create_indexed_borrowed(unsigned width, unsigned height,
    unsigned bpp, void *pixels, size_t pixels_size, void *clut, size_t clut_size);
/* Retires pending uploads and invalidates an unlocked borrowed image for editing. */
bool athena_image_begin_update(AthenaImage *image);

typedef struct AthenaImagePool AthenaImagePool;
typedef struct {
    unsigned slots, used, peak;
    uint64_t failures;
} AthenaImagePoolStats;

/* Main thread. Reserve at startup. Every slot holds pixel_bytes + a CT32 CLUT. */
AthenaImagePool *athena_image_pool_create(unsigned slots, size_t pixel_bytes);
/* Returns false while images still own slots; retry after destroying them. */
bool athena_image_pool_destroy(AthenaImagePool *pool);
void athena_image_pool_stats(const AthenaImagePool *pool, AthenaImagePoolStats *out);
/* Main thread. Fill surface->Mem/Clut before any draw, then destroy to return the slot.
 * Pool images and decoded pages have partial upload on (athena_image_set_partial_upload). */
AthenaImage *athena_image_pool_acquire(AthenaImagePool *pool, unsigned width,
    unsigned height, unsigned bpp);
/* Main thread. On failure the slot is returned to the pool. */
AthenaPageResult athena_image_pool_decode_page(AthenaImagePool *pool, const void *data,
    size_t size, AthenaImage **out);
/*
 * Main thread. Decodes a page record into one heap block owned by the image
 * and freed by destroy: for pages smaller than the pool's slots, or a pool
 * fallback. Fails with ATHENA_PAGE_MEMORY when that block cannot be reserved.
 */
AthenaPageResult athena_image_decode_page(const void *data, size_t size, AthenaImage **out);
void athena_image_destroy(AthenaImage *image);
bool athena_image_is_loaded(const AthenaImage *image);
void athena_image_refresh_status(AthenaImage *image);
void athena_image_draw(AthenaImage *image, float x, float y, float width,
	float height, float startx, float starty, float endx, float endy,
	float angle, uint32_t color);
/*
 * Sprites of this image in one packet per chunk, through the 2D view: what
 * Image.drawList() and Sprite batches send. Nothing while not loaded.
 */
void athena_image_draw_list(AthenaImage *image, float x, float y,
	prim_tex_sprite *list, int count);
/*
 * A box of w x h at (x, y) from the source rectangle (sx, sy)-(ex, ey) cut in
 * 3x3 by margins in texels: corners keep their size times scale, edges and
 * the center stretch. One packet; `center` false leaves the middle empty.
 */
void athena_image_draw_nine_patch(AthenaImage *image, float x, float y,
	float w, float h, float sx, float sy, float ex, float ey,
	float left, float top, float right, float bottom, float scale,
	bool center, uint32_t color);
/*
 * A textured quad from its corners (top-left, top-right, bottom-left,
 * bottom-right) with a texture coordinate each, as two triangles through
 * the 2D view: for texture rectangles a GS sprite cannot map (turned 90
 * degrees in an atlas). Nothing while not loaded.
 */
void athena_image_draw_quad(AthenaImage *image, const float x[4], const float y[4],
	const float u[4], const float v[4], uint32_t color);
/* Textured Gouraud triangles in one packet per chunk, through the 2D view:
 * rotated sprites and particles without a packet per quad. */
void athena_image_draw_triangles(AthenaImage *image, prim_tex_gouraud_triangle *list, int count);
/* Applies the GS texture function to every packet of this draw. */
void athena_image_draw_triangles_ex(AthenaImage *image, prim_tex_gouraud_triangle *list,
    int count, eColorFunctions function);
bool athena_image_lock(AthenaImage *image);
/*
 * Main thread. With partial upload on, a draw sends to VRAM only the bands of
 * rows it samples, and later draws send the bands still missing: atlases with
 * many sprites per texture upload a fraction of each page. For textures the
 * GS only samples (never a render target) and draws with V inside the
 * image. athena_image_copy_vram_block() first sends the rows it reads and a
 * partial destination whole. Lock and upload still make the whole image resident.
 * Changing it drops the image's VRAM copy. Returns false for no image.
 */
bool athena_image_set_partial_upload(AthenaImage *image, bool on);
/*
 * Main thread only: makes a loaded image resident in VRAM now, and locks it
 * when `lock` is set. On failure the image is marked failed at the "upload"
 * stage. Owned pixels are freed; a borrowed owner stays attached until destroy.
 */
int athena_image_upload(AthenaImage *image, bool lock);
bool athena_image_unlock(AthenaImage *image);
bool athena_image_locked(const AthenaImage *image);
bool athena_image_optimize(AthenaImage *image);
bool athena_image_copy_vram_block(AthenaImage *source, int source_x,
	int source_y, AthenaImage *destination, int destination_x, int destination_y);

#endif
