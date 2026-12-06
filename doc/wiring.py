#!/usr/bin/env python3
"""Pico-GB ST7735 wiring diagram -> SVG (fixed colours, white ground)."""
import sys

W, H = 1180, 900
out = []
def a(s): out.append(s)

# colours
C = dict(btn='#d9480f', sd='#1864ab', lcd='#7048e8', amp='#0c8599',
         pwr='#c92a2a', gnd='#343a40', ink='#212529', dim='#868e96')

PITCH = 30
PX0 = 215            # x of pin 1 (top) and pin 40 (bottom)
PY_TOP, PY_BOT = 318, 522
def top_x(pin):  return PX0 + (pin - 1) * PITCH          # pins 1..20
def bot_x(pin):  return PX0 + (40 - pin) * PITCH         # pins 21..40

PIN_NAMES = {1:'GP0',2:'GP1',3:'GND',4:'GP2',5:'GP3',6:'GP4',7:'GP5',8:'GND',
 9:'GP6',10:'GP7',11:'GP8',12:'GP9',13:'GND',14:'GP10',15:'GP11',16:'GP12',
 17:'GP13',18:'GND',19:'GP14',20:'GP15',21:'GP16',22:'GP17',23:'GND',24:'GP18',
 25:'GP19',26:'GP20',27:'GP21',28:'GND',29:'GP22',30:'RUN',31:'GP26',32:'GP27',
 33:'AGND',34:'GP28',35:'VREF',36:'3V3',37:'3V3_EN',38:'GND',39:'VSYS',40:'VBUS'}
used = {}

def wire(pts, col, w=2.2):
    d = ' '.join(f'{x},{y}' for x, y in pts)
    a(f'<polyline points="{d}" fill="none" stroke="{col}" stroke-width="{w}" stroke-linejoin="round" stroke-linecap="round"/>')

def dot(x, y, col):
    a(f'<circle cx="{x}" cy="{y}" r="4" fill="{col}"/>')

def text(x, y, s, size=12, col=None, anchor='middle', weight=400, rot=None):
    col = col or C['ink']
    tr = f' transform="rotate({rot} {x} {y})"' if rot is not None else ''
    a(f'<text x="{x}" y="{y}" font-size="{size}" fill="{col}" text-anchor="{anchor}" font-weight="{weight}"{tr}>{s}</text>')

a(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}" role="img" '
  'aria-label="Wiring of the Pico-GB handheld: Raspberry Pi Pico to 8 buttons, the 1.8 inch ST7735 display with its SD card slot, and a MAX98357A I2S amplifier">')
a('<rect width="100%" height="100%" fill="#ffffff"/>')
a('<g font-family="Inter, Helvetica, Arial, sans-serif">')
text(40, 44, 'Pico-GB with a 1.8" ST7735 + SD module: wiring', 22, anchor='start', weight=700)
text(40, 68, 'Pico seen from the top, USB on the left. Match module pins by their printed label: the header order varies by maker.', 13, C['dim'], anchor='start')

# ---------------- Pico board ----------------
bx0, bx1, by0, by1 = 190, 815, 300, 540
a(f'<rect x="{bx0}" y="{by0}" width="{bx1-bx0}" height="{by1-by0}" rx="10" fill="#2b8a3e"/>')
a(f'<rect x="{bx0-22}" y="{(by0+by1)/2-22}" width="34" height="44" rx="4" fill="#ced4da" stroke="#868e96"/>')
text(bx0-30, (by0+by1)/2+4, 'USB', 11, C['dim'], anchor='end')
a(f'<rect x="{(bx0+bx1)/2-40}" y="{(by0+by1)/2-40}" width="80" height="80" rx="4" fill="#212529"/>')
text((bx0+bx1)/2, (by0+by1)/2+5, 'RP2040', 13, '#f8f9fa', weight=700)
text((bx0+bx1)/2+150, (by0+by1)/2+5, 'Raspberry Pi Pico', 15, '#ffffff', weight=700)

