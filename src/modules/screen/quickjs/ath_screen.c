#include <stdint.h>

#include <ath_env.h>
#include <athena/graphics.h>
#include <athena/graphics/owl_packet.h>
#include <athena/screen.h>

#include "ath_screen.h"

static JSClassID render_target_class_id;

static void render_target_finalizer(JSRuntime *rt, JSValue val) {
    AthenaRenderTarget *target = JS_GetOpaque(val, render_target_class_id);
    if (target)
        athena_render_target_destroy(target);
}

static JSClassDef render_target_class = {
    "RenderTarget",
    .finalizer = render_target_finalizer,
};

static AthenaRenderTarget *render_target_this(JSContext *ctx, JSValueConst val) {
    AthenaRenderTarget *target = JS_GetOpaque(val, render_target_class_id);
    if (!target)
        JS_ThrowTypeError(ctx, "not a Screen.RenderTarget, or it was freed");
    return target;
}

static int screen_argc(JSContext *ctx, int argc, int minimum, int maximum,
    const char *name) {
    if (argc < minimum || argc > maximum) {
        if (minimum == maximum) {
            JS_ThrowTypeError(ctx, "%s expects %d argument%s", name, minimum,
                minimum == 1 ? "" : "s");
        } else {
            JS_ThrowTypeError(ctx, "%s expects between %d and %d arguments",
                name, minimum, maximum);
        }
        return 0;
    }
    return 1;
}

static int screen_color(JSContext *ctx, JSValueConst value, Color *result) {
    uint32_t color;
    if (JS_ToUint32(ctx, &color, value))
        return 0;
    *result = color;
    return 1;
}

static JSValue screen_flip(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 0, 0, "Screen.flip"))
        return JS_EXCEPTION;
    if (!flipScreen)
        return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    flipScreen();
    return JS_UNDEFINED;
}

static JSValue screen_clear(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    Color color = GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0);
    if (!screen_argc(ctx, argc, 0, 1, "Screen.clear"))
        return JS_EXCEPTION;
    if (argc == 1 && !screen_color(ctx, argv[0], &color))
        return JS_EXCEPTION;
    if (!getGSGLOBAL())
        return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    clearScreen(color);
    return JS_UNDEFINED;
}

static JSValue screen_wait_vblank(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 0, 0, "Screen.waitVblankStart"))
        return JS_EXCEPTION;
    graphicWaitVblankStart();
    return JS_UNDEFINED;
}

static JSValue screen_set_flip_mode(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 1, 1, "Screen.setFlipMode"))
        return JS_EXCEPTION;
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name)
        return JS_EXCEPTION;
    AthenaScreenFlipMode mode = !strcmp(name, "sync") ? ATHENA_SCREEN_FLIP_SYNC :
        !strcmp(name, "vblank-async") ? ATHENA_SCREEN_FLIP_VBLANK_ASYNC : -1;
    JS_FreeCString(ctx, name);
    switch (athena_screen_set_flip_mode(mode)) {
        case ATHENA_SCREEN_OK: return JS_UNDEFINED;
        case ATHENA_SCREEN_ERR_INVALID:
            return JS_ThrowRangeError(ctx, "expected sync or vblank-async");
        default:
            return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    }
}

static JSValue screen_wait_present(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 0, 0, "Screen.waitPresent"))
        return JS_EXCEPTION;
    athena_screen_wait_present();
    return JS_UNDEFINED;
}

static JSValue screen_set_vsync(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 1, 1, "Screen.setVSync"))
        return JS_EXCEPTION;
    setVSync(JS_ToBool(ctx, argv[0]));
    return JS_UNDEFINED;
}

static JSValue screen_set_frame_counter(JSContext *ctx,
    JSValueConst this_val, int argc, JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 1, 1, "Screen.setFrameCounter"))
        return JS_EXCEPTION;
    toggleFrameCounter(JS_ToBool(ctx, argv[0]));
    return JS_UNDEFINED;
}

static JSValue screen_memory_stats(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    uint32_t mode = VRAM_USED_TOTAL;
    if (!screen_argc(ctx, argc, 0, 1, "Screen.getMemoryStats"))
        return JS_EXCEPTION;
    if (argc == 1 && JS_ToUint32(ctx, &mode, argv[0]))
        return JS_EXCEPTION;
    if (mode < VRAM_SIZE || mode > VRAM_UPLOADED)
        return JS_ThrowRangeError(ctx, "Screen.getMemoryStats mode is invalid");
    return JS_NewUint32(ctx, (uint32_t)getFreeVRAM(mode));
}

