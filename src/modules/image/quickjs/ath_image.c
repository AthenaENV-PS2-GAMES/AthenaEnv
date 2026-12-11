#include <stdint.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <math.h>

#include <ath_env.h>
#include <athena/graphics.h>

#include <athena/image.h>
#include <athena/js/image.h>

#if defined(ATHENA_MEMORY_DIAGNOSTICS) && ATHENA_MEMORY_DIAGNOSTICS
#define ATHENA_MEMORY_CATEGORY ATHENA_MEM_IMAGE
#include <athena/memory_tags.h>
#endif

static JSClassID image_class_id;

static AthenaImage *image_this(JSContext *ctx, JSValueConst value)
{
	return JS_GetOpaque2(ctx, value, image_class_id);
}

AthenaImage *athena_image_from_value(JSContext *ctx, JSValueConst value)
{
	return image_this(ctx, value);
}

AthenaImage *athena_image_peek(JSValueConst value)
{
	return JS_GetOpaque(value, image_class_id);
}

JSValue athena_image_to_value(JSContext *ctx, AthenaImage *image)
{
	JSValue object = JS_NewObjectClass(ctx, image_class_id);
	if (JS_IsException(object))
		return object;
	JS_SetOpaque(object, image);
	return object;
}

static int image_argc(JSContext *ctx, int argc, int minimum, int maximum,
	const char *name)
{
	if (argc < minimum || argc > maximum) {
		if (minimum == maximum)
			JS_ThrowTypeError(ctx, "%s expects exactly %d arguments",
				name, minimum);
		else
			JS_ThrowTypeError(ctx, "%s expects between %d and %d arguments",
				name, minimum, maximum);
		return 0;
	}
	return 1;
}

static uint32_t image_size(const AthenaImage *image)
{
	if (!image || !image->surface || !image->surface->Width ||
		!image->surface->Height)
		return 0;
	{
		uint32_t size = athena_surface_size(image->surface->Width,
			image->surface->Height, image->surface->PSM);
		return size == UINT32_MAX ? 0 : size;
	}
}

static void image_update_ready(AthenaImage *image)
{
	uint32_t size;

	if (!image || !image->surface)
		return;

	size = image_size(image);
	image->loaded = image->surface->Mem != NULL &&
		image->surface->Width > 0 &&
		image->surface->Height > 0 &&
		size > 0 &&
		size != UINT32_MAX &&
		((image->surface->PSM != GS_PSM_T4 &&
		  image->surface->PSM != GS_PSM_T8) ||
		 image->surface->Clut != NULL);
}

/*
 * A borrowed Image (athena_image_wrap, e.g. Video.frame) draws a surface its
 * owner keeps writing to and frees. Its storage must not be replaced here.
 */
static int image_check_owned(JSContext *ctx, const AthenaImage *image)
{
	if (!image->owns_surface || image->borrowed_pixels) {
		JS_ThrowTypeError(ctx, "cannot change the storage of a borrowed Image");
		return 0;
	}
	return 1;
}

static int image_invalidate_storage(JSContext *ctx, AthenaImage *image)
{
	if (!image || !image->surface)
		return 0;
	if (!image_check_owned(ctx, image))
		return 0;
	if (graphics_surface_is_locked(image->surface)) {
		JS_ThrowTypeError(ctx, "cannot change a locked Image");
		return 0;
	}

	graphics_surface_release(image->surface);
	free(image->surface->Mem);
	free(image->surface->Clut);
	image->surface->Mem = NULL;
	image->surface->Clut = NULL;
	image->surface->Vram = 0;
	image->surface->VramClut = 0;
	image->loaded = false;
	return 1;
}

static int image_float_valid(float value, int nonnegative)
{
	return isfinite(value) && (!nonnegative || value >= 0.0f);
}

static int image_set_buffer(JSContext *ctx, AthenaImage *image,
	JSValueConst value, uint32_t **destination, uint32_t size,
	const char *name)
{
	size_t source_size;
	uint8_t *source = JS_GetArrayBuffer(ctx, &source_size, value);
	uint32_t *copy;

	if (!image_check_owned(ctx, image))
		return 0;
	if (!source)
		return 0;
	if (source_size != size) {
		JS_ThrowRangeError(ctx, "%s must contain exactly %lu bytes", name,
			(unsigned long)size);
		return 0;
	}

	/* The public buffer contains payload only; DMA_REF reads complete QWs. */
	size_t capacity = ((size_t)size + 15) & ~(size_t)15;
	copy = memalign(128, capacity);
	if (!copy) {
		JS_ThrowOutOfMemory(ctx);
		return 0;
	}
	memset(copy, 0, capacity);
	memcpy(copy, source, size);
	/* Retire the previous DMA source before replacing its storage. */
	graphics_surface_release(image->surface);
	free(*destination);
	*destination = copy;
	return 1;
}

static void image_finalizer(JSRuntime *rt, JSValue value)
{
	AthenaImage *image = JS_GetOpaque(value, image_class_id);
	if (image) {
		athena_image_destroy(image);
		JS_SetOpaque(value, NULL);
	}
}

static int image_parse_options(JSContext *ctx, JSValueConst value,
	bool *delayed)
{
	JSValue delayed_value;

	if (!JS_IsObject(value) || JS_IsArray(ctx, value))
		return JS_ThrowTypeError(ctx, "Image options must be an object");

	delayed_value = JS_GetPropertyStr(ctx, value, "delayed");
	if (JS_IsException(delayed_value))
		return 0;
	if (!JS_IsUndefined(delayed_value)) {
		if (!JS_IsBool(delayed_value)) {
			JS_FreeValue(ctx, delayed_value);
			JS_ThrowTypeError(ctx, "Image options.delayed must be a boolean");
			return 0;
		}
		*delayed = JS_ToBool(ctx, delayed_value) != 0;
	}
	JS_FreeValue(ctx, delayed_value);
	return 1;
}

