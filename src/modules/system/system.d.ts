/**
 * PS2 system, filesystem, timing and hardware helpers.
 *
 * Paths use the PS2 device syntax such as `host:/`, `mass:/` or `mc0:/`.
 * Return values from filesystem and device operations are native result codes;
 * callers should check them before continuing.
 *
 * Example:
 * ```js
 * console.log(System.bootPath);
 * for (const entry of System.listDir('host:/')) {
 *     console.log(entry.dir ? '[DIR]' : entry.size, entry.name);
 * }
 * System.sleep(16);
 * ```
 */
declare namespace System {
    /** One directory entry returned by `listDir()`. */
    interface DirectoryEntry {
        /** File or directory name. */
        name: string;
        /** File size in bytes; directory sizes may be zero. */
        size: number;
        /** True when this entry is a directory. */
        dir: boolean;
    }

    /** Memory counters returned by `getMemoryStats()`. */
    interface MemoryStats {
        /** Core/binary footprint in bytes. */
        core: number;
        /** Reserved native stack in bytes. */
        nativeStack: number;
        /** Current native allocations in bytes. */
        allocs: number;
        /** Highest observed current native allocation total in bytes since startup. */
        allocsPeak: number;
        /** Failed nonzero native allocation requests since startup. */
        allocationFailures: number;
        /** Total reported usage in bytes. */
        used: number;
        /** Total arena and mapped regions requested from the EE heap. */
        heapReserved: number;
        /** Bytes in allocator in-use chunks, including chunk overhead. */
        heapAllocated: number;
        /** Approximate allocator metadata/alignment overhead in bytes. */
        heapOverhead: number;
        /** Bytes in reusable free chunks. */
        heapFree: number;
        /** Number of free chunks in the allocator. */
        heapFreeChunks: number;
        /** Free bytes in the topmost releasable chunk. */
        heapTopFree: number;
        /** Free bytes outside the top chunk; a fragmentation indicator. */
        heapNonTopFree: number;
        linkedImageSpan: number;
        physicalEE: number;
        heapStart: number;
        heapBreak: number;
        heapLimit: number;
        heapCapacity: number;
        heapUncommitted: number;
        /** Top chunk plus uncommitted bytes, before alignment, metadata and allocator rounding. */
        heapTopSpan: number;
        /** Exact reusable payload when supported by the allocator. */
        heapLargestFree: number | null;
        jsMallocSize: number;
        jsMallocCount: number;
        jsMemoryUsedEstimate: number;
        tracking: {
            enabled: boolean;
            capacity: number;
            metadataBytes: number;
            unmatchedFreeCalls: number;
            unmatchedFreeUsable: number;
            droppedRecords: number;
            counterConsistent: boolean;
            recordedUsable: number;
            usableCounterDifference: number;
            categories: Record<"other" | "image" | "texture" | "geometry" | "font" |
                "audio" | "workerStack" | "staging" | "graphics", MemoryCategoryStats>;
        };
        /** Bytes allocated by the QuickJS runtime, measured like `allocs` and part of it. */
        jsHeap: number;
        /** Current QuickJS allocation ceiling in bytes. Initially half of free RAM at runtime start; may be recalculated with `setNativeMemoryHeadroom()`. */
        jsLimit: number;
        /** Live JavaScript objects. */
        jsObjects: number;
    }

    interface MemoryCategoryStats {
        requested: number;
        usable: number;
        peakRequested: number;
        peakUsable: number;
        blocks: number;
    }

    interface GraphicsMemoryStats {
        initialized: number;
        total: number;
        used: number;
        free: number;
        locked: number;
        framebuffer: number;
        depth: number;
        texture: number;
        clut: number;
        targetEstimate: number;
        largestBlock: number;
        largestPageBlock: number;
        freeIntervals: number;
        nodes: number;
        diagnosticsEnabled: number;
        peakUsed: number;
        evictions: number;
        evictionsLastFrame: number;
        uploadedBytesLastFrame: number;
        /** Texture VRAM allocations whose CPU uploads have finished. */
        residentTextures: number;
        /** Texture VRAM allocations, including those with uploads pending. */
        allocatedTextures: number;
        allocationFailures: number;
        queueCancellations: number;
        linearRetirements: number;
        macroblockRetirements: number;
        queuedUploads: number;
        residentPendingSurfaces: number;
        residentPendingCpuPayload: number;
        authoredGeneration: number;
        authoredQwords: number;
        pendingChannels: number;
        owlDiagnosticsEnabled: number;
        owlDmaWaitCalls: number;
        owlFenceWaitCalls: number;
        owlSubmitWaitCalls: number;
        owlReuseWaitCalls: number;
        owlFlushes: number;
        owlPeakHalfQwords: number;
        gsIdleCalls: number;
        finishedFrames: number;
        textureRetirementResources: number;
        textureRetirementCpuPayload: number;
        textureRetirementReady: number;
        meshRetirementReferences: number;
        meshPendingReferences: number;
        meshRetirementCapacity: number;
        fragmentation: number;
        intervals: { start: number; size: number }[];
        intervalsTruncated: boolean;
        pendingGenerations: number[];
    }