static JSValue screen_free_vram(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 0, 0, "Screen.getFreeVRAM"))
        return JS_EXCEPTION;
    if (!athena_screen_ready())
        return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    return JS_NewUint32(ctx, athena_screen_free_vram());
}

static JSValue screen_fps(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    int32_t interval;
    if (!screen_argc(ctx, argc, 1, 1, "Screen.getFPS"))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &interval, argv[0]))
        return JS_EXCEPTION;
    if (interval <= 0)
        return JS_ThrowRangeError(ctx, "Screen.getFPS interval must be positive");
    return JS_NewFloat64(ctx, FPSCounter(interval));
}

static JSValue screen_get_mode(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    AthenaScreenMode mode;
    JSValue result;
    if (!screen_argc(ctx, argc, 0, 0, "Screen.getMode"))
        return JS_EXCEPTION;
    if (athena_screen_get_mode(&mode) != ATHENA_SCREEN_OK)
        return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    result = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, result, "mode", JS_NewInt32(ctx, mode.mode));
    JS_SetPropertyStr(ctx, result, "width", JS_NewInt32(ctx, mode.width));
    JS_SetPropertyStr(ctx, result, "height", JS_NewInt32(ctx, mode.height));
    JS_SetPropertyStr(ctx, result, "psm", JS_NewInt32(ctx, mode.psm));
    JS_SetPropertyStr(ctx, result, "interlace", JS_NewInt32(ctx, mode.interlace));
    JS_SetPropertyStr(ctx, result, "field", JS_NewInt32(ctx, mode.field));
    JS_SetPropertyStr(ctx, result, "psmz", JS_NewInt32(ctx, mode.psmz));
    JS_SetPropertyStr(ctx, result, "zbuffering", JS_NewBool(ctx, mode.zbuffering));
    JS_SetPropertyStr(ctx, result, "double_buffering",
        JS_NewBool(ctx, mode.double_buffering));
    return result;
}

static int screen_property_int(JSContext *ctx, JSValueConst object,
    const char *name, int32_t *result) {
    JSValue value = JS_GetPropertyStr(ctx, object, name);
    int failed = JS_IsException(value) || JS_IsUndefined(value) ||
        JS_ToInt32(ctx, result, value);
    JS_FreeValue(ctx, value);
    return !failed;
}

static int screen_property_bool(JSContext *ctx, JSValueConst object,
    const char *name, bool *result) {
    JSValue value = JS_GetPropertyStr(ctx, object, name);
    if (JS_IsException(value)) {
        JS_FreeValue(ctx, value);
        return 0;
    }
    if (JS_IsUndefined(value)) {
        JS_FreeValue(ctx, value);
        return 0;
    }
    if (!JS_IsBool(value)) {
        JS_FreeValue(ctx, value);
        return 0;
    }
    *result = JS_ToBool(ctx, value);
    JS_FreeValue(ctx, value);
    return 1;
}

static JSValue screen_set_mode(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    int32_t mode, width, height, psm, interlace, field;
    int32_t psmz = GS_PSMZ_16S;
    bool zbuffering = false;
    bool double_buffering = true;
    int32_t pass_count = 0;
    if (!screen_argc(ctx, argc, 1, 1, "Screen.setMode"))
        return JS_EXCEPTION;
    if (!JS_IsObject(argv[0]) || JS_IsArray(ctx, argv[0]) ||
        !screen_property_int(ctx, argv[0], "mode", &mode) ||
        !screen_property_int(ctx, argv[0], "width", &width) ||
        !screen_property_int(ctx, argv[0], "height", &height) ||
        !screen_property_int(ctx, argv[0], "psm", &psm) ||
        !screen_property_int(ctx, argv[0], "interlace", &interlace) ||
        !screen_property_int(ctx, argv[0], "field", &field)) {
        return JS_ThrowTypeError(ctx,
            "Screen.setMode requires mode, width, height, psm, interlace, and field");
    }
    {
        JSValue value = JS_GetPropertyStr(ctx, argv[0], "psmz");
        if (!JS_IsUndefined(value) && JS_ToInt32(ctx, &psmz, value)) {
            JS_FreeValue(ctx, value);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, value);
    }
    if (!screen_property_bool(ctx, argv[0], "zbuffering", &zbuffering) ||
        !screen_property_bool(ctx, argv[0], "double_buffering", &double_buffering))
        return JS_ThrowTypeError(ctx,
            "Screen.setMode requires zbuffering and double_buffering");
    {
        JSValue value = JS_GetPropertyStr(ctx, argv[0], "pass_count");
        if (!JS_IsUndefined(value) && JS_ToInt32(ctx, &pass_count, value)) {
            JS_FreeValue(ctx, value);
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, value);
    }
    {
        AthenaScreenMode requested = {
            .mode = mode, .width = width, .height = height, .psm = psm,
            .interlace = interlace, .field = field, .psmz = psmz,
            .zbuffering = zbuffering, .double_buffering = double_buffering,
            .pass_count = pass_count,
        };
        const char *error = NULL;
        switch (athena_screen_set_mode(&requested, &error)) {
        case ATHENA_SCREEN_OK:
            break;
        case ATHENA_SCREEN_ERR_INVALID:
            return JS_ThrowRangeError(ctx, "Screen.setMode %s", error);
        default:
            return JS_ThrowInternalError(ctx, "Screen.setMode %s", error);
        }
    }
    return JS_UNDEFINED;
}