static JSValue image_constructor(JSContext *ctx, JSValueConst new_target,
	int argc, JSValueConst *argv)
{
	AthenaImage *image;
	JSValue prototype, object;
	const char *path = NULL;
	bool delayed = true;
	int options_index = -1;

	if (!image_argc(ctx, argc, 0, 2, "Image"))
		return JS_EXCEPTION;
	if (argc >= 1 && JS_IsObject(argv[0]) && !JS_IsArray(ctx, argv[0]))
		options_index = 0;
	else if (argc >= 1 && !JS_IsUndefined(argv[0])) {
		path = JS_ToCString(ctx, argv[0]);
		if (!path)
			return JS_EXCEPTION;
	}
	if (argc == 2) {
		if (options_index != -1) {
			if (!JS_IsUndefined(argv[1]))
				return JS_ThrowTypeError(ctx,
					"Image accepts either options or path plus options");
		} else {
			options_index = 1;
		}
	}
	if (options_index != -1 &&
		!image_parse_options(ctx, argv[options_index], &delayed)) {
		if (path)
			JS_FreeCString(ctx, path);
		return JS_EXCEPTION;
	}

	AthenaImageLoadError load_error = ATHENA_IMAGE_LOAD_OK;
	uint32_t fail_w = 0, fail_h = 0;

	image = path ? athena_image_create_ex(path, delayed, &load_error, &fail_w, &fail_h) :
		athena_image_create_empty(delayed);
	if (!image && load_error != ATHENA_IMAGE_LOAD_TOO_LARGE &&
		load_error != ATHENA_IMAGE_LOAD_OPEN &&
		load_error != ATHENA_IMAGE_LOAD_FORMAT) {
		/*
		 * Pixels live outside the JavaScript heap, so the collector does not
		 * see them: garbage images in reference cycles may be what is
		 * holding the memory. Collect and try once more.
		 */
		JS_RunGC(JS_GetRuntime(ctx));
		image = path ? athena_image_create_ex(path, delayed, &load_error, &fail_w, &fail_h) :
			athena_image_create_empty(delayed);
	}
	if (!image) {
		const char *code_name = athena_image_error_code_name(
			load_error == ATHENA_IMAGE_LOAD_OK ? ATHENA_IMAGE_LOAD_SURFACE : load_error);
		if (path && load_error == ATHENA_IMAGE_LOAD_TOO_LARGE) {
			JS_ThrowInternalError(ctx,
				"failed to create Image from '%s': %ux%u exceeds the 1024 px texture limit",
				path, (unsigned)fail_w, (unsigned)fail_h);
		} else if (path && load_error == ATHENA_IMAGE_LOAD_OPEN) {
			JS_ThrowInternalError(ctx,
				"failed to create Image from '%s': file could not be opened", path);
		} else if (path && load_error == ATHENA_IMAGE_LOAD_FORMAT) {
			JS_ThrowInternalError(ctx,
				"failed to create Image from '%s': unsupported image format", path);
		} else if (path) {
			JS_ThrowInternalError(ctx,
				"failed to create Image from '%s' (%s)", path, code_name);
		} else {
			JS_ThrowInternalError(ctx, "failed to create Image (%s)", code_name);
		}
		JSValue err = JS_GetException(ctx);
		JS_SetPropertyStr(ctx, err, "code", JS_NewString(ctx, code_name));
		if (path) {
			JS_SetPropertyStr(ctx, err, "path", JS_NewString(ctx, path));
			JS_FreeCString(ctx, path);
		}
		if (load_error == ATHENA_IMAGE_LOAD_TOO_LARGE) {
			JS_SetPropertyStr(ctx, err, "width", JS_NewUint32(ctx, fail_w));
			JS_SetPropertyStr(ctx, err, "height", JS_NewUint32(ctx, fail_h));
		}
		return JS_Throw(ctx, err);
	}
	if (path)
		JS_FreeCString(ctx, path);

	prototype = JS_GetPropertyStr(ctx, new_target, "prototype");
	if (JS_IsException(prototype)) {
		athena_image_destroy(image);
		return JS_EXCEPTION;
	}
	object = JS_NewObjectProtoClass(ctx, prototype, image_class_id);
	JS_FreeValue(ctx, prototype);
	if (JS_IsException(object)) {
		athena_image_destroy(image);
		return JS_EXCEPTION;
	}
	JS_SetOpaque(object, image);
	return object;
}

static JSValue image_ready(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	return JS_NewBool(ctx, athena_image_is_loaded(image_this(ctx, this_val)));
}

static JSValue image_loading(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	return JS_NewBool(ctx, image && image->loading);
}

static JSValue image_failed(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	return JS_NewBool(ctx, image && image->failed);
}

static JSValue image_status(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);

	if (!image)
		return JS_EXCEPTION;
	athena_image_refresh_status(image);
	switch (image->status) {
	case ATHENA_IMAGE_STATUS_LOADING:
		return JS_NewString(ctx, "loading");
	case ATHENA_IMAGE_STATUS_READY:
		return JS_NewString(ctx, "ready");
	case ATHENA_IMAGE_STATUS_DECODED:
		return JS_NewString(ctx, "decoded");
	case ATHENA_IMAGE_STATUS_UPLOAD_PENDING:
		return JS_NewString(ctx, "upload_pending");
	case ATHENA_IMAGE_STATUS_FAILED:
		return JS_NewString(ctx, "failed");
	case ATHENA_IMAGE_STATUS_CANCELLED:
		return JS_NewString(ctx, "cancelled");
	case ATHENA_IMAGE_STATUS_QUEUED:
	default:
		return JS_NewString(ctx, "queued");
	}
}

JSValue athena_image_error_value(JSContext *ctx, const AthenaImage *image,
	const char *path)
{
	JSValue error = JS_NewObject(ctx);

	if (JS_IsException(error))
		return error;
	if (path)
		JS_SetPropertyStr(ctx, error, "path", JS_NewString(ctx, path));
	JS_SetPropertyStr(ctx, error, "code",
		JS_NewString(ctx, athena_image_error_code_name(image->error_code)));
	JS_SetPropertyStr(ctx, error, "stage",
		JS_NewString(ctx, image->error_stage));
	JS_SetPropertyStr(ctx, error, "message",
		JS_NewString(ctx, image->error_message));
	return error;
}

static JSValue image_error(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);

	if (!image)
		return JS_EXCEPTION;
	if (!image->failed)
		return JS_UNDEFINED;
	return athena_image_error_value(ctx, image, image->path);
}

static JSValue image_free(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	if (image) {
		athena_image_destroy(image);
		JS_SetOpaque(this_val, NULL);
	}
	return JS_UNDEFINED;
}

/*
 * Option names of draw() and drawList(), as atoms made once per runtime:
 * JS_GetPropertyStr() would turn each name into an atom again on every call.
 */
enum {
	ATOM_WIDTH, ATOM_HEIGHT, ATOM_STARTX, ATOM_STARTY, ATOM_ENDX, ATOM_ENDY,
	ATOM_ANGLE, ATOM_COLOR, ATOM_X, ATOM_Y, ATOM_FIRST, ATOM_COUNT,
	ATOM_FLIPX, ATOM_FLIPY, ATOM_CORNER, ATOM_LEFT, ATOM_TOP, ATOM_RIGHT,
	ATOM_BOTTOM, ATOM_SCALE, ATOM_CENTER, ATOM_ORIGINX, ATOM_ORIGINY,
	ATOM_BLENDMODE, ATOM_TOTAL
};
static const char *const image_atom_names[ATOM_TOTAL] = {
	"width", "height", "startx", "starty", "endx", "endy",
	"angle", "color", "x", "y", "first", "count",
	"flipX", "flipY", "corner", "left", "top", "right", "bottom", "scale",
	"center", "originX", "originY", "blendMode",
};
static JSAtom image_atoms[ATOM_TOTAL];
/* Atoms belong to one runtime: other runtimes (os.Worker) look names up. */
static JSRuntime *image_atoms_runtime;

static JSValue image_get_option(JSContext *ctx, JSValueConst options, int atom)
{
	if (JS_GetRuntime(ctx) == image_atoms_runtime)
		return JS_GetProperty(ctx, options, image_atoms[atom]);
	return JS_GetPropertyStr(ctx, options, image_atom_names[atom]);
}

/* Reads an optional float option into target; 0 on exception. */
static int image_option_float(JSContext *ctx, JSValueConst options, int atom,
	float *target)
{
	JSValue value = image_get_option(ctx, options, atom);
	int ok = 1;

	if (JS_IsException(value))
		return 0;
	if (!JS_IsUndefined(value) && JS_ToFloat32(ctx, target, value))
		ok = 0;
	JS_FreeValue(ctx, value);
	return ok;
}

/*
 * Like image_option_float(), telling whether the option was given. No NAN
 * sentinel: the runtime builds with finite-math, where isnan() is always false.
 */
