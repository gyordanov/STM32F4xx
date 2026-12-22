# Keep-out zones plugin (0.04)

`Src/keepout.c` + `Src/keepout_geom.h`, enabled by `-D KEEPOUT_ENABLE=1` in `[env:flexi]`,
initialised from `my_plugin_init()`. No grblHAL core changes.

## Zones

Built at runtime from the RapidChange settings below, at load and on every zone setting write.
Machine coordinates (G53), mm, boundaries count as inside.

| # | Name | X | Y | Z |
|---|------|---|---|---|
| 0 | towers | `$937`..`$938` (94..360) | `$939`..`$940` (0..39) | <= `$941` - 0.01 (-0.01: travel at exactly Z0 over the towers is allowed) |
| 1 | probe dock | `$942`..`$943` (0..94) | `$944`..`$945` (0..55) | any |

Tool-change mode (`M101 P2`) uses the same boxes with Y max cut back to the physical bodies:
towers Y `$939`..`$946` (default 39), probe dock Y `$944`..`$947` (default 55). X and Z as above.

A zone setting write that leaves X min >= X max or Y min >= Y max in either the job or the tool-change boxes
(so `$939` must stay below `$946` and `$944` below `$947`), or a value outside +-10000, is rejected with
error 52 (value out of range) and the zone stays as it was. If the stored settings fail their checksum, have a
different version, or hold an invalid box, all RapidChange settings are reset to defaults at boot.

## RapidChange settings ($900-$947)

Group "RapidChange", stored in their own NVS block (`nvs_alloc`, `settings_register`, load/save/restore).
900-999 is the core's ATC range (`grbl/settings.h`); no plugin compiled into `[env:flexi]` uses it.
Besides the zones they hold every number `tc.macro` uses, which reads them with `PRM[n]`. Ids and defaults:
`rc_defaults` in `Src/keepout.c`, and the table in the rapidchange repo `DESIGN_NOTES.md` section 10.

- `$900` is the layout version (now 2), read only. Writing any other value is rejected. Bump `RC_SETTINGS_VERSION`
  when the layout changes, and tc.macro refuses to run until it is updated. A stored block of another version is
  replaced by defaults, except version 1: it is read in place, keeps `$901`-`$945`, gets `$946`=39 and `$947`=55
  (or the job Y max if that default would not be above the stored Y min), and is saved as version 2.
- `$RST=&` and `$RST=*` restore the defaults. `$RST=$` restores core settings only.
- If `nvs_alloc` fails, the zones use the defaults, the settings are not registered, and a warning is shown at startup.
- The block is allocated in `my_plugin_init`, before `spindle_select_init`. Adding it, or growing it (version 2
  grew it by 8 bytes), shifts the spindle-select NVS block, so on the first boot after flashing that block fails
  its checksum and the spindle-select settings (`$510`-`$517`, `$520`-`$527`) go back to defaults. Re-enter them,
  for this machine `$511=1`.

## Rules

- Enforced only when soft limits are on (`$20=1`) and X, Y, Z are homed. `$20=0` turns zones off too.
  Not evaluated in check mode (`$C`).
- A straight move is tested as a segment (slab test) from the planner position to the target, not just endpoints.
- A move that **starts inside** a zone is allowed for that zone if it does not lower Z (escape; home at X1 Y1 Z0
  is inside the dock). It must still not enter any other zone. All rules use the boxes of the current mode.
- Program moves (G0/G1, G28/G30, canned cycles, probing) that enter a zone: `[MSG:Keepout: move enters <zone>]`
  then the normal soft-limit alarm (feed hold, Alarm 2).
- Arcs (G2/G3, helices, multi-turn): the core validates an arc once in `check_arc_travel_limits` and then skips
  per-segment checks, so the plugin tests the arc as chords against zones grown by the chord sagitta plus `$12`.
  An arc starting inside a zone may only leave it in G17 without lowering Z.
- Jogs (`$J=`, `$40=1`): clipped 0.05 mm short of the zone edge, `[MSG:Keepout: jog clipped at <zone>]`.
  A jog that would lower Z inside a zone does not move. With `$40=0` a jog into a zone is rejected (error 15).
- Probing moves with `$65` probe soft limits get the probe target clipped by the core only; the zone check
  happens in the line check, so a probe move into a zone alarms instead of being clipped.

## Homing

X homes across the towers and the dock, so before any homing cycle with X in it (`$H`, `$HX`) Y is moved behind both
job zones: to the larger of `$940` and `$945`, plus 5 mm and the pull-off. If X and Y share a cycle, X is homed first.
Logic in `Src/keepout_home.h`, tested on the PC by `sh test/keepout_home/run.sh`.

Both Y switches are on one input, so the direction of the move tells which one was hit:

| At the start | What happens |
|---|---|
| Y homed, behind the zones | no Y move |
| Y homed, not behind the zones | moves only as far as needed |
| Y not homed | moves the full distance |
| back switch hit on the way | stops, backs off until it releases plus the pull-off, then X homes |
| a Y switch already pressed, Y not homed | refused with alarm 12: unlock and jog off the switch first |

- A switch signal that is gone when the move has stopped is taken for noise: alarm 18. One that does not release within
  10 mm: alarm 8.
- Runs whatever `M101`, `$20` or `$KO` say. Needs Y homing to its low end with Y0 there (`$23`, `$22` force origin),
  otherwise homing is unchanged.
- "Homed" is not believed when `$22` keeps the homed state on reset. It cannot notice an axis pushed by hand.
- Not covered: `$HY` alone on a pressed back switch. The core takes it for the front switch before the plugin is asked.

## M101 (zone mode for the tool-change macro)

- `M101 P0` - open the zones (disable enforcement). `M101 P1` - job zones (closed, the default).
  `M101 P2` - tool-change mode: the towers and dock bodies only (`$946`, `$947`). Any other P is error 39 (value out of range), no P is error 28.
- Executed in program order: waits for preceding motion to finish, like M62/M63.
- Job zones (P1) are forced back on, from P0 or P2, on: soft/hard reset, entering Alarm/E-stop, M2/M30, end of the
  file that ran `M101 P0`/`P2` (EOF), or when no file is being streamed any more after a file set the mode
  (macro error/abort).
- Not tied to tool select/change events (M61 inside the macro would fire them).
- Known gap: if `tc.macro` runs inside an SD job and leaves via `M99` without `M101 P1`, zones stay open (or in
  tool-change mode) until the job ends. End every exit path of `tc.macro` with `M101 P1`.
- `M101 P0` or `P2` sent from MDI (no file) stays until `M101 P1`, reset, alarm or M2/M30.

## Report

`$KO` prints:

```
[KO:ON]
[KO ZONE:0 towers X94.000..360.000 Y0.000..39.000 Z<=-0.010]
[KO ZONE:1 probe dock X0.000..94.000 Y0.000..55.000 Z any]
```

In tool-change mode the first line is `[KO:ON TC]` and the zone lines show the tool-change boxes; P0 and P1
print exactly as before (`[KO:OFF]` / `[KO:ON]`, job boxes).
`[KO:ON (idle: not homed)]` / `[KO:ON TC (idle: not homed)]` / `(idle: soft limits off)` when enforcement is on but
cannot apply.
`$I` lists the plugin as `Keepout zones`.
