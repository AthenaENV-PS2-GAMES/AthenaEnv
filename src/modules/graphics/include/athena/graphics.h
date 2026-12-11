#ifndef GRAPHICS_H
#define GRAPHICS_H

#include <stdint.h>
#include <stddef.h>

#include <kernel.h>

#include <gsKit.h>
#include <dmaKit.h>

#include <math3d.h>

#include <packet2.h>
#include <packet2_utils.h>

#include <athena/graphics/view.h>

#undef GS_PSMZ_32 
#undef GS_PSMZ_24 
#undef GS_PSMZ_16 
#undef GS_PSMZ_16S

#define GS_PSMZ_32  0x30
#define GS_PSMZ_24  0x31
#define GS_PSMZ_16  0x32
#define GS_PSMZ_16S 0x3A

#define GS_ZBUF_32  0x00
#define GS_ZBUF_24  0x01
#define GS_ZBUF_16  0x02
#define GS_ZBUF_16S 0x0A

#define CHANNEL_SHUFFLE_RED 0x000000FF
#define CHANNEL_SHUFFLE_GREEN 0x0000FF00
#define CHANNEL_SHUFFLE_BLUE 0x00FF0000
#define CHANNEL_SHUFFLE_ALPHA 0xFF000000

struct gsContext
{
	int16_t Mode;            ///< Display Mode
	int16_t Interlace;       ///< Interlace (On/Off)
	int16_t Field;           ///< Field / Frame
	uint8_t Dithering;        ///< Dithering (On/Off)
	int8_t DitherMatrix[16]; ///< Dithering Matrix
	uint8_t DoubleBuffering;	 ///< Enable/Disable Double Buffering
	uint8_t ZBuffering;       ///< Enable/Disable Z Buffering
	uint32_t ScreenBuffer[2]; ///< Screenbuffer Pointer Array
	uint32_t ZBuffer;         ///< ZBuffer Pointer
	uint8_t EvenOrOdd;        ///< Is ((GSREG*)CSR)->FIELD (Used for Interlace Correction)
	uint8_t DrawOrder;        ///< Drawing Order (GS_PER_OS/GS_OS_PER) (GS_PER_OS = Persitant objects always drawn first)
	uint8_t FirstFrame;       ///< Have we executed a frame yet?
	uint8_t DrawField;        ///< Field to draw (GS_FIELD_NORMAL/GS_FIELD_ODD/GS_FIELD_EVEN)
	uint8_t ActiveBuffer;     ///< Active Framebuffer
	int Width;           ///< Framebuffer Width (the mode's DW is a multiple of this value)
	int Height;          ///< Framebuffer Height (the mode's DH is a multiple of this value)
	int Aspect;          ///< Framebuffer Aspect Ratio (GS_ASPECT_4_3/GS_ASPECT_16_9)
	int OffsetX;         ///< X Window Offset
	int OffsetY;         ///< Y Window Offset
	int StartX;          ///< X Starting Coordinate (Used for Placement Correction) Default value
	int StartY;          ///< Y Starting Coordinate (Used for Placement Correction) Default value
	int StartXOffset;    ///< X Starting Coordinate (Used for Placement Correction) Additional correction
	int StartYOffset;    ///< Y Starting Coordinate (Used for Placement Correction) Additional correction
	int MagH;            ///< X Magnification Value (MAGH = DW / Width - 1)
	int MagV;            ///< Y Magnification Value (MAGV = DH / Height - 1)
	int DW;              ///< Total Display Area Width (DW = Width * (MAGH + 1))
    int DH;              ///< Total Display Area Height (DH = Height * (MAGH + 1))
	int PSM;             ///< Pixel Storage Method (Color Mode)
	int PSMZ;            ///< ZBuffer Pixel Storage Method
	int PrimContext;     ///< Primitive Context
	int PrimFogEnable;   ///< Primitive Fog Enable
	int PrimAAEnable;    ///< Primitive AntiAlaising Enable
	int PrimAlphaEnable; ///< Primitive Alpha Blending Enable
	uint64_t PrimAlpha;       ///< Primitive Alpha Value
};
typedef struct gsContext GSCONTEXT;