static JSValue screen_alpha_equation(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    int32_t a, b, c, d, fix;
    uint64_t value;
    if (!screen_argc(ctx, argc, 5, 5, "Screen.alphaEquation"))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &a, argv[0]) || JS_ToInt32(ctx, &b, argv[1]) ||
        JS_ToInt32(ctx, &c, argv[2]) || JS_ToInt32(ctx, &d, argv[3]) ||
        JS_ToInt32(ctx, &fix, argv[4]))
        return JS_EXCEPTION;
    if (athena_screen_alpha_equation(a, b, c, d, fix, &value) != ATHENA_SCREEN_OK)
        return JS_ThrowRangeError(ctx, "Screen.alphaEquation values are invalid");
    return JS_NewInt64(ctx, (int64_t)value);
}

/*
 * Converts a JS value to the raw parameter value. Ranges are checked by
 * athena_screen_set_param(); registers are built by the native encoders.
 */
static int screen_param_value(JSContext *ctx, int param, JSValueConst value,
    uint64_t *result) {
    switch (param) {
    case ALPHA_TEST_ENABLE:
    case DST_ALPHA_TEST_ENABLE:
    case DEPTH_TEST_ENABLE:
    case PIXEL_ALPHA_BLEND_ENABLE:
        *result = JS_ToBool(ctx, value);
        return 1;
    case ALPHA_BLEND_EQUATION: {
        int32_t a, b, c, d, fix;
        return JS_IsObject(value) &&
            screen_property_int(ctx, value, "a", &a) &&
            screen_property_int(ctx, value, "b", &b) &&
            screen_property_int(ctx, value, "c", &c) &&
            screen_property_int(ctx, value, "d", &d) &&
            screen_property_int(ctx, value, "fix", &fix) &&
            athena_screen_alpha_equation(a, b, c, d, fix, result) == ATHENA_SCREEN_OK;
    }
    case SCISSOR_BOUNDS: {
        int32_t x0, y0, x1, y1;
        return JS_IsObject(value) &&
            screen_property_int(ctx, value, "x0", &x0) &&
            screen_property_int(ctx, value, "y0", &y0) &&
            screen_property_int(ctx, value, "x1", &x1) &&
            screen_property_int(ctx, value, "y1", &y1) &&
            athena_screen_scissor(x0, y0, x1, y1, result) == ATHENA_SCREEN_OK;
    }
    default: {
        int64_t integer;
        if (JS_ToInt64(ctx, &integer, value) || integer < 0)
            return 0;
        *result = (uint64_t)integer;
        return 1;
    }
    }
}

static JSValue screen_set_param(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    int32_t param;
    uint64_t value;
    if (!screen_argc(ctx, argc, 2, 2, "Screen.setParam"))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &param, argv[0]) ||
        !screen_param_value(ctx, param, argv[1], &value) ||
        athena_screen_set_param(param, value) != ATHENA_SCREEN_OK)
        return JS_ThrowTypeError(ctx, "Screen.setParam received an invalid value");
    return JS_UNDEFINED;
}

