/**
 * Pico-GB hardware-in-the-loop check, on a dual-core rp2040js.
 *
 * Runs the real firmware .uf2 and models the board around it:
 *  - SPI0 runs at the speed the firmware actually programs it to, measured
 *    against the true 266 MHz overclocked system clock (clk_peri = clk_sys).
 *  - A ST7735 model decodes CASET/RASET/RAMWR/MADCTL into a 160x128
 *    framebuffer and writes PNGs. The data/command line is sampled when the
 *    last bit of each word leaves the Pico, as the panel samples it.
 *  - A bus checker flags protocol errors that would garble a real panel:
 *    DC or CS changing while a word is still shifting out, data with CS high,
 *    16-bit words in a command phase, writes outside the window.
 *  - SD card on SPI1 answers 0xFF (no card), START is held so the menu falls
 *    through to the ROM in flash at +1 MiB.
 *
 * Usage: npx tsx run-picogb.ts <firmware.uf2> <firmware.elf> <rom.gb> <outdir> [frames]
 */
import { execFileSync } from 'child_process';
import * as fs from 'fs';
import { PNG } from 'pngjs';
import { decodeBlock } from 'uf2';
import { bootromB1 } from './rp2040js-core1/demo/bootrom';
import { RP2040 } from './rp2040js-core1/dist/cjs';
import { MockClock } from './rp2040js-core1/dist/cjs/clock/mock-clock';
import { GPIOPinState } from './rp2040js-core1/dist/cjs/gpio-pin';

const [uf2Path, elfPath, romPath, outDir, framesArg] = process.argv.slice(2);
const FRAMES = Number(framesArg ?? 12);
const SYS_HZ = 266e6; // Pico-GB sets 266 MHz; clk_peri runs from clk_sys.
const PIN = { CS: 17, DC: 20, RST: 21, LED: 22, START: 9 };
const W = 160, H = 128;
fs.mkdirSync(outDir, { recursive: true });

/* ---- firmware symbols, to attribute core-0 cycles ---- */
const NM = process.env.NM ?? 'arm-none-eabi-nm';
const syms: { name: string; lo: number; hi: number }[] = [];
for (const line of execFileSync(NM, ['-S', '-C', elfPath]).toString().split('\n')) {
  const m = line.match(/^([0-9a-f]+) ([0-9a-f]+) [tTW] (\S+)/);
  if (m) {
    const lo = parseInt(m[1], 16) & ~1;
    syms.push({ name: m[3], lo, hi: lo + parseInt(m[2], 16) });
  }
}
const symRange = (n: string) => syms.find((s) => s.name === n);
const lcdDrawLine = symRange('lcd_draw_line');
const i2sWrite = symRange('i2s_dma_write');

/* ---- MCU ---- */
// All timers (SDK alarms, DMA beats) run on emulated time, not host time.
const clock = new MockClock();
const mcu = new RP2040(clock);
mcu.loadBootrom(bootromB1);
const fd = fs.openSync(uf2Path, 'r');
const blk = new Uint8Array(512);
while (fs.readSync(fd, blk) === 512) {
  const { flashAddress, payload } = decodeBlock(blk);
  mcu.flash.set(payload, flashAddress - 0x10000000);
}
mcu.flash.set(fs.readFileSync(romPath), 1024 * 1024);

for (let p = 2; p <= 9; p++) mcu.gpio[p].setInputValue(true); // buttons released
mcu.gpio[PIN.START].setInputValue(false); // hold START: boot the ROM in flash

mcu.uart[0].onByte = (b) => process.stdout.write(new Uint8Array([b]));

/* ---- time base: lock-step the two cores on their cycle counters ---- */
let now = 0;
const c0 = mcu.core0, c1 = mcu.core1;

/* ---- SPI0 timing + ST7735 model ---- */
const spi0 = mcu.spi[0] as any;
const fb = new Uint16Array(W * H);
let pending: { value: number; bits: number; doneAt: number; dc: boolean; cs: boolean } | null = null;
let spiBusyCycles = 0;
let spiHz = 0;
const errors = new Map<string, number>();
const err = (k: string) => errors.set(k, (errors.get(k) ?? 0) + 1);
const dcOut = () => mcu.gpio[PIN.DC].outputValue;
const csOut = () => mcu.gpio[PIN.CS].outputValue;

