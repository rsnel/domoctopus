# Transformer temperature normalization

The Sunny Island cluster (si60: a master and two slaves) reports the
temperature of each unit's transformer. The cluster derates, and in the
end stops, on these temperatures, and domoctopus plans the battery with
them, so a wrong reading matters. The master's reading (modbus) has a
known fault: a bad contact makes it jump by several kelvin, sometimes for
tens of minutes, while the transformer itself can't change that fast.
The slaves' readings come from the CAN bus (0x191/0x192, see
[CAN.md](CAN.md)).

`trafo.c` turns each raw reading into a *value*: the reading when it is
plausible, otherwise the best estimate of the real temperature. This
document describes both parts: the filter (when is a reading suspect,
when is it trusted again) and the thermal model that stands in for a
suspect reading.

## 1. The filter

Per unit (master and each slave) a `trafo_t` keeps the last raw reading,
the last trusted (*good*) reading and whether the reading is *suspect*.

- A reading of exactly 0.0, or outside −40…250 °C, is not a reading (a
  dropout of the logger or the inverter) and is ignored.
- **Jump**: more than `jump` K (3) between readings at most `jump_seconds`
  s (60) apart makes the reading suspect.
- **Slaves**: when the slaves' temperatures are known, the master is
  compared with their mean plus a learned offset. More than `slave_diff`
  K (15) off: suspect. The offset is learned from the first 30 trusted
  readings with slaves, then slowly (α = 0.001, about two hours) and only
  from readings within 2 K of it, so a drifting contact doesn't pull it.
- **Trusted again**:
  - with slaves: within `back` K (5) of the slaves' estimate;
  - without slaves, with a ready thermal model: no jump for `quiet` s
    (600) and the reading within `margin` + `drift` × minutes since the
    last trusted reading of the model's temperature (section 3);
  - without slaves or a model: no jump for `quiet` s and within `margin`
    + `rate` × minutes (1 K/min) of the last good reading;
  - without slaves, after `resync` s (6 h) the reading is followed
    anyway.
- **Value while suspect**: the slaves' estimate if there is one, else
  the model's temperature if the model is ready, else the last good
  reading.
- A suspect reading above `stop` °C (80) is reported, as it may stop the
  cluster.

## 2. The thermal model

The transformer is one lump of iron and copper with heat capacity C. It
is heated by its losses and cools to the air around it:

    C dT/dt = a + b S² − (g + g_f F) (T − T_amb)

| symbol | meaning | unit |
|---|---|---|
| T | transformer temperature | °C |
| S | apparent power through the unit: V × I of its phase | VA |
| a | loss without load (magnetizing, iron) | W |
| b | copper loss per VA² (I²R at a roughly fixed voltage) | W/VA² |
| g | conductance to the air, blower off | W/K |
| g_f | what the blower adds at 100 % demand | W/K |
| F | the blower's demand, 0…1 (section 2.1) | |
| T_amb | the air around the inverters | °C |
| C | mass × specific heat | J/K |

The apparent power is used, not the active power: the current heats the
copper whatever the power factor, and when the battery charges and
discharges through the same unit both count. Each unit carries one
phase: master L1, slave 1 L2, slave 2 L3 (`l1`/`l2`/`l3` voltage ×
current of the si60).

**C**: the whole SI 6.0H weighs 62 kg; the transformer is at least 40 kg
of it. With iron at 450 J/(kg K) (copper 385) that gives C = 40 × 450 =
18 kJ/K. C only scales the watts: the model learns C·dT/dt, so a, b, g and g_f
come out in proportion to C and the temperatures it predicts don't depend
on it (a test with a 62 kg transformer and the model at 40 kg: at most
0.04 K off after 2 h on the model alone). Only the watts shown (loss,
conductance) are affected by a wrong mass. The time constant is C/(g + g_f F).

At constant load the transformer settles at

    T∞ = T_amb + (a + b S²) / (g + g_f F)

and goes there exponentially with time constant τ = C/(g + g_f F).
Between two moments the model is integrated exactly with the load and
the blower held constant over the step (readings come every few seconds):

    T(t + Δt) = T∞ + (T(t) − T∞) · exp(−(g + g_f F) Δt / C)

**Ambient**: a sensor named in the configuration (`"ambient"`, e.g. one
in the attic near the inverters), used when it reported within 30
minutes; otherwise 20 °C. A constant ambient goes into a (a − g·ΔT_amb),
so the model still works without the sensor, only less well when the
attic's temperature swings.