static int image_option_float_set(JSContext *ctx, JSValueConst options, int atom,
	float *target, int *present)
{
	JSValue value = image_get_option(ctx, options, atom);
	int ok = 1;

	if (JS_IsException(value))
		return 0;
	if (!JS_IsUndefined(value)) {
		ok = !JS_ToFloat32(ctx, target, value);
		*present = ok;
	}
	JS_FreeValue(ctx, value);
	return ok;
}

static int image_option_bool(JSContext *ctx, JSValueConst options, int atom,
	int *target)
{
	JSValue value = image_get_option(ctx, options, atom);

	if (JS_IsException(value))
		return 0;
	if (!JS_IsUndefined(value))
		*target = JS_ToBool(ctx, value);
	JS_FreeValue(ctx, value);
	return 1;
}

static int image_option_uint(JSContext *ctx, JSValueConst options, int atom,
	uint32_t *target)
{
	JSValue value = image_get_option(ctx, options, atom);
	int ok = 1;

	if (JS_IsException(value))
		return 0;
	if (!JS_IsUndefined(value) && JS_ToUint32(ctx, target, value))
		ok = 0;
	JS_FreeValue(ctx, value);
	return ok;
}

static int image_option_int_set(JSContext *ctx, JSValueConst options, int atom,
	int32_t *target, int *present)
{
	JSValue value = image_get_option(ctx, options, atom);
	int ok = 1;

	if (JS_IsException(value))
		return 0;
	if (!JS_IsUndefined(value)) {
		ok = !JS_ToInt32(ctx, target, value);
		*present = ok;
	}
	JS_FreeValue(ctx, value);
	return ok;
}

static JSValue image_draw(JSContext *ctx, JSValueConst this_val, int argc,
	JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	float x, y, width, height, startx, starty, endx, endy, angle;
	uint32_t color;
	int flip_x = 0, flip_y = 0;
	float origin_x = 0.0f, origin_y = 0.0f;
	int has_origin_x = 0, has_origin_y = 0;
	int32_t blend_mode = ATHENA_BLEND_ALPHA;
	int has_blend = 0;

	if (!image_argc(ctx, argc, 2, 3, "Image.draw"))
		return JS_EXCEPTION;
	if (!athena_image_is_loaded(image))
		return JS_ThrowInternalError(ctx, "image is not loaded");
	if (JS_ToFloat32(ctx, &x, argv[0]) || JS_ToFloat32(ctx, &y, argv[1]))
		return JS_EXCEPTION;
	if (!image_float_valid(x, 0) || !image_float_valid(y, 0))
		return JS_ThrowRangeError(ctx, "Image.draw coordinates must be finite");

	width = image->width;
	height = image->height;
	startx = image->startx;
	starty = image->starty;
	endx = image->endx;
	endy = image->endy;
	angle = image->angle;
	color = image->color;

	if (argc == 3) {
		JSValueConst options = argv[2];
		if (!JS_IsObject(options) || JS_IsArray(ctx, options))
			return JS_ThrowTypeError(ctx, "Image.draw options must be an object");
		if (!image_option_float(ctx, options, ATOM_WIDTH, &width) ||
			!image_option_float(ctx, options, ATOM_HEIGHT, &height) ||
			!image_option_float(ctx, options, ATOM_STARTX, &startx) ||
			!image_option_float(ctx, options, ATOM_STARTY, &starty) ||
			!image_option_float(ctx, options, ATOM_ENDX, &endx) ||
			!image_option_float(ctx, options, ATOM_ENDY, &endy) ||
			!image_option_float(ctx, options, ATOM_ANGLE, &angle) ||
			!image_option_uint(ctx, options, ATOM_COLOR, &color) ||
			!image_option_bool(ctx, options, ATOM_FLIPX, &flip_x) ||
			!image_option_bool(ctx, options, ATOM_FLIPY, &flip_y) ||
			!image_option_float_set(ctx, options, ATOM_ORIGINX, &origin_x, &has_origin_x) ||
			!image_option_float_set(ctx, options, ATOM_ORIGINY, &origin_y, &has_origin_y) ||
			!image_option_int_set(ctx, options, ATOM_BLENDMODE, &blend_mode, &has_blend))
			return JS_EXCEPTION;
	}
	if (has_blend && (blend_mode < ATHENA_BLEND_ALPHA || blend_mode > ATHENA_BLEND_REPLACE))
		return JS_ThrowRangeError(ctx, "Image.draw blendMode must be a Screen.BLEND_* constant");

	if (!image_float_valid(width, 1) || !image_float_valid(height, 1) ||
		!image_float_valid(startx, 1) || !image_float_valid(starty, 1) ||
		!image_float_valid(endx, 1) || !image_float_valid(endy, 1) ||
		!image_float_valid(angle, 0))
		return JS_ThrowRangeError(ctx, "Image.draw options must be finite and non-negative");
	if (endx < startx || endy < starty ||
		endx > image->surface->Width || endy > image->surface->Height)
		return JS_ThrowRangeError(ctx, "Image.draw source rectangle is outside the image");

	/* The GS maps a reversed texture range mirrored: swap the source edges. */
	if (flip_x) {
		float t = startx;
		startx = endx;
		endx = t;
	}
	if (flip_y) {
		float t = starty;
		starty = endy;
		endy = t;
	}
	if (angle != 0.0f && (has_origin_x || has_origin_y)) {
		/*
		 * Turning about a point other than the center is turning about the
		 * center, with the center moved to where the pivot carries it.
		 */
		float ox = has_origin_x ? origin_x : width / 2;
		float oy = has_origin_y ? origin_y : height / 2;
		float dx = width / 2 - ox, dy = height / 2 - oy;
		float c = cosf(angle), s = sinf(angle);

		if (!isfinite(ox) || !isfinite(oy))
			return JS_ThrowRangeError(ctx, "Image.draw origin must be finite");
		x += ox + dx * c - dy * s - width / 2;
		y += oy + dy * c + dx * s - height / 2;
	}
	{
		AthenaBlendMode prev_blend = ATHENA_BLEND_ALPHA;
		if (has_blend) {
			prev_blend = athena_graphics_get_blend_mode();
			if ((AthenaBlendMode)blend_mode != prev_blend)
				athena_graphics_set_blend_mode((AthenaBlendMode)blend_mode);
		}
		athena_image_draw(image, x, y, width, height, startx, starty, endx, endy,
			angle, color);
		if (has_blend && (AthenaBlendMode)blend_mode != prev_blend)
			athena_graphics_set_blend_mode(prev_blend);
	}
	return JS_UNDEFINED;
}

