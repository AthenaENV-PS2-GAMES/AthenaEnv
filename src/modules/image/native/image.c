#include <stdlib.h>
#include <malloc.h>
#include <string.h>

#include <athena/graphics.h>

#include <athena/image.h>

#if defined(ATHENA_MEMORY_DIAGNOSTICS) && ATHENA_MEMORY_DIAGNOSTICS
#define ATHENA_MEMORY_CATEGORY ATHENA_MEM_IMAGE
#include <athena/memory_tags.h>
#endif

static GSSURFACE *image_alloc_surface(bool delayed)
{
	GSSURFACE *surface = malloc(sizeof(*surface));
	if (!surface)
		return NULL;

	if (graphics_surface_init(surface) < 0) {
		free(surface);
		return NULL;
	}

	surface->Delayed = delayed;
	return surface;
}

static void image_release_surface(GSSURFACE *surface, bool borrowed)
{
	if (!surface)
		return;

	graphics_surface_release(surface);
	if (!borrowed) {
		free(surface->Mem);
		free(surface->Clut);
	}
	free(surface);
}

static void image_set_error(AthenaImage *image, AthenaImageLoadError code)
{
	const char *stage = "decode";
	const char *message = "image decoding failed";

	if (!image)
		return;
	switch (code) {
	case ATHENA_IMAGE_LOAD_OPEN:
		stage = "open";
		message = "image file could not be opened";
		break;
	case ATHENA_IMAGE_LOAD_FORMAT:
		stage = "decode";
		message = "unsupported image format";
		break;
	case ATHENA_IMAGE_LOAD_SURFACE:
		stage = "surface";
		message = "image surface could not be created";
		break;
	case ATHENA_IMAGE_LOAD_UPLOAD:
		stage = "upload";
		message = "texture could not be uploaded to VRAM";
		break;
	case ATHENA_IMAGE_LOAD_TOO_LARGE:
		stage = "decode";
		message = "image dimensions exceed the 1024 px texture limit";
		break;
	case ATHENA_IMAGE_LOAD_DECODE:
	default:
		break;
	}
	image->error_code = code;
	strncpy(image->error_stage, stage, sizeof(image->error_stage) - 1);
	image->error_stage[sizeof(image->error_stage) - 1] = '\0';
	strncpy(image->error_message, message, sizeof(image->error_message) - 1);
	image->error_message[sizeof(image->error_message) - 1] = '\0';
}

AthenaImage *athena_image_create_empty(bool delayed)
{
	AthenaImage *image = calloc(1, sizeof(*image));
	if (!image)
		return NULL;

	image->surface = image_alloc_surface(delayed);
	if (!image->surface) {
		free(image);
		return NULL;
	}

	image->owns_surface = true;
	image->delayed = delayed;
	image->status = ATHENA_IMAGE_STATUS_QUEUED;
	image->color = 0x80808080;
	return image;
}

AthenaImage *athena_image_create_ex(const char *path, bool delayed,
	AthenaImageLoadError *error_out, uint32_t *width_out, uint32_t *height_out)
{
	if (error_out)
		*error_out = ATHENA_IMAGE_LOAD_OK;
	if (width_out)
		*width_out = 0;
	if (height_out)
		*height_out = 0;

	AthenaImage *image = athena_image_create_empty(delayed);
	if (!image) {
		if (error_out)
			*error_out = ATHENA_IMAGE_LOAD_SURFACE;
		return NULL;
	}

	if (path) {
		image->path = strdup(path);
		AthenaImageLoadError error = ATHENA_IMAGE_LOAD_OK;
		if (!image->path ||
			load_image_ex(image->surface, path, delayed, &error) < 0) {
			if (!image->path)
				error = ATHENA_IMAGE_LOAD_SURFACE;
			if (error_out)
				*error_out = error;
			if (width_out)
				*width_out = image->surface->Width;
			if (height_out)
				*height_out = image->surface->Height;
			image_set_error(image, error);
			athena_image_destroy(image);
			return NULL;
		}

		image->loaded = true;
		image->status = ATHENA_IMAGE_STATUS_DECODED;
		image->width = (float)image->surface->Width;
		image->height = (float)image->surface->Height;
		image->endx = image->width;
		image->endy = image->height;
	}

	return image;
}