static JSValue screen_get_param(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    int32_t param;
    uint64_t value;
    if (!screen_argc(ctx, argc, 1, 1, "Screen.getParam"))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &param, argv[0]))
        return JS_EXCEPTION;
    if (athena_screen_get_param(param, &value) != ATHENA_SCREEN_OK)
        return JS_ThrowRangeError(ctx, "Screen.getParam received an invalid parameter");
    switch (param) {
    case ALPHA_BLEND_EQUATION: {
        alpha_reg alpha = { .data = value };
        JSValue result = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, result, "a", JS_NewInt32(ctx, alpha.fields.a));
        JS_SetPropertyStr(ctx, result, "b", JS_NewInt32(ctx, alpha.fields.b));
        JS_SetPropertyStr(ctx, result, "c", JS_NewInt32(ctx, alpha.fields.c));
        JS_SetPropertyStr(ctx, result, "d", JS_NewInt32(ctx, alpha.fields.d));
        JS_SetPropertyStr(ctx, result, "fix", JS_NewInt32(ctx, alpha.fields.fix));
        return result;
    }
    case SCISSOR_BOUNDS: {
        scissor_reg scissor = { .data = value };
        JSValue result = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, result, "x0", JS_NewInt32(ctx, scissor.fields.x0));
        JS_SetPropertyStr(ctx, result, "y0", JS_NewInt32(ctx, scissor.fields.y0));
        JS_SetPropertyStr(ctx, result, "x1", JS_NewInt32(ctx, scissor.fields.x1));
        JS_SetPropertyStr(ctx, result, "y1", JS_NewInt32(ctx, scissor.fields.y1));
        return result;
    }
    case ALPHA_TEST_ENABLE:
    case DST_ALPHA_TEST_ENABLE:
    case DEPTH_TEST_ENABLE:
    case PIXEL_ALPHA_BLEND_ENABLE:
        return JS_NewBool(ctx, value != 0);
    default:
        return JS_NewInt64(ctx, (int64_t)value);
    }
}

static JSValue js_screen_switch_context(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 0, 0, "Screen.switchContext"))
        return JS_EXCEPTION;
    return JS_NewInt32(ctx, screen_switch_context());
}

static JSValue screen_flush(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 0, 0, "Screen.flush"))
        return JS_EXCEPTION;
    owl_flush_packet();
    return JS_UNDEFINED;
}

static JSValue screen_set_blend_mode(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    int32_t mode;
    if (!screen_argc(ctx, argc, 1, 1, "Screen.setBlendMode"))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &mode, argv[0]))
        return JS_EXCEPTION;
    if (mode < ATHENA_BLEND_ALPHA || mode > ATHENA_BLEND_REPLACE)
        return JS_ThrowRangeError(ctx, "Screen.setBlendMode mode is invalid");
    if (!getGSGLOBAL())
        return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    athena_graphics_set_blend_mode((AthenaBlendMode)mode);
    return JS_UNDEFINED;
}

static JSValue screen_get_blend_mode(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 0, 0, "Screen.getBlendMode"))
        return JS_EXCEPTION;
    return JS_NewInt32(ctx, (int32_t)athena_graphics_get_blend_mode());
}

static JSValue screen_clear_target(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    Color color = GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0);
    if (!screen_argc(ctx, argc, 0, 1, "Screen.clearTarget"))
        return JS_EXCEPTION;
    if (argc == 1 && !screen_color(ctx, argv[0], &color))
        return JS_EXCEPTION;
    if (!getGSGLOBAL())
        return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    athena_graphics_clear_target(color);
    return JS_UNDEFINED;
}

static JSValue screen_set_render_target(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    if (!screen_argc(ctx, argc, 1, 1, "Screen.setRenderTarget"))
        return JS_EXCEPTION;
    if (!getGSGLOBAL())
        return JS_ThrowInternalError(ctx, "Graphics service is not initialized");
    if (JS_IsNull(argv[0]) || JS_IsUndefined(argv[0])) {
        athena_graphics_set_render_target(NULL);
        return JS_UNDEFINED;
    }
    AthenaRenderTarget *target = render_target_this(ctx, argv[0]);
    if (!target)
        return JS_EXCEPTION;
    athena_graphics_set_render_target(target);
    return JS_UNDEFINED;
}