/* image.drawRegion(x, y, sx, sy, sw, sh, dw?, dh?, color?, flipX?, flipY?, angle?, blendMode?) */
static JSValue image_draw_region(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	float x, y, sx, sy, sw, sh, dw, dh, angle = 0.0f;
	float startx, starty, endx, endy;
	uint32_t color;
	int flip_x = 0, flip_y = 0;
	int32_t blend_mode = ATHENA_BLEND_ALPHA;
	int has_blend = 0;

	if (!image_argc(ctx, argc, 6, 13, "Image.drawRegion"))
		return JS_EXCEPTION;
	if (!athena_image_is_loaded(image))
		return JS_ThrowInternalError(ctx, "image is not loaded");
	if (JS_ToFloat32(ctx, &x, argv[0]) || JS_ToFloat32(ctx, &y, argv[1]) ||
		JS_ToFloat32(ctx, &sx, argv[2]) || JS_ToFloat32(ctx, &sy, argv[3]) ||
		JS_ToFloat32(ctx, &sw, argv[4]) || JS_ToFloat32(ctx, &sh, argv[5]))
		return JS_EXCEPTION;

	dw = sw;
	dh = sh;
	color = image->color;
	if (argc >= 7 && !JS_IsUndefined(argv[6]) && JS_ToFloat32(ctx, &dw, argv[6]))
		return JS_EXCEPTION;
	if (argc >= 8 && !JS_IsUndefined(argv[7]) && JS_ToFloat32(ctx, &dh, argv[7]))
		return JS_EXCEPTION;
	if (argc >= 9 && !JS_IsUndefined(argv[8]) && JS_ToUint32(ctx, &color, argv[8]))
		return JS_EXCEPTION;
	if (argc >= 10 && !JS_IsUndefined(argv[9]))
		flip_x = JS_ToBool(ctx, argv[9]);
	if (argc >= 11 && !JS_IsUndefined(argv[10]))
		flip_y = JS_ToBool(ctx, argv[10]);
	if (argc >= 12 && !JS_IsUndefined(argv[11]) && JS_ToFloat32(ctx, &angle, argv[11]))
		return JS_EXCEPTION;
	if (argc >= 13 && !JS_IsUndefined(argv[12])) {
		if (JS_ToInt32(ctx, &blend_mode, argv[12]))
			return JS_EXCEPTION;
		if (blend_mode < ATHENA_BLEND_ALPHA || blend_mode > ATHENA_BLEND_REPLACE)
			return JS_ThrowRangeError(ctx,
				"Image.drawRegion blendMode must be a Screen.BLEND_* constant");
		has_blend = 1;
	}

	if (!image_float_valid(x, 0) || !image_float_valid(y, 0))
		return JS_ThrowRangeError(ctx, "Image.drawRegion coordinates must be finite");
	if (!image_float_valid(sx, 1) || !image_float_valid(sy, 1) ||
		!image_float_valid(sw, 1) || !image_float_valid(sh, 1) ||
		!image_float_valid(dw, 1) || !image_float_valid(dh, 1) ||
		!image_float_valid(angle, 0))
		return JS_ThrowRangeError(ctx,
			"Image.drawRegion dimensions must be finite and non-negative");

	startx = sx;
	starty = sy;
	endx = sx + sw;
	endy = sy + sh;
	if (endx > image->surface->Width || endy > image->surface->Height)
		return JS_ThrowRangeError(ctx, "Image.drawRegion source rectangle is outside the image");

	if (flip_x) {
		float t = startx;
		startx = endx;
		endx = t;
	}
	if (flip_y) {
		float t = starty;
		starty = endy;
		endy = t;
	}
	{
		AthenaBlendMode prev_blend = ATHENA_BLEND_ALPHA;
		if (has_blend) {
			prev_blend = athena_graphics_get_blend_mode();
			if ((AthenaBlendMode)blend_mode != prev_blend)
				athena_graphics_set_blend_mode((AthenaBlendMode)blend_mode);
		}
		athena_image_draw(image, x, y, dw, dh, startx, starty, endx, endy, angle, color);
		if (has_blend && (AthenaBlendMode)blend_mode != prev_blend)
			athena_graphics_set_blend_mode(prev_blend);
	}
	return JS_UNDEFINED;
}

/* image.drawNinePatch(x, y, width, height, options?) */
static JSValue image_draw_nine_patch(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	float v[4], startx, starty, endx, endy, corner = 0.0f, scale = 1.0f;
	float left, top, right, bottom;
	uint32_t color;
	int center = 1;

	if (!image_argc(ctx, argc, 4, 5, "Image.drawNinePatch"))
		return JS_EXCEPTION;
	if (!athena_image_is_loaded(image))
		return JS_ThrowInternalError(ctx, "image is not loaded");
	for (int i = 0; i < 4; i++)
		if (JS_ToFloat32(ctx, &v[i], argv[i]))
			return JS_EXCEPTION;
	startx = image->startx;
	starty = image->starty;
	endx = image->endx;
	endy = image->endy;
	color = image->color;
	left = top = right = bottom = -1.0f;

	if (argc == 5 && !JS_IsUndefined(argv[4])) {
		JSValueConst options = argv[4];
		if (!JS_IsObject(options) || JS_IsArray(ctx, options))
			return JS_ThrowTypeError(ctx, "Image.drawNinePatch options must be an object");
		if (!image_option_float(ctx, options, ATOM_STARTX, &startx) ||
			!image_option_float(ctx, options, ATOM_STARTY, &starty) ||
			!image_option_float(ctx, options, ATOM_ENDX, &endx) ||
			!image_option_float(ctx, options, ATOM_ENDY, &endy) ||
			!image_option_float(ctx, options, ATOM_CORNER, &corner) ||
			!image_option_float(ctx, options, ATOM_LEFT, &left) ||
			!image_option_float(ctx, options, ATOM_TOP, &top) ||
			!image_option_float(ctx, options, ATOM_RIGHT, &right) ||
			!image_option_float(ctx, options, ATOM_BOTTOM, &bottom) ||
			!image_option_float(ctx, options, ATOM_SCALE, &scale) ||
			!image_option_uint(ctx, options, ATOM_COLOR, &color) ||
			!image_option_bool(ctx, options, ATOM_CENTER, &center))
			return JS_EXCEPTION;
	}
	if (left < 0.0f) left = corner;
	if (top < 0.0f) top = corner;
	if (right < 0.0f) right = corner;
	if (bottom < 0.0f) bottom = corner;

	if (!image_float_valid(v[0], 0) || !image_float_valid(v[1], 0) ||
		!image_float_valid(v[2], 1) || !image_float_valid(v[3], 1) ||
		!image_float_valid(scale, 1) || !image_float_valid(corner, 1) ||
		!image_float_valid(startx, 1) || !image_float_valid(starty, 1) ||
		!image_float_valid(endx, 1) || !image_float_valid(endy, 1) ||
		!image_float_valid(left, 1) || !image_float_valid(top, 1) ||
		!image_float_valid(right, 1) || !image_float_valid(bottom, 1))
		return JS_ThrowRangeError(ctx,
			"Image.drawNinePatch values must be finite and non-negative");
	if (endx < startx || endy < starty ||
		endx > image->surface->Width || endy > image->surface->Height ||
		left + right > endx - startx || top + bottom > endy - starty)
		return JS_ThrowRangeError(ctx,
			"Image.drawNinePatch margins or source rectangle are outside the image");

	athena_image_draw_nine_patch(image, v[0], v[1], v[2], v[3], startx, starty,
		endx, endy, left, top, right, bottom, scale, center != 0, color);
	return JS_UNDEFINED;
}

static JSValue image_bool_method(JSContext *ctx, JSValueConst this_val,
	int magic)
{
	AthenaImage *image = image_this(ctx, this_val);
	switch (magic) {
	case 0: return JS_NewBool(ctx, athena_image_lock(image));
	case 1: return JS_NewBool(ctx, athena_image_unlock(image));
	case 2: return JS_NewBool(ctx, athena_image_locked(image));
	case 3: return JS_NewBool(ctx, athena_image_optimize(image));
	default: return JS_EXCEPTION;
	}
}

static JSValue image_lock(JSContext *ctx, JSValueConst this_val, int argc,
	JSValueConst *argv) { return image_bool_method(ctx, this_val, 0); }
static JSValue image_unlock(JSContext *ctx, JSValueConst this_val, int argc,
	JSValueConst *argv) { return image_bool_method(ctx, this_val, 1); }
static JSValue image_locked(JSContext *ctx, JSValueConst this_val, int argc,
	JSValueConst *argv) { return image_bool_method(ctx, this_val, 2); }