let cmd = -1;
let args: number[] = [];
let madctl = -1, colmod = -1;
let xs = 0, xe = W - 1, ys = 0, ye = H - 1, x = 0, y = 0;
let ramwr = false, byteHalf = -1;
let frames = 0, pixelsThisFrame = 0;
let lastFrameAt = 0;
const frameLog: string[] = [];
let c0LcdAt = 0, c0AudioAt = 0, c0Lcd = 0, c0Audio = 0, spiAt = 0;
const ON = { sleepOut: false, displayOn: false };

function putPixel(p: number) {
  if (x < 0 || x >= W || y < 0 || y >= H) err('pixel outside 160x128');
  else fb[y * W + x] = p;
  pixelsThisFrame++;
  // End of a frame = last pixel of a picture-sized window (bars are skipped).
  const last = x === xe && y === ye && ye - ys >= 63 && xe - xs >= 63;
  if (++x > xe) { x = xs; if (++y > ye) y = ys; }
  if (last) endFrame();
}

/* Each i2s_dma_write() call is one emulated Game Boy frame. A call that
 * returns without waiting means the previous buffer had already played out:
 * the emulator was late and the sound had a gap. */
let gbFrames = 0, gbLate = 0, gbFramesAt = 0, gbLateAt = 0, callAt = 0, callAudio = 0, firstCall = 0;
function audioCall() {
  if (gbFrames > 0 && c0Audio - callAudio < 0.2 * MS) gbLate++;
  if (gbFrames === 0) firstCall = now;
  gbFrames++; callAt = now; callAudio = c0Audio;
}
function endFrame() {
  frames++;
  const dt = now - lastFrameAt;
  const msg =
    `frame ${frames}: ${(dt / SYS_HZ * 1e3).toFixed(2)} ms emulated` +
    ` | core0 waiting on LCD ${((c0Lcd - c0LcdAt) / SYS_HZ * 1e3).toFixed(2)} ms` +
    ` | core0 in audio ${((c0Audio - c0AudioAt) / SYS_HZ * 1e3).toFixed(2)} ms` +
    ` | SPI busy ${((spiBusyCycles - spiAt) / SYS_HZ * 1e3).toFixed(2)} ms` +
    ` | px ${pixelsThisFrame}` +
    ` | GB frames ${gbFrames - gbFramesAt} (late ${gbLate - gbLateAt})`;
  gbFramesAt = gbFrames; gbLateAt = gbLate;
  frameLog.push(msg);
  console.log(msg);
  c0LcdAt = c0Lcd; c0AudioAt = c0Audio; spiAt = spiBusyCycles;
  lastFrameAt = now; pixelsThisFrame = 0; lastFrameNow = now;
  if ([1, 3, 6].includes(frames) || frames >= FRAMES || process.env.ALLPNG) savePng(`${outDir}/frame${String(frames).padStart(3, '0')}.png`);
  if (frames >= FRAMES) finish();
}

function savePng(path: string) {
  const png = new PNG({ width: W * 3, height: H * 3 });
  for (let py = 0; py < H * 3; py++)
    for (let px = 0; px < W * 3; px++) {
      const v = fb[((py / 3) | 0) * W + ((px / 3) | 0)];
      const i = (py * W * 3 + px) * 4;
      // BGR bit in MADCTL (0x08) swaps the panel's R and B
      let r = ((v >> 11) & 31) * 255 / 31, g = ((v >> 5) & 63) * 255 / 63, b = (v & 31) * 255 / 31;
      // panel colour order assumed to match MADCTL.BGR (the knob users tune)
      png.data[i] = r; png.data[i + 1] = g; png.data[i + 2] = b; png.data[i + 3] = 255;
    }
  fs.writeFileSync(path, PNG.sync.write(png));
}