static JSValue screen_set_clip(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    int32_t x = 0, y = 0, w = 0, h = 0;
    if (!screen_argc(ctx, argc, 0, 4, "Screen.setClip"))
        return JS_EXCEPTION;
    if (argc != 0 && argc != 4)
        return JS_ThrowTypeError(ctx, "Screen.setClip expects 0 or 4 arguments");
    if (argc == 4) {
        if (JS_ToInt32(ctx, &x, argv[0]) || JS_ToInt32(ctx, &y, argv[1]) ||
            JS_ToInt32(ctx, &w, argv[2]) || JS_ToInt32(ctx, &h, argv[3]))
            return JS_EXCEPTION;
    }
    athena_view_set_clip(x, y, w, h);
    return JS_UNDEFINED;
}

static JSValue screen_get_clip(JSContext *ctx, JSValueConst this_val,
    int argc, JSValueConst *argv) {
    int x = 0, y = 0, w = 0, h = 0;
    JSValue result;
    if (!screen_argc(ctx, argc, 0, 0, "Screen.getClip"))
        return JS_EXCEPTION;
    athena_view_get_clip(&x, &y, &w, &h);
    result = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, result, "x", JS_NewInt32(ctx, x));
    JS_SetPropertyStr(ctx, result, "y", JS_NewInt32(ctx, y));
    JS_SetPropertyStr(ctx, result, "width", JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, result, "height", JS_NewInt32(ctx, h));
    return result;
}

static JSValue js_rt_ctor(JSContext *ctx, JSValueConst new_target, int argc,
    JSValueConst *argv) {
    int32_t width, height, psm = GS_PSM_CT32;
    AthenaRenderTarget *target;
    JSValue obj, proto;

    if (!screen_argc(ctx, argc, 2, 3, "Screen.RenderTarget"))
        return JS_EXCEPTION;
    if (JS_ToInt32(ctx, &width, argv[0]) || JS_ToInt32(ctx, &height, argv[1]))
        return JS_EXCEPTION;
    if (argc == 3 && !JS_IsUndefined(argv[2]) && JS_ToInt32(ctx, &psm, argv[2]))
        return JS_EXCEPTION;

    target = athena_render_target_create(width, height, psm);
    if (!target)
        return JS_ThrowInternalError(ctx,
            "Screen.RenderTarget failed to allocate %dx%d render target in VRAM",
            (int)width, (int)height);

    if (JS_IsUndefined(new_target)) {
        obj = JS_NewObjectClass(ctx, (int)render_target_class_id);
    } else {
        proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsException(proto)) {
            athena_render_target_destroy(target);
            return proto;
        }
        obj = JS_NewObjectProtoClass(ctx, proto, render_target_class_id);
        JS_FreeValue(ctx, proto);
    }
    if (JS_IsException(obj)) {
        athena_render_target_destroy(target);
        return obj;
    }
    JS_SetOpaque(obj, target);
    return obj;
}

static JSValue js_rt_clear(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    AthenaRenderTarget *target = render_target_this(ctx, this_val);
    Color color = GS_SETREG_RGBAQ(0, 0, 0, 0x80, 0);
    AthenaRenderTarget *prev;
    if (!target || !screen_argc(ctx, argc, 0, 1, "RenderTarget.clear"))
        return JS_EXCEPTION;
    if (argc == 1 && !screen_color(ctx, argv[0], &color))
        return JS_EXCEPTION;
    prev = athena_graphics_get_render_target();
    if (prev != target)
        athena_graphics_set_render_target(target);
    athena_graphics_clear_target(color);
    if (prev != target)
        athena_graphics_set_render_target(prev);
    return JS_UNDEFINED;
}

static JSValue js_rt_bake_alpha(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    AthenaRenderTarget *target = render_target_this(ctx, this_val);
    if (!target || !screen_argc(ctx, argc, 0, 0, "RenderTarget.bakeAlpha"))
        return JS_EXCEPTION;
    return JS_NewBool(ctx, athena_render_target_bake_alpha(target));
}

static JSValue js_rt_desaturate(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    AthenaRenderTarget *target = render_target_this(ctx, this_val);
    double amount = 1.0;
    if (!target || !screen_argc(ctx, argc, 0, 1, "RenderTarget.desaturate"))
        return JS_EXCEPTION;
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && JS_ToFloat64(ctx, &amount, argv[0]))
        return JS_EXCEPTION;
    return JS_NewBool(ctx, athena_render_target_desaturate(target, (float)amount));
}

static JSValue screen_desaturate(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    double amount = 1.0;
    (void)this_val;
    if (!screen_argc(ctx, argc, 0, 1, "Screen.desaturate"))
        return JS_EXCEPTION;
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && JS_ToFloat64(ctx, &amount, argv[0]))
        return JS_EXCEPTION;
    return JS_NewBool(ctx, athena_graphics_desaturate_screen((float)amount));
}

