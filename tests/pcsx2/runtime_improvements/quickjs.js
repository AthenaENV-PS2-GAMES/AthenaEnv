const flags = std.loadFile("flags.txt");
const log = std.open(flags ? flags.split("\n")[1] : "improvements.log", "w");
let failures = 0;
const cases = [];

function record(line) {
    console.log(`ATHENA_IMPROVEMENTS ${line}`);
    if (log) {
        log.puts(`ATHENA_IMPROVEMENTS ${line}\n`);
        log.flush();
    }
}
function expect(value, message) {
    if (!value) throw new Error(message);
}
function run(name, test) {
    try {
        const result = test();
        cases.push(`PASS  ${name}`);
        record(`PASS ${name} ${JSON.stringify(result || {})}`);
    } catch (error) {
        failures++;
        cases.push(`FAIL  ${name}`);
        record(`FAIL ${name} ${error}`);
    }
}

function texture(bpp, width, height) {
    const pixels = Image.allocDmaBuffer(width * height * bpp / 8);
    const clut = Image.allocDmaBuffer(bpp === 4 ? 64 : 1024);
    new Uint8Array(pixels).fill(bpp === 4 ? 0x11 : 1);
    new Uint32Array(clut)[1] = bpp === 4 ? 0x804ab7eb : 0x80da9940;
    return Image.fromIndexed(width, height, bpp, pixels, clut);
}

run("allocator-reload", () => {
    const last = std.lastRun();
    expect(last && last.status === "reloaded", "reload workload did not run");
    const line = last.output.split("\n").find(line => line.startsWith("ATHENA_RELOAD_HEAP "));
    expect(line, "missing pre-reload heap snapshot");
    const {before, peak} = JSON.parse(line.slice("ATHENA_RELOAD_HEAP ".length));
    const after = System.getMemoryStats().allocs;
    expect(peak - before > 512 * 1024 && peak - after > 512 * 1024, "heap retained after reload");
    return {before, peak, after};
});

run("borrowed-indexed-dma-gc", () => {
    let rejected = false;
    try {
        Image.fromIndexed(16, 16, 4, new ArrayBuffer(128), Image.allocDmaBuffer(64));
    } catch (_) {
        rejected = true;
    }
    expect(rejected, "unaligned buffer accepted");
    const t4 = texture(4, 128, 128);
    const t8 = texture(8, 128, 128);
    std.gc();
    t4.draw(100, 90);
    t8.draw(330, 90);
    Screen.flip();
    expect(t8.beginUpdate(), "invalidate failed");
    t4.draw(100, 90);
    t8.draw(330, 90);
    t8.free();
    t4.free();
    Screen.flip();
});

run("vram-pressure", () => {
    const images = [];
    try {
        for (let i = 0; i < 10; i++) {
            const image = texture(8, 512, 512);
            images.push(image);
            image.draw(0, 0, { width: 64, height: 64 });
        }
        Screen.flip();
        const first = System.getGraphicsMemoryStats();
        expect(first.residentTextures > 0 && first.residentTextures < 10, "no VRAM pressure");
        expect(first.uploadedBytesLastFrame >= 10 * 256 * 1024, "uploads missing");
        expect(first.diagnosticsEnabled ? first.evictionsLastFrame > 0 : first.evictionsLastFrame === 0,
            "diagnostic setting mismatch");
        images[0].draw(0, 0);
        Screen.flip();
        const uploaded = System.getGraphicsMemoryStats().uploadedBytesLastFrame;
        expect(uploaded >= 256 * 1024, "evicted page was not uploaded again");
        return {first, uploaded};
    } finally {
        images.forEach(image => image.free());
    }
});

run("present", () => {
    const timings = {};
    for (const mode of ["sync", "vblank-async"]) {
        Screen.setFlipMode(mode);
        timings[mode] = [];
        for (let index = 0; index < 40; index++) {
            Screen.clear(index % 2 ? 0x80103060 : 0x80603010);
            const start = System.getMilliseconds();
            Screen.flip();
            timings[mode].push(System.getMilliseconds() - start);
        }
        Screen.waitPresent();
    }
    Screen.setVSync(false);
    Screen.clear(0x80101820);
    Screen.flip();
    Screen.setVSync(true);
    Screen.setFlipMode("sync");
    return timings;
});

run("prepared-wav-and-sfx", () => {
    const loadStart = System.getMilliseconds();
    const intro = Sound.Stream.preload("tone.wav");
    const loop = Sound.Stream.preload("loop.ogg");
    const openMs = System.getMilliseconds() - loadStart;
    const data = new Uint8Array(32);
    data.set([65, 80, 67, 77, 1, 1, 0, 0, 0, 16, 0, 0, 28]);
    data[17] = 1;
    const sample = Sound.Sfx.fromMemory(data.buffer, true);
    data.fill(0);
    std.gc();
    let switchMs, firstPlayMs;
    try {
        intro.play();
        for (let i = 0; i < 20; i++) Screen.flip();
        expect(intro.position > 50, "intro not playing");
        const start = System.getMilliseconds();
        loop.play();
        switchMs = System.getMilliseconds() - start;
        for (let i = 0; i < 30; i++) Screen.flip();
        expect(loop.position > 50, "loop not playing");
        const playStart = System.getMilliseconds();
        expect(sample.play() >= 0, "cached sample did not play");
        firstPlayMs = System.getMilliseconds() - playStart;
    } finally {
        sample.free();
        intro.free();
        loop.free();
    }
    const stats = Sound.getMemoryStats();
    expect(stats.eeBytes === 0 && stats.streamPreloadUsed === 0, "budget was not reclaimed");
    return {openMs, switchMs, firstPlayMs, underruns: stats.streamUnderruns};
});

run("runtime-churn", () => {
    const values = [];
    for (let frame = 0; frame < 36; frame++) {
        const start = System.getMilliseconds();
        const allocations = Array.from({length: 300}, (_, index) => ({
            data: Array.from({length: 12}, () => `${frame}-${index}`),
        }));
        expect(allocations[2].data[1] === `${frame}-2`, "allocation corruption");
        if (frame % 6 === 0) std.gc();
        values.push(System.getMilliseconds() - start);
        Screen.flip();
    }
    return {values, ram: System.getMemoryStats()};
});

record(failures ? "COMPLETE_FAIL" : "COMPLETE_PASS");
const saved = log && log.close() === 0;
const font = new Font("default", {size: 18});
for (;;) {
    Screen.clear(failures ? 0x801820b0 : 0x80208018);
    font.print(32, 32, `ATHENAENV / ${failures ? "FAIL" : "PASS"} / ${cases.length - failures} de ${cases.length}`);
    for (let index = 0; index < cases.length; index++)
        font.print(32, 70 + index * 25, cases[index]);
    font.print(32, 350, saved ? "Relatorio salvo" : "Relatorio indisponivel");
    Screen.flip();
}
