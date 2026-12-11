/**
 * Image loading, CPU pixel access and textured 2D drawing.
 *
 * `Image` accepts paths understood by the active PS2 filesystem driver,
 * including paths relative to the boot directory. A newly loaded image is
 * CPU-resident; call `lock()` when it must remain resident in VRAM.
 *
 * Pixel buffers use the image's current `bpp` and dimensions. For 32-bit
 * images, `pixels` contains four bytes per pixel. Palette data is used only
 * by indexed 4-bit and 8-bit formats.
 *
 * Some Images borrow a texture owned by another object, such as
 * `Video.frame`. Their storage cannot be replaced: setting `pixels`,
 * `palette`, `bpp`, `texWidth` or `texHeight` throws a TypeError and
 * `optimize()` returns false.
 *
 * @example
 * ```js
 * const logo = new Image('my_image.png');
 * if (!logo.ready()) throw new Error('image load failed');
 * logo.color = Color.new(255, 255, 255, 255);
 * logo.lock();
 * logo.draw(100, 80);
 * Screen.flip();
 * ```
 */

/** Optional destination, source-rectangle and tint overrides for `draw()`. */
type ImageDrawOptions = {
    /** Destination width in pixels; defaults to `width`. */
    width?: number;
    /** Destination height in pixels; defaults to `height`. */
    height?: number;
    /** Source rectangle's left coordinate in texture pixels. */
    startx?: number;
    /** Source rectangle's top coordinate in texture pixels. */
    starty?: number;
    /** Source rectangle's right coordinate in texture pixels. */
    endx?: number;
    /** Source rectangle's bottom coordinate in texture pixels. */
    endy?: number;
    /** Rotation angle in radians. */
    angle?: number;
    /**
     * Pivot of `angle`, in destination pixels from the sprite's top-left corner
     * (so `width / 2`, `height / 2` is the default center). An omitted axis
     * keeps its center. Has no effect without an angle.
     */
    originX?: number;
    originY?: number;
    /** Packed RGBA tint, normally created with `Color.new()`. */
    color?: number;
    /** Mirrors the sprite horizontally, by swapping `startx` and `endx`. */
    flipX?: boolean;
    /** Mirrors the sprite vertically, by swapping `starty` and `endy`. */
    flipY?: boolean;
    /** Temporary 2D GS blend mode (`Screen.BLEND_ALPHA`, `BLEND_ADDITIVE`, `BLEND_MULTIPLY`, `BLEND_REPLACE`). */
    blendMode?: number;
};

/** Options of `drawNinePatch()`: margins are in source texels. */
type ImageNinePatchOptions = {
    /** Source rectangle; default to the image's `startx`..`endy`. */
    startx?: number;
    starty?: number;
    endx?: number;
    endy?: number;
    /** Margin of all four sides; `left`, `top`, `right` and `bottom` override it. Defaults to 0. */
    corner?: number;
    left?: number;
    top?: number;
    right?: number;
    bottom?: number;
    /** Destination size of a margin texel (corners are margin * scale); defaults to 1. */
    scale?: number;
    /** Packed RGBA tint; defaults to the image's `color`. */
    color?: number;
    /** Draws the middle cell; defaults to true. */
    center?: boolean;
};

/** Options of `drawList()`. */
type ImageDrawListOptions = {
    /** Offset added to every sprite; defaults to 0. */
    x?: number;
    y?: number;
    /** First record to draw; defaults to 0. */
    first?: number;
    /** Records to draw; defaults to the rest of the buffer. */
    count?: number;
};

/** Options controlling image creation and texture upload behavior. */
type ImageOptions = {
    /** Whether texture uploads use the deferred VIF1 path; defaults to true. */
    delayed?: boolean;
};

declare class Image {
    /** Allocates a zeroed, DMA-aligned ArrayBuffer for fromIndexed(). */
    static allocDmaBuffer(size: number): ArrayBuffer;