static JSValue js_rt_draw(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    AthenaRenderTarget *target = render_target_this(ctx, this_val);
    GSSURFACE *surface;
    double x = 0.0, y = 0.0, w, h;
    Color color = GS_SETREG_RGBAQ(0x80, 0x80, 0x80, 0x80, 0);

    if (!target || !screen_argc(ctx, argc, 2, 5, "RenderTarget.draw"))
        return JS_EXCEPTION;
    surface = athena_render_target_surface(target);
    if (!surface)
        return JS_ThrowInternalError(ctx, "RenderTarget surface is not valid");
    w = (double)surface->Width;
    h = (double)surface->Height;
    if (JS_ToFloat64(ctx, &x, argv[0]) || JS_ToFloat64(ctx, &y, argv[1]))
        return JS_EXCEPTION;
    if (argc >= 3 && !JS_IsUndefined(argv[2]) && JS_ToFloat64(ctx, &w, argv[2]))
        return JS_EXCEPTION;
    if (argc >= 4 && !JS_IsUndefined(argv[3]) && JS_ToFloat64(ctx, &h, argv[3]))
        return JS_EXCEPTION;
    if (argc >= 5 && !JS_IsUndefined(argv[4]) && !screen_color(ctx, argv[4], &color))
        return JS_EXCEPTION;

    draw_image(surface, (float)x, (float)y, (float)w, (float)h,
        0.0f, 0.0f, (float)surface->Width, (float)surface->Height, color);
    return JS_UNDEFINED;
}

static JSValue js_rt_free(JSContext *ctx, JSValueConst this_val, int argc,
    JSValueConst *argv) {
    AthenaRenderTarget *target = render_target_this(ctx, this_val);
    if (!target || !screen_argc(ctx, argc, 0, 0, "RenderTarget.free"))
        return JS_EXCEPTION;
    JS_SetOpaque((JSValue)this_val, NULL);
    athena_render_target_destroy(target);
    return JS_UNDEFINED;
}

enum {
    RT_PROP_WIDTH,
    RT_PROP_HEIGHT,
    RT_PROP_PSM,
    RT_PROP_VRAM_BYTES,
    RT_PROP_FILTER,
    RT_PROP_PRESERVE_ALPHA,
};

static JSValue js_rt_get(JSContext *ctx, JSValueConst this_val, int magic) {
    AthenaRenderTarget *target = render_target_this(ctx, this_val);
    if (!target)
        return JS_EXCEPTION;
    switch (magic) {
        case RT_PROP_WIDTH: return JS_NewInt32(ctx, athena_render_target_width(target));
        case RT_PROP_HEIGHT: return JS_NewInt32(ctx, athena_render_target_height(target));
        case RT_PROP_PSM: return JS_NewInt32(ctx, athena_render_target_psm(target));
        case RT_PROP_VRAM_BYTES: return JS_NewUint32(ctx, athena_render_target_vram_bytes(target));
        case RT_PROP_FILTER: return JS_NewUint32(ctx, athena_render_target_get_filter(target));
        case RT_PROP_PRESERVE_ALPHA: return JS_NewBool(ctx, athena_render_target_get_preserve_alpha(target));
        default: return JS_UNDEFINED;
    }
}

