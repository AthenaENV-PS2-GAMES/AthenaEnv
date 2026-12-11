/**
 * Display, frame synchronization, VRAM statistics and GS state controls.
 *
 * A typical frame is `Screen.clear()`, drawing commands, then `Screen.flip()`.
 * Most numeric constants are raw PS2 GS values and are intended to be passed
 * back to this module rather than interpreted as application-level units.
 */
declare namespace Screen {
    /** Current video configuration accepted by `getMode()` and `setMode()`. */
    interface VideoMode {
        /** Video mode identifier such as `NTSC` or `PAL`. */
        mode: number;
        /** Visible width in pixels. */
        width: number;
        /** Visible height in pixels. */
        height: number;
        /** Color pixel storage format such as `CT32` or `CT24`. */
        psm: number;
        /** Interlaced/progressive mode. */
        interlace: number;
        /** Field/frame timing mode. */
        field: number;
        /** Depth-buffer pixel storage format. */
        psmz: number;
        /** Enables depth buffering. */
        zbuffering: boolean;
        /** Enables double-buffered presentation. */
        double_buffering: boolean;
        /** Reserved for future multi-pass rendering; only zero is currently accepted. */
        pass_count?: number;
    }

    /** Arguments for the GS alpha blend equation. */
    interface AlphaEquation {
        a: number;
        b: number;
        c: number;
        d: number;
        fix: number;
    }

    /** Pixel bounds used by the GS scissor register. */
    interface ScissorBounds {
        x0: number;
        y0: number;
        x1: number;
        y1: number;
    }

    /** Presents the completed draw buffer and synchronizes the frame. */
    function flip(): void;
    /** Clears the current draw buffer using a packed RGBA color. */
    function clear(color?: number): void;
    /** Blocks until the next vertical blank starts. */
    function waitVblankStart(): void;
    /** Enables or disables synchronization with vertical blank. */
    function setVSync(enabled: boolean): void;

    /** Async presents a completed double-buffered frame at vblank when vsync is enabled. */
    function setFlipMode(mode: "sync" | "vblank-async"): void;

    /** Waits for the queued presentation; drawing the next frame also waits. */
    function waitPresent(): void;
    /** Enables or disables the on-screen frame counter. */
    function setFrameCounter(enabled: boolean): void;
    /**
     * Returns the total or used VRAM amount for the selected `VRAM_*`
     * accounting mode. `VRAM_UPLOADED` is the bytes uploaded to VRAM during
     * the last frame: a scene that keeps it high is thrashing VRAM.
     */
    function getMemoryStats(mode?: number): number;
    /** Returns currently unallocated VRAM in bytes. */
    function getFreeVRAM(): number;
    /** Returns the measured FPS over the requested positive frame interval. */
    function getFPS(interval: number): number;
    /** Returns the active video configuration. */
    function getMode(): VideoMode;
    /** Reconfigures the video mode and render targets; invalid modes throw. */
    function setMode(mode: VideoMode): void;
    /** Packs the five GS alpha-equation fields into a register value. */
    function alphaEquation(a: number, b: number, c: number, d: number,
        fix: number): bigint;
    /** Reads a supported GS parameter by its `Screen` constant. */
    function getParam(param: number): number | bigint | AlphaEquation | ScissorBounds;
    /** Writes a supported GS parameter by its `Screen` constant. */
    function setParam(param: number, value: number | bigint | AlphaEquation | ScissorBounds): void;
    /** Switches the active GS context and returns its native result code. */
    function switchContext(): number;
    /** Clip rectangle returned by `getClip()`. */
    interface ClipRect {
        x: number;
        y: number;
        width: number;
        height: number;
    }

    /** Offscreen render-to-texture surface resident in GS VRAM. */
    class RenderTarget {
        /**
         * Allocates a power-of-two VRAM render target (`width` 64..1024, `height` 32..1024).
         * Default `psm` is `Screen.CT32`. Throws if VRAM is full or arguments are invalid.
         */
        constructor(width: number, height: number, psm?: number);
        readonly width: number;
        readonly height: number;
        readonly psm: number;
        readonly vramBytes: number;
        /** `Screen.NEAREST` or `Screen.LINEAR` (default `LINEAR`). */
        filter: number;
        /**
         * `CT32` only (default `false`; assigning `true` on other formats throws).
         * When `true`, drawing into the target never modifies its alpha byte
         * (the GS writes source alpha straight into the RT, which punches holes
         * behind antialiased text/glyphs). `clear(color)` still writes alpha, so
         * clear with an opaque alpha (e.g. `Color.new(0,0,0,128)`) first. Leave
         * `false` for lightmaps that rely on `bakeAlpha()`.
         */
        preserveAlpha: boolean;
        /** Clears this render target with an exact packed RGBA color. */
        clear(color?: number): void;
        /**
         * Copies the accumulated Red channel (0..255) into Alpha (0..0x80) in VRAM
         * for `CT32` lightmaps before compositing with `Screen.BLEND_MULTIPLY`.
         */
        bakeAlpha(): boolean;
        /**
         * Converts RGB of a `CT32` or `CT24` render target to Rec.601 luminance
         * grayscale in-place in VRAM. `amount` in `[0, 1]` defaults to `1.0`.
         */
        desaturate(amount?: number): boolean;
        /** Draws this render target as a texture on the current target. */
        draw(x: number, y: number, width?: number, height?: number, color?: number): void;
        /** Releases locked VRAM immediately. */
        free(): void;
    }

