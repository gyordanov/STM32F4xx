# Keep-out tool-change mode (plugin 0.03, settings version 2)

The job zones `$940` (tower Y max) and `$945` (dock Y max) are larger than the towers and dock to give the dust
shoe room, so the tc.macro staging point (X `$919`, Y `$920`) can sit inside the job dock zone. During M6 the
macro switches to `M101 P2`: the zones shrink to the physical bodies instead of opening. Details:
`keepout_plugin.md`.

## Modes

| `M101` | Mode | Tower box | Dock box | `$KO` first line |
|--------|------|-----------|----------|------------------|
| `P0` | open | none | none | `[KO:OFF]` |
| `P1` | job zones (default) | X `$937`..`$938`, Y `$939`..`$940`, Z <= `$941` - 0.01 | X `$942`..`$943`, Y `$944`..`$945`, all Z | `[KO:ON]` |
| `P2` | tool-change | X `$937`..`$938`, Y `$939`..`$946`, Z <= `$941` - 0.01 | X `$942`..`$943`, Y `$944`..`$947`, all Z | `[KO:ON TC]` |

- All three wait for preceding motion (synced). Other P values: error 39; missing P: error 28.
- P1 is restored from P0 or P2 by reset, Alarm/E-stop, M2/M30, EOF of the file that set the mode, and loss of
  that file stream (macro error/abort). P0/P2 from MDI stays until P1 or one of those events.
- Move rules (segment test, escape from inside without lowering Z, arcs, G38 alarm, jog clipping) use the boxes
  of the current mode.
- The `[KO ZONE:...]` lines show the boxes of the current mode. Parsers that only look at `[KO:ON` / `[KO:OFF`
  keep working; `TC` follows `ON` with a space.

## New settings

| Id | Name | Unit | Default | Rule |
|----|------|------|---------|------|
| `$946` | RC tower body Y max | mm | 39 | must be > `$939`, within +-10000, else error 52 and the old value stays |
| `$947` | RC dock body Y max | mm | 55 | must be > `$944`, within +-10000, else error 52 and the old value stays |

Writing `$939` or `$944` is also rejected if it would invert the job box or the tool-change box.

## Version table (for the EGSender wizard)

| `$900` | Plugin | Settings | Notes |
|--------|--------|----------|-------|
| 1 | 0.02 | `$900`-`$945` | job zones only, `M101 P0/P1` |
| 2 | 0.03 | `$900`-`$947` | adds `$946`, `$947` and `M101 P2` |

`$900` is read only; tc.macro aborts unless it reads 2.

## Upgrade from version 1 NVS

On the first boot of 0.03 the version 2 read fails (size and checksum differ), so the plugin re-reads the block
at the same address with the version 1 size and checksum. If that passes and `$900` = 1, `$901`-`$945` are kept,
`$946` = 39 and `$947` = 55 are added (a default that would not be above the stored Y min is replaced by the job
Y max, so the box stays valid), and the block is saved as version 2. Any other failure restores all defaults,
as before.

The block grew by 8 bytes, which shifts the spindle-select NVS block allocated after it. On that first boot the
spindle-select settings (`$510`-`$517`, `$520`-`$527`) fail their checksum and go back to defaults: note them
(`$$`) before flashing and re-enter them afterwards, for this machine `$511=1`.