static JSValue js_rt_set(JSContext *ctx, JSValueConst this_val, JSValueConst val,
    int magic) {
    AthenaRenderTarget *target = render_target_this(ctx, this_val);
    uint32_t filter;
    if (!target)
        return JS_EXCEPTION;
    if (magic == RT_PROP_FILTER) {
        if (JS_ToUint32(ctx, &filter, val))
            return JS_EXCEPTION;
        athena_render_target_set_filter(target, filter);
        return JS_UNDEFINED;
    }
    if (magic == RT_PROP_PRESERVE_ALPHA) {
        int enable = JS_ToBool(ctx, val);
        if (enable < 0)
            return JS_EXCEPTION;
        if (!athena_render_target_set_preserve_alpha(target, enable))
            return JS_ThrowTypeError(ctx, "RenderTarget.preserveAlpha requires a CT32 target");
        return JS_UNDEFINED;
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry rt_proto[] = {
    JS_CFUNC_DEF("clear", 1, js_rt_clear),
    JS_CFUNC_DEF("bakeAlpha", 0, js_rt_bake_alpha),
    JS_CFUNC_DEF("desaturate", 1, js_rt_desaturate),
    JS_CFUNC_DEF("draw", 5, js_rt_draw),
    JS_CFUNC_DEF("free", 0, js_rt_free),
    JS_CGETSET_MAGIC_DEF("width", js_rt_get, NULL, RT_PROP_WIDTH),
    JS_CGETSET_MAGIC_DEF("height", js_rt_get, NULL, RT_PROP_HEIGHT),
    JS_CGETSET_MAGIC_DEF("psm", js_rt_get, NULL, RT_PROP_PSM),
    JS_CGETSET_MAGIC_DEF("vramBytes", js_rt_get, NULL, RT_PROP_VRAM_BYTES),
    JS_CGETSET_MAGIC_DEF("filter", js_rt_get, js_rt_set, RT_PROP_FILTER),
    JS_CGETSET_MAGIC_DEF("preserveAlpha", js_rt_get, js_rt_set, RT_PROP_PRESERVE_ALPHA),
};

static const JSCFunctionListEntry screen_funcs[] = {
    JS_CFUNC_DEF("flip", 0, screen_flip),
    JS_CFUNC_DEF("clear", 1, screen_clear),
    JS_CFUNC_DEF("waitVblankStart", 0, screen_wait_vblank),
    JS_CFUNC_DEF("setFlipMode", 1, screen_set_flip_mode),
    JS_CFUNC_DEF("waitPresent", 0, screen_wait_present),
    JS_CFUNC_DEF("setVSync", 1, screen_set_vsync),
    JS_CFUNC_DEF("setFrameCounter", 1, screen_set_frame_counter),
    JS_CFUNC_DEF("getMemoryStats", 1, screen_memory_stats),
    JS_CFUNC_DEF("getFreeVRAM", 0, screen_free_vram),
    JS_CFUNC_DEF("getFPS", 1, screen_fps),
    JS_CFUNC_DEF("getMode", 0, screen_get_mode),
    JS_CFUNC_DEF("setMode", 1, screen_set_mode),
    JS_CFUNC_DEF("alphaEquation", 5, screen_alpha_equation),
    JS_CFUNC_DEF("getParam", 1, screen_get_param),
    JS_CFUNC_DEF("setParam", 2, screen_set_param),
    JS_CFUNC_DEF("switchContext", 0, js_screen_switch_context),
    JS_CFUNC_DEF("flush", 0, screen_flush),
    JS_CFUNC_DEF("setBlendMode", 1, screen_set_blend_mode),
    JS_CFUNC_DEF("getBlendMode", 0, screen_get_blend_mode),
    JS_CFUNC_DEF("clearTarget", 1, screen_clear_target),
    JS_CFUNC_DEF("setRenderTarget", 1, screen_set_render_target),
    JS_CFUNC_DEF("setClip", 4, screen_set_clip),
    JS_CFUNC_DEF("getClip", 0, screen_get_clip),
    JS_CFUNC_DEF("desaturate", 1, screen_desaturate),
    JS_PROP_INT32_DEF("BLEND_ALPHA", ATHENA_BLEND_ALPHA, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("BLEND_ADDITIVE", ATHENA_BLEND_ADDITIVE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("BLEND_MULTIPLY", ATHENA_BLEND_MULTIPLY, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("BLEND_REPLACE", ATHENA_BLEND_REPLACE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("NEAREST", GS_FILTER_NEAREST, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("LINEAR", GS_FILTER_LINEAR, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("VRAM_SIZE", VRAM_SIZE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("VRAM_USED_TOTAL", VRAM_USED_TOTAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("VRAM_USED_STATIC", VRAM_USED_STATIC, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("VRAM_USED_DYNAMIC", VRAM_USED_DYNAMIC, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("VRAM_UPLOADED", VRAM_UPLOADED, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_TEST_ENABLE", ALPHA_TEST_ENABLE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_TEST_METHOD", ALPHA_TEST_METHOD, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_TEST_REF", ALPHA_TEST_REF, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_TEST_FAIL", ALPHA_TEST_FAIL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DST_ALPHA_TEST_ENABLE", DST_ALPHA_TEST_ENABLE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DST_ALPHA_TEST_METHOD", DST_ALPHA_TEST_METHOD, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DEPTH_TEST_ENABLE", DEPTH_TEST_ENABLE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DEPTH_TEST_METHOD", DEPTH_TEST_METHOD, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_BLEND_EQUATION", ALPHA_BLEND_EQUATION, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("SCISSOR_BOUNDS", SCISSOR_BOUNDS, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("PIXEL_ALPHA_BLEND_ENABLE", PIXEL_ALPHA_BLEND_ENABLE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("COLOR_CLAMP_MODE", COLOR_CLAMP_MODE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_NEVER", ALPHA_NEVER, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_ALWAYS", ALPHA_ALWAYS, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_LESS", ALPHA_LESS, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_LEQUAL", ALPHA_LEQUAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_EQUAL", ALPHA_EQUAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_GEQUAL", ALPHA_GEQUAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_GREATER", ALPHA_GREATER, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_NEQUAL", ALPHA_NEQUAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_FAIL_NO_UPDATE", ALPHA_FAIL_NO_UPDATE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_FAIL_FB_ONLY", ALPHA_FAIL_FB_ONLY, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_FAIL_ZB_ONLY", ALPHA_FAIL_ZB_ONLY, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_FAIL_RGB_ONLY", ALPHA_FAIL_RGB_ONLY, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DST_ALPHA_ZERO", DEST_ALPHA_ZERO, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DST_ALPHA_ONE", DEST_ALPHA_ONE, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DEPTH_NEVER", DEPTH_NEVER, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DEPTH_ALWAYS", DEPTH_ALWAYS, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DEPTH_GEQUAL", DEPTH_GEQUAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DEPTH_GREATER", DEPTH_GREATER, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("SRC_RGB", SRC_RGB, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DST_RGB", DST_RGB, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ZERO_RGB", ZERO_RGB, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("SRC_ALPHA", SRC_ALPHA, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DST_ALPHA", DST_ALPHA, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("ALPHA_FIX", ALPHA_FIX, JS_PROP_CONFIGURABLE),
    JS_PROP_INT64_DEF("BLEND_DEFAULT", GS_ALPHA_BLEND_NORMAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT64_DEF("BLEND_ADD_NOALPHA", GS_ALPHA_BLEND_ADD_NOALPHA, JS_PROP_CONFIGURABLE),
    JS_PROP_INT64_DEF("BLEND_ADD", GS_ALPHA_BLEND_ADD, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("NTSC", GS_MODE_NTSC, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("PAL", GS_MODE_PAL, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DTV_480p", GS_MODE_DTV_480P, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DTV_576p", GS_MODE_DTV_576P, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DTV_720p", GS_MODE_DTV_720P, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DTV_1080i", GS_MODE_DTV_1080I, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("INTERLACED", GS_INTERLACED, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("PROGRESSIVE", GS_NONINTERLACED, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("FIELD", GS_FIELD, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("FRAME", GS_FRAME, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("CT32", GS_PSM_CT32, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("CT24", GS_PSM_CT24, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("CT16", GS_PSM_CT16, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("CT16S", GS_PSM_CT16S, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("Z32", GS_ZBUF_32, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("Z24", GS_ZBUF_24, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("Z16", GS_ZBUF_16, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("Z16S", GS_ZBUF_16S, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DRAW_BUFFER", DRAW_BUFFER, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DISPLAY_BUFFER", DISPLAY_BUFFER, JS_PROP_CONFIGURABLE),
    JS_PROP_INT32_DEF("DEPTH_BUFFER", DEPTH_BUFFER, JS_PROP_CONFIGURABLE)
};

static int screen_module_init(JSContext *ctx, JSModuleDef *module) {
    JSValue proto, ctor;
    graphics_service_init();
    if (athena_register_class(ctx, &render_target_class_id, &render_target_class) < 0)
        return -1;
    proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, proto, rt_proto, countof(rt_proto));
    JS_SetClassProto(ctx, render_target_class_id, proto);
    ctor = JS_NewCFunction2(ctx, js_rt_ctor, "RenderTarget", 2, JS_CFUNC_constructor, 0);
    JS_SetConstructor(ctx, ctor, proto);
    JS_SetModuleExport(ctx, module, "RenderTarget", ctor);
    return JS_SetModuleExportList(ctx, module, screen_funcs,
        countof(screen_funcs));
}

JSModuleDef *athena_screen_init(JSContext *ctx) {
    JSModuleDef *m = athena_push_module(ctx, screen_module_init, screen_funcs,
        countof(screen_funcs), "Screen");
    if (!m)
        return NULL;
    JS_AddModuleExport(ctx, m, "RenderTarget");
    return m;
}