function onCommand(c: number) {
  cmd = c; args = []; ramwr = false; byteHalf = -1;
  if (c === 0x11) ON.sleepOut = true;
  if (c === 0x29) ON.displayOn = true;
  if (c === 0x2c) {
    if (!ON.sleepOut || !ON.displayOn) err('RAMWR before SLPOUT/DISPON');
    ramwr = true; x = xs; y = ys;
  }
}

function onDataByte(b: number) {
  args.push(b);
  if (cmd === 0x2a && args.length === 4) { xs = (args[0] << 8) | args[1]; xe = (args[2] << 8) | args[3]; }
  if (cmd === 0x2b && args.length === 4) { ys = (args[0] << 8) | args[1]; ye = (args[2] << 8) | args[3]; }
  if (cmd === 0x36) madctl = b;
  if (cmd === 0x3a) colmod = b;
}

function wordDone(w: { value: number; bits: number; dc: boolean; cs: boolean }) {
  if (w.cs) { err('word sent with CS high'); return; }
  if (!w.dc) {
    if (w.bits !== 8) err(`command sent as a ${w.bits}-bit word`);
    onCommand(w.value & 0xff);
    return;
  }
  if (ramwr) {
    if (w.bits === 16) {
      if (byteHalf >= 0) err('16-bit pixel after odd byte');
      putPixel(w.value);
    } else if (byteHalf < 0) byteHalf = w.value & 0xff;
    else { putPixel((byteHalf << 8) | (w.value & 0xff)); byteHalf = -1; }
  } else {
    if (w.bits === 16) { onDataByte(w.value >> 8); onDataByte(w.value & 0xff); }
    else onDataByte(w.value & 0xff);
  }
}

spi0.onTransmit = (value: number) => {
  const div = spi0.clockDivisor * (1 + ((spi0.control0 >> 8) & 0xff));
  spiHz = SYS_HZ / div;
  const bits = spi0.dataBits;
  pending = { value, bits, doneAt: now + bits * div, dc: dcOut(), cs: csOut() };
  spiBusyCycles += bits * div;
};
// A line that changes while a word is in flight corrupts that word.
mcu.gpio[PIN.DC].addListener(() => { if (pending) err('DC changed while SPI word in flight'); });
mcu.gpio[PIN.CS].addListener(() => { if (pending) err('CS changed while SPI word in flight'); });
mcu.gpio[PIN.RST].addListener((s) => {
  if (s === GPIOPinState.Low) { ON.sleepOut = false; ON.displayOn = false; madctl = -1; }
});

/* PIO clocked from emulated cycles (rp2040js would otherwise step it once
 * per host timer tick, which starves the I2S audio DMA). */
const pios = (mcu as any).pio as any[];
for (const p of pios) p.run = () => {};
const pioAcc = pios.map(() => [0, 0, 0, 0]);
let pioAt = 0;
function clockPIO() {
  const d = now - pioAt;
  if (d <= 0) return;
  pioAt = now;
  pios.forEach((p, pi) => {
    let any = false;
    p.machines.forEach((m: any, mi: number) => {
      if (!m.enabled) return;
      const div = (m.clockDivInt || 65536) + m.clockDivFrac / 256;
      let acc = pioAcc[pi][mi] + d;
      while (acc >= div) { m.step(); acc -= div; any = true; }
      pioAcc[pi][mi] = acc;
    });
    if (any) p.checkChangedPins();
  });
}

/* ---- PSM: model FRCE_OFF.PROC1 so multicore_reset_core1() really resets core 1
 * (rp2040js leaves PSM unimplemented, so the game-exit path was never exercised). */