    /** Wraps GS-ready T4/T8 indices and a CT32 CSM1 palette without copying.
     * Use separate buffers from allocDmaBuffer(). Leave them unchanged while
     * the image is in use. The image keeps the allocations alive. */
    static fromIndexed(width: number, height: number, bpp: 4 | 8,
        pixels: ArrayBuffer, palette: ArrayBuffer): Image;

    /** Drains uploads and invalidates an unlocked borrowed image for edits in place. */
    beginUpdate(): boolean;

    /** Loads an image from `path`, or creates an empty image when omitted. */
    constructor(options?: ImageOptions);
    constructor(path: string, options?: ImageOptions);
    /** Linear size in bytes of the current pixel buffer. */
    readonly size: number;
    /** Whether texture uploads use the deferred VIF1 path. */
    readonly delayed: boolean;
    /** CPU pixel buffer; assigning it copies the supplied `ArrayBuffer`. */
    pixels: ArrayBuffer;
    /** CPU palette buffer for indexed images; required for indexed images. */
    palette: ArrayBuffer;
    /** Texture width in pixels (1..1024); changing it discards pixels and VRAM. */
    texWidth: number;
    /** Texture height in pixels (1..1024); changing it discards pixels and VRAM. */
    texHeight: number;
    /** Pixel storage format: 4, 8, 16, 24 or 32 bits per pixel; changing it discards storage. */
    bpp: number;
    /** Texture filter mode; must be GS_FILTER_NEAREST or GS_FILTER_LINEAR. */
    filter: number;
    /** Whether dimensions and a valid pixel buffer are available for drawing. */
    renderable: boolean;
    /** Destination draw width in pixels. */
    width: number;
    /** Destination draw height in pixels. */
    height: number;
    /** Source rectangle's left coordinate in texture pixels. */
    startx: number;
    /** Source rectangle's top coordinate in texture pixels. */
    starty: number;
    /** Source rectangle's right coordinate in texture pixels. */
    endx: number;
    /** Source rectangle's bottom coordinate in texture pixels. */
    endy: number;
    /** Rotation angle in radians used by `draw()`. */
    angle: number;
    /** Packed RGBA tint multiplied with sampled texture color. */
    color: number;