AthenaImage *athena_image_create(const char *path, bool delayed)
{
	return athena_image_create_ex(path, delayed, NULL, NULL, NULL);
}

const char *athena_image_error_code_name(AthenaImageLoadError code)
{
	switch (code) {
	case ATHENA_IMAGE_LOAD_OPEN:
		return "open_failed";
	case ATHENA_IMAGE_LOAD_FORMAT:
		return "unsupported_format";
	case ATHENA_IMAGE_LOAD_SURFACE:
		return "surface_failed";
	case ATHENA_IMAGE_LOAD_UPLOAD:
		return "upload_failed";
	case ATHENA_IMAGE_LOAD_TOO_LARGE:
		return "too_large";
	case ATHENA_IMAGE_LOAD_DECODE:
	default:
		return "decode_failed";
	}
}

void athena_image_set_failed(AthenaImage *image, const char *path,
	AthenaImageLoadError code)
{
	if (!image)
		return;
	if (path) {
		free(image->path);
		image->path = strdup(path);
	}
	image->loaded = false;
	image->loading = false;
	image->failed = true;
	image->status = ATHENA_IMAGE_STATUS_FAILED;
	image_set_error(image, code == ATHENA_IMAGE_LOAD_OK ?
		ATHENA_IMAGE_LOAD_DECODE : code);
}

static uint32_t image_clut_size(uint8_t psm)
{
	if (psm == GS_PSM_T4)
		return athena_surface_size(8, 2, GS_PSM_CT32);
	if (psm == GS_PSM_T8)
		return athena_surface_size(16, 16, GS_PSM_CT32);
	return 0;
}

void athena_image_buffer_release(AthenaImageBuffer *buffer)
{
	if (!buffer)
		return;
	free(buffer->mem);
	free(buffer->clut);
	buffer->mem = NULL;
	buffer->clut = NULL;
	buffer->bytes = 0;
}

/* path, or data/size: one source. */
static int image_decode(const char *path, const void *data, size_t data_size,
	AthenaImageBuffer *buffer)
{
	/*
	 * The format loaders fill a GSSURFACE, but this one is a private
	 * parameter block: it is never registered with the texture manager and
	 * only its CPU fields are read back.
	 */
	GSSURFACE scratch;
	uint32_t size;

	if (!buffer)
		return -1;
	memset(buffer, 0, sizeof(*buffer));
	if (!path && !data) {
		buffer->error = ATHENA_IMAGE_LOAD_OPEN;
		return -1;
	}
	memset(&scratch, 0, sizeof(scratch));
	scratch.PSM = GS_PSM_CT32;
	scratch.ClutPSM = GS_PSM_CT32;
	scratch.Filter = GS_FILTER_NEAREST;
	if ((path ? load_image_ex(&scratch, path, true, &buffer->error) :
		load_image_memory_ex(&scratch, data, data_size, true, &buffer->error)) < 0) {
		free(scratch.Mem);
		free(scratch.Clut);
		if (buffer->error == ATHENA_IMAGE_LOAD_OK)
			buffer->error = ATHENA_IMAGE_LOAD_DECODE;
		return -1;
	}
	size = athena_surface_size(scratch.Width, scratch.Height, scratch.PSM);
	if (!scratch.Mem || scratch.Width == 0 || scratch.Height == 0 ||
		size == UINT32_MAX ||
		((scratch.PSM == GS_PSM_T4 || scratch.PSM == GS_PSM_T8) &&
			!scratch.Clut)) {
		free(scratch.Mem);
		free(scratch.Clut);
		buffer->error = ATHENA_IMAGE_LOAD_DECODE;
		return -1;
	}
	buffer->width = scratch.Width;
	buffer->height = scratch.Height;
	buffer->tbw = scratch.TBW;
	buffer->filter = scratch.Filter;
	buffer->psm = scratch.PSM;
	buffer->clut_psm = scratch.ClutPSM;
	buffer->clut_storage_mode = scratch.ClutStorageMode;
	buffer->mem = scratch.Mem;
	buffer->clut = scratch.Clut;
	buffer->bytes = size + (scratch.Clut ? image_clut_size(scratch.PSM) : 0);
	buffer->error = ATHENA_IMAGE_LOAD_OK;
	return 0;
}