struct gsSurface
{
	uint32_t Width;		///< Width of the Texture
	uint32_t Height;		///< Height of the Texture
	uint8_t	PSM;		///< Pixel Storage Method (Color Format)
	uint8_t	ClutPSM;	///< CLUT Pixel Storage Method (Color Format)
	/* Opt-in: upload only the bands of rows the draws sample (see
	 * graphics_surface_bind_rows). Only for linear textures that are sampled,
	 * never written by the GS, and drawn with V inside [0, Height]. */
	uint8_t	PartialUpload;
	uint32_t	TBW;		///< Texture Base Width
	uint32_t *Mem;		///< EE Memory Pointer
	uint32_t *Clut;		///< EE CLUT Memory Pointer
	uint32_t Vram;		///< GS VRAM Memory Pointer
	uint32_t VramClut;	///< GS VRAM CLUT Memory Pointer
	uint32_t Filter;		///< NEAREST or LINEAR
	uint8_t ClutStorageMode;	///< CLUT Storage Mode
	uint8_t	Delayed;	///< Delay Texture Upload To VRAM
	uint8_t PageAligned;
	uint8_t Macroblock;	///< Data is in 16x16 macroblock format (for MPEG)
	uint32_t Mask;      ///< Framebuffer Mask
	/* Last OWL chain borrowing Mem/Clut. UINT64_MAX denotes standalone GIF
	 * upload; only the texture manager writes this internal ownership ticket. */
	uint64_t UploadGeneration;
};
typedef struct gsSurface GSSURFACE;

#define GRAPHICS_BIND_RESIDENT (-1)
#define GRAPHICS_BIND_ERROR    (-2)
#define GRAPHICS_TRANSFER_REQUEST_MASK 0x80000000u

int graphics_surface_init(GSSURFACE *surface);
void graphics_surface_release(GSSURFACE *surface);
int graphics_surface_bind(GSSURFACE *surface, bool async);
int graphics_surface_bind_sync(GSSURFACE *surface);
/* As graphics_surface_bind, for a draw that samples rows [v0, v1) only: a
 * surface with PartialUpload uploads just the bands those rows (plus one row
 * of filter margin) fall in. Any other surface binds whole. */
int graphics_surface_bind_rows(GSSURFACE *surface, bool async, float v0, float v1);
int graphics_surface_lock_and_bind(GSSURFACE *surface, bool async);
int graphics_surface_lock(GSSURFACE *surface);
int graphics_surface_unlock(GSSURFACE *surface);
bool graphics_surface_is_locked(const GSSURFACE *surface);
void graphics_surface_invalidate(GSSURFACE *surface);
int graphics_surface_copy_block(
	GSSURFACE *source, int source_x, int source_y,
	GSSURFACE *destination, int destination_x, int destination_y);

void athena_calculate_tbw(GSSURFACE *Texture);

void athena_set_tw_th(const GSSURFACE *Texture, int *tw, int *th);

void athena_texture_optimize(GSSURFACE *Texture);

/* CPU payload bytes: CT24 is packed RGB (3 B/pixel). DMA owners must allocate
 * and initialize a full final QW. GS allocation uses athena_vram_surface_size. */
uint32_t athena_surface_size(int width, int height, int psm);

uint32_t athena_vram_surface_size(int width, int height, int psm);

typedef enum {
	DRAW_BUFFER,
	DISPLAY_BUFFER,
	DEPTH_BUFFER
} eScreenBuffers;

typedef enum {
	ALPHA_TEST_ENABLE,
	ALPHA_TEST_METHOD,
	ALPHA_TEST_REF,
	ALPHA_TEST_FAIL,

	DST_ALPHA_TEST_ENABLE,
	DST_ALPHA_TEST_METHOD,

	DEPTH_TEST_ENABLE,
	DEPTH_TEST_METHOD,

	ALPHA_BLEND_EQUATION,
	SCISSOR_BOUNDS,
	PIXEL_ALPHA_BLEND_ENABLE,
	COLOR_CLAMP_MODE,
} eScreenParams;

typedef struct {
    uint64_t alpha_test_enabled     : 1;   
    uint64_t alpha_test_method      : 3;   
    uint64_t alpha_test_ref         : 8;   
    uint64_t alpha_fail_processing  : 2;   
    uint64_t dest_alpha_test_enabled: 1;   
    uint64_t dest_alpha_test_method : 1;   
    uint64_t depth_test_enabled     : 1;   
    uint64_t depth_test_method      : 2;   
    uint64_t                        : 45;  
} test_reg_fields;

typedef union {
	uint64_t data;
	test_reg_fields fields;
} test_reg;