    /** True when dimensions, pixel data and indexed palette data are valid. */
    ready(): boolean;
    /** True while an ImageList request is waiting or being processed. */
    loading(): boolean;
    /** True when the most recent ImageList request failed. */
    failed(): boolean;
    /**
     * Returns the loading state. `decoded` has CPU pixels; `upload_pending`
     * has a queued VRAM upload; `ready` is resident in VRAM.
     */
    status(): "queued" | "loading" | "decoded" | "upload_pending" | "ready" | "failed" | "cancelled";
    /** Returns structured load diagnostics, or undefined when no load failed. */
    error(): ImageLoadError | undefined;
    /**
     * Queues a textured sprite at `(x, y)` for the current frame.
     * On the EE, reuse the `options` object across calls (or use `drawRegion()`)
     * to avoid allocating a fresh object literal on every draw.
     */
    draw(x: number, y: number, options?: ImageDrawOptions): void;
    /**
     * Positional sub-rectangle draw without an options object: draws source
     * `(sx, sy, sw, sh)` at `(x, y)` with size `(dw, dh)` (defaults to `sw, sh`).
     * Much faster than `draw(x, y, { ... })` in hot loops on the EE.
     * Optional `blendMode` (`Screen.BLEND_*`) applies to this call only and the
     * previous mode is restored; switching modes breaks GS batching, so use sparingly.
     */
    drawRegion(
        x: number, y: number,
        sx: number, sy: number, sw: number, sh: number,
        dw?: number, dh?: number,
        color?: number, flipX?: boolean, flipY?: boolean, angle?: number,
        blendMode?: number
    ): void;
    /**
     * Draws a box of `width` x `height` at `(x, y)` from a source rectangle cut
     * in 3x3 by margins: corners keep their size (times `scale`), edges and
     * the center stretch. One packet for the 9 cells. A box smaller than its
     * margins shrinks them together.
     */
    drawNinePatch(x: number, y: number, width: number, height: number, options?: ImageNinePatchOptions): void;
    /**
     * Mirroring: a record with `u1 > u2` (or `v1 > v2`) is drawn mirrored;
     * `draw()` has `flipX`/`flipY` for the same.
     *
     * Queues many sprites of this image at once: the texture state is sent
     * once per 128 sprites instead of once per sprite, which makes it several
     * times cheaper than as many `draw()` calls. `sprites` uses the record
     * layout of `TileMap.SpriteBuffer` (`TileMap.layout`: x, y, w, h, u1, v1,
     * u2, v2 in pixels and texels, r, g, b, a with 128 as neutral), so one
     * buffer serves both; the TileMap module is not required. Records with a
     * zero width or height are skipped, and so are, under a Camera2D camera,
     * records outside its viewport.
     *
     * @example
     * ```js
     * const sprites = new Float32Array(16 * count);        // 64-byte records
     * const colors = new Uint32Array(sprites.buffer);
     * // record i: sprites[16*i + 0..7] = x, y, w, h, u1, v1, u2, v2;
     * //           colors[16*i + 8..11] = r, g, b, a
     * image.drawList(sprites, { x: cameraX, y: cameraY });
     * ```
     */
    drawList(sprites: ArrayBuffer | ArrayBufferView, options?: ImageDrawListOptions): void;
    /**
     * `drawList(sprites, count, first?)`: the same without an options object. On the EE building and reading
     * `{ count }` costs ~20 us a call, which is more than drawing a few dozen sprites.
     */
    drawList(sprites: ArrayBuffer | ArrayBufferView, count: number, first?: number): void;
    /**
     * Draws free quads (rotated, sheared, per-corner placement) as two
     * triangles each, one GS packet per 64 quads. Each record is 20 floats
     * (80 bytes): the corners top-left, top-right, bottom-left, bottom-right as
     * `x, y` (floats 0-7), their texels `u, v` in the same order (8-15) and a
     * color `r, g, b, a` with 128 as neutral (16-19). Under a Camera2D camera,
     * quads whose bounding box is outside the viewport are skipped, as are
     * quads with a non-finite corner. Positions are in world units: there is
     * no `x`/`y` offset option.
     *
     * @example
     * ```js
     * // A blade of grass leaning by `lean` pixels at the top, base fixed.
     * const q = new Float32Array(20 * count);
     * q.set([x + lean, y, x + w + lean, y, x, y + h, x + w, y + h,
     *        u1, v1, u2, v1, u1, v2, u2, v2, 128, 128, 128, 128], 20 * i);
     * image.drawQuads(q, count);
     * ```
     */
    drawQuads(quads: ArrayBuffer | ArrayBufferView, options?: { first?: number; count?: number }): void;
    /** `drawQuads(quads, count, first?)`: the same without an options object. */
    drawQuads(quads: ArrayBuffer | ArrayBufferView, count: number, first?: number): void;
    /** Uploads the image synchronously and pins its VRAM allocation. */
    lock(): boolean;
    /** Allows the texture manager to evict the image from VRAM. */
    unlock(): boolean;
    /** Returns whether the image is currently pinned in VRAM. */
    locked(): boolean;
    /** Converts an unlocked CT24 texture to CT16S and invalidates its VRAM copy. */
    optimize(): boolean;
    /** Releases the native image and its CPU/VRAM resources. */
    free(): void;

    /** Copies a rectangular VRAM region between two resident images. */
    static copyVRAMBlock(
        source: Image,
        sourceX: number,
        sourceY: number,
        destination: Image,
        destinationX: number,
        destinationY: number
    ): void;
}

/** Structured diagnostics for a failed image load. */
interface ImageLoadError {
    /** Path as it was requested. */
    path: string;
    code: "open_failed" | "unsupported_format" | "decode_failed" | "surface_failed" | "upload_failed" | "too_large";
    /** `upload` is reported only for ImageList requests with an `upload` option. */
    stage: "open" | "decode" | "surface" | "upload";
    /** Human-readable description. */
    message: string;
}