int athena_image_decode(const char *path, AthenaImageBuffer *buffer)
{
	if (!path) {
		if (buffer) {
			memset(buffer, 0, sizeof(*buffer));
			buffer->error = ATHENA_IMAGE_LOAD_OPEN;
		}
		return -1;
	}
	return image_decode(path, NULL, 0, buffer);
}

int athena_image_decode_memory(const void *data, size_t size,
	AthenaImageBuffer *buffer)
{
	return image_decode(NULL, data, size, buffer);
}

int athena_image_apply_buffer(AthenaImage *image, const char *path,
	AthenaImageBuffer *buffer)
{
	GSSURFACE *surface;
	char *new_path = NULL;

	if (!image || !buffer) {
		athena_image_buffer_release(buffer);
		return -1;
	}
	if (buffer->error != ATHENA_IMAGE_LOAD_OK || !buffer->mem) {
		AthenaImageLoadError code = buffer->error;
		athena_image_buffer_release(buffer);
		athena_image_set_failed(image, path, code);
		return -1;
	}
	if (image->borrowed_pixels || (image->surface && graphics_surface_is_locked(image->surface))) {
		athena_image_buffer_release(buffer);
		athena_image_set_failed(image, path, ATHENA_IMAGE_LOAD_SURFACE);
		return -1;
	}
	surface = image_alloc_surface(image->delayed);
	if (path)
		new_path = strdup(path);
	if (!surface || (path && !new_path)) {
		free(surface);
		free(new_path);
		athena_image_buffer_release(buffer);
		athena_image_set_failed(image, path, ATHENA_IMAGE_LOAD_SURFACE);
		return -1;
	}
	surface->Width = buffer->width;
	surface->Height = buffer->height;
	surface->TBW = buffer->tbw;
	surface->Filter = buffer->filter;
	surface->PSM = buffer->psm;
	surface->ClutPSM = buffer->clut_psm;
	surface->ClutStorageMode = buffer->clut_storage_mode;
	surface->Mem = buffer->mem;
	surface->Clut = buffer->clut;
	buffer->mem = NULL;
	buffer->clut = NULL;
	buffer->bytes = 0;

	if (image->owns_surface)
		image_release_surface(image->surface, image->borrowed_pixels);
	image->surface = surface;
	image->owns_surface = true;
	free(image->path);
	image->path = new_path;
	image->loaded = true;
	image->loading = false;
	image->failed = false;
	image->status = ATHENA_IMAGE_STATUS_DECODED;
	image->error_code = ATHENA_IMAGE_LOAD_OK;
	image->error_stage[0] = '\0';
	image->error_message[0] = '\0';
	image->width = (float)surface->Width;
	image->height = (float)surface->Height;
	image->startx = 0.0f;
	image->starty = 0.0f;
	image->endx = image->width;
	image->endy = image->height;
	image->angle = 0.0f;
	image->color = 0x80808080;
	return 0;
}

int athena_image_load_path(AthenaImage *image, const char *path)
{
	AthenaImageBuffer buffer;

	if (!image || !image->surface || image->borrowed_pixels || !path ||
		graphics_surface_is_locked(image->surface))
		return -1;
	athena_image_decode(path, &buffer);
	return athena_image_apply_buffer(image, path, &buffer);
}