static JSValue image_optimize(JSContext *ctx, JSValueConst this_val, int argc,
	JSValueConst *argv) { return image_bool_method(ctx, this_val, 3); }

static JSValue image_get(JSContext *ctx, JSValueConst this_val, int magic)
{
	AthenaImage *image = image_this(ctx, this_val);
	if (!image)
		return JS_EXCEPTION;
	switch (magic) {
	case 0: return JS_NewFloat64(ctx, image->width);
	case 1: return JS_NewFloat64(ctx, image->height);
	case 2: return JS_NewFloat64(ctx, image->startx);
	case 3: return JS_NewFloat64(ctx, image->starty);
	case 4: return JS_NewFloat64(ctx, image->endx);
	case 5: return JS_NewFloat64(ctx, image->endy);
	case 6: return JS_NewFloat64(ctx, image->angle);
	}
	return JS_UNDEFINED;
}

static JSValue image_set(JSContext *ctx, JSValueConst this_val, JSValue value,
	int magic)
{
	AthenaImage *image = image_this(ctx, this_val);
	float number;
	if (!image || JS_ToFloat32(ctx, &number, value))
		return JS_EXCEPTION;
	if (!image_float_valid(number, magic >= 0 && magic <= 5))
		return JS_ThrowRangeError(ctx, "Image property must be finite and non-negative");
	switch (magic) {
	case 0: image->width = number; break;
	case 1: image->height = number; break;
	case 2: image->startx = number; break;
	case 3: image->starty = number; break;
	case 4: image->endx = number; break;
	case 5: image->endy = number; break;
	case 6: image->angle = number; break;
	}
	return JS_UNDEFINED;
}

static JSValue image_get_uint(JSContext *ctx, JSValueConst this_val, int magic)
{
	AthenaImage *image = image_this(ctx, this_val);
	GSSURFACE *surface;
	uint32_t size;
	if (!image || !image->surface)
		return JS_EXCEPTION;
	surface = image->surface;
	switch (magic) {
	case 0: return JS_NewUint32(ctx, image->color);
	case 1: return JS_NewUint32(ctx, surface->Filter);
	case 2: return JS_NewUint32(ctx, image_size(image));
	case 3:
		switch (surface->PSM) {
		case GS_PSM_T4: return JS_NewUint32(ctx, 4);
		case GS_PSM_T8: return JS_NewUint32(ctx, 8);
		case GS_PSM_CT16:
		case GS_PSM_CT16S: return JS_NewUint32(ctx, 16);
		case GS_PSM_CT24: return JS_NewUint32(ctx, 24);
		case GS_PSM_CT32: return JS_NewUint32(ctx, 32);
		default: return JS_NewUint32(ctx, 0);
		}
	case 4: return JS_NewBool(ctx, image->delayed);
	case 5:
		size = image_size(image);
		return size && surface->Mem ? JS_NewArrayBufferCopy(ctx,
			(const uint8_t *)surface->Mem, size) : JS_UNDEFINED;
	case 6:
		size = surface->PSM == GS_PSM_T4 ?
			athena_surface_size(8, 2, GS_PSM_CT32) :
			(surface->PSM == GS_PSM_T8 ?
				athena_surface_size(16, 16, GS_PSM_CT32) : 0);
		return size && surface->Clut ? JS_NewArrayBufferCopy(ctx,
			(const uint8_t *)surface->Clut, size) : JS_UNDEFINED;
	case 7: return JS_NewUint32(ctx, surface->Width);
	case 8: return JS_NewUint32(ctx, surface->Height);
	case 9: return JS_NewBool(ctx, surface->PageAligned);
	}
	return JS_UNDEFINED;
}

static JSValue image_set_uint(JSContext *ctx, JSValueConst this_val,
	JSValue value, int magic)
{
	AthenaImage *image = image_this(ctx, this_val);
	GSSURFACE *surface;
	uint32_t number;
	if (!image || !image->surface || JS_ToUint32(ctx, &number, value))
		return JS_EXCEPTION;
	surface = image->surface;
	switch (magic) {
	case 0: image->color = number; break;
	case 1:
		if (number != GS_FILTER_NEAREST && number != GS_FILTER_LINEAR)
			return JS_ThrowRangeError(ctx,
				"Image.filter must be GS_FILTER_NEAREST or GS_FILTER_LINEAR");
		surface->Filter = number;
		break;
	case 3:
		if (number != 4 && number != 8 && number != 16 &&
			number != 24 && number != 32)
			return JS_ThrowRangeError(ctx, "unsupported Image.bpp");
		if ((number == 4 && surface->PSM == GS_PSM_T4) ||
			(number == 8 && surface->PSM == GS_PSM_T8) ||
			(number == 16 && (surface->PSM == GS_PSM_CT16 ||
				surface->PSM == GS_PSM_CT16S)) ||
			(number == 24 && surface->PSM == GS_PSM_CT24) ||
			(number == 32 && surface->PSM == GS_PSM_CT32))
			break;
		if (!image_invalidate_storage(ctx, image))
			return JS_EXCEPTION;
		switch (number) {
		case 4: surface->PSM = GS_PSM_T4; break;
		case 8: surface->PSM = GS_PSM_T8; break;
		case 16: surface->PSM = GS_PSM_CT16S; break;
		case 24: surface->PSM = GS_PSM_CT24; break;
		case 32: surface->PSM = GS_PSM_CT32; break;
		}
		break;
	case 5:
		if (graphics_surface_is_locked(surface)) {
			JS_ThrowTypeError(ctx, "cannot change a locked Image");
			return JS_EXCEPTION;
		}
		if (!image_set_buffer(ctx, image, value, &surface->Mem,
			image_size(image), "Image.pixels"))
			return JS_EXCEPTION;
		graphics_surface_release(surface);
		image_update_ready(image);
		break;
	case 6: {
		if (surface->PSM != GS_PSM_T4 && surface->PSM != GS_PSM_T8)
			return JS_ThrowTypeError(ctx,
				"Image.palette is only valid for indexed images");
		if (graphics_surface_is_locked(surface)) {
			JS_ThrowTypeError(ctx, "cannot change a locked Image");
			return JS_EXCEPTION;
		}
		uint32_t size = surface->PSM == GS_PSM_T4 ?
			athena_surface_size(8, 2, GS_PSM_CT32) :
			(surface->PSM == GS_PSM_T8 ?
				athena_surface_size(16, 16, GS_PSM_CT32) : 0);
		if (!size || !image_set_buffer(ctx, image, value, &surface->Clut,
			size, "Image.palette"))
			return JS_EXCEPTION;
		graphics_surface_release(surface);
		image_update_ready(image);
		break;
	}
	case 7:
		if (number < 1 || number > 1024)
			return JS_ThrowRangeError(ctx, "Image.texWidth must be between 1 and 1024");
		if (number != surface->Width && !image_invalidate_storage(ctx, image))
			return JS_EXCEPTION;
		surface->Width = number;
		image_update_ready(image);
		break;
	case 8:
		if (number < 1 || number > 1024)
			return JS_ThrowRangeError(ctx, "Image.texHeight must be between 1 and 1024");
		if (number != surface->Height && !image_invalidate_storage(ctx, image))
			return JS_EXCEPTION;
		surface->Height = number;
		image_update_ready(image);
		break;
	case 9: surface->PageAligned = number != 0; break;
	default: break;
	}
	return JS_UNDEFINED;
}