typedef struct {
    uint64_t x0        : 11;
    uint64_t 		   : 5; 
    uint64_t x1        : 11;
    uint64_t 		   : 5; 
    uint64_t y0        : 11;
    uint64_t 	       : 5; 
    uint64_t y1        : 11;
    uint64_t 	       : 5; 
} scissor_reg_fields;

typedef union {
	uint64_t data;
	scissor_reg_fields fields;
} scissor_reg;

typedef struct {
    uint64_t a    : 2;  
    uint64_t b    : 2;  
    uint64_t c    : 2;  
    uint64_t d    : 2;  
    uint64_t      : 24;
    uint64_t fix  : 8;
    uint64_t      : 24; 
} alpha_reg_fields;

typedef union {
	uint64_t data;
	alpha_reg_fields fields;
} alpha_reg;

typedef enum {
    ALPHA_NEVER,  
    ALPHA_ALWAYS, 
    ALPHA_LESS,   
    ALPHA_LEQUAL, 
    ALPHA_EQUAL,  
    ALPHA_GEQUAL, 
    ALPHA_GREATER,
    ALPHA_NEQUAL  
} alpha_test_methods;

typedef enum {
    ALPHA_FAIL_NO_UPDATE = 0,    
    ALPHA_FAIL_FB_ONLY = 1,      
    ALPHA_FAIL_ZB_ONLY = 2,      
    ALPHA_FAIL_RGB_ONLY = 3      
} alpha_fail_processing;

typedef enum {
    DEST_ALPHA_ZERO = 0,   
    DEST_ALPHA_ONE = 1     
} dest_alpha_test_method;

typedef enum {
    DEPTH_NEVER = 0,   
    DEPTH_ALWAYS = 1,  
    DEPTH_GEQUAL = 2,  
    DEPTH_GREATER = 3  
} depth_test_method;

typedef enum {
	GS_CACHE_TEX0,
	GS_CACHE_TEX0_2,
	GS_CACHE_CLAMP,
	GS_CACHE_CLAMP_2,
	GS_CACHE_TEX1,
	GS_CACHE_TEX1_2,
	GS_CACHE_TEX2,
	GS_CACHE_TEX2_2,
	GS_CACHE_XYOFFSET,
	GS_CACHE_XYOFFSET_2,
	GS_CACHE_PRMODECONT,
	GS_CACHE_PRMODE,
	GS_CACHE_TEXCLUT,
	GS_CACHE_MIPTBP1,
	GS_CACHE_MIPTBP1_2,
	GS_CACHE_MIPTBP2,
	GS_CACHE_MIPTBP2_2,
	GS_CACHE_TEXA,
	GS_CACHE_SCISSOR,
	GS_CACHE_SCISSOR_2,
	GS_CACHE_ALPHA,
	GS_CACHE_ALPHA_2,
	GS_CACHE_DIMX,
	GS_CACHE_DTHE,
	GS_CACHE_COLCLAMP,
	GS_CACHE_TEST,
	GS_CACHE_TEST_2,
	GS_CACHE_PABE,
	GS_CACHE_FBA,
	GS_CACHE_FBA_2,
	GS_CACHE_FRAME,
	GS_CACHE_FRAME_2,
	GS_CACHE_ZBUF,
	GS_CACHE_ZBUF_2,

	GS_CACHE_SIZE
} eGSRegCacheEntries;

uint64_t get_register(int reg_id);

void set_register(int reg_id, uint64_t data);
void set_register_force(int reg_id, uint64_t data);

uint64_t get_screen_param(uint8_t param);

void set_screen_param(uint8_t param, uint64_t value);

void set_screen_buffer(eScreenBuffers id, GSSURFACE *buf, uint32_t mask);

int screen_switch_context();

void flush_gs_texcache();

// The GS's alpha blending formula is fixed but it contains four variables that can be reconfigured:
// Output = (((A - B) * C) >> 7) + D
// A, B, and D are colors and C is an alpha value. Their specific values come from the ALPHA register:
//       A                B                C                   D
//   0   Source RGB       Source RGB       Source alpha        Source RGB
//   1   Framebuffer RGB  Framebuffer RGB  Framebuffer alpha   Framebuffer RGB
//   2   0                0                FIX                 0
//   3   Reserved         Reserved         Reserved            Reserved

#define SRC_RGB 0
#define DST_RGB 1
#define ZERO_RGB 2