    /** Sends queued graphics commands without waiting for DMA, VIF/GIF completion, or VBlank. */
    function flush(): void;
    /** Sets the active 2D blend mode (`BLEND_ALPHA`, `BLEND_ADDITIVE`, `BLEND_MULTIPLY`, `BLEND_REPLACE`). */
    function setBlendMode(mode: number): void;
    /** Returns the active 2D blend mode. */
    function getBlendMode(): number;
    /** Clears the currently bound target (render target or main framebuffer). */
    function clearTarget(color?: number): void;
    /** Binds an offscreen `RenderTarget`, or `null` to restore the main framebuffer. */
    function setRenderTarget(target: RenderTarget | null): void;
    /** Sets the hardware GS scissor clip rectangle (no arguments resets to full target). */
    function setClip(x?: number, y?: number, width?: number, height?: number): void;
    /** Returns the active GS scissor clip rectangle. */
    function getClip(): ClipRect;
    /**
     * Desaturates the currently active draw target (bound `RenderTarget`, or main
     * framebuffer) in-place in VRAM using GS hardware channel shuffle.
     * `amount` in `[0, 1]` defaults to `1.0`. Requires `CT32` or `CT24`.
     */
    function desaturate(amount?: number): boolean;

    const VRAM_SIZE: number;
    const VRAM_USED_TOTAL: number;
    const VRAM_USED_STATIC: number;
    const VRAM_USED_DYNAMIC: number;
    const VRAM_UPLOADED: number;
    const ALPHA_TEST_ENABLE: number;
    const ALPHA_TEST_METHOD: number;
    const ALPHA_TEST_REF: number;
    const ALPHA_TEST_FAIL: number;
    const DST_ALPHA_TEST_ENABLE: number;
    const DST_ALPHA_TEST_METHOD: number;
    const DEPTH_TEST_ENABLE: number;
    const DEPTH_TEST_METHOD: number;
    const ALPHA_BLEND_EQUATION: number;
    const SCISSOR_BOUNDS: number;
    const PIXEL_ALPHA_BLEND_ENABLE: number;
    const COLOR_CLAMP_MODE: number;
    const ALPHA_NEVER: number;
    const ALPHA_ALWAYS: number;
    const ALPHA_LESS: number;
    const ALPHA_LEQUAL: number;
    const ALPHA_EQUAL: number;
    const ALPHA_GEQUAL: number;
    const ALPHA_GREATER: number;
    const ALPHA_NEQUAL: number;
    const ALPHA_FAIL_NO_UPDATE: number;
    const ALPHA_FAIL_FB_ONLY: number;
    const ALPHA_FAIL_ZB_ONLY: number;
    const ALPHA_FAIL_RGB_ONLY: number;
    const DST_ALPHA_ZERO: number;
    const DST_ALPHA_ONE: number;
    const DEPTH_NEVER: number;
    const DEPTH_ALWAYS: number;
    const DEPTH_GEQUAL: number;
    const DEPTH_GREATER: number;
    const SRC_RGB: number;
    const DST_RGB: number;
    const ZERO_RGB: number;
    const SRC_ALPHA: number;
    const DST_ALPHA: number;
    const ALPHA_FIX: number;
    const BLEND_DEFAULT: bigint;
    const BLEND_ADD_NOALPHA: bigint;
    const BLEND_ADD: bigint;
    const BLEND_ALPHA: number;
    const BLEND_ADDITIVE: number;
    const BLEND_MULTIPLY: number;
    const BLEND_REPLACE: number;
    const NEAREST: number;
    const LINEAR: number;
    const NTSC: number;
    const PAL: number;
    const DTV_480p: number;
    const DTV_576p: number;
    const DTV_720p: number;
    const DTV_1080i: number;
    const INTERLACED: number;
    const PROGRESSIVE: number;
    const FIELD: number;
    const FRAME: number;
    const CT32: number;
    const CT24: number;
    const CT16: number;
    const CT16S: number;
    const Z32: number;
    const Z24: number;
    const Z16: number;
    const Z16S: number;
    const DRAW_BUFFER: number;
    const DISPLAY_BUFFER: number;
    const DEPTH_BUFFER: number;
}