    /** Allocator and upload snapshot. Eviction counters require MEMORY_DIAGNOSTICS=1. */
    function getGraphicsMemoryStats(): GraphicsMemoryStats | null;

    /** EE CPU information returned by `getCPUInfo()`. */
    interface CPUInfo {
        /** EE CPU implementation identifier. */
        implementation: number;
        /** EE CPU revision identifier. */
        revision: number;
        /** Installed EE RAM size in bytes. */
        RAMSize: number;
        /** EE bus clock frequency. */
        BUSClock: number;
        /** EE CPU clock frequency. */
        CPUClock: number;
        /** PS2 machine type identifier. */
        MachineType: number;
    }

    /** Recalculates the QuickJS heap ceiling using current free EE memory and
     * leaves `bytes` available for native assets at this snapshot. Call at a
     * phase boundary before loading assets. Native allocations made later can
     * consume this headroom. At least 64 KiB must remain available for JS.
     * Returns the resulting QuickJS allocation limit in bytes. */
    function setNativeMemoryHeadroom(bytes: number): number;

    /** Memory-card status returned by `getMCInfo()`. */
    interface MemoryCardInfo {
        /** Memory-card type identifier. */
        type: number;
        /** Free memory reported by the card driver. */
        freemem: number;
        /** Format/status flag reported by the card driver. */
        format: number;
    }

    /** GS GPU information returned by `getGPUInfo()`. */
    interface GPUInfo {
        revision: number;
        id: number;
    }

    /** One registered filesystem/device entry. */
    interface DeviceInfo {
        name: string;
        desc: string;
    }

    /** The path from which the application booted (e.g. "mass0:/", "cdfs:/") */
    const bootPath: string;
    /** Legacy alias for bootPath. */
    const boot_path: string;

    /** Lists entries in a directory or path relative to `bootPath`. */
    function listDir(path?: string): DirectoryEntry[];

    /** Removes an empty directory and returns the underlying system result. */
    function removeDirectory(path: string): number;

    /** Copies a file and returns zero on success. */
    function copyFile(source: string, destination: string): number;

    /** Moves or renames a file and returns zero on success. */
    function moveFile(source: string, destination: string): number;
    /** Renames a file or directory and returns the native result code. */
    function rename(source: string, destination: string): number;

    /** Returns raw EE CPU clock ticks. */
    function getTicks(): number;

    /** Returns high-resolution elapsed time in milliseconds. */
    function getMilliseconds(): number;

    /** Suspends the current EE thread for the specified milliseconds. */
    function sleep(ms: number): void;

    /** Returns currently used EE RAM in bytes. */
    function getUsedMemory(): number;

    /** Returns remaining available EE RAM in bytes. */
    function getFreeMemory(): number;

    /** Yields briefly to the EE scheduler. */
    function delay(): void;

    /** Returns memory counters from the legacy System API. */
    function getMemoryStats(): MemoryStats;

    /** Returns basic EE CPU and memory information. */
    function getCPUInfo(): CPUInfo;

    /** Returns basic GS GPU information. */
    function getGPUInfo(): GPUInfo;

    /** Returns the console temperature in Celsius when supported. */
    function getTemperature(): number | undefined;

    /** Returns memory-card information for a controller port (0 or 1). */
    function getMCInfo(port?: number): MemoryCardInfo;

    /** Returns information about a mass-storage block device. */
    function getBDMInfo(device: string): { name: string; index: number } | undefined;

    /** Returns currently registered file-system devices. */
    function devices(): DeviceInfo[];

    /** Mounts a block device at a file-system mount point. */
    function mount(mountpoint: string, blockdev: string, mode?: number): number;

    /** Unmounts a file-system device. */
    function umount(device: string): number;

    /** Loads an ELF using the legacy Athena loader. */
    function loadELF(path: string, args?: string[]): number;

    /** Enables or disables the legacy dark-mode flag. */
    function setDarkMode(enabled: boolean): void;

    /** Forces a QuickJS garbage-collection cycle. */
    function gc(): void;

    /** Exit application to the PS2 browser/OSDSYS */
    function exit(): void;

    /** Alias for exiting to the PS2 browser/OSDSYS. */
    function exitToBrowser(): void;
}