#define SRC_ALPHA 0
#define DST_ALPHA 1
#define ALPHA_FIX 2

#define ALPHA_EQUATION(A,B,C,D,FIX) ( (((uint64_t)(A))&3) | ((((uint64_t)(B))&3)<<2) | ((((uint64_t)(C))&3)<<4) | ((((uint64_t)(D))&3)<<6) | ((((uint64_t)(FIX))&0xffULL)<<32UL) )//(A - B)*C >> 7 + D

#define GS_ALPHA_BLEND_NORMAL         (ALPHA_EQUATION(SRC_RGB, DST_RGB, SRC_ALPHA, DST_ALPHA, 0x00))
#define GS_ALPHA_BLEND_ADD_NOALPHA    (ALPHA_EQUATION(SRC_RGB, ZERO_RGB, ALPHA_FIX, DST_ALPHA, 0x80))
#define GS_ALPHA_BLEND_ADD            (ALPHA_EQUATION(SRC_RGB, ZERO_RGB, SRC_ALPHA, DST_ALPHA, 0x00))
/*
 * Multiplicative modulation on the PS2 GS: Output = ((Cd - 0) * As) >> 7 + 0 = Cd * (As / 128).
 * Note: the GS ALPHA_1 unit takes a scalar C factor (As, Ad or FIX), so lightmap
 * compositing modulates destination RGB by the source texture's Alpha channel (0x00..0x80).
 * For RGB lightmaps built with ATHENA_BLEND_ADDITIVE in an AthenaRenderTarget, call
 * athena_render_target_bake_alpha(rt) first to copy accumulated intensity into Alpha.
 */
#define GS_ALPHA_BLEND_MULTIPLY       (ALPHA_EQUATION(DST_RGB, ZERO_RGB, SRC_ALPHA, ZERO_RGB, 0x00))
/* Direct copy: Output = ((Cs - 0) * 0x80) >> 7 + 0 = Cs (paired with ABE = 0). */
#define GS_ALPHA_BLEND_REPLACE        (ALPHA_EQUATION(SRC_RGB, ZERO_RGB, ALPHA_FIX, ZERO_RGB, 0x80))

/*
 * 2D blend modes for the GS pipeline.
 * Restored to ATHENA_BLEND_ALPHA automatically on frame flips (setactive).
 *
 * GS ALPHA_1 equation: Output = (((A - B) * C) >> 7) + D
 *   - ATHENA_BLEND_ALPHA:    A=SRC_RGB, B=DST_RGB,  C=SRC_ALPHA, D=DST_RGB,  FIX=0x00, ABE=1 -> Cs*As + Cd*(1-As)
 *   - ATHENA_BLEND_ADDITIVE: A=SRC_RGB, B=ZERO_RGB, C=SRC_ALPHA, D=DST_RGB,  FIX=0x00, ABE=1 -> Cs*As + Cd
 *   - ATHENA_BLEND_MULTIPLY: A=DST_RGB, B=ZERO_RGB, C=SRC_ALPHA, D=ZERO_RGB, FIX=0x00, ABE=1 -> (Cd*As) >> 7
 *   - ATHENA_BLEND_REPLACE:  A=SRC_RGB, B=ZERO_RGB, C=ALPHA_FIX, D=ZERO_RGB, FIX=0x80, ABE=0 -> Cs (no blend)
 */
typedef enum {
	ATHENA_BLEND_ALPHA = 0,
	ATHENA_BLEND_ADDITIVE = 1,
	ATHENA_BLEND_MULTIPLY = 2,
	ATHENA_BLEND_REPLACE = 3,
} AthenaBlendMode;

/* Sets/queries the active 2D blend mode. Updates GS_ALPHA_1/2 and PrimAlphaEnable. */
void athena_graphics_set_blend_mode(AthenaBlendMode mode);
AthenaBlendMode athena_graphics_get_blend_mode(void);

