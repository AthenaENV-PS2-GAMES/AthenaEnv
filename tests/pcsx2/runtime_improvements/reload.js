const before = System.getMemoryStats().allocs;
globalThis.retained = Array.from({length: 4096}, (_, i) => {
    const buffer = new Uint8Array(256 + i % 96);
    buffer[0] = i & 255;
    return buffer;
});
const peak = System.getMemoryStats().allocs;
console.log(`ATHENA_RELOAD_HEAP ${JSON.stringify({before, peak})}`);
std.reload("quickjs.js");