let psmFrceOff = 0, core1Resets = 0;
function resetCore1() {
  const k: any = c1;
  k.registers.fill(0); k.N = k.Z = k.C = k.V = false; k.PM = false;
  k.SPSEL = 0; k.nPRIV = false; k.currentMode = 0; k.IPSR = 0;
  k.pendingInterrupts = 0; k.enabledInterrupts = 0;
  k.interruptPriorities = [0xffffffff, 0, 0, 0];
  k.pendingNMI = k.pendingPendSV = k.pendingSVCall = k.pendingSystick = false;
  k.VTOR = 0; k.SHPR2 = 0; k.SHPR3 = 0; k.waiting = false; k.eventRegistered = false;
  c1.SP = bv.getUint32(0, true); k.bankedSP = c1.SP;
  c1.PC = bv.getUint32(4, true) & ~1;
  c1.cycles = now; core1Resets++;
  // level-sensitive IRQ lines still high re-pend in the fresh NVIC
  (mcu.dma as any).checkInterrupts();
  if (process.env.INJECT_STALE) {
    // Fault injection: the line DMA completes in the window between core-1 reset
    // and core 0's dma_channel_abort() (or RP2040-E13's late completion): raw INTR set.
    let a = 0;
    for (const l of execFileSync(NM, [elfPath]).toString().split('\n')) { const m = l.match(/^([0-9a-f]+) [tTbBdD] dma_ch$/); if (m) a = parseInt(m[1], 16); }
    const ch = mcu.readUint32(a) | 0;
    (mcu.dma as any).intRaw |= 1 << ch; (mcu.dma as any).checkInterrupts();
    console.log(`[inject] DMA ch${ch} completion latched in INTR`);
  }
  console.log(`[psm] core 1 reset #${core1Resets} at ${(now / SYS_HZ * 1e3).toFixed(2)} ms; DMA INTR=0x${(mcu.dma as any).intRaw.toString(16)}`);
}
(mcu as any).peripherals[0x40010] = {
  readUint32: (o: number) => (o === 4 ? psmFrceOff : o === 0xc ? 0x1ffff : 0),
  readUint32ViaCore(o: number) { return this.readUint32(o); },
  writeUint32(o: number, v: number) {
    if (o !== 4) return;
    const was = psmFrceOff & 0x10000; psmFrceOff = v;
    if (!was && (v & 0x10000)) { resetCore1(); c1.stopped = true; }
    if (was && !(v & 0x10000)) c1.stopped = false;
  },
  writeUint32ViaCore(o: number, v: number) { this.writeUint32(o, v); },
  writeUint32Atomic(o: number, v: number, t: number) {
    const cur = this.readUint32(o);
    this.writeUint32(o, t === 2 ? cur | v : t === 3 ? cur & ~v : t === 1 ? cur ^ v : v);
  },
};

/* ---- button script: EXIT_AT=<panel frame> releases START, then presses
 * SELECT+START (Pico-GB's "exit to menu" hotkey); START stays held so the menu
 * relaunches the game. Repeats EXIT_REPEAT times. */
const EXIT_AT = Number(process.env.EXIT_AT ?? 0);
let exitRepeat = Number(process.env.EXIT_REPEAT ?? 1), exitPhase = 0, exitT = 0;
const MS = SYS_HZ / 1e3;
let lastFrameNow = 0;
/* KEYS="30:START:4,60:A+RIGHT:10": from panel frame 30 hold START for 4
 * frames, and so on. START is held to boot the ROM and let go after frame 2
 * (frame 1 is the menu's screen clear, before the firmware reads START). */