AthenaImage *athena_image_wrap(GSSURFACE *surface, bool delayed)
{
	AthenaImage *image;

	if (!surface)
		return NULL;

	image = calloc(1, sizeof(*image));
	if (!image)
		return NULL;

	image->surface = surface;
	image->owns_surface = false;
	image->delayed = delayed;
	image->loaded = true;
	image->status = ATHENA_IMAGE_STATUS_READY;
	image->width = (float)surface->Width;
	image->height = (float)surface->Height;
	image->endx = image->width;
	image->endy = image->height;
	image->color = 0x80808080;
	return image;
}

AthenaImage *athena_image_from_render_target(AthenaRenderTarget *rt)
{
	GSSURFACE *surface = athena_render_target_surface(rt);

	if (!surface)
		return NULL;
	return athena_image_wrap(surface, false);
}

AthenaImage *athena_image_create_indexed_borrowed(unsigned width, unsigned height,
	unsigned bpp, void *pixels, size_t pixels_size, void *clut, size_t clut_size)
{
	if (!width || width > 1024 || !height || height > 1024 ||
		(bpp != 4 && bpp != 8) || (bpp == 4 && width % 2) || !pixels || !clut ||
		(((uintptr_t)pixels | (uintptr_t)clut) & 127))
		return NULL;

	unsigned psm = bpp == 4 ? GS_PSM_T4 : GS_PSM_T8;
	size_t bytes = athena_surface_size(width, height, psm);
	if (pixels_size < ((bytes + 15) & ~(size_t)15) || clut_size != image_clut_size(psm))
		return NULL;

	AthenaImage *image = athena_image_create_empty(true);
	if (!image)
		return NULL;
	GSSURFACE *surface = image->surface;
	surface->Width = width;
	surface->Height = height;
	surface->PSM = psm;
	surface->Mem = pixels;
	surface->Clut = clut;
	athena_calculate_tbw(surface);
	image->borrowed_pixels = true;
	image->width = image->endx = width;
	image->height = image->endy = height;
	image->loaded = true;
	image->status = ATHENA_IMAGE_STATUS_DECODED;
	return image;
}

bool athena_image_begin_update(AthenaImage *image)
{
	if (!athena_image_is_loaded(image) || !image->borrowed_pixels ||
		graphics_surface_is_locked(image->surface))
		return false;
	graphics_surface_release(image->surface);
	image->status = ATHENA_IMAGE_STATUS_DECODED;
	return true;
}

void athena_image_destroy(AthenaImage *image)
{
	if (!image)
		return;

	if (image->owns_surface)
		image_release_surface(image->surface, image->borrowed_pixels);
	if (image->release_pixel_owner)
		image->release_pixel_owner(image->pixel_owner);
	free(image->path);
	free(image);
}

bool athena_image_is_loaded(const AthenaImage *image)
{
	return image && image->loaded && image->surface;
}

void athena_image_refresh_status(AthenaImage *image)
{
	if (!image || !image->surface || !image->loaded)
		return;
	if (image->surface->Vram & GRAPHICS_TRANSFER_REQUEST_MASK ||
		image->surface->VramClut & GRAPHICS_TRANSFER_REQUEST_MASK) {
		image->status = ATHENA_IMAGE_STATUS_UPLOAD_PENDING;
	} else if (image->status == ATHENA_IMAGE_STATUS_UPLOAD_PENDING ||
		(image->status == ATHENA_IMAGE_STATUS_DECODED &&
			image->surface->Vram != 0)) {
		image->status = ATHENA_IMAGE_STATUS_READY;
	}
}

void athena_image_draw(AthenaImage *image, float x, float y, float width,
	float height, float startx, float starty, float endx, float endy,
	float angle, uint32_t color)
{
	if (!athena_image_is_loaded(image))
		return;
	if (image->delayed && image->status == ATHENA_IMAGE_STATUS_DECODED)
		image->status = ATHENA_IMAGE_STATUS_UPLOAD_PENDING;

	if (angle != 0.0f) {
		draw_image_rotate(image->surface, x, y, width, height,
			startx, starty, endx, endy, angle, color);
	} else {
		draw_image(image->surface, x, y, width, height,
			startx, starty, endx, endy, color);
	}
}