/*
 * Offscreen render-to-texture target resident in GS VRAM (page-aligned, locked).
 *
 * Dimensions must be powers of two with width in [64, 1024] and height in [32, 1024]
 * (whole 64x32 GS pages). Supported PSMs: GS_PSM_CT32 (default, 4 B/px, required for
 * Alpha channel / lightmap multiply), GS_PSM_CT24 (4 B/px in VRAM), GS_PSM_CT16 / CT16S (2 B/px).
 *
 * Approximate VRAM consumption:
 *   - 128x128 CT32:  64 KiB  ( 8 GS pages)
 *   - 256x256 CT32: 256 KiB  (32 GS pages, ~6.25% of 4 MiB VRAM; recommended for 2D lightmaps)
 *   - 256x256 CT16: 128 KiB  (16 GS pages)
 *   - 512x256 CT32: 512 KiB  (64 GS pages)
 *
 * Best practices:
 *   - Create long-lived render targets once (e.g. at startup/level load) rather than per frame.
 *   - Always restore the main framebuffer with athena_graphics_set_render_target(NULL) before
 *     sampling the target or flipping; unbinding automatically issues GS_TEXFLUSH.
 *   - Destroy unused targets with athena_render_target_destroy() to return locked VRAM.
 */
typedef struct AthenaRenderTarget AthenaRenderTarget;

AthenaRenderTarget *athena_render_target_create(int width, int height, int psm);
void athena_render_target_destroy(AthenaRenderTarget *rt);
GSSURFACE *athena_render_target_surface(AthenaRenderTarget *rt);
int athena_render_target_width(const AthenaRenderTarget *rt);
int athena_render_target_height(const AthenaRenderTarget *rt);
int athena_render_target_psm(const AthenaRenderTarget *rt);
uint32_t athena_render_target_vram_bytes(const AthenaRenderTarget *rt);
void athena_render_target_set_filter(AthenaRenderTarget *rt, uint32_t filter);
uint32_t athena_render_target_get_filter(const AthenaRenderTarget *rt);
/* CT32 only: when enabled, drawing leaves the RT alpha byte untouched (FBMSK);
 * clear() still writes it. Returns false for non-CT32 targets. */
bool athena_render_target_set_preserve_alpha(AthenaRenderTarget *rt, bool enable);
bool athena_render_target_get_preserve_alpha(const AthenaRenderTarget *rt);

/*
 * Copies the accumulated Red channel (0..255) of a CT32 render target into its
 * own Alpha channel (0..0x80) in VRAM using hardware GS channel shuffle (FBMASK
 * preserves RGB). Call after drawing additive light halos into a lightmap target
 * and before compositing it over the main framebuffer with ATHENA_BLEND_MULTIPLY.
 * Returns true on success.
 */
bool athena_render_target_bake_alpha(AthenaRenderTarget *rt);

/*
 * Converts RGB of a CT32 or CT24 render target to Rec.601 luminance grayscale
 * in-place in VRAM via GS hardware channel shuffle. `amount` in [0.0, 1.0]
 * blends between original color (0) and full grayscale (1), preserving Alpha.
 * Returns true on success.
 */
bool athena_render_target_desaturate(AthenaRenderTarget *rt, float amount);

/*
 * Desaturates the currently active draw target (bound RenderTarget, or main
 * framebuffer when none is bound) in-place in VRAM. Requires CT32 or CT24.
 */
bool athena_graphics_desaturate_screen(float amount);

/*
 * Binds `rt` as the active draw target (updating FRAME, SCISSOR and XYOFFSET),
 * or restores the main framebuffer when `rt` is NULL (also issuing GS_TEXFLUSH).
 */
void athena_graphics_set_render_target(AthenaRenderTarget *rt);
AthenaRenderTarget *athena_graphics_get_render_target(void);
/* Active target dimensions (offscreen RT if bound, else main framebuffer). */
void athena_graphics_get_target_size(int *width, int *height);

extern GSCONTEXT *gsGlobal;
extern GSSURFACE *cur_screen_buffer[3];
extern GSSURFACE *main_screen_buffer[3];

//remove fontm specific things here
typedef enum {
    FONT_TYPE_FNT,
    FONT_TYPE_BMP_DAT,
    FONT_TYPE_PNG_DAT,
    FONT_TYPE_JPEG_DAT
} eTextureFontTypes;

/// gsKit Font Structure
/// This structure holds all relevant data for any
/// given font object, regardless of original format or type.
struct gsFont
{
	char *Path;		///< Path (string) to the Font File
	char *Path_DAT;		///< Path (string) to the Glyph DAT File
	u8 Type;		///< Font Type
	u8 *RawData;		///< Raw File Data
	int RawSize;		///< Raw File Datasize
	GSSURFACE *Texture;	///< Font Texture Object
	u32 CharWidth;		///< Character Width
	u32 CharHeight;		///< Character Height
	u32 HChars;		///< Character Rows
	u32 VChars;		///< Character Columns
	s16 *Additional;		///< Additional Font Data
    int pgcount;    /// Number of pages used in one call to gsKit_font_print_scaled
};
typedef struct gsFont GSFONT;

