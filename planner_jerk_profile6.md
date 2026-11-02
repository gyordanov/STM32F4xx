# Feature: `G187 P6` - full acceleration, jerk (S-curve) off

## Patch file

`planner_jerk_profile6.patch` - submodule: `grbl/`. Touches `gcode.c`,
`gcode.h`, `planner.c`, `planner.h`. Generated against the current
patched working tree, so apply it **after** `planner_jerk_rapids.patch`
(same `planner.c` jerk gate line), from inside `grbl/`:

```bash
git -C grbl apply --check ../planner_jerk_profile6.patch
git -C grbl apply ../planner_jerk_profile6.patch
```

Only compiled when both `ENABLE_ACCELERATION_PROFILES` and
`ENABLE_JERK_ACCELERATION` are on (both are, in `platformio.ini` `flexi`).

## The problem

`planner_jerk_rapids` took G0 off the S-curve, but G1 / G2 / G3 / G38
still get it. Short, slow feed moves in `tc.macro` (the Z plunge onto
the nut, the toolsetter approach) spend ~2.7 s crawling over the last
~0.06 mm: the same end-of-move tail the rapids patch removed. For these
moves the gentleness of jerk limiting buys nothing; there is no cut.

## What the patch does

Adds a 6th acceleration profile to `G187`:

| Command | Acceleration | Jerk / S-curve on feed moves |
|---|---|---|
| `G187` or `G187 P1` | 100% | on (default) |
| `G187 P2..P5` | 80 / 60 / 40 / 20% | on (unchanged) |
| `G187 P6` | 100% | **off** - trapezoidal, like G0 and `$J` |

Implementation: a modal `jerk_off` bool in `gc_state.modal`, copied into
`plan_line_data_t` next to `acceleration_factor`, and OR'ed into the
planner's jerk gate (`planner.c`, the `block->condition.jerk = !(...)` line).
With `jerk_off` set, a block takes the existing trapezoidal branch
(`block->acceleration = limit_acceleration_by_axis_maximum() * factor`),
exactly the path rapids and jogs already use. No new planner math.

P6 is matched exactly (`P6` / `P6.0`); `P5.5` etc. still fail with
`Status_GcodeValueOutOfRange` as before, and `P0` / `P7` still fail.
P1..P5 parse and plan exactly as before.

## What clears P6

Same paths that reset the acceleration factor to profile 1:

- `G187` (no P) or `G187 P1..P5`
- program end `M2` / `M30`
- `gc_init` (power-up, soft reset / `Ctrl-X`): memset plus
  explicit clear
- internal planner moves built by `plan_data_init` (homing, tool-change
  internal moves, parking, backlash) never see it: they start with
  `jerk_off = false`

Not restored by macro modal-state save/restore (`M70`/`M72`, auto-restore
of named-O macros): neither is the acceleration profile itself. A macro
that sets `G187 P6` must put the profile back itself.

## How to use

In `tc.macro` (or any macro), bracket the slow moves:

```gcode
G187 P6          ; full accel, no S-curve
G1 Z-... F...    ; plunge / approach - no end-of-move crawl
G38.2 Z-... F... ; probe moves too
G187 P1          ; back to the default profile with S-curve
```

Blocks already queued keep the profile they were planned with; the
switch takes effect for the next planned block.

## Reporting

`$G` (parser state) does not print the G187 profile in this grblHAL
version (no profile field in `report.c`), so P6 is not visible there,
same as P1..P5.

## Risk assessment

- Junctions between jerk and non-jerk blocks already occur (G1 -> G0
  since `planner_jerk_rapids`); the planner handles them through the
  normal junction-speed path.
- Trapezoidal accel on short feed moves is the same profile G0 already
  uses on this machine; no cutting force is involved in the tool-change
  moves this is meant for. Do not leave P6 active for cutting if you
  want the S-curve's gentler motion there.