def pin(x, y, num, top):
    name = PIN_NAMES[num]
    col = used.get(num)
    fill = col if col else '#e9ecef'
    a(f'<circle cx="{x}" cy="{y}" r="7" fill="{fill}" stroke="#f8f9fa" stroke-width="1.5"/>')
    # name inside board, number outside
    ly = y + 14 if top else y - 14
    a(f'<text x="{x}" y="{ly}" font-size="10" fill="#f8f9fa" text-anchor="{"end" if top else "start"}" transform="rotate(-90 {x} {ly})" dominant-baseline="middle" font-weight="{700 if col else 400}">{name}</text>')

# ---------------- connections (filled into `used` first) ----------------
BTN = [(4,'UP'),(5,'DOWN'),(6,'LEFT'),(7,'RIGHT'),(9,'A'),(10,'B'),(11,'SELECT'),(12,'START')]
for p,_ in BTN: used[p] = C['btn']
used[8] = C['gnd']
# SD: module header left->right, pico pin, level
SD = [('SD_MOSI',20,190),('SD_SCK',19,170),('SD_CS',17,150),('SD_MISO',16,130)]
for _,p,_ in SD: used[p] = C['sd']
# LCD header left->right
LCD = [('CS',22,'GP17'),('SCL / SCK',24,'GP18'),('SDA / MOSI',25,'GP19'),('A0 / DC',26,'GP20'),
       ('RESET',27,'GP21'),('GND',28,'GND'),('LED / BL',29,'GP22'),('VCC',36,'3V3')]
for _,p,_ in LCD: used[p] = C['lcd']
used[28] = C['gnd']; used[36] = C['pwr']
AMP = [(40,'VIN','5 V'),(38,'GND',''),(34,'LRC',''),(32,'BCLK',''),(31,'DIN','')]
for p,_,_ in AMP: used[p] = C['amp']
used[40] = C['pwr']; used[38] = C['gnd']

# ---------------- buttons (top-left) ----------------
bus_y = 112
wire([(top_x(4)-12, bus_y), (top_x(12)+12, bus_y)], C['gnd'])
wire([(top_x(8), bus_y), (top_x(8), PY_TOP)], C['gnd'])
text(top_x(4)-18, bus_y+4, 'GND', 11, C['gnd'], anchor='end', weight=700)
for p, name in BTN:
    x = top_x(p)
    wire([(x, PY_TOP), (x, 214)], C['btn'])
    wire([(x, 172), (x, bus_y)], C['btn'])
    # push button symbol
    a(f'<circle cx="{x}" cy="214" r="3" fill="{C["btn"]}"/><circle cx="{x}" cy="172" r="3" fill="{C["btn"]}"/>')
    a(f'<line x1="{x+9}" y1="168" x2="{x+9}" y2="218" stroke="{C["btn"]}" stroke-width="2.5"/>')
    a(f'<line x1="{x+9}" y1="193" x2="{x+15}" y2="193" stroke="{C["btn"]}" stroke-width="2"/>')
    text(x-4, 262, name, 11, C['btn'], weight=700, rot=-90, anchor='start')
dot(top_x(8), bus_y, C['gnd'])
text((top_x(4)+top_x(12))/2, 92, 'Buttons: one side to the GPIO, other side to GND (internal pull-ups)', 12, C['btn'], weight=600)

# ---------------- ST7735 + SD module (right) ----------------
mx0, mx1, my0, my1 = 880, 1130, 215, 575
a(f'<rect x="{mx0}" y="{my0}" width="{mx1-mx0}" height="{my1-my0}" rx="8" fill="#c92a2a" opacity="0.9"/>')
a(f'<rect x="{mx0+22}" y="{my0+82}" width="{mx1-mx0-44}" height="{my1-my0-174}" rx="3" fill="#212529"/>')
text((mx0+mx1)/2, (my0+my1)/2-10, '1.8" ST7735', 15, '#f8f9fa', weight=700)
text((mx0+mx1)/2, (my0+my1)/2+12, '128 x 160 TFT', 12, '#ced4da')
text((mx0+mx1)/2, (my0+my1)/2+32, 'microSD slot on the back', 11, '#ced4da')
# SD header (top edge)
sd_x = [925, 965, 1005, 1045]
for (name, p, lvl), x in zip(SD, sd_x):
    wire([(x, my0), (x, lvl), (top_x(p), lvl), (top_x(p), PY_TOP)], C['sd'])
    a(f'<rect x="{x-6}" y="{my0-6}" width="12" height="12" fill="#ffd43b" stroke="#495057"/>')
    text(x, my0+22, name, 10, '#ffffff', weight=700, rot=-90, anchor='end')