/// GSKit CLUT base struct. This should've been in gsKit from the start :)
typedef struct
{
    u8 PSM;       ///< Pixel Storage Method (Color Format)
    u8 ClutPSM;   ///< CLUT Pixel Storage Method (Color Format)
    u32 *Clut;    ///< EE CLUT Memory Pointer
    u32 VramClut; ///< GS VRAM CLUT Memory Pointer
} GSCLUT;

typedef struct
{
    float x, y;
    float u, v;
} rm_tx_coord_t;

typedef struct
{
    rm_tx_coord_t ul;
    rm_tx_coord_t br;
    u64 color;
    GSSURFACE *txt;
} rm_quad_t;

typedef enum {
    COLOR_MODULATE,
    COLOR_DECAL,
    COLOR_HIGHLIGHT,
    COLOR_HIGHLIGHT2
} eColorFunctions;

typedef u64 Color;
#define A(color) ((u8)(color >> 24 & 0xFF))
#define B(color) ((u8)(color >> 16 & 0xFF))
#define G(color) ((u8)(color >> 8 & 0xFF))
#define R(color) ((u8)(color & 0xFF))

void init_graphics();
void graphics_service_init();
/* Drains VIF/GIF and waits for raster completion before releasing/reusing VRAM.
 * Main thread only; does not flip or wait for VSync. */
void graphics_wait_idle(void);

void clearScreen(Color color);
/* Clears the currently bound target (offscreen RT or main framebuffer) with exact RGBA. */
void athena_graphics_clear_target(Color color);

extern void (*flipScreen)();

void graphicWaitVblankStart();

/* Vertical blanks counted since the graphics service started; wraps around. */
uint32_t graphicVblankCount(void);

void setVSync(bool vsync_flag);

bool getVSync(void);

void toggleFrameCounter(bool enable);

GSCONTEXT *getGSGLOBAL();

int GetInterlacedFrameMode();

typedef enum {
	VRAM_SIZE,
	VRAM_USED_TOTAL,
	VRAM_USED_STATIC,
	VRAM_USED_DYNAMIC,
	VRAM_UPLOADED
} eVRAMBlockType;

int getFreeVRAM(int mode);

float FPSCounter(int interval);

int setVideoMode(s16 mode, int width, int height, int psm, s16 interlace, s16 field, bool zbuffering, int psmz, bool double_buffering, uint8_t pass_count);

typedef enum {
	ATHENA_IMAGE_LOAD_OK = 0,
	ATHENA_IMAGE_LOAD_OPEN = 1,
	ATHENA_IMAGE_LOAD_FORMAT = 2,
	ATHENA_IMAGE_LOAD_DECODE = 3,
	ATHENA_IMAGE_LOAD_SURFACE = 4,
	ATHENA_IMAGE_LOAD_UPLOAD = 5,
	ATHENA_IMAGE_LOAD_TOO_LARGE = 6
} AthenaImageLoadError;

int load_image_ex(GSSURFACE* image, const char* path, bool delayed,
	AthenaImageLoadError *error);
/* load_image_ex() from memory: PNG, JPEG or BMP bytes, borrowed for the call. */
int load_image_memory_ex(GSSURFACE* image, const void* data, size_t size,
	bool delayed, AthenaImageLoadError *error);
int load_image(GSSURFACE* image, const char* path, bool delayed);

void draw_image(GSSURFACE* source, float x, float y, float width, float height, float startx, float starty, float endx, float endy, Color color);
void draw_image_rotate(GSSURFACE* source, float x, float y, float width, float height, float startx, float starty, float endx, float endy, float angle, Color color);

typedef struct {
	float x;
	float y;

	Color rgba;
} prim_point;

typedef struct {
	float x;
	float y;

	float x2;
	float y2;

	Color rgba;
} prim_line;

typedef struct {
	float x;
	float y;
    Color rgba;

	float x2;
	float y2;
    Color rgba2;
} prim_gouraud_line;

typedef struct {
	float x;
	float y;

	float x2;
	float y2;

	float x3;
	float y3;

	Color rgba;
} prim_triangle;

