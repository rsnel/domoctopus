# The CAN bus of a Sunny Island 6.0H three-phase cluster

What the frames on the cluster bus of three SMA Sunny Island 6.0H-13 and
a JK-BMS mean, and what happens on the bus when the cluster starts, goes
on and off the grid, saves energy or gets a new power setpoint. Nothing
here comes from SMA documentation of the bus: it was all reverse
engineered from captures (cansniff, a CANable at 500 kbit/s), next to the
Modbus registers, the 1 s log of the master (DA files on the SD card) and
the operating manual SI44M-80H-13-BE-en-15. The layout of the battery
frames 0x300-0x35F was later checked against the signal tables in the
firmware images SMA publishes (see *The firmware's CAN tables*).

Confidence is marked per field:

- **sure**: checked against an independent source (Modbus, the 1 s log,
  the manual, an external protocol description) or beyond doubt from many
  observations
- **likely**: consistent with everything seen, not checked independently
- **guess**: a hypothesis; a `?` in a decoder name means the same
- **[inferred]**: a conclusion from the firmware analysis that was not
  checked against the bus

The decoders are in `candecode.c` (used by `cansniff` and, for 0x010 and
0x070, by `domoctopus`' cluster status in `cluster.c`).

## The setup

```
JK-BMS ── CAN ── master (L1) ── slave 1 (L2) ── slave 2 (L3) ── CANable
                 ComSync          ComSync          ComSync
```

- 500 kbit/s, 11-bit identifiers, **little endian** everywhere except
  0x060.
- The ComSync RJ45 (manual and battery-gateway manuals): pin 2 ground,
  4/5 CAN-H/CAN-L, **3/6 SYNC-H/SYNC-L** ("for cluster communication"),
  1, 7, 8 reserved. The SMA terminator plug terminates both CAN and SYNC
  (100 Ω each). What is on SYNC has not been measured yet; CAN carries no
  phase information (see *Going on the grid*), so the phase reference of
  the slaves almost certainly runs over SYNC.
- Identifier scheme: low digit 0 is the master (or the cluster as a
  whole), low digit 1/2 is slave 1/2 with the same layout for both; the
  CANopen ranges (0x000, 0x080, 0x580/0x600, 0x700) use the node number
  1/2 of the slaves.
- Serial numbers of the Sunny Islands are in no frame (not even 24 bits
  of them); they only appear in the text of 0x561. The master knows the
  slaves by node number (1 = L2, 2 = L3), assigned once in the
  installation assistant. Modbus 40783/40785 on the master give the
  slaves' serial numbers.

## Overview of the identifiers

| id | from | rate | what | conf. |
|---|---|---|---|---|
| 0x000 | master | event | CANopen NMT (start all nodes) | sure |
| 0x001 | master | 10 Hz | status word (0x0220 normal) | guess |
| 0x005 | ? | 2 Hz | always 01 | – |
| 0x010 | master | 100 Hz | **cluster command**: state, relays, f, V, energy saving | sure |
| 0x020 | master | 10 Hz | bytes 6-7 change while synchronising | – |
| 0x03n | slave n | 100 Hz | slave state, relay, fast power values | sure (state, relay) |
| 0x04n | slave n | 10 Hz | DC power and more | likely |
| 0x051 | ? | 10 Hz | always 0 | – |
| 0x060 | master | 1 Hz | charge voltage setpoint (big endian) | sure |
| 0x070 | master | 100 Hz | **power reference of the cluster** | sure |
| 0x08n | master | 50 Hz, start only | zero-length frames for node n | guess |
| 0x110 | master | 10 Hz | always 0 | – |
| 0x18n | slave n | 4.5 Hz | AC voltage inverter side, grid side | sure |
| 0x19n | slave n | 0.4 Hz | transformer and inverter temperature | sure |
| 0x1An | slave n | 2 Hz | always 0 | – |
| 0x1Bn | slave n | 2 Hz | frequency, AC current | sure |
| 0x1Cn | slave n | 4 Hz | 0/1/2, changes at transitions | – |
| 0x1Dn | slave n | 4 Hz | AC power (+ charging) | likely |
| 0x1En | slave n | 1 Hz | grid-side AC current, lifetime counter | sure (current) |
| 0x1Fn | slave n | 1 Hz | AC P and Q of the slave's phase | sure |
| 0x20n | slave n | 2 Hz | apparent power, inverter state | likely |
| 0x300-0x30A | master | 1 Hz | SMA battery protocol: AC per phase, battery, state | sure (offsets and scales from the firmware); 0x307/0x308 content open |
| 0x351, 0x355, 0x356, 0x35A, 0x35E, 0x35F | BMS | 1 Hz | Victron CAN-bus BMS protocol, in the master's RX table | sure |
| 0x360, 0x370-0x381 | BMS | 1 Hz | Victron protocol extensions of the JK-BMS, not in the master's RX table | sure (meaning) |
| 0x561 | all three comm. boards | text | debug text, events, boot log | sure |
| 0x58n/0x60n | slave n / master | event | CANopen SDO: parameters, date, time, commands | sure |
| 0x70n, 0x7C0 | slaves, ? | event | CANopen boot-up / heartbeat | sure |

## The master

### 0x010: the cluster command (100 Hz) — sure

The master's command to the slaves; every state change of the cluster is
visible here first and the slaves follow it within milliseconds.

| bytes | meaning |
|---|---|
| 0 | cluster state: **1** starting (master boots, slaves being configured), **2** standby, **3** active (from the button press: soft start, waiting, synchronising, on the grid) |
| 1 | bits: **0** grid relays closed (the *synchronous click*; both slaves close within 3 ms), **1** inverters on (bridges run), **4** set for one frame every 250 ms, **7** set once at the start (the button press) |
| 2-3 | frequency in 1/256 Hz (12800 = 50.000 Hz). Before the relays close the slaves run at exactly this frequency (0x1Bn). 50.000 in standby and while waiting; while synchronising the measured grid frequency − 0.10 Hz; on the grid and in energy saving no longer the inverter frequency (frozen at the last value, or a control output that jumps around 49.9-50.3 right after the click) |
| 4-5 | voltage setpoint, ~0.01 V but about 3 % above the measured voltage (23683 = 236.83 while the inverters make 230.0 V); raised by ~1.3 % while synchronising, when each unit matches its own grid phase |
| 6 | 0x00 normal, **0x0F energy saving** |
| 7 | 0x02 standby, **0x04** island voltage up (230 V/50 Hz, relays open, waiting), **0x0A** synchronising and on the grid |

Example (`0303E431BE5D000A`): state 3, relays closed and inverters on,
49.891 Hz, voltage setpoint 239.98, no energy saving, synchronising/on
the grid. Byte 6 follows Modbus 40805 (energy saving mode) only while
40151 = Act; with 40151 = Ina the master decides on energy saving
itself.

The frame is sent with the master's crystal: 99.99 frames/s, also while
the inverters run at 49.88 Hz (it would be 99.76 if it were locked to
the waveform). So its timing carries no phase.

### 0x070: power reference (100 Hz) — sure

| bytes | meaning |
|---|---|
| 0-3 | 0 |
| 4 | bit 4: cluster complete (0x04/0x05 with the master alone and during the start, 0x06 while the slaves synchronise at the start, then 0x14); bit 0 toggles now and then |
| 6-7 | signed, **half the effective power reference of the cluster in W** (+ discharging, AC side) |

- With 40151 = Act it follows the last written 40149 after a ramp of
  about 5 s (800 W → 794 ×2; 8600 W → 8434 after 4 s, 8548 after 10 s).
- It is limited: 8600 W written gives about 8500-8550 W.
- With 40151 = Ina it is the output of the cluster's own
  self-consumption controller.
- In energy saving and in standby it keeps its last value (not valid);
  `cluster.c` treats it as valid only while byte 0 of 0x010 is 3, the
  relays are closed and there is no energy saving.
- **Discharging to charging is not direct**: +8600 W → −3100 W written
  at 15:24:04 gave 8522 W for another 45 s, then (with an SDO write
  0x2C1C := 2 to both slaves) a fall to a floor of about 2330 W in 20 s,
  40 s at that floor, then (0x2C1C := 1) −3100 W within 6 s: 85 s in
  total. Charging to discharging and changes within one direction were
  immediate (ramp of a few s).

### 0x001 (10 Hz) — guess

`2002` in normal operation; `0000` while the master boots, `3802` for
7 s during the start, then `2002` again. A status word of the master.

### 0x020, 0x110, 0x051, 0x005

- 0x020: bytes 6-7 are 22609 (`5158`) normally, 22199 (`B756`) while
  synchronising; the rest 0.
- 0x110, 0x051: always 0 so far. 0x005: always `01`, 2 Hz.

### 0x060: charge voltage setpoint (1 Hz) — sure

Two bytes, **big endian**, 0.1 V: `0228` = 55.2 V on the grid, `021E` =
54.2 V in standby and while synchronising (changes a second after the
relays open or close), `0000` right after a boot. The same value is in
0x306 bytes 6-7 and the BMS's 0x351 (55.2 V).

### 0x08n: start (50 Hz, 3 s) — guess

Zero-length frames for node n at 50 Hz for about 3 s during the cluster
start, while 0x070 byte 4 is 0x06: part of bringing the slaves into the
cluster (the continuous phase reference is not on CAN).

## The slaves (n = 1: L2, n = 2: L3)

### 0x03n: state and fast values (100 Hz) — sure for bytes 0-1

| bytes | meaning |
|---|---|
| 0 | slave state: **2** standby, **3** inverter on, not on the grid (soft start, waiting, synchronising; 9/0x0A briefly before), **4** on the grid, **0x0B** energy saving (0x0B/0x0D briefly when the relays close) |
| 1 | 0x20, bit 2 (0x24) **grid relay closed**: set by both slaves within 3 ms of the master's 0x010 bit 0 |
| 2-3 | signed, −4915 − P_dc (the DC power of 0x04n word 0): −4915 at 0 W, −3811 at −1106 W, −5809 at +894 W; 0x8001 (invalid) while the inverter is off |
| 4-5 | signed, power-like (−1127 at −1106 W DC, +922 at +895 W), changes every frame |
| 6-7 | signed, power-like, about 0.65 × bytes 4-5 |

### 0x04n: DC power (10 Hz) — likely

| word | meaning |
|---|---|
| 0 | DC power in W, + discharging: a bit more than the AC power when discharging (175 at 150 W AC, ~4840 at 4600 W), less when charging (−1106 at −1041 W AC); 27-28 W own consumption in standby |
| 1 | about −1.33 × word 0 (1470 at −1106) |
| 2 | slowly varying (an integrator?): −29 → −23 over a minute on the grid. **While synchronising** (relays open) small values 3..12 that follow the phase difference to the grid with one period per slip cycle; the synchronous click came 10-26° before its maximum in all three runs of 2026-11-29 |
| 3 | word 0 − 4915 (the same constant as 0x03n) |

### 0x18n: AC voltages (4.5 Hz) — sure

Two unsigned 32-bit values in mV: **inverter side**, then **grid side**
(`2B830300A8860300`: 230.187 V and 231.080 V). The inverter side is 0 in
standby, ramps up in 2 s at the soft start and decays in ~1.3 s at the
stop.

### 0x19n: temperatures (0.4 Hz) — sure

Two signed 32-bit values in m°C (37.370 and 23.522 °C): **transformer
temperature**, then **inverter temperature** of the slave (confirmed by
Rik's own decoder). They are the slave counterparts of
Coolsys.Tr.TmpVal and Coolsys.Inverter.TmpVal of the master, but they
are **not** in the master's 1 s log and not in Modbus: this frame is
the only place to read the slaves' temperatures.

### 0x1Bn: frequency and current (2 Hz) — sure

Unsigned 32-bit inverter-side frequency in mHz (49890 while
synchronising, equal to 0x010), signed 32-bit AC current in mA (1006 =
the filter current with the relays open, 4594 on the grid at 1041 W,
matching the 1 s log).

### 0x1Cn (4 Hz)

32 bit, 0, 1 or 2: 0 for ~2 s at every transition (stop, click, energy
saving), then 2 (after a stop, a boot, until the next transition) or 1.
Meaning unknown.

### 0x1Dn: AC power (4 Hz) — likely

Signed 32-bit power in W with **+ charging** (1035 while charging
3100 W, −821 discharging, −380 at 1203 W in October), then a second
value near 0 (−213 to 0 when it changed, not Q).

### 0x1En (1 Hz) — sure for the first value

First value: signed 32-bit **grid-side AC current** in mA
(ExtGridMs.A.phsB/C in the master's 1 s log; 4499 charging, 141 while
synchronising, when only the measuring circuit on the grid side carries
current). Second value: steps of 100, survives a power cycle: a lifetime
counter (operating time in s?).

### 0x1Fn: P and Q (1 Hz) — sure

Signed 32-bit active power in W (+ discharging) and reactive power in
var of the slave's phase, identical to GridMs.W/VAr.phsB/C in the
master's 1 s log (−1031 W, −222 var while charging 3100 W; 2 W, −232 var
with the relays open: the filter).

### 0x20n (2 Hz) — likely

Unsigned 32-bit apparent power in VA (V·I of 0x18n/0x1Bn: 1054 VA at
1041 W/−222 var), then 3 (inverter off) or 4 (inverter on, also before
the relays close), then `0100`.

## The master to the battery: 0x300-0x30A (SMA battery protocol, 1 Hz)

| id | meaning | conf. |
|---|---|---|
| 0x301 | active power per phase L1, L2, L3 in 100 W (+ discharging), = GridMs.W.phsA/B/C of the 1 s log within the rounding | sure |
| 0x300 | almost the same with the opposite sign, but a different signal in the firmware (`0x0E36`-`0x0E38` against `0x0D79`-`0x0D7B` for 0x301): in 114 of 1181 frames of the 29 Nov capture 0x300 + 0x301 is not 0 but nearly always +100 W, so two quantities rounded separately (which two is open) | sure (values), likely (two quantities) |
| 0x303 | reactive power per phase in 100 var (= GridMs.VAr.phsA/B/C) | sure |
| 0x302 | per phase, 100 W scale; 0 or −200 W (`FEFFFEFFFEFF0000`) on all three phases at once | – |
| 0x308 | bytes 0-1: one value with a custom encoder in the firmware; seen 0, 1 and 2 in byte 0, the rest 0 | – |
| 0x30A | bytes 2-3 grid import, bytes 4-5 grid export in 100 W: the SMA energy meter (= Metering.GridMs.TotWIn/TotWOut); the firmware has a third 100 W field at bytes 0-1 (signal `0x0E42`), 0 in all 1177 frames of the 29 Nov capture | sure (import/export), bytes 0-1 open |
| 0x304 | **AC inverter side**: V L1, L2, L3 in 0.1 V, f in 0.01 Hz (the slaves' voltages included) | sure |
| 0x305 | battery: V 0.1 V, I 0.1 A (+ discharging), T 0.1 °C, SOC 0.1 % (`0E020300B5008A02`: 52.6 V, 0.3 A, 18.1 °C, 65.0 %); the first frame after a boot has T = 66.7 °C (the bogus 67 °C maximum on restart days) | sure |
| 0x306 | bytes 0-1 SOH %, byte 2 charge procedure, byte 3 state, bytes 4-5 error (847 for 5 s at the start), bytes 6-7 charge voltage setpoint 0.1 V (`6400000100002802`: 100 %, 0, 1, 0, 55.2 V; also 54.2 V) | sure (layout, SOH, voltage), likely (the rest) |
| 0x307 | bytes 0-3: one 32-bit value with a custom encoder in the firmware; it changes in bytes 2-3 too (`0006C633`, `00064631`, `00064633`), so probably a bit field of flags; byte 4 `02`, byte 5 0x00/0x12/0x18, both outside the firmware's table | – |
| 0x309 | **AC grid side**: V L1, L2, L3 in 0.1 V, f in 0.01 Hz (the only grid frequency on the bus) | sure |

The byte offsets and scales are from the master's TX signal table in
the firmware (34 records of 20 bytes, see *The firmware's CAN tables*);
they match the captures. In both tables the scale turns the unit on
the bus into the unit of the firmware object (object = value × scale):
0.1 V × 100 = mV, 0.01 V × 10 = mV, 0.01 Hz × 10 = mHz, 0.1 A × 100 = mA,
0.1 °C × 100 = m°C, 0.1 % × 100 = 1 % × 1000 = 0.01 % × 10 = 0.001 %, and
100 W × 100 = W. So the objects are in mV, mHz, mA, m°C, 0.001 % and W.
The one that doesn't fit is the error code of 0x306 with scale 1000:
either the field is not a plain error number or the record was misread.

## The BMS: 0x351-0x381 (Victron CAN-bus BMS protocol, 1 Hz) — sure

Checked against a public decoder of the Victron protocol and the BYD
reverse engineering, and against the data.

The JK-BMS sends the ids below and nothing else in 0x350-0x3FF (29 Nov
capture). The master's RX table in the firmware (see *The firmware's
CAN tables*) covers 0x350-0x35F; 0x360 and 0x370-0x381 have no record
there, so the master most likely ignores them **[inferred]**; their
meaning is from the public decoder and the data.

| id | meaning (example from 2026-11-29) | in the master's table |
|---|---|---|
| 0x351 | charge voltage 0.1 V, charge current limit 0.1 A, discharge current limit 0.1 A, discharge voltage 0.1 V (55.2 V, 456 A, 456 A, 42.2 V) | yes, scales 100 (mV, mA) |
| 0x355 | SOC %, SOH %, SOC 0.01 % (65, 100, 64.90) | yes, scales 1000/1000/10 (0.001 %) |
| 0x356 | V 0.01 V, I 0.1 A (**+ charging**, the opposite of 0x305), T 0.1 °C (52.71 V, −6.0 A, 18.1 °C) | yes, scales 10/100/100 (mV, mA, m°C) |
| 0x35A | alarms (bytes 0-3) and warnings (bytes 4-7), 2 bits per item: 10 ok, 01 active, 00 not supported (`A8A80200A8A80202`: all ok) | a status-map record without an object; see the doubts below |
| 0x35E | manufacturer/name, ASCII ("JK-BMS") | yes |
| 0x35F | product id, firmware, available capacity Ah (2039 Ah at 65 % of 3140) | yes |
| 0x360 | always 0 | no |
| 0x370 | manufacturer/name, ASCII ("JK-BMS") | no |
| 0x371 | always 0 | no |
| 0x372 | batteries online / offline (10 online) | no |
| 0x373 | lowest/highest cell voltage mV, lowest/highest cell temperature K (3.293..3.296 V, 15.9..19.9 °C) | no |
| 0x374-0x377 | ASCII: which battery/cell has the lowest/highest V and T ("03::01") | no |
| 0x378 | charged/discharged energy 0.1 kWh (702.4 / 636.7) | no |
| 0x379 | installed capacity Ah (3140) | no |
| 0x380, 0x381 | serial number, ASCII | no |

The master's table also has records for 0x350, 0x352-0x354 and
0x357-0x35D, which this BMS never sends (see the firmware table below).

## The firmware's CAN tables

**Source.** The firmware update images SMA publishes for the Sunny
Island 6.0H/8.0H: V3.41.01.R, V3.40.03.R, V3.30.37.R and V3.20.20.R.
Nothing of the images is in this repository, only offsets into them.
The analysis was done with the help of an AI assistant; the offsets
below are positions in one image after a step the analysis calls
"de-paging" (presumably undoing the paged layout of the update file;
what exactly it does is to be added).
*To add: which of the four images the offsets refer to (version and
sha256 of the file), whether the tables are the same in the others, and
the tool or script that did the de-paging.*

**Terms.** "Pollux", "KP", "ODB", "LRI", "TLC" and the component
names are names that occur in the boot log on 0x561 (and in the image);
their exact meaning is not known. Here "Pollux block" is the part of
the image that holds the battery interface, "object" an entry of the
firmware's object (parameter/measurement) database,
"signal id" the id of a value in the TX table, "CPU address" an address
as the processor sees it and "image offset" a position in the de-paged
image.

The only CAN signal table found is the battery interface in the Pollux
block. It is two arrays of records, both ending in an all-zero record:

| image range | count | record | direction |
|---|---:|---:|---|
| `0x2E1648`–`0x2E22D4` | 72 | 44 B | BMS → master (RX) |
| `0x2E22D4`–`0x2E2590` | 34 | 20 B | master → BMS (TX) |

The direction is inferred from the contents: the 44-byte records carry
the BMS limits and status objects, the 20-byte records the master's
measurements and setpoints, and both match the captures.

**RX record (44 B)**, the layout that parses all 72 records and the
terminator (the meaning of the fields is inferred from their values):

```
+0x00 u32 CAN id
+0x04 u16 byte offset
+0x06 u16 length in bytes
+0x08 u32 signal id (DSP/LRI id)
+0x0C u32 ODB object id (0xFFFF = none)
+0x10 u32 scale: object = raw * scale
+0x14 u32 kind: 1 = signal, 2 = enum/status map, 4 = frame timeout/validity
+0x18 u32 enum value / aux
+0x1C s32 min (object units)
+0x20 s32 max (object units)
+0x24 u32 flags
+0x28 u32 optional custom handler (Thumb pointer) or 0
```

**TX record (20 B)**:

```
+0x00 u32 CAN id
+0x04 u16 byte offset
+0x06 u16 length in bytes
+0x08 u32 signal id (0 for a custom field)
+0x0C u32 scale
+0x10 u32 optional custom handler (Thumb pointer) or 0
```

### The master's battery frames (0x300-0x30A), from `0x2E22D4`

| id | bytes | signal id | scale | object / note |
|---|---|---|---|---|
| 0x300 | 0/2/4 | `0x0E36`–`0x0E38` | 100 | per phase |
| 0x301 | 0/2/4 | `0x0D79`–`0x0D7B` | 100 | per phase; the ids may belong to the consecutive names `FedInPwrAtComL1/2…` in the Pollux name pool (image `0x2BD76F`–`0x2BD79E`; whether there is an L3 name is to be checked) **[guess]** |
| 0x302 | 0/2/4 | `0x0E33`–`0x0E35` | 100 | per phase |
| 0x303 | 0/2/4 | `0x0D42`–`0x0D44` | 100 | per phase (VAr) |
| 0x304 | 0/2/4 | `0x0D17`–`0x0D19` | 100 | V L1/L2/L3 |
| 0x304 | 6 | `0x0D7F` | 10 | frequency |
| 0x305 | 0 | `0x0803` | 100 | battery voltage |
| 0x305 | 2 | `0x0802` | 100 | battery current |
| 0x305 | 4 | `0x080B` | 100 | battery temperature |
| 0x305 | 6 | `0x0807` | 100 | SOC |
| 0x306 | 0 | `0x0808` | 1000 | SOH |
| 0x306 | 2 | `0x080D` | 1 | charge procedure |
| 0x306 | 3 | `0x0D57` | 1 | state |
| 0x306 | 4 | `0x0D6A` | 1000 | error |
| 0x306 | 6 | `0x0800` | 100 | charge voltage setpoint |
| 0x307 | 0 | 0 | 1 | 4-byte custom value, handler at CPU `0x8003E314` (stored as Thumb pointer `0x8003E315`; image `0x273314`) |
| 0x308 | 0 | `0x0DA8` | 100 | 2-byte custom value, handler at CPU `0x8003D914` (stored `0x8003D915`; image `0x272914`) |
| 0x309 | 0/2/4 | `0x0E2D`–`0x0E2F` | 100 | grid V L1/L2/L3 |
| 0x309 | 6 | `0x0E1B` | 10 | grid frequency |
| 0x30A | 0/2/4 | `0x0E42`, `0x0E3F`, `0x0E40` | 100 | three 100 W values |

What this adds: 0x307 bytes 0-3 are one 32-bit value with its own
encoder (on the bus it behaves as a bit field), bytes 4-5 are not in the
table; 0x308 has a custom encoder too; 0x30A has a third 100 W field at
bytes 0-1 (0 so far); the import/export fields at bytes 2-3 and 4-5 are
signal ids `0x0E3F` and `0x0E40`; and 0x300/0x301 are different
signals (see the master's frames above).

### The BMS frames (0x350-0x35F), from `0x2E1648`

Of these ids the JK-BMS sends only 0x351, 0x355, 0x356, 0x35A, 0x35E
and 0x35F; the others are in the table but never on this bus.

| id | bytes | object | scale | min..max (object) | note |
|---|---|---|---|---|---|
| 0x350 | 0 / 2 | `0xB0B` / `0xB0C` | 100 | – | two values |
| 0x351 | 0 | `0x84F` | 100 | 54000..60000 | charge voltage |
| 0x351 | 2 | `0x84D` | 100 | 0..60000 | charge current limit |
| 0x351 | 4 | `0x84E` | 100 | 0..60000 | discharge current limit |
| 0x351 | 6 | `0x850` | 100 | 41000..60000 | discharge voltage |
| 0x351 | – | `0xFFFF` | – | – | timeout/validity record, handler at CPU `0x8003E2A0` (stored `0x8003E2A1`; image `0x2732A0`) |
| 0x352 | 0 | `0xDFB` | 10 | – | |
| 0x353 | 0 | `0xDFA` | 100 | – | |
| 0x353 | 0 / 2 / 4 | `0xC16` / `0xC17` / `0xC18` | 100 | – | |
| 0x354 | – | `0xA06`, `0xA00`, `0xD5A`, `0xD03` | – | – | enum/status map |
| 0x355 | 0 | `0x26B` | 1000 | 0..60000 | SOC % |
| 0x355 | 2 | `0x26C` | 1000 | 0..60000 | SOH % |
| 0x355 | 4 | `0x851` | 10 | 0..60000 | SOC 0.01 % |
| 0x355 | – | `0xFFFF` | – | – | timeout/validity record |
| 0x356 | 0 | `0x84A` | 10 | 0..60000 | voltage |
| 0x356 | 2 | `0x84B` | 100 | 0..60000 | current |
| 0x356 | 4 | `0x84C` | 100 | 0..60000 | temperature |
| 0x357 | 0 / 2 / 4 | `0xB04`–`0xB06` | 100 | – | |
| 0x358 | 0 / 2 / 4 | `0xB01`–`0xB03` | 100 | – | |
| 0x359 | – | – | – | – | enum/status map |
| 0x35A | – | – | – | – | enum/status map (no object) |
| 0x35B | – | – | – | – | enum/status map |
| 0x35C | – | 27 records → `0xD5A`, `0xA00`, `0xA06`, `0xD03`, `0x1`, `0x5`, `0x2`, `0x6`, `0x3`, `0x7`, `0x4`, `0x8`, `0xB07`, `0x411` | – | – | status map |
| 0x35D | 0 / 2 | `0xB08` / `0xB00` | 100 | – | |
| 0x35E | 0 / 4 | `0x141` / `0x142` | 1 | – | 4-byte ASCII |
| 0x35F | 0 / 2 / 4 / 6 | `0x13D`, `0x13F`, `0x13E`, `0x140` | 1 | – | |

The 44-byte array stops at 0x35F, so 0x360 and 0x370-0x381 are most
likely not decoded by the master **[inferred]** (there could be another
table that wasn't found).

Doubts about this table, to be checked before relying on it:

- **min..max are not limits in object units.** The voltages of 0x351
  fit (55200 mV in 54000..60000), but the current limits have max
  60000 (60 A in mA) while the bus carries 456 A (456000 mA), and the
  SOC/SOH fields of 0x355 have max 60000 where 100 % is 100000. So these
  two fields mean something else, or the records were split wrongly;
  they confirm nothing about the scales.
- **0x353** has two records on byte 0 (objects `0xDFA` and `0xC16`).
- **0x35C** maps to "objects" `0x1`-`0x8`, which look like enum values,
  not object ids; for the status-map records (kind 2) the object is
  perhaps in the +0x18 field rather than at +0x0C.
- **0x35A** has a status-map record without an object, although the BMS
  sends meaningful alarm and warning bits in it. Either the master
  ignores the Victron alarms (it has its own limits from 0x351) or the
  kind-2 records are misread (the previous point).

### What the tables do not cover

There is no corresponding table for the cluster frames 0x010, 0x070,
0x03n, 0x04n, 0x18n, 0x19n, 0x1Bn, 0x1Cn, 0x1Dn, 0x1En, 0x1Fn or
0x20n: the only CAN ids found as table keys in the image are the
battery ids above. Likewise the SDO indices 2C1C, 2D6F, 2E53, … were
not found as a constant or table entry in the de-paged image, and the
only direct CAN transmit call found in the code of the communication
processor (the "KP" part, CPU `0x916A6`) sends id `0x521`. So the
cluster frames and the SDO list are probably made elsewhere (the DSPs,
or code in the image that wasn't recognised). **[inferred]**

### The per-slave names behind the cluster frames

The Pollux name pool (image `0x2BC400`–`0x2C0400`) names the per-slave
and per-phase objects that the cluster frames feed:

| object names | image |
|---|---|
| `Rly1OpSlv1/2`, `Rly2OpSlv1/2` | `0x2BC40A`–`0x2BC456` |
| `SNSlv1/2/3` | `0x2BC471`–`0x2BC572` |
| `SlvPhs`, `SiComEna`, `SiComCAN` | `0x2BC621`–`0x2BC65D` |
| `CANBaud` | `0x2BC93D` |
| `BatCurSlv1/2/3` | `0x2BD346`–`0x2BD35C` |
| `FedInPwrRtComL1/2…`, `FedInPwrAtComL1/2…` | `0x2BD73F`–`0x2BD79E` |
| `CurSpntAtSlv1/2`, `CurSpntRt`, `SlvLossMsk` | `0x2BD810`–`0x2BD842` |
| `SmaOpSttDspSlv1/2` | `0x2BE791`, `0x2BE7A1` |
| `InvTmpHiSlv1/2`, `InvVtgHiSlv1/2`, `InvFrqHiSlv1/2` | `0x2C0214`–`0x2C0404` |

The pool names the per-slave and per-phase objects in this area
(state, relay, temperatures and their limits, voltages, frequency,
power, current). It is consistent with the per-slave/per-phase layout
of the 0x03n, 0x18n, 0x19n, 0x1Bn, 0x1Dn, 0x1En and 0x1Fn sections,
but it does not give the byte offsets or scales of those frames.

## Text: 0x561 — sure

The debug output of the communication boards (Sunny Communication Board,
K66). All three boards use this id, so while the slaves boot their lines
are interleaved character by character. Event lines look like
`Evt(kommend): 10427 ...`; `cansniff` appends the short text of the
event from the manual (212 codes, `can_event_text()`), e.g. 7613 energy
meter CAN fault, 10061 feeding the grid, 10416/10417 manual start/stop,
10427 transfer relay. The SUSyIDs (SMA device type numbers) are only
here, never in a binary frame: "FwId: 0x0172 = 370", "SIBFSLAN SN:<serial>
(SUSy-ID: 370)" (the communication assembly), "Susy ID 172 found ->
SI6.0-8.0H-12", and while booting the firmware package with one
"Compblock: SUSyID:0x....-Version:0xMMmmbbTT" line per component
(0x0172 communication 1.6.9.R, 0x0165 main processor 2.1.2.R, 0x014B,
0x0130, 0x016A, 0x0144; TT 04 = release). The text also contains the serial numbers ("ODBWA
API: Found 0x0172_<serial>", "NBNS0=SMA<serial>"), the "TLC" link of
each board with its own DSP, and the 5 minute logger table ("Object LRI
value").

## CANopen

### NMT and heartbeat (0x000, 0x70n, 0x7C0) — sure

At the cluster start the slaves send a boot-up (`0x701`/`0x702` `00`)
and the master answers with "start all nodes" (`0x000` `01 00`).
`0x7C0` `05`: node 0x40 operational (who that is is unknown).

### SDO (0x60n requests, 0x58n responses) — sure for the protocol

Only the master writes, always expedited 4 bytes (`23 idx idx sub
value`), and the slaves answer `60` (ok). Not one abort in 22 minutes.

| when | index := value | meaning |
|---|---|---|
| every ~21 s | 2D67 := date, 2D68 := time | the master sets the slaves' clock |
| going off the grid | **2D6F := 1** | deactivate (0.3 s before 0x010 state 2) |
| at a boot | reads 2D52 = 2102 and 2D1E = 2100 (firmware of the main processor 2.1.2 and the logic component 2.1.0, as in the parameter export), 258D = 4600000 (rated active power 4600 W in mW), 2D4E = 0x01000604, 2D1A = 0x0204; writes 2D48 := 1, 2D4B := 1 | likely: the master checks the slaves' firmware and rating (event 8620 is a firmware mismatch) |
| discharging → charging | 2C1C := 2 at the start of the descent, 2C1C := 1 when it goes into charging; also 2C1C := 1 after a boot | guess: charge/discharge mode of the slaves |
| every start (button) | ~70 parameters into both slaves, ~0.3 s apart, see below | nominal values and grid code |

The parameter block at every start, matched against the parameter
export of the master (web interface, 2026-11-29). **sure** where the
value and its neighbours fit one parameter unambiguously; several
values occur more than once in the export, then the candidates are
given. Units: voltages in mV, frequencies in mHz, times in ms, p.u. of
230 V.

| index | value | parameter in the export | conf. |
|---|---|---|---|
| 2501 | 50000 | Inverter nominal frequency 50 Hz | sure |
| 2502 | 230000 | Inverter nominal voltage 230 V | sure |
| 2504 | −199 | Frequency droop P(f) −0.199 Hz/kW | sure |
| 2505 | −1729 | Voltage droop Q(V) −1.729 V/kVAr | sure |
| 2509 | 20000 | Maximum AC battery charge current 20.000 A | sure |
| 2449 | 264500 | Volt. increase prot. (10 minute mean) 1.150 p.u. = 264.5 V; also written once more at the very end | sure |
| 2710 | 100000 | 100: current sensor gain 100 A? | guess |
| 252C | 3000 | 3 s: external reactive power setting timeout, or the 3.00 s nominal value filter of the external active power setting | guess |
| 2700, 270B | 3, 3 | 3: max. start attempts after error? | guess |
| 2E02 | 50000 | Nominal frequency (country standard) 50.00 Hz | sure |
| 2E00 | 66000 | Frequency monitoring upper maximum threshold 66.00 Hz | sure |
| 2E01 | 44000 | Frequency monitoring lower minimum threshold 44.00 Hz | sure |
| 2EBD, 2EBC | 30000, 30000 | their trip times, 30,000 ms each | likely |
| 2E03 | 299000 | Voltage monitoring upper maximum threshold 1.300 p.u. | sure |
| 2E04 | 69000 | Voltage monitoring lower minimum threshold 0.300 p.u. | sure |
| 2E05 | 25000 | Maximum current from utility grid 25.000 A? | likely |
| 2E53 | 60 | **Reconnection time after grid fault 1.00 min** (the 64 s timer before synchronising) | sure |
| 2E80/2E81 | 60000 / 30000 | Frequency median maximum threshold 60.00 Hz, 30,000 ms | sure |
| 2E82/2E83 | 51500 / 100 | Frequency lower maximum threshold 51.50 Hz, 100 ms | sure |
| 2E84/2E85 | 44000 / 30000 | Frequency median minimum threshold 44.00 Hz, 30,000 ms | sure |
| 2E86/2E87 | 47500 / 100 | Frequency upper minimum threshold 47.50 Hz, 100 ms | sure |
| 2E88/2E89 | 287500 / 100 | Voltage median maximum threshold 1.250 p.u., 100 ms | sure |
| 2E8A/2E8B | 276000 / 200 | Voltage lower maximum threshold 1.200 p.u., 200 ms | sure |
| 2E8C/2E8D | 46000 / 10000 | Voltage median minimum threshold 0.200 p.u., 10,000 ms | sure |
| 2E8E/2E8F | 184000 / 3000 | Voltage upper minimum threshold 0.800 p.u., 3,000 ms | sure |
| 2E90 | 195500 | Min. voltage for reconnection / min. connection voltage after restart 0.850 p.u. | sure |
| 2E91 | 253000 | Max. voltage for reconnection / max. connection voltage after restart 1.100 p.u. | sure |
| 2E92 | 299000 | Voltage upper maximum threshold 1.300 p.u. (again) | sure |
| 2E93 | 69000 | Voltage lower minimum threshold 0.300 p.u. (again) | sure |
| 2E96, 2E97 | 30000, 30000 | their trip times, 30,000 ms each | likely |
| 2E94 | 49500 | Minimum connection frequency after restart 49.50 Hz (= minimum switching frequency) | sure |
| 2E95 | 50100 | Maximum connection frequency after restart 50.10 Hz | sure |
| 24AF | 1200 | Dynamic grid support, overvoltage threshold for zero current 1.20 p.u. | likely |
| 24B0 | 500 | Dynamic grid support, undervoltage threshold for zero current 0.50 p.u. | likely |
| 24B1 | 20 | Dynamic grid support, hysteresis voltage 0.02 p.u. | likely |
| 2448, 2500, 2532, 253A, 2411, 258C, 258E, 2600, 2604, 2608, 2D00, 2E5A, 2B18, 2D04, 2E50, 2C07, 2E14, 2E11, 2E16, 2E06-2E09, 2E0D-2E10 | 2, 1, 1, 1, 1, 2, 2, 2, 2, 3, 6, 0, 2, 2, 2, 2, 2, 5, 500, 0, 10/15/25/40 | enumerations and values without a unique match in the export | – |

So the slaves get the country standard (EN 50549-1:2018 LV) grid
monitoring, the nominal values and droops, the charge current limit and
the reconnection conditions from the master at every start; nothing of
it is configured in the slaves themselves.

The index list above comes from the captures and the parameter export;
the indices were not found in the firmware images (see *What the tables
do not cover*), so they don't help with 0x2C1C and the unmatched
enumerations.

Two parameters in the export explain behaviour seen on the bus:

- *External active power setting, nominal value filter On, setting
  time 3.00 s*: the ramp of 0x070 after a new 40149 (about 5 s to 99 %).
- *External active power setting, timeout 5 min, fallback value of
  maximum active power 6,000 W*: what happens when nobody writes
  40149/40151 for 5 minutes (a power limit, not a setpoint).

## The master's 1 s log (DA files) and the bus

The DA log of the master has every per-phase value of the slaves, and
they are all on the bus. Matched on 2026-11-29 (1200 rows against the
CAN capture; in steady periods the difference phase B − phase C of the
log equals slave 1 − slave 2 on the bus, and the swapped pairing is 10-30
times worse):

| DA column (phsB / phsC) | from | phsA (master) |
|---|---|---|
| GridMs.PhV | 0x181 / 0x182 inverter side (mV) | 0x304 L1 |
| ExtGridMs.PhV | 0x181 / 0x182 grid side (mV) | 0x309 L1 |
| GridMs.A | 0x1B1 / 0x1B2 current (mA) | not on the bus |
| ExtGridMs.A | 0x1E1 / 0x1E2 first value (mA) | not on the bus |
| GridMs.W | 0x1F1 / 0x1F2 P (W); 0x301 has all three phases in 100 W | 0x301 L1 |
| GridMs.VAr | 0x1F1 / 0x1F2 Q (var); 0x303 all three in 100 var | 0x303 L1 |

Also on the bus: GridMs.Hz (0x304 / 0x1Bn), ExtGridMs.Hz (0x309),
Metering.GridMs.TotWIn/TotWOut (0x30A, 100 W steps; the log has the
energy meter's 1 W values; the third 100 W field at bytes 0-1 is not in
the log), Bat.Vol/Amp/TmpVal and Bat.ChaStt (0x305),
Cha.ActlChaVolSpt (0x060, 0x306). Slave 1 is phsB (L2), slave 2 phsC
(L3). The log runs 1-2 s behind the bus, and most of its values change
only every ~3 s. Only the master's own current, P and Q of L1 come from
inside the master (and are on the bus only as the 100 W / 100 var steps
of 0x301/0x303).

## Behaviour

Times are from the captures of 2026-11-28/29 (the CAN timestamps are
the bridge's; the master's 1 s log runs 1-2 s behind them and many of
its values change only every ~3 s).

### Cluster start (master button, slaves off)

```
  0 s    only the BMS on the bus (that does not wake the slaves)
  0      the master's communication board boots (0x561 text)
  5.3    the master's DSP sends 0x010/0x070/0x001/0x020/0x110
  5.6    the slaves' communication boards boot
  8.6    0x300..0x30A to the battery (0x305 T bogus once), 0x060
 10.7    the slave DSPs send 0x03n, 0x04n (own use ramps up to 28 W)
 11.7    0x306 state 2, error 847, for 5 s
 13      CANopen boot-up of the slaves, NMT start, SDO parameters
 13.7    0x309 has the voltages of L2 and L3 (from the slaves)
 15.4    0x070 byte 4 0x06, 0x081/0x082 at 50 Hz for 3 s
 16      0x010 byte 0 1 -> 2 (standby)
 18.4    0x070 byte 4 0x14: cluster complete
```

A power cycle of the master alone (2026-11-29 15:33-15:34) looked the
same from 0x010 state 1 (15:34:10.7) to state 2 (15:34:21.3); 0x001 was
`0000`, then `3802`, then `2002`; 0x060 `0000`, then 54.2 V.

### Going on the grid (master button until the beep)

All through 0x010; the SDO parameter block runs in parallel.

1. **Start**: 0x010 byte 0 2 → 3, byte 1 bit 7 for one frame, bit 1
   (inverters on). The slaves go to state 3 each on its own (the
   *non-synchronous* click: their inverter relays).
2. **Soft start**: the inverters ramp up to 230.0 V / 50.000 Hz in about
   2 s, relays to the grid open (0x18n inverter side, 0x304). 0x010
   byte 7 0x04.
3. **Reconnection timer**: byte 7 stays 0x04 until **64.2-64.3 s after
   the cluster went to standby** (byte 0 = 2: after a stop, or after the
   master booted). A start later than that goes on at once (0x04 for
   30 ms instead of 3 or 17 s). Nothing on the bus ends the wait: it
   is the *reconnection time after grid fault* of the country standard
   (1.00 min, also sent to the slaves as SDO 2E53 := 60) plus ~4 s.
4. **Synchronising**: byte 7 0x0A. In ~2.5 s the frequency goes to the
   measured grid frequency − 0.10 Hz (grid 49.99 → 49.89, grid 49.97 →
   49.875), so the phase slips through the grid once every ~10 s; each
   unit matches its amplitude to its own grid phase (0x304 against 0x309
   within 0.5-1 V).
5. **The synchronous click**: 0x010 byte 1 bit 0; both slaves set 0x03n
   byte 1 bit 2 within 3 ms and go to state 4; 0x070 starts to carry
   the power reference; event 10061; 0x060 54.2 → 55.2 V about 2 s later. The click
   came 10.3-13.7 s after the start of synchronising, but always at the
   same point of the slip (10-26° before the maximum of 0x04n word 2):
   it is phase controlled. Nothing from the slaves changes before it:
   the master decides alone (it measures L1 inverter and grid itself).
6. **Frequency at and after the click**: the frequency field of 0x010 is
   *not* set to the grid frequency. 50 ms after the click it rises for
   0.2 s to about the grid frequency (49.977/49.957/49.980 with the grid
   at 49.99/49.97/49.99), then falls back to grid − 0.1 Hz within 30 ms
   (a phase step of only ~3°), and it stays at grid − 0.1 Hz for as
   long as the cluster is on the grid, whatever the power (−3.1 kW:
   49.87, +0.3 kW: 49.89, +8.5 kW: 49.89 with the grid at 49.98-49.99).
   With the relays closed the grid sets the frequency; the inverters
   follow it ("Current control mode: On" in the parameter export), so
   on the grid this field is no longer the frequency of the inverters.
   In the first 0.4 s after the click power flows *into* the cluster in
   all three runs (0x04n word 0 −16..−229 W per slave): the inverters
   lag the grid at the moment of closing. Only in run 1 (setpoint
   −3100 W) did the field make a sawtooth up to 50.3 Hz for 5 s while
   the power ramped in.

| run 2026-11-29 | standby | start | synchronising | click |
|---|---|---|---|---|
| 1 | 15:26:07.944 | 15:27:07.7 | 15:27:12.247 (+64.30 s) | 15:27:24.352 |
| 2 | 15:29:02.655 | 15:30:07.4 | 15:30:08.948 (+66.3 s) | 15:30:22.660 |
| 3 (after boot) | 15:34:21.283 | 15:35:07.0 | 15:35:25.507 (+64.22 s) | 15:35:35.847 |

### Going off the grid (the same button)

SDO 2D6F := 1 to both slaves, 0.3 s later 0x010 state 2 (byte 7 0x02,
frequency back to 50.000), the slaves open their relays within 8 ms, the
inverter voltages decay in 1.3 s; 0x070 keeps its last value; 0x060
55.2 → 54.2 V.

### Energy saving

- **Enter** (40805 := On with 40151 = Act, or by the cluster itself with
  Ina): 0x010 byte 6 0x00 → 0x0F about 0.5 s after the write; the slaves
  go to state 0x0B, 0x1Cn 0 for 2 s then 1; 0x070 freezes; the relays
  stay closed (0x03n byte 1 bit 2, 0x010 byte 1 bit 0); the slaves' DC
  power drops to about −14 W.
- **Leave** (40805 := Off, or a setpoint): byte 6 back to 0x00 about
  1.4 s after the write, the slaves back to state 4.
- In the master's 1 s log: Operation state EnSavGri, PubGri.Stt
  EnSavStop for a few seconds at the transition.

### A new setpoint (40149, with 40151 = Act)

0x070 ramps to half the new value in about 5 s (most of it in 2 s);
0x1Dn, 0x1Fn, 0x20n, 0x04n and 0x1Bn follow with their own rates. From
discharging to charging see 0x070: 85 s with a hold and a floor, with
SDO 0x2C1C. The cluster caps a setpoint of 8600 W at about 8500 W.

### Modbus and the bus

- 40151 := Ina: 0x070 becomes the output of the cluster's own controller
  (e.g. +190 W for the house load) and the cluster decides on energy
  saving itself (40805 is ignored).
- No Modbus read-back of the setpoint (44425/44427 are NaN); 0x070 is
  the only way to see the setpoint that is in effect.

## What is still open

- What is on the SYNC pair (pins 3/6) and how it relates to the phase of
  the master's sine, the click and the 250 ms tick of 0x010. The
  firmware has the objects `SyncPulsFail`, `SyncPulsHWOk`,
  `SyncPulsHWFail`, `SyncPulsOk`, `SyncPulsFailed` and `SlvPhs`, so a
  hardware sync pulse is monitored per unit, but its timing is not in
  the battery table and no SYNC waveform was captured. **[inferred
  from the object names]**
- 0x307: which flags are in the 32-bit field at bytes 0-3 (custom
  encoder at CPU `0x8003E314`), and bytes 4-5. 0x308 (custom encoder,
  0/1/2 seen). 0x30A bytes 0-1 (signal `0x0E42`, 0 so far). Which two
  quantities 0x300 and 0x301 are, and 0x302.
- The doubts about the RX table (min..max, 0x353, 0x35C, 0x35A), see
  *The BMS frames*; and which image the offsets refer to.
- The cluster frame fields: 0x04n words 1-2 (word 2 follows the phase
  difference while synchronising), 0x03n bytes 4-7, 0x1Cn, 0x1En
  word 0 and 0x020. The package contains no signal table for these
  frames (the only CAN ids found as table keys are 0x300-0x35F), so
  the images don't help there.
- The SDO parameters without a match in the export (the enumerations),
  and what 0x2C1C does (not found in the images).
- The behaviour off-grid (the cluster forming the grid on its own).
  The firmware has the cluster mode enum `ClstMod`
  (`SingleClst`/`MainClst`/`ExtnClst`), `ClstPwrNom`, `ClstAdr`,
  `SlvPhs` and the per-slave objects `SmaOpSttDspSlv1/2`,
  `Rly1OpSlv1/2`, but no trace of the off-grid state machine.
