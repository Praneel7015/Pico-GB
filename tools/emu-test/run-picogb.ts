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
const SYS_HZ = Number(process.env.SYS_HZ ?? 266e6); // Pico-GB 266 MHz, Doom 270 MHz; clk_peri = clk_sys.
const PERI_HZ = Number(process.env.PERI_HZ ?? SYS_HZ); // SDK 2.x leaves clk_peri at 48 MHz unless told otherwise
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
mcu.flash.set(fs.readFileSync(romPath), Number(process.env.ROM_OFF ?? 1024 * 1024));
for (const extra of (process.env.EXTRA_UF2 ?? '').split(',').filter(Boolean)) {
  const d = fs.readFileSync(extra);
  for (let i = 0; i + 512 <= d.length; i += 512) { const { flashAddress, payload } = decodeBlock(d.subarray(i, i + 512)); mcu.flash.set(payload, flashAddress - 0x10000000); }
}

for (let p = 2; p <= 9; p++) mcu.gpio[p].setInputValue(true); // buttons released
mcu.gpio[PIN.START].setInputValue(process.env.HOLD_START === '0'); // hold START: boot the ROM in flash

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
  if ([1, 3, 6].includes(frames) || frames >= FRAMES || process.env.ALLPNG || (process.env.PNG_EVERY && frames % Number(process.env.PNG_EVERY) === 0)) savePng(`${outDir}/frame${String(frames).padStart(3, '0')}.png`);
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
  spiHz = PERI_HZ / div;
  const bits = spi0.dataBits;
  const cyc = Math.ceil(bits * div * SYS_HZ / PERI_HZ);
  pending = { value, bits, doneAt: now + cyc, dc: dcOut(), cs: csOut() };
  spiBusyCycles += cyc;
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
  if (!KEYS.length || (frames < 2 && process.env.HOLD_START !== '0')) return;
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
  if (!process.env.NO_STALL && frames > 0 && now - lastFrameNow > 3000 * MS && exitPhase === 0) {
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
/* SD_IMG=card.img: an SD card in SPI mode (SDHC, block addressed) on SPI1, CS GP13. */
const SD_IMG = process.env.SD_IMG;
const sdImg = SD_IMG ? fs.readFileSync(SD_IMG) : null;
let sdCmd: number[] = [], sdOut: number[] = [], sdAcmd = false, sdIdle = true, sdReads = 0;
(mcu.spi[1] as any).onTransmit = (v: number) => {
  const spi1 = mcu.spi[1] as any;
  if (!sdImg || mcu.gpio[13].outputValue) { sdCmd = []; spi1.completeTransmit(0xff); return; }
  let r = sdOut.length ? sdOut.shift()! : 0xff;
  if (sdCmd.length || (v & 0xc0) === 0x40) {
    sdCmd.push(v);
    if (sdCmd.length === 6) {
      const c = sdCmd[0] & 0x3f, arg = ((sdCmd[1] << 24) | (sdCmd[2] << 16) | (sdCmd[3] << 8) | sdCmd[4]) >>> 0;
      sdCmd = [];
      const r1 = () => (sdIdle ? 1 : 0);
      if (sdAcmd && c === 41) { sdIdle = false; sdOut = [0xff, 0x00]; }
      else if (c === 0) { sdIdle = true; sdOut = [0xff, 0x01]; }
      else if (c === 8) sdOut = [0xff, r1(), 0, 0, 1, arg & 0xff];
      else if (c === 55) sdOut = [0xff, r1()];
      else if (c === 58) sdOut = [0xff, r1(), 0xc0, 0xff, 0x80, 0x00];
      else if (c === 16) sdOut = [0xff, r1()];
      else if (c === 17) {
        const off = arg * 512; sdReads++;
        const blk = off + 512 <= sdImg.length ? sdImg.subarray(off, off + 512) : new Uint8Array(512);
        sdOut = [0xff, 0x00, 0xff, 0xff, 0xfe, ...blk, 0x12, 0x34];
      } else sdOut = [0xff, 0x04]; // illegal command
      sdAcmd = c === 55;
    }
  }
  spi1.completeTransmit(r);
};

/* Flash writes: rp2040js ignores the SSI commands the boot ROM sends, so do the
 * ROM's flash_range_erase ('RE') / flash_range_program ('RP') here. */
const romBytes = new Uint8Array(bootromB1.buffer, bootromB1.byteOffset, bootromB1.byteLength);
const rom16 = (a: number) => romBytes[a] | (romBytes[a + 1] << 8);
const romFn: Record<number, string> = {};
for (let t = rom16(0x14); rom16(t); t += 4) romFn[rom16(t + 2) & ~1] = String.fromCharCode(rom16(t) & 0xff, rom16(t) >> 8);
let flashErased = 0, flashProgrammed = 0;
function romHook(core: any) {
  const fn = romFn[core.PC];
  if (fn !== 'RE' && fn !== 'RP') return;
  const r = core.registers;
  if (fn === 'RE') { mcu.flash.fill(0xff, r[0], r[0] + r[1]); flashErased += r[1]; }
  else { for (let i = 0; i < r[2]; i++) mcu.flash[r[0] + i] = mcu.readUint8(r[1] + i); flashProgrammed += r[2]; }
  core.PC = r[14] & ~1;
  core.cycles += fn === 'RE' ? Math.round((r[1] / 4096) * 45e-3 * SYS_HZ) : Math.round((r[2] / 256) * 0.7e-3 * SYS_HZ);
}

/* Watchdog: scratch registers survive; CTRL.TRIGGER reboots both cores into boot2. */
const wd = new Uint32Array(16);
let reboots = 0;
function reboot() {
  reboots++;
  console.log(`[watchdog] reboot #${reboots} at ${(now / SYS_HZ * 1e3).toFixed(1)} ms, scratch0=0x${wd[3].toString(16)}`);
  const k: any = c0;
  k.registers.fill(0); k.N = k.Z = k.C = k.V = false; k.PM = false;
  k.SPSEL = 0; k.currentMode = 0; k.IPSR = 0; k.pendingInterrupts = 0; k.enabledInterrupts = 0;
  k.interruptPriorities = [0xffffffff, 0, 0, 0];
  k.pendingPendSV = k.pendingSVCall = k.pendingSystick = false; k.VTOR = 0; k.waiting = false;
  c0.PC = 0x10000000; c0.SP = 0x20041f00; k.bankedSP = c0.SP;
  resetCore1(); c1.stopped = false;
}
(mcu as any).peripherals[0x40058] = {
  readUint32: (o: number) => (o === 8 ? 0 : wd[o >> 2]),
  readUint32ViaCore(o: number) { return this.readUint32(o); },
  writeUint32(o: number, v: number) {
    wd[o >> 2] = v >>> 0;
    if (o === 0 && (v & 0x80000000)) reboot();
  },
  writeUint32ViaCore(o: number, v: number) { this.writeUint32(o, v); },
  writeUint32Atomic(o: number, v: number, t: number) {
    const cur = wd[o >> 2];
    this.writeUint32(o, t === 2 ? cur | v : t === 3 ? cur & ~v : t === 1 ? cur ^ v : v);
  },
};

/* KEYS_MS="1500:A:200,4000:DOWN:100": hold buttons by emulated milliseconds.
 * PNG_MS="3000,9000": save the panel at those times. */
const KEYS_MS = (process.env.KEYS_MS ?? '').split(',').filter(Boolean).map((k) => {
  const [t, b, d] = k.split(':');
  return { from: Number(t), to: Number(t) + Number(d ?? 150), pins: b.split('+').map((x) => BTN[x.toUpperCase()]) };
});
const PNG_MS = (process.env.PNG_MS ?? '').split(',').filter(Boolean).map(Number);
function msScript() {
  const ms = now / MS;
  if (KEYS_MS.length)
    for (let p = 2; p <= 9; p++) mcu.gpio[p].setInputValue(!KEYS_MS.some((k) => ms >= k.from && ms < k.to && k.pins.includes(p)));
  while (PNG_MS.length && ms >= PNG_MS[0]) { const t = PNG_MS.shift()!; savePng(`${outDir}/t${String(t).padStart(6, '0')}ms.png`); console.log(`[png] ${t} ms`); if (!PNG_MS.length && process.env.END_AFTER_PNG) finish(); }
}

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
    sd_block_reads: sdReads, flash_erased: flashErased, flash_programmed: flashProgrammed, watchdog_reboots: reboots,
    counts: Object.fromEntries(countFns.map((c) => [c.n, { hits: c.hits, per_s: c.hits > 1 ? +((c.hits - 1) * SYS_HZ / (c.last - c.first)).toFixed(2) : null }])),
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
      panicCheck(c0, 'core0');
      romHook(c0);
      c0.executeInstruction();
      const d = c0.cycles - before;
      if (lcdDrawLine && pc >= lcdDrawLine.lo && pc < lcdDrawLine.hi) c0Lcd += d;
      if (i2sWrite && pc >= i2sWrite.lo && pc < i2sWrite.hi) c0Audio += d;
      if (i2sWrite && pc === i2sWrite.lo) audioCall();
      if (!r1) c1.cycles = c0.cycles;
    } else {
      (mcu as any).isCore0Running = false;
      panicCheck(c1, 'core1');
      romHook(c1);
      c1.executeInstruction();
      if (!r0) c0.cycles = c1.cycles;
    }
    now = Math.min(r0 ? c0.cycles : Infinity, r1 ? c1.cycles : Infinity);
    if (!isFinite(now)) now = Math.max(c0.cycles, c1.cycles);
    clockPIO();
    if (i % 61 === 0) profSample();
    if ((i & 1023) === 0) { buttonScript(); msScript(); stallCheck(); }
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
const panicSyms = ['panic', 'hard_assertion_failure', '__assert_func', 'isr_hardfault'].map(symRange).filter(Boolean) as any[];
let panicReported = false;
/* COUNT_FN=pd_end_frame: count entries (either core) from panel frame COUNT_FROM on, and report a rate. */
const countFns = (process.env.COUNT_FN ?? '').split(',').filter(Boolean).map((n) => ({ n, r: symRange(n), hits: 0, first: 0, last: 0 }));
const COUNT_FROM = Number(process.env.COUNT_FROM ?? 0);
function countCheck(pc: number) {
  if (frames < COUNT_FROM) return;
  for (const c of countFns) if (c.r && pc === c.r.lo) { if (!c.hits) c.first = now; c.hits++; c.last = now; }
}
function panicCheck(core: any, name: string) {
  countCheck(core.PC);
  if (panicReported) return;
  const pc = core.PC;
  for (const p of panicSyms) if (pc === p.lo) {
    panicReported = true;
    const lr = core.registers[14] >>> 0;
    console.log(`[panic] ${name} entered ${p.name}, LR=0x${lr.toString(16)} in ${symAt(lr & ~1)}`);
    // walk the stack for return addresses that land in code
    const sp = core.SP >>> 0; const outs: string[] = [];
    for (let i = 0; i < 64 && outs.length < 12; i++) { const v = mcu.readUint32(sp + i * 4) >>> 0; if ((v & 1) && (v >>> 28) <= 2) { const n = symAt(v & ~1); if (!n.startsWith('0x')) outs.push(n); } }
    console.log(`[panic] stack: ${outs.join(' <- ')}`);
  }
}
console.log(`lcd_draw_line ${lcdDrawLine ? 'found' : 'MISSING'}, i2s_dma_write ${i2sWrite ? 'found' : 'MISSING'}`);
c0.stopped = false; c1.stopped = false;
setImmediate(chunk);