typedef struct {
	float x;
	float y;
    Color rgba;

	float x2;
	float y2;
    Color rgba2;

	float x3;
	float y3;
	Color rgba3;
} prim_gouraud_triangle;

typedef struct {
	float x;
	float y;
	float u;
	float v;

	float x2;
	float y2;
	float u2;
	float v2;

	float x3;
	float y3;
	float u3;
	float v3;

	Color rgba;
} prim_tex_triangle;

typedef struct {
	float x;
	float y;
	float u;
	float v;
    Color rgba;

	float x2;
	float y2;
	float u2;
	float v2;
    Color rgba2;

	float x3;
	float y3;
	float u3;
	float v3;
	Color rgba3;
} prim_tex_gouraud_triangle;

typedef struct {
	float x;
	float y;
	float u1;
	float v1;

	float w;
	float h;
	float u2;
	float v2;

	Color rgba;
} prim_tex_sprite;

void draw_point_list(float x, float y, prim_point *list, int list_size);

void draw_line_list(float x, float y, prim_line *list, int list_size);
/* Preprojected pixel-space segments. Ignores the 2D view; caller guarantees
 * finite coordinates in [-16383,16383]. Same half-away-from-zero pixel
 * rounding, color, scissor and packet ownership as draw_line_list(). */
#include <athena/graphics/screen_lines.h>
void draw_screen_line_list(const AthenaScreenLine *list, int list_size);

void draw_line_gouraud_list(float x, float y, prim_gouraud_line *list, int list_size);

void draw_triangle_list(float x, float y, prim_triangle *list, int list_size);

void draw_triangle_gouraud_list(float x, float y, prim_gouraud_triangle *list, int list_size);

void draw_tex_triangle_list(GSSURFACE* source, float x, float y, prim_tex_triangle *list, int list_size);

void draw_tex_triangle_gouraud_list(GSSURFACE* source, float x, float y, prim_tex_gouraud_triangle *list, int list_size);
void draw_tex_triangle_gouraud_list_ex(GSSURFACE *source, float x, float y,
    prim_tex_gouraud_triangle *list, int list_size, eColorFunctions function);

void draw_image_list(GSSURFACE* source, float x, float y, prim_tex_sprite *list, int list_size);

/* A textured rectangle between two corners, texels u1,v1 to u2,v2. */
typedef struct {
	float x1, y1, x2, y2;
	float u1, v1, u2, v2;
} prim_tex_rect;

/*
 * Rectangles of one texture in one color, through the 2D view: one packet
 * of triangles per batch instead of one per rectangle. UVs keep their
 * 1/16 texel precision (glyphs sample half texels). Meant for rotating
 * views, where rectangles cannot be GS sprites; any view works.
 */
void draw_tex_rect_list(GSSURFACE *source, const prim_tex_rect *list, int count,
	Color color);

void gs_copy_block(GSSURFACE *src, int src_x, int src_y, GSSURFACE *dst, int dst_x, int dst_y);

void draw_point(float x, float y, Color color);
void draw_line(float x, float y, float x2, float y2, Color color);
void draw_sprite(float x, float y, int width, int height, Color color);
/*
 * draw_sprite() with fractional sizes: under a camera a world rectangle of
 * 0.5 units is 2 pixels at zoom 4. Same result for whole sizes.
 */
void draw_rect_f(float x, float y, float width, float height, Color color);
void draw_circle(float x, float y, float radius, u64 color, u8 filled);
void draw_circle_ex(float x, float y, float radius, u64 color, u8 filled, u8 segments);
void draw_triangle(float x, float y, float x2, float y2, float x3, float y3, Color color);
void draw_triangle_gouraud(float x, float y, float x2, float y2, float x3, float y3, Color color, Color color2, Color color3);
void draw_quad(float x, float y, float x2, float y2, float x3, float y3, float x4, float y4, Color color);
void draw_quad_gouraud(float x, float y, float x2, float y2, float x3, float y3, float x4, float y4, Color color, Color color2, Color color3, Color color4);

GSFONT* loadFont(const char* path);
void printFontText(GSFONT* font, const char* text, float x, float y, float scale, Color color);
void printFontTextPlus(GSFONT* font, const char* text, float x, float y, float scale, Color color,
                       short aligned, size_t width, size_t height,
                       float outline, Color outline_color,
                       float dropshadow, Color dropshadow_color);
void unloadFont(GSFONT* font);

#endif
