# Solar accounting: where the solar energy went

domoctopus keeps track of how much of the energy of the solar panels is
used in the house, lost in the battery, and sent back to the grid, either
immediately or later via the battery. This document describes how that is
calculated (solaracct.c, the table solar_account in dayplan.sql, the card
"Solar: where it went" on the status page).

## The data

The calculation works per quarter of an hour, on the rows of the table
`netload` that the day planner writes after every quarter (kWh in the
quarter, AC):

| column              | meaning                                        |
|---------------------|------------------------------------------------|
| `netload_pv`        | produced by the solar panels                   |
| `netload_grid_in`   | imported from the grid (the meter)             |
| `netload_grid_out`  | exported to the grid (the meter)               |
| `netload_bat_in`    | into the battery (the battery cluster)         |
| `netload_bat_out`   | out of the battery                             |
| `netload_stored`    | what the battery holds at the end of the quarter (kWh above the reserve, the state of charge estimate; NULL when the estimate is not fresh) |

What the house used follows from the balance:

    usage = pv + grid_in − grid_out + bat_out − bat_in

Only quarters with the energy columns filled in are used (`netload_grid_in
IS NOT NULL`).

## The rules

1. **Solar is used first.** The solar of a quarter goes first to the
   house (as far as the house uses power in that quarter), then into the
   battery (as far as the battery charges), and only what is left is
   exported.
2. **The battery remembers where its energy came from.** What it holds is
   split into a solar part and a grid part (the *pool*).
3. **The loss of the battery is solar first.** The battery loss of a
   quarter is taken from its solar part first, then from its grid part.
4. **The house gets the battery's solar first, the grid its grid energy
   first.** When the battery delivers, what goes to the house comes from
   its solar part first; what is exported comes from its grid part first.

Rules 1, 3 and 4 all say the same: solar energy is counted as exported
only when there was no other use for it. The result is the smallest
amount of exported solar that is consistent with the measurements.

## One quarter

In the order in which the calculation is done (`sa_step` in solaracct.c):

**The solar panels.**

    pv_house = min(pv, usage)               solar to the house
    pv_bat   = min(pv − pv_house, bat_in)   solar into the battery
    pv_grid  = min(pv − pv_house − pv_bat, grid_out)
                                            solar exported directly
    grid_bat = bat_in − pv_bat              the battery charged from the grid

**The battery's output.** What the meter saw exported and was not solar
came from the battery; the rest of the battery's output went to the
house:

    bat_grid  = min(bat_out, grid_out − pv_grid)
    bat_house = bat_out − bat_grid
    grid_house = usage − pv_house − bat_house

When a quarter both imports and exports (a load switched on and off
within the quarter), the export of the battery is counted as the meter
saw it, not the smaller netted amount.

**The pool.** The solar and the grid energy that went in are added:

    pool_solar += pv_bat
    pool_grid  += grid_bat

**The loss.** What it held plus what went in, minus what came out and
what it holds at the end:

    loss = pool_solar + pool_grid − bat_out − stored

This is the same battery loss as in the energy table (v_energy_quarter):
the losses of charging and discharging, the inverters and the drain
while idle, all together. A positive loss is taken from `pool_solar`
first, then from `pool_grid` (rule 3). A negative loss (the battery holds
more than it got: an error of the state of charge estimate) is added to
both parts in proportion to what they hold.

**What the battery delivers.**

    bat_house_solar, bat_house_grid   bat_house, from pool_solar first
    bat_grid_grid, bat_grid_solar     bat_grid, from pool_grid first

`bat_grid_solar` is the **solar exported via the battery**.

After the quarter the pool adds up to `stored` again.

## The result

Of the solar of a period:

    pv = pv_house + bat_house_solar + loss_solar   used or lost
       + pv_grid + bat_grid_solar                  exported
       + (the change of pool_solar)                still in the battery

    solar exported = pv_grid + bat_grid_solar

The value of the exported solar is calculated at the sell price of its
quarter (v_solar_account: `pv_grid_eur`, `bat_grid_solar_eur`).

## The start, and missing data

* **The start.** Before the first quarter with a known `stored` nothing is
  known about the pool; the battery's output is counted as grid energy.
  At the first quarter with a known `stored` the pool starts with what
  the battery held at its beginning (`stored − bat_in + bat_out`), all of
  it counted as grid energy. After a couple of full cycles of the battery
  the start no longer matters.
* **The estimate not fresh** (`netload_stored` NULL). No loss is
  calculated for that quarter; the pool just moves with what went in and
  out. The next quarter with a known `stored` puts what was lost (or
  gained) in the meantime into its loss.
* **Missing quarters** (domoctopus was not running). The same: the next
  quarter's loss covers what happened in between.
* **The battery delivers more than its pool** (only possible while the
  estimate is not known). The rest is counted as grid energy.

## Limits

* The data is per quarter. Within a quarter the calculation cannot see
  the order of events, so it applies the rules to the totals. A quarter
  in which the battery charges from solar early and the house exports
  later is split by the rules, not by what happened exactly.
* The split of the battery's contents depends on the rules above; it is
  an accounting, not a measurement. With other rules (for example every
  kWh out of the battery having the current mix) the numbers differ.
* The loss includes everything the battery system uses (see above), so
  the solar lost in the battery is the solar part of all of that.

## In domoctopus

* **solaracct.c** `sa_step()`: one quarter, the rules above. Tested in
  test_solaracct.c (make check) and itest/itest_solaracct.c (make itest).
* **The table `solar_account`** (dayplan.sql), one row per quarter of
  netload with all the flows above and the pool at its end. The view
  `v_solar_account` adds the solar and the sell price.
* **The thread `solaracct`** (with the day planner on) starts 30 s after
  domoctopus, and then every 5 minutes accounts the quarters of netload
  after the last row of solar_account, going on from that row's pool.
  The first time that is all of netload: **the replay** of the history,
  2000 quarters per query (a year is 35 000 quarters). The battery
  control does not wait for it.
* **All over again** (for example after a change of the rules):
  `DELETE FROM solar_account;` and the thread replays everything.
* **energy.json** `solar`: the sums per quarter, hour, day, month and year
  (as the energy table), `pool` (what the battery holds now, by origin)
  and `accounted` (the quarters accounted since domoctopus started).
* **The status page**, the card "Solar: where it went": per period the
  solar, what went to the house directly, into the battery, from the
  battery to the house, lost in the battery, exported directly, exported
  via the battery, the total exported, the share of the solar that was
  exported and what that brought at the sell price.
