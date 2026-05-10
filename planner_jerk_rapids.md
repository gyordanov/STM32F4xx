# Fix: exclude G0 rapids from jerk / S-curve acceleration

## Patch file

`planner_jerk_rapids.patch` — submodule: `grbl/`. One-line change to
`planner.c:534`. Apply with `git apply` from inside the `grbl/`
submodule, or just keep the working-tree modification.

## The bug

With `ENABLE_JERK_ACCELERATION=1`, grblHAL plans S-curve (jerk-limited)
acceleration profiles for almost every block.  The original gate only
excluded:

- `jog_motion` — manual jogs
- `system_motion` — internal moves like homing
- `spindle.state.synchronized` — sync'd spindle moves (threading)

G0 rapids were *not* on that list, so rapids got the same jerk profile
as cutting moves.  Symptoms:

- Rapids visibly **crawl** at the end of the move, far below the
  programmed feedrate.  The S-curve's third derivative limit makes
  the planner shed velocity over a long tail at the end of every
  rapid.
- Especially obvious in adaptive toolpaths and probing sequences with
  short G0 retracts: the retract takes longer than the cut.
- Effective rapid speed can be cut nearly in half.

This is a known, long-standing issue.  The grblHAL wiki notes "work is
ongoing" on jerk acceleration.  Discussion threads agree jerk should
not be active for jog or probe moves; rapids were just an oversight in
the original gate.

## What the patch does

Adds `block->condition.rapid_motion` to the OR list that disables jerk
processing:

```c
// before
if((block->condition.jerk = !(block->condition.jog_motion ||
                              block->condition.system_motion ||
                              block->spindle.state.synchronized))) {

// after
if((block->condition.jerk = !(block->condition.jog_motion ||
                              block->condition.system_motion ||
                              block->condition.rapid_motion ||  // NEW
                              block->spindle.state.synchronized))) {
```

After the change:

- **G0 rapids**: trapezoidal acceleration (fast, no tail crawl).
  This is what GRBL classic and every Marlin machine does — it is
  not "jerky" in the mechanical sense, it just transitions
  instantly from accel to constant velocity.
- **G1/G2/G3 cutting moves**: still get the S-curve.  The whole
  point of jerk acceleration is to be gentler on the machine
  during cutting.

## Why it's safe on this machine

- Ball-screw machine with HGR20 rails — handles trapezoidal accel
  on rapids without complaint.  G0 rapids have no cutting force,
  so the only thing being limited is acceleration of the moving
  mass, which is well within rail/screw capability.
- Confirmed visually on probe retracts (clean fast G0 Z moves)
  and on adaptive pocket rapids (no more end-of-move crawl).

## Risk assessment

- **Junction smoothness at G1→G0 transitions**: the planner already
  handles transitions between blocks with different jerk flags via
  the standard junction-deviation path planner.  Each block plans
  its own velocity profile; the junction speed between a jerk
  block and a non-jerk block is computed from the path angle and
  the lower of the two block's limits.  No special-casing needed.
- **Did NOT propose this upstream** because the wiki already says
  jerk work is ongoing — this is a local workaround until a proper
  fix lands.

## Files modified

| File | Change |
|------|--------|
| `grbl/planner.c:534` | Add `rapid_motion` to the jerk-disable OR list |