const BTN: Record<string, number> = { UP: 2, DOWN: 3, LEFT: 4, RIGHT: 5, A: 6, B: 7, SELECT: 8, START: 9 };
const KEYS = (process.env.KEYS ?? '').split(',').filter(Boolean).map((k) => {
  const [f, b, n] = k.split(':');
  return { from: Number(f), to: Number(f) + Number(n ?? 3), pins: b.split('+').map((x) => BTN[x.toUpperCase()]) };
});
function keyScript() {
  if (!KEYS.length || frames < 2) return;
  for (let p = 2; p <= 9; p++) mcu.gpio[p].setInputValue(!KEYS.some((k) => frames >= k.from && frames < k.to && k.pins.includes(p)));
}
function buttonScript() {
  keyScript();
  if (!EXIT_AT || exitRepeat <= 0) return;
  if (exitPhase === 0 && frames >= EXIT_AT) { mcu.gpio[PIN.START].setInputValue(true); exitPhase = 1; exitT = now; }
  else if (exitPhase === 1 && now - exitT > 60 * MS) { mcu.gpio[8].setInputValue(false); exitPhase = 2; exitT = now; }
  else if (exitPhase === 2 && now - exitT > 40 * MS) { mcu.gpio[PIN.START].setInputValue(false); exitPhase = 3; exitT = now; }
  else if (exitPhase === 3 && now - exitT > 200 * MS) { mcu.gpio[8].setInputValue(true); exitPhase = 0; exitRepeat--; console.log(`[btn] exit sequence done at frame ${frames}`); }
}
/* stall detector: no panel frame for 300 ms of emulated time */
function stallCheck() {
  if (frames > 0 && now - lastFrameNow > 3000 * MS && exitPhase === 0) {
    console.log(`STALL: no complete panel frame for 3 s (frames=${frames})`);
    err('stall: no frame for 3 s');
    const f = (pc: number) => { const q = syms.find((z) => pc >= z.lo && pc < z.hi); return q ? q.name : pc.toString(16); };
    const dsym = (n: string) => { for (const l of execFileSync(NM, [elfPath]).toString().split('\n')) { const m = l.match(/^([0-9a-f]+) [bBdD] (\S+)$/); if (m && m[2] === n) return parseInt(m[1], 16); } return 0; };
    const rd = (n: string) => { const a = dsym(n); return a ? (mcu.readUint32(a & ~3) >>> ((a & 3) * 8)) >>> 0 : NaN; };
    console.log(`core0 PC in ${f(c0.PC)}, core1 PC in ${f(c1.PC)} (IPSR ${(c1 as any).IPSR})`);
    console.log(`head=${rd('head')} tail=${rd('tail')} dma_ch=${rd('dma_ch')} dma_running=${rd('dma_running') & 0xff} DMA INTR=0x${(mcu.dma as any).intRaw.toString(16)}`); savePng(`${outDir}/stall.png`); finish();
  }
}

/* SD card absent: MISO idles high. */
(mcu.spi[1] as any).onTransmit = () => (mcu.spi[1] as any).completeTransmit(0xff);

/* ---- boot ---- */
c0.PC = 0x10000000;
const bv = new DataView(bootromB1.buffer, bootromB1.byteOffset);
c1.SP = bv.getUint32(0, true);
c1.PC = bv.getUint32(4, true) & ~1;

let done = false;
const t0 = Date.now();
/* PROFILE="15-39": sample core 0's PC every 61 loop steps during those
 * panel frames and print the top functions when the run ends. */
const PROF = (process.env.PROFILE ?? '').split('-').map(Number);
const profHits = new Map<string, number>();
let profTotal = 0;
const sortedSyms = syms.slice().sort((a, b) => a.lo - b.lo);
function symAt(pc: number) {
  let lo = 0, hi = sortedSyms.length - 1, best = -1;
  while (lo <= hi) { const m = (lo + hi) >> 1; if (sortedSyms[m].lo <= pc) { best = m; lo = m + 1; } else hi = m - 1; }
  return best >= 0 && pc < sortedSyms[best].hi ? sortedSyms[best].name : `0x${pc.toString(16)}`;
}
function profSample() {
  if (PROF.length !== 2 || frames < PROF[0] || frames > PROF[1]) return;
  const n = c0.waiting ? '(core 0 asleep)' : symAt(c0.PC);
  profHits.set(n, (profHits.get(n) ?? 0) + 1); profTotal++;
  if (process.env.PROFILE_PCS && !c0.waiting) pcHits.set(c0.PC, (pcHits.get(c0.PC) ?? 0) + 1);
}
const pcHits = new Map<number, number>();
function profReport() {
  if (!profTotal) return;
  console.log(`core 0 profile, frames ${PROF[0]}-${PROF[1]} (${profTotal} samples):`);
  [...profHits].sort((a, b) => b[1] - a[1]).slice(0, 20)
    .forEach(([n, h]) => console.log(`  ${(100 * h / profTotal).toFixed(1).padStart(5)}%  ${n}`));
  if (process.env.PROFILE_PCS) fs.writeFileSync(`${outDir}/pcs.txt`, [...pcHits].sort((a, b) => b[1] - a[1])
    .map(([pc, h]) => `${pc.toString(16)} ${h}`).join('\n'));
}
function finish() {
  if (done) return;
  done = true;
  profReport();
  const report = {
    frames,
    gb_frames: gbFrames,
    gb_frames_late: gbLate,
    game_speed_pct: gbFrames > 1 ? +(100 * (gbFrames - 1) * (70224 / 4194304) * SYS_HZ / (callAt - firstCall)).toFixed(1) : null,
    spi_hz_actual: Math.round(spiHz),
    madctl: '0x' + madctl.toString(16),
    colmod: '0x' + colmod.toString(16),
    protocol_errors: Object.fromEntries(errors),
    core1_resets: core1Resets,
    wall_seconds: (Date.now() - t0) / 1000,
  };
  console.log(JSON.stringify(report, null, 2));
  fs.writeFileSync(`${outDir}/report.json`, JSON.stringify({ ...report, frameLog }, null, 2));
  process.exit(0);
}