void athena_image_draw_list(AthenaImage *image, float x, float y,
	prim_tex_sprite *list, int count)
{
	if (!athena_image_is_loaded(image) || count <= 0)
		return;
	if (image->delayed && image->status == ATHENA_IMAGE_STATUS_DECODED)
		image->status = ATHENA_IMAGE_STATUS_UPLOAD_PENDING;
	draw_image_list(image->surface, x, y, list, count);
}

void athena_image_draw_nine_patch(AthenaImage *image, float x, float y,
	float w, float h, float sx, float sy, float ex, float ey,
	float left, float top, float right, float bottom, float scale,
	bool center, uint32_t color)
{
	prim_tex_sprite list[9];
	float dl = left * scale, dt = top * scale;
	float dr = right * scale, db = bottom * scale;
	float xs[4], ys[4], us[4], vs[4];
	int count = 0;

	if (!athena_image_is_loaded(image) || w <= 0.0f || h <= 0.0f)
		return;
	/* Margins larger than the box shrink together, so the corners never overlap. */
	if (dl + dr > w) {
		float k = w / (dl + dr);
		dl *= k;
		dr *= k;
	}
	if (dt + db > h) {
		float k = h / (dt + db);
		dt *= k;
		db *= k;
	}
	xs[0] = x;          xs[1] = x + dl;         xs[2] = x + w - dr;     xs[3] = x + w;
	ys[0] = y;          ys[1] = y + dt;         ys[2] = y + h - db;     ys[3] = y + h;
	us[0] = sx;         us[1] = sx + left;      us[2] = ex - right;     us[3] = ex;
	vs[0] = sy;         vs[1] = sy + top;       vs[2] = ey - bottom;    vs[3] = ey;

	for (int row = 0; row < 3; row++) {
		for (int col = 0; col < 3; col++) {
			prim_tex_sprite *s;
			float cw = xs[col + 1] - xs[col], ch = ys[row + 1] - ys[row];

			if (cw <= 0.0f || ch <= 0.0f || (!center && row == 1 && col == 1))
				continue;
			s = &list[count++];
			s->x = xs[col];
			s->y = ys[row];
			s->w = cw;
			s->h = ch;
			s->u1 = us[col];
			s->v1 = vs[row];
			s->u2 = us[col + 1];
			s->v2 = vs[row + 1];
			s->rgba = color;
		}
	}
	athena_image_draw_list(image, 0.0f, 0.0f, list, count);
}

void athena_image_draw_quad(AthenaImage *image, const float x[4], const float y[4],
	const float u[4], const float v[4], uint32_t color)
{
	/* Top-left, top-right, bottom-left, bottom-right: two triangles. */
	prim_tex_gouraud_triangle triangles[2] = {
		{ x[0], y[0], u[0], v[0], color, x[1], y[1], u[1], v[1], color,
			x[2], y[2], u[2], v[2], color },
		{ x[1], y[1], u[1], v[1], color, x[3], y[3], u[3], v[3], color,
			x[2], y[2], u[2], v[2], color },
	};

	if (!athena_image_is_loaded(image))
		return;
	if (image->delayed && image->status == ATHENA_IMAGE_STATUS_DECODED)
		image->status = ATHENA_IMAGE_STATUS_UPLOAD_PENDING;
	draw_tex_triangle_gouraud_list(image->surface, 0.0f, 0.0f, triangles, 2);
}

void athena_image_draw_triangles(AthenaImage *image, prim_tex_gouraud_triangle *list, int count)
{
	athena_image_draw_triangles_ex(image, list, count, COLOR_MODULATE);
}

void athena_image_draw_triangles_ex(AthenaImage *image, prim_tex_gouraud_triangle *list,
	int count, eColorFunctions function)
{
	if (!athena_image_is_loaded(image) || count <= 0 || (unsigned)function > COLOR_HIGHLIGHT2)
		return;
	if (image->delayed && image->status == ATHENA_IMAGE_STATUS_DECODED)
		image->status = ATHENA_IMAGE_STATUS_UPLOAD_PENDING;
	draw_tex_triangle_gouraud_list_ex(image->surface, 0.0f, 0.0f, list, count, function);
}