text((sd_x[0]+sd_x[-1])/2, 116, 'SD card: SPI1', 12, C['sd'], weight=700)
# LCD header (bottom edge)
lcd_x = [902, 930, 958, 986, 1014, 1042, 1070, 1098]
for i, ((name, p, gp), x) in enumerate(zip(LCD, lcd_x)):
    lvl = 600 + i * 14
    col = C['pwr'] if p == 36 else C['gnd'] if p == 28 else C['lcd']
    wire([(x, my1), (x, lvl), (bot_x(p), lvl), (bot_x(p), PY_BOT)], col)
    a(f'<rect x="{x-6}" y="{my1-6}" width="12" height="12" fill="#ffd43b" stroke="#495057"/>')
    text(x, my1-14, name, 10, '#ffffff', weight=700, rot=-90, anchor='start')
text(1000, 745, 'Display: SPI0', 12, C['lcd'], weight=700)

# ---------------- I2S amplifier (bottom-left) ----------------
ax0, ax1, ay0, ay1 = 180, 540, 770, 850
a(f'<rect x="{ax0}" y="{ay0}" width="{ax1-ax0}" height="{ay1-ay0}" rx="8" fill="#e3fafc" stroke="{C["amp"]}" stroke-width="2"/>')
text((ax0+ax1)/2+20, ay1-16, 'MAX98357A I2S amplifier', 13, C['amp'], weight=700)
for p, name, note in AMP:
    x = bot_x(p)
    col = C['pwr'] if p == 40 else C['gnd'] if p == 38 else C['amp']
    wire([(x, PY_BOT), (x, ay0)], col)
    a(f'<rect x="{x-6}" y="{ay0-6}" width="12" height="12" fill="#ffd43b" stroke="#495057"/>')
    text(x, ay0+24, name, 11, C['ink'], weight=700)
a(f'<rect x="{ax1+30}" y="{ay0+18}" width="44" height="44" rx="22" fill="#f1f3f5" stroke="{C["gnd"]}"/>')
text(ax1+52, ay0+44, 'spk', 11)
wire([(ax1, ay0+30), (ax1+30, ay0+30)], C['gnd'], 1.6)
wire([(ax1, ay0+50), (ax1+30, ay0+50)], C['gnd'], 1.6)

# ---------------- Pico pins last (on top) ----------------
for n in range(1, 21): pin(top_x(n), PY_TOP, n, True)
for n in range(21, 41): pin(bot_x(n), PY_BOT, n, False)
text(bx0-8, PY_TOP+4, 'pin 1', 10, C['dim'], anchor='end')
text(bx1+8, PY_TOP+4, '20', 10, C['dim'], anchor='start')
text(bx0-8, PY_BOT+4, 'pin 40', 10, C['dim'], anchor='end')
text(bx1+8, PY_BOT+4, '21', 10, C['dim'], anchor='start')

# legend
lx, ly = 40, 880
for i, (k, lab) in enumerate([('btn','Buttons'),('sd','SD card (SPI1)'),('lcd','Display (SPI0)'),('amp','I2S audio'),('pwr','Power'),('gnd','Ground')]):
    x = 640 + i * 0  # unused
items = [('btn','Buttons'),('sd','SD card, SPI1'),('lcd','Display, SPI0'),('amp','I2S audio'),('pwr','Power'),('gnd','Ground')]
x = 600
for k, lab in items:
    a(f'<rect x="{x}" y="{ly-10}" width="14" height="14" rx="3" fill="{C[k]}"/>')
    text(x+20, ly+1, lab, 12, anchor='start')
    x += 30 + len(lab) * 7
a('</g></svg>')
open(sys.argv[1], 'w').write('\n'.join(out))