### 2.1 The blower

Each SI 6.0H-13 has one fan, driven by two curves, one on the
transformer temperature and one on the heat sink (the "inverter"
temperature); the fan runs at the higher demand. Per curve:

| | transformer | heat sink |
|---|---|---|
| off below (low) | 67 °C | 58 °C |
| start, 53 % | 70 °C | 60 °C |
| end of the ramp | 119 °C | 78 °C |
| latched off above (high) | 123 °C | 85 °C |
| latch released below | 121 °C | 81 °C |

- Off below *start*; at *start* it runs at 53 %, linearly up to 100 %
  at *end*, and 100 % up to *high*.
- Running, it stays at 53 % below *start* until the temperature is below
  *low*: hysteresis of 3 K (transformer) and 2 K (heat sink).
- Above *high* it is latched off until below *release*.
- Temperatures are truncated to 0.01 °C and the slope of the ramp is an
  integer per mille per 0.01 K, so the ramp ends a little short: the
  transformer ramp reaches 97 % at 119 °C (slope 9) and the heat sink
  99 % at 78 °C (slope 26), then jumps to 100 %.
- The PWM duty to the fan is scaled by the battery voltage
  (`(4000 + 1100·(15000·demand/V_bat[mV]))/1000` %), which keeps the
  fan's voltage at about the same value whatever the battery: at 100 %
  demand 38 % of 48 V ≈ 18 V, 33 % of 54 V ≈ 18 V. So the demand is what
  sets the airflow, and F = demand/100.

`trafo_fan_step()` is the same state machine; `trafo_fan()` runs both
curves for a unit after each reading. **The unit acts on its own raw
reading**, so the model's blower is fed the raw transformer reading,
not the filtered value: during a contact fault that reads high the real
blower runs (and the transformer cools faster), during one that reads
low it doesn't. A dropout (exactly 0) leaves the curve as it was.

The model only sees the readings every few seconds, while the unit runs
its control at 1 Hz; with the hysteresis that rarely makes a difference.

The heat sink curve starts at 60 °C, the transformer curve only at
70 °C, so the heat sink will usually be what starts the blower, at high
power.

### Learning

a, b and g are learned with recursive least squares on *windows*
between trusted readings:

- A window starts at a trusted reading T₀ and ends at the first trusted
  reading T₁ at least 300 s of load later. Over it the load is
  integrated: mean S², and for the cooling terms mean (T − T_amb) and
  mean F·(T − T_amb), with T the model started again from every trusted
  reading in the window (the readings come every few seconds, so this is
  close to the readings themselves).
- The window is learned from only when it is at most 900 s long and the
  load was known for at least 90 % of it. A gap in the load of more than
  120 s, a suspect reading or an unknown load ends it without learning.
- One window gives the equation

      C (T₁ − T₀)/len = a + b·mean(S²) − g·mean(T − T_amb) − g_f·mean(F (T − T_amb))

  which is one RLS update with regressor
  (1, mean S², −mean(T − T_amb), −mean(F (T − T_amb))).
- Forgetting λ = 0.998 per window (a memory of about 500 windows, two
  days); measurement noise 100 W² (the noise of C dT/dt over a window).
- Prior: an SI 6.0H loses about 150 W in its transformer at its 4600 VA
  and runs about 45 K above the air there: a = 40 W, b = 5·10⁻⁶ W/VA²,
  g = 3 W/K, with standard deviations of the same size (50 W, 5·10⁻⁶,
  3 W/K); the blower doubles the conductance at 100 %: g_f = 6 ± 6 W/K.
  g_f is only learned in windows where the blower ran; until then it
  stays near the prior.
- Bounds: 0 ≤ a ≤ 1000 W, 0 ≤ b ≤ 10⁻⁴, 0.1 ≤ g ≤ 100 W/K,
  0 ≤ g_f ≤ 200 W/K. No wind-up:
  the covariance never grows past the prior's when the load doesn't
  excite a parameter for a while (a night without load).
- The model is *ready* after 12 learned windows (about an hour of
  trusted readings with load).
- After 1800 s without a load the model's temperature is lost and starts
  again at the next trusted reading; the parameters stay.

A check on the prior: at 6 kVA it heats at (40 + 180) W / 18 kJ/K ≈
0.7 K/min from ambient, close to the 0.5 K/min seen at most in the data,
and well below the 3 K jumps of the contact fault.