bool athena_image_set_partial_upload(AthenaImage *image, bool on)
{
	if (!image || !image->surface)
		return false;
	if (image->surface->PartialUpload != on) {
		/* The resident bands were tracked for the old mode. */
		graphics_surface_invalidate(image->surface);
		image->surface->PartialUpload = on;
	}
	return true;
}

bool athena_image_lock(AthenaImage *image)
{
	int result;

	if (!athena_image_is_loaded(image))
		return false;
	if (graphics_surface_is_locked(image->surface))
		return true;

	/*
	 * Locking must leave the texture resident. The synchronous bind returns
	 * once the upload was sent: a video texture's asynchronous bind would
	 * only queue a MARK upload that the draws of a locked texture never
	 * emit.
	 */
	result = graphics_surface_bind_sync(image->surface);
	if (result == GRAPHICS_BIND_ERROR)
		return false;

	result = graphics_surface_lock(image->surface);
	if (result != 0)
		image->status = ATHENA_IMAGE_STATUS_READY;
	return result != 0;
}

int athena_image_upload(AthenaImage *image, bool lock)
{
	GSSURFACE *surface;

	if (!athena_image_is_loaded(image))
		return -1;
	if (lock ? athena_image_lock(image) :
		graphics_surface_bind_sync(image->surface) != GRAPHICS_BIND_ERROR) {
		image->status = ATHENA_IMAGE_STATUS_READY;
		return 0;
	}
	/*
	 * VRAM could not hold the texture. The failed image keeps no pixels, so
	 * a large texture does not also stay pinned in CPU memory.
	 */
	surface = image->surface;
	if (image->owns_surface && !graphics_surface_is_locked(surface)) {
		graphics_surface_release(surface);
		if (!image->borrowed_pixels) {
			free(surface->Mem);
			free(surface->Clut);
		}
		surface->Mem = NULL;
		surface->Clut = NULL;
	}
	athena_image_set_failed(image, NULL, ATHENA_IMAGE_LOAD_UPLOAD);
	return -1;
}

bool athena_image_unlock(AthenaImage *image)
{
	if (!athena_image_is_loaded(image))
		return false;
	return graphics_surface_unlock(image->surface) != 0;
}

bool athena_image_locked(const AthenaImage *image)
{
	return athena_image_is_loaded(image) &&
		graphics_surface_is_locked(image->surface);
}

bool athena_image_optimize(AthenaImage *image)
{
	if (!athena_image_is_loaded(image) || !image->owns_surface ||
		image->surface->PSM != GS_PSM_CT24)
		return false;
	if (graphics_surface_is_locked(image->surface))
		return false;

	athena_texture_optimize(image->surface);
	return image->surface->PSM == GS_PSM_CT16S;
}

bool athena_image_copy_vram_block(AthenaImage *source, int source_x,
	int source_y, AthenaImage *destination, int destination_x, int destination_y)
{
	if (!athena_image_is_loaded(source) || !athena_image_is_loaded(destination))
		return false;

	return graphics_surface_copy_block(source->surface, source_x, source_y,
		destination->surface, destination_x, destination_y) == 0;
}

void athena_image_set_dimensions(AthenaImage *image, float width, float height)
{
	if (!image)
		return;
	image->width = width;
	image->height = height;
}

void athena_image_set_src_rect(AthenaImage *image, float startx, float starty,
	float endx, float endy)
{
	if (!image)
		return;
	image->startx = startx;
	image->starty = starty;
	image->endx = endx;
	image->endy = endy;
}

void athena_image_set_angle(AthenaImage *image, float angle)
{
	if (image)
		image->angle = angle;
}

void athena_image_set_color(AthenaImage *image, Color color)
{
	if (image)
		image->color = color;
}

void athena_image_set_filter(AthenaImage *image, uint32_t filter)
{
	if (athena_image_is_loaded(image))
		image->surface->Filter = filter;
}