static JSValue image_copy_vram_block(JSContext *ctx, JSValueConst this_val,
	int argc, JSValueConst *argv)
{
	AthenaImage *source, *destination;
	int32_t source_x, source_y, destination_x, destination_y;
	if (!image_argc(ctx, argc, 6, 6, "Image.copyVRAMBlock"))
		return JS_EXCEPTION;
	source = image_this(ctx, argv[0]);
	destination = image_this(ctx, argv[3]);
	if (!source || !destination ||
		JS_ToInt32(ctx, &source_x, argv[1]) ||
		JS_ToInt32(ctx, &source_y, argv[2]) ||
		JS_ToInt32(ctx, &destination_x, argv[4]) ||
		JS_ToInt32(ctx, &destination_y, argv[5]))
		return JS_EXCEPTION;
	if (source_x < 0 || source_y < 0 || destination_x < 0 || destination_y < 0)
		return JS_ThrowRangeError(ctx, "Image.copyVRAMBlock coordinates must be non-negative");
	if (!athena_image_copy_vram_block(source, source_x, source_y,
		destination, destination_x, destination_y))
		return JS_ThrowInternalError(ctx,
			"failed to copy Image VRAM block; images must be resident and coordinates must fit");
	return JS_UNDEFINED;
}

static JSClassDef image_class = {
	"Image",
	.finalizer = image_finalizer,
};

/*
 * One record of TileMap.SpriteBuffer (AthenaTileSprite in <athena/tilemap.h>,
 * TileMap.layout): drawList() reads the same buffers, so the Image module
 * does not need TileMap in the build.
 */
typedef struct {
	float x, y, w, h;
	float u1, v1, u2, v2;
	uint32_t r, g, b, a;
	uint32_t pad0, pad1;
	float zindex;
	uint32_t pad2;
} ImageSpriteRecord;

#define IMAGE_LIST_CHUNK 128
static prim_tex_sprite image_list_chunk[IMAGE_LIST_CHUNK];

static uint32_t image_channel(uint32_t value)
{
	return value > 255 ? 255 : value;
}

/*
 * image.drawList(sprites, { x, y, first, count }): draws many sprites of this
 * texture in one GIF packet per 128, with the texture state sent once.
 */
static JSValue image_draw_list(JSContext *ctx, JSValueConst this_val, int argc,
	JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	uint8_t *data;
	size_t size, total;
	float x = 0.0f, y = 0.0f;
	uint32_t first = 0, count;
	int queued = 0;
	AthenaViewCuller culler;
	bool cull;

	if (!image_argc(ctx, argc, 1, 3, "Image.drawList"))
		return JS_EXCEPTION;
	if (!athena_image_is_loaded(image))
		return JS_ThrowInternalError(ctx, "image is not loaded");

	/*
	 * A typed array is the normal case. JS_GetArrayBuffer() on it fails by
	 * throwing, and building that exception (error object and stack) took
	 * ~100 us a call on the EE, so typed arrays are told apart first.
	 */
	if (JS_GetTypedArrayType(argv[0]) >= 0) {
		size_t offset, length, element;
		JSValue buffer = JS_GetTypedArrayBuffer(ctx, argv[0], &offset, &length, &element);

		if (JS_IsException(buffer))
			return JS_EXCEPTION;
		data = JS_GetArrayBuffer(ctx, &size, buffer);
		JS_FreeValue(ctx, buffer);
		if (!data)
			return JS_EXCEPTION;
		data += offset;
		size = length;
	} else {
		data = JS_GetArrayBuffer(ctx, &size, argv[0]);
		if (!data) {
			JS_FreeValue(ctx, JS_GetException(ctx));
			return JS_ThrowTypeError(ctx,
				"Image.drawList expects a sprite buffer (ArrayBuffer or typed array)");
		}
	}
	total = size / sizeof(ImageSpriteRecord);
	count = (uint32_t)total;

	if (argc >= 2 && JS_IsNumber(argv[1])) {
		/* drawList(buffer, count[, first]): no options object to build and read. */
		count = UINT32_MAX;
		if (JS_ToUint32(ctx, &count, argv[1]))
			return JS_EXCEPTION;
		if (argc == 3 && !JS_IsUndefined(argv[2]) && JS_ToUint32(ctx, &first, argv[2]))
			return JS_EXCEPTION;
	} else if (argc >= 2 && !JS_IsUndefined(argv[1])) {
		JSValueConst options = argv[1];
		if (argc != 2)
			return JS_ThrowTypeError(ctx, "Image.drawList expects (buffer, options) or (buffer, count, first)");
		if (!JS_IsObject(options) || JS_IsArray(ctx, options))
			return JS_ThrowTypeError(ctx, "Image.drawList options must be an object or a count");
		count = UINT32_MAX;
		if (!image_option_float(ctx, options, ATOM_X, &x) ||
			!image_option_float(ctx, options, ATOM_Y, &y) ||
			!image_option_uint(ctx, options, ATOM_FIRST, &first) ||
			!image_option_uint(ctx, options, ATOM_COUNT, &count))
			return JS_EXCEPTION;
		if (count == UINT32_MAX)
			count = first <= total ? (uint32_t)(total - first) : 0;
	}
	if (first > total || count > total - first)
		return JS_ThrowRangeError(ctx,
			"Image.drawList: sprites %u..%u are outside the buffer (%u sprites)",
			(unsigned)first, (unsigned)(first + count), (unsigned)total);
	if (!image_float_valid(x, 0) || !image_float_valid(y, 0))
		return JS_ThrowRangeError(ctx, "Image.drawList x and y must be finite");

	if (image->delayed && image->status == ATHENA_IMAGE_STATUS_DECODED)
		image->status = ATHENA_IMAGE_STATUS_UPLOAD_PENDING;

	/* Under a camera, sprites outside its viewport never reach the GS. */
	cull = athena_view_culler_init(&culler);

	for (uint32_t i = first; i < first + count; i++) {
		ImageSpriteRecord record;
		prim_tex_sprite *sprite;

		/* Typed arrays may start anywhere: the EE faults on unaligned float loads. */
		memcpy(&record, data + (size_t)i * sizeof(record), sizeof(record));
		if (record.w == 0.0f || record.h == 0.0f)
			continue;   /* TileMap.EMPTY and unused records */
		if (cull && !athena_view_culler_visible(&culler, x + record.x,
				y + record.y, record.w, record.h)) {
			athena_view_count_culled(1);
			continue;
		}

		sprite = &image_list_chunk[queued++];
		sprite->x = record.x;
		sprite->y = record.y;
		sprite->w = record.w;
		sprite->h = record.h;
		sprite->u1 = record.u1;
		sprite->v1 = record.v1;
		sprite->u2 = record.u2;
		sprite->v2 = record.v2;
		sprite->rgba = image_channel(record.r) | (image_channel(record.g) << 8) |
			(image_channel(record.b) << 16) | (image_channel(record.a) << 24);
		if (queued == IMAGE_LIST_CHUNK) {
			draw_image_list(image->surface, x, y, image_list_chunk, queued);
			queued = 0;
		}
	}
	if (queued)
		draw_image_list(image->surface, x, y, image_list_chunk, queued);
	return JS_UNDEFINED;
}

/*
 * One record of drawQuads(): 20 floats. Corners top-left, top-right,
 * bottom-left, bottom-right (x, y each), their texels (u, v each) and a color
 * r, g, b, a with 128 as neutral.
 */