### Use

- At every trusted reading the model's temperature is set to the
  reading.
- While the reading is suspect and the slaves give no estimate, the
  value is the model's temperature, carried on with the load since the
  last trusted reading.
- Trusted again (without slaves): no jump for `quiet` s and

      |raw − T_model| ≤ margin + drift × (minutes since the last trusted reading)

  with drift 0.2 K/min, how fast the model may be off. This is much
  tighter than the old `rate` rule (1 K/min), which let a stuck reading
  come back too early during a long fault while the transformer warmed.
- `"model": false` learns (and shows) the model but doesn't use it.

### Persistence

The parameters per unit go to the table `transformer_model` every 30
minutes and are loaded at the first check after a start:

| column | |
|---|---|
| tmo_unit | 0 master, 1 slave 1, 2 slave 2 |
| tmo_capacity | C when stored (J/K) |
| tmo_a, tmo_b, tmo_g, tmo_gf | the parameters |
| tmo_p | the covariance, 16 numbers, comma separated |
| tmo_n | windows learned |
| tmo_stored | when |

When the configured mass or specific heat changed since, a, b and g are
scaled by C_now/C_stored (and the covariance by its square), so the
temperatures stay the same. A broken covariance is replaced by the
prior's. A row stored before the blower was in the model (9 numbers, no
tmo_gf) keeps a, b, g and their covariance and takes the prior for g_f.
Only models that learned are stored.

The blower's demand (the most in the minute) is kept with the history too
(`transformer_minute.tm_fan`) and drawn under each transformer chart.
The model's temperature is kept with the history of the readings
(`transformer_minute.tm_model`, per minute).

## 3. Configuration

```jsonc
"transformer": { "jump": 3, "jump_seconds": 60, "slave_diff": 15, "back": 5,
	"quiet": 600, "rate": 1, "margin": 3, "resync": 21600, "stop": 80,
	"mass": 40, "specific_heat": 450, "drift": 0.2, "model": true,
	"ambient": "<sensor id>" },
```

| key | default | range | |
|---|---|---|---|
| mass | 40 | 1–1000 | kg of the transformer |
| specific_heat | 450 | 100–2000 | J/(kg K) |
| drift | 0.2 | 0–10 | K/min the model may be off |
| model | true | | use the model (it learns anyway) |
| ambient | none | a sensor id | the air around the inverters, else 20 °C |

## 4. Where it shows

- **Status page**, transformer charts: a dashed line "thermal model"
  next to the reading and the value; the heading says
  "blower N %" (or off), and
  "model: a W + b W/kVA², g W/K + g_f W/K with the blower, τ min,
  settles at T∞ °C", or "model learning (n of 12 windows)"; the tooltip
  has the model's temperature.
- **transformer.json**: per unit `"params"` (ready, windows, capacity,
  loss_idle, loss_per_kva2, conductance, conductance_fan, tau_min (with
  the blower now), temperature, steady, va, fan (%)) and a `"model"` array in the history.
- **MQTT**: the transformer state has a `"model"` object with the same
  fields.

## 5. Tests

- `test_trafo` (562 checks): the blower curves step by step against the
  unit's code (start, hysteresis, ramp with its rounding, latch,
  release); a three-day simulation (true a 35 W, b 6·10⁻⁶, g 2.5 W/K,
  g_f 4 W/K, the simulated unit's blower at 1 Hz on the heat sink, up to
  54 %) learns 34.5 / 5.98·10⁻⁶ / 2.48 / 3.93; a contact fault of 35
  minutes reading 55 K high (the simulated blower runs on it) while the
  transformer warms from 40.4 to 53.0 °C is followed within 1.5 K and the
  reading is trusted again when it is right; with the
  model off the value is the last good reading; parameters set from
  storage; the model lost after a gap; a 62 kg transformer with the model
  at 40 kg.
- `test_config`: the keys, their ranges and an unknown ambient sensor.
- The cluster itest: the VA per phase reaches each unit, the stored
  model of slave 1 (a row from before the blower) is loaded and scaled to
  the configured mass, the blower is off at those temperatures, and only
  learned models are stored.

## 6. Installing

    mariadb stroom < transformer.sql

adds the columns `tm_model` and `tm_fan`, the table `transformer_model` and its column
`tmo_gf` (safe to run again). Then
rebuild and restart; optionally add `"ambient"`.