const WALL_LIMIT = Number(process.env.WALL_LIMIT ?? 900) * 1000;
function chunk() {
  for (let i = 0; i < 200000 && !done; i++) {
    const r0 = !c0.stopped && !c0.waiting, r1 = !c1.stopped && !c1.waiting;
    if (!r0 && !r1) {
      // both asleep: jump to the next SPI or timer event
      const tNext = clock.timers[0] ? Math.ceil(clock.timers[0].micros * SYS_HZ / 1e6) : Infinity;
      const next = Math.min(pending ? pending.doneAt : Infinity, tNext);
      if (!isFinite(next)) { console.log('deadlock: both cores asleep, nothing scheduled'); finish(); break; }
      now = Math.max(now + 1, next); c0.cycles = c1.cycles = now;
    } else if (r0 && (!r1 || c0.cycles <= c1.cycles)) {
      (mcu as any).isCore0Running = true;
      const pc = c0.PC, before = c0.cycles;
      c0.executeInstruction();
      const d = c0.cycles - before;
      if (lcdDrawLine && pc >= lcdDrawLine.lo && pc < lcdDrawLine.hi) c0Lcd += d;
      if (i2sWrite && pc >= i2sWrite.lo && pc < i2sWrite.hi) c0Audio += d;
      if (i2sWrite && pc === i2sWrite.lo) audioCall();
      if (!r1) c1.cycles = c0.cycles;
    } else {
      (mcu as any).isCore0Running = false;
      c1.executeInstruction();
      if (!r0) c0.cycles = c1.cycles;
    }
    now = Math.min(r0 ? c0.cycles : Infinity, r1 ? c1.cycles : Infinity);
    if (!isFinite(now)) now = Math.max(c0.cycles, c1.cycles);
    clockPIO();
    if (i % 61 === 0) profSample();
    if ((i & 1023) === 0) { buttonScript(); stallCheck(); }
    const us = now * 1e6 / SYS_HZ;
    if (us > clock.micros) { clock.advance(us - clock.micros); clock.micros = us; }
    if (pending && now >= pending.doneAt) {
      const w = pending;
      w.dc = dcOut(); w.cs = csOut(); // panel samples DC on the last bit
      pending = null;
      wordDone(w);
      spi0.completeTransmit(0);
    }
  }
  if (process.env.TRACE) {
    const f = (pc: number) => { const s = syms.find((q) => pc >= q.lo && pc < q.hi); return s ? s.name : pc.toString(16); };
    console.log(`c0 ${f(c0.PC)} ${c0.waiting ? 'WFE' : ''} | c1 ${f(c1.PC)} ${c1.waiting ? 'WFE' : ''} | cyc ${now}`);
  }
  if (Date.now() - t0 > WALL_LIMIT) { console.log('wall-clock limit reached'); savePng(`${outDir}/last.png`); finish(); }
  if (!done) setImmediate(chunk);
}
console.log(`lcd_draw_line ${lcdDrawLine ? 'found' : 'MISSING'}, i2s_dma_write ${i2sWrite ? 'found' : 'MISSING'}`);
c0.stopped = false; c1.stopped = false;
setImmediate(chunk);