#define IMAGE_QUAD_FLOATS 20
#define IMAGE_QUAD_CHUNK 64
static prim_tex_gouraud_triangle image_quad_chunk[IMAGE_QUAD_CHUNK * 2];

/*
 * image.drawQuads(quads, count[, first]) / (quads, { first, count }): draws
 * free quads (rotated, sheared, scaled per corner) in one packet per 64.
 */
static JSValue image_draw_quads(JSContext *ctx, JSValueConst this_val, int argc,
	JSValueConst *argv)
{
	AthenaImage *image = image_this(ctx, this_val);
	uint8_t *data;
	size_t size, total, offset = 0;
	uint32_t first = 0, count;
	int queued = 0;
	AthenaViewCuller culler;
	bool cull;

	if (!image_argc(ctx, argc, 1, 3, "Image.drawQuads"))
		return JS_EXCEPTION;
	if (!athena_image_is_loaded(image))
		return JS_ThrowInternalError(ctx, "image is not loaded");

	if (JS_GetTypedArrayType(argv[0]) >= 0) {
		size_t length, element;
		JSValue buffer = JS_GetTypedArrayBuffer(ctx, argv[0], &offset, &length, &element);

		if (JS_IsException(buffer))
			return JS_EXCEPTION;
		data = JS_GetArrayBuffer(ctx, &size, buffer);
		JS_FreeValue(ctx, buffer);
		if (!data)
			return JS_EXCEPTION;
		data += offset;
		size = length;
	} else {
		data = JS_GetArrayBuffer(ctx, &size, argv[0]);
		if (!data) {
			JS_FreeValue(ctx, JS_GetException(ctx));
			return JS_ThrowTypeError(ctx,
				"Image.drawQuads expects a quad buffer (ArrayBuffer or typed array)");
		}
	}
	total = size / (IMAGE_QUAD_FLOATS * sizeof(float));
	count = (uint32_t)total;

	if (argc >= 2 && JS_IsNumber(argv[1])) {
		count = UINT32_MAX;
		if (JS_ToUint32(ctx, &count, argv[1]))
			return JS_EXCEPTION;
		if (argc == 3 && !JS_IsUndefined(argv[2]) && JS_ToUint32(ctx, &first, argv[2]))
			return JS_EXCEPTION;
	} else if (argc >= 2 && !JS_IsUndefined(argv[1])) {
		JSValueConst options = argv[1];
		if (argc != 2)
			return JS_ThrowTypeError(ctx, "Image.drawQuads expects (buffer, options) or (buffer, count, first)");
		if (!JS_IsObject(options) || JS_IsArray(ctx, options))
			return JS_ThrowTypeError(ctx, "Image.drawQuads options must be an object or a count");
		count = UINT32_MAX;
		if (!image_option_uint(ctx, options, ATOM_FIRST, &first) ||
			!image_option_uint(ctx, options, ATOM_COUNT, &count))
			return JS_EXCEPTION;
		if (count == UINT32_MAX)
			count = first <= total ? (uint32_t)(total - first) : 0;
	}
	if (first > total || count > total - first)
		return JS_ThrowRangeError(ctx,
			"Image.drawQuads: quads %u..%u are outside the buffer (%u quads)",
			(unsigned)first, (unsigned)(first + count), (unsigned)total);

	cull = athena_view_culler_init(&culler);

	for (uint32_t i = first; i < first + count; i++) {
		float q[IMAGE_QUAD_FLOATS];
		float x0, x1, y0, y1;
		uint32_t color;
		prim_tex_gouraud_triangle *t;

		/* Typed arrays may start anywhere: the EE faults on unaligned float loads. */
		memcpy(q, data + (size_t)i * sizeof(q), sizeof(q));
		x0 = fminf(fminf(q[0], q[2]), fminf(q[4], q[6]));
		x1 = fmaxf(fmaxf(q[0], q[2]), fmaxf(q[4], q[6]));
		y0 = fminf(fminf(q[1], q[3]), fminf(q[5], q[7]));
		y1 = fmaxf(fmaxf(q[1], q[3]), fmaxf(q[5], q[7]));
		/* Also drops NaN and infinite corners, which the GS cannot place. */
		if (!isfinite(x0) || !isfinite(x1) || !isfinite(y0) || !isfinite(y1))
			continue;
		if (cull && !athena_view_culler_visible(&culler, x0, y0, x1 - x0, y1 - y0)) {
			athena_view_count_culled(1);
			continue;
		}
		color = image_channel((uint32_t)fmaxf(q[16], 0.0f)) |
			(image_channel((uint32_t)fmaxf(q[17], 0.0f)) << 8) |
			(image_channel((uint32_t)fmaxf(q[18], 0.0f)) << 16) |
			(image_channel((uint32_t)fmaxf(q[19], 0.0f)) << 24);

		/* Two triangles: TL-TR-BL and TR-BR-BL. */
		t = &image_quad_chunk[queued * 2];
		t[0] = (prim_tex_gouraud_triangle){ q[0], q[1], q[8], q[9], color,
			q[2], q[3], q[10], q[11], color, q[4], q[5], q[12], q[13], color };
		t[1] = (prim_tex_gouraud_triangle){ q[2], q[3], q[10], q[11], color,
			q[6], q[7], q[14], q[15], color, q[4], q[5], q[12], q[13], color };
		if (++queued == IMAGE_QUAD_CHUNK) {
			athena_image_draw_triangles(image, image_quad_chunk, queued * 2);
			queued = 0;
		}
	}
	if (queued)
		athena_image_draw_triangles(image, image_quad_chunk, queued * 2);
	return JS_UNDEFINED;
}

static JSValue image_begin_update(JSContext *, JSValueConst, int, JSValueConst *);

static const JSCFunctionListEntry image_proto_funcs[] = {
	JS_CFUNC_DEF("draw", 2, image_draw),
	JS_CFUNC_DEF("drawRegion", 6, image_draw_region),
	JS_CFUNC_DEF("drawList", 2, image_draw_list),
	JS_CFUNC_DEF("drawQuads", 2, image_draw_quads),
	JS_CFUNC_DEF("drawNinePatch", 4, image_draw_nine_patch),
	JS_CFUNC_DEF("ready", 0, image_ready),
	JS_CFUNC_DEF("loading", 0, image_loading),
	JS_CFUNC_DEF("failed", 0, image_failed),
	JS_CFUNC_DEF("status", 0, image_status),
	JS_CFUNC_DEF("error", 0, image_error),
	JS_CFUNC_DEF("free", 0, image_free),
	JS_CFUNC_DEF("beginUpdate", 0, image_begin_update),
	JS_CFUNC_DEF("lock", 0, image_lock),
	JS_CFUNC_DEF("unlock", 0, image_unlock),
	JS_CFUNC_DEF("locked", 0, image_locked),
	JS_CFUNC_DEF("optimize", 0, image_optimize),
	JS_CGETSET_MAGIC_DEF("width", image_get, image_set, 0),
	JS_CGETSET_MAGIC_DEF("height", image_get, image_set, 1),
	JS_CGETSET_MAGIC_DEF("startx", image_get, image_set, 2),
	JS_CGETSET_MAGIC_DEF("starty", image_get, image_set, 3),
	JS_CGETSET_MAGIC_DEF("endx", image_get, image_set, 4),
	JS_CGETSET_MAGIC_DEF("endy", image_get, image_set, 5),
	JS_CGETSET_MAGIC_DEF("angle", image_get, image_set, 6),
	JS_CGETSET_MAGIC_DEF("color", image_get_uint, image_set_uint, 0),
	JS_CGETSET_MAGIC_DEF("filter", image_get_uint, image_set_uint, 1),
	JS_CGETSET_MAGIC_DEF("size", image_get_uint, image_set_uint, 2),
	JS_CGETSET_MAGIC_DEF("bpp", image_get_uint, image_set_uint, 3),
	JS_CGETSET_MAGIC_DEF("pixels", image_get_uint, image_set_uint, 5),
	JS_CGETSET_MAGIC_DEF("palette", image_get_uint, image_set_uint, 6),
	JS_CGETSET_MAGIC_DEF("texWidth", image_get_uint, image_set_uint, 7),
	JS_CGETSET_MAGIC_DEF("texHeight", image_get_uint, image_set_uint, 8),
	JS_CGETSET_MAGIC_DEF("renderable", image_get_uint, image_set_uint, 9),
};

typedef struct {
	uint8_t *data;
	size_t size;
	unsigned references;
} ImageDmaBuffer;

typedef struct {
	ImageDmaBuffer *pixels;
	ImageDmaBuffer *clut;
} ImageIndexedOwner;

static void image_dma_release(ImageDmaBuffer *buffer)
{
	if (--buffer->references == 0) {
		free(buffer->data);
		free(buffer);
	}
}

static void image_dma_finalizer(JSRuntime *rt, void *opaque, void *ptr)
{
	(void)rt;
	(void)ptr;
	image_dma_release(opaque);
}

static void image_indexed_release(void *opaque)
{
	ImageIndexedOwner *owner = opaque;
	image_dma_release(owner->pixels);
	image_dma_release(owner->clut);
	free(owner);
}

static JSValue image_dma_buffer(JSContext *ctx, JSValueConst self, int argc,
	JSValueConst *argv)
{
	uint64_t size;
	(void)self;
	if (!image_argc(ctx, argc, 1, 1, "Image.allocDmaBuffer") ||
		JS_ToIndex(ctx, &size, argv[0]))
		return JS_EXCEPTION;
	if (!size || size > 1024u * 1024u)
		return JS_ThrowRangeError(ctx, "invalid image DMA buffer size");

	ImageDmaBuffer *owner = malloc(sizeof(*owner));
	if (!owner)
		return JS_ThrowOutOfMemory(ctx);
	size_t capacity = ((size_t)size + 15) & ~(size_t)15;
	uint8_t *data = memalign(128, capacity);
	if (!data) {
		free(owner);
		return JS_ThrowOutOfMemory(ctx);
	}
	memset(data, 0, capacity);
	*owner = (ImageDmaBuffer){data, capacity, 1};
	JSValue value = JS_NewArrayBuffer(ctx, data, size, image_dma_finalizer, owner, false);
	if (JS_IsException(value))
		image_dma_release(owner);
	return value;
}

static JSValue image_create_indexed(JSContext *ctx, JSValueConst self, int argc,
	JSValueConst *argv)
{
	uint64_t width, height, bpp;
	(void)self;
	if (!image_argc(ctx, argc, 5, 5, "Image.fromIndexed") ||
		JS_ToIndex(ctx, &width, argv[0]) || JS_ToIndex(ctx, &height, argv[1]) ||
		JS_ToIndex(ctx, &bpp, argv[2]))
		return JS_EXCEPTION;
	if (!width || width > 1024 || !height || height > 1024 ||
		(bpp != 4 && bpp != 8) || (bpp == 4 && width % 2))
		return JS_ThrowRangeError(ctx, "invalid indexed image dimensions or bpp");
	ImageDmaBuffer *pixels = JS_GetArrayBufferOwner(argv[3], image_dma_finalizer);
	ImageDmaBuffer *clut = JS_GetArrayBufferOwner(argv[4], image_dma_finalizer);
	if (!pixels || !clut || pixels == clut)
		return JS_ThrowTypeError(ctx, "pixels and palette must be separate Image DMA buffers");
	size_t pixel_length, clut_length;
	JS_GetArrayBuffer(ctx, &pixel_length, argv[3]);
	JS_GetArrayBuffer(ctx, &clut_length, argv[4]);
	if (pixel_length != width * height * bpp / 8 || clut_length != (bpp == 4 ? 64 : 1024))
		return JS_ThrowRangeError(ctx, "invalid indexed image buffer length");

	ImageIndexedOwner *owner = malloc(sizeof(*owner));
	if (!owner)
		return JS_ThrowOutOfMemory(ctx);
	AthenaImage *image = athena_image_create_indexed_borrowed(width, height, bpp,
		pixels->data, pixels->size, clut->data, clut_length);
	if (!image) {
		free(owner);
		return JS_ThrowOutOfMemory(ctx);
	}
	*owner = (ImageIndexedOwner){pixels, clut};
	pixels->references++;
	clut->references++;
	image->pixel_owner = owner;
	image->release_pixel_owner = image_indexed_release;
	JSValue value = athena_image_to_value(ctx, image);
	if (JS_IsException(value))
		athena_image_destroy(image);
	return value;
}

static JSValue image_begin_update(JSContext *ctx, JSValueConst self, int argc,
	JSValueConst *argv)
{
	(void)argv;
	if (!image_argc(ctx, argc, 0, 0, "Image.beginUpdate"))
		return JS_EXCEPTION;
	AthenaImage *image = image_this(ctx, self);
	return image ? JS_NewBool(ctx, athena_image_begin_update(image)) : JS_EXCEPTION;
}

static const JSCFunctionListEntry image_static_funcs[] = {
	JS_CFUNC_DEF("copyVRAMBlock", 6, image_copy_vram_block),
	JS_CFUNC_DEF("allocDmaBuffer", 1, image_dma_buffer),
	JS_CFUNC_DEF("fromIndexed", 5, image_create_indexed),
};

static int image_module_init(JSContext *ctx, JSModuleDef *module)
{
	JSValue prototype, constructor;

	if (!image_atoms_runtime) {
		for (int i = 0; i < ATOM_TOTAL; i++)
			image_atoms[i] = JS_NewAtom(ctx, image_atom_names[i]);
		image_atoms_runtime = JS_GetRuntime(ctx);
	}
	JS_NewClassID(&image_class_id);
	JS_NewClass(JS_GetRuntime(ctx), image_class_id, &image_class);
	prototype = JS_NewObject(ctx);
	JS_SetPropertyFunctionList(ctx, prototype, image_proto_funcs,
		countof(image_proto_funcs));
	constructor = JS_NewCFunction2(ctx, image_constructor, "Image", 2,
		JS_CFUNC_constructor, 0);
	JS_SetConstructor(ctx, constructor, prototype);
	JS_SetClassProto(ctx, image_class_id, prototype);
	JS_SetPropertyFunctionList(ctx, constructor, image_static_funcs,
		countof(image_static_funcs));
	JS_SetModuleExport(ctx, module, "Image", constructor);
	return 0;
}

void athena_image_cleanup(JSContext *ctx)
{
	if (JS_GetRuntime(ctx) != image_atoms_runtime)
		return;
	for (int i = 0; i < ATOM_TOTAL; i++) {
		JS_FreeAtom(ctx, image_atoms[i]);
		image_atoms[i] = JS_ATOM_NULL;
	}
	image_atoms_runtime = NULL;
}

JSModuleDef *athena_image_init(JSContext *ctx)
{
	JSModuleDef *module = JS_NewCModule(ctx, "Image", image_module_init);
	if (!module)
		return NULL;
	JS_AddModuleExport(ctx, module, "Image");
	return module;
}
