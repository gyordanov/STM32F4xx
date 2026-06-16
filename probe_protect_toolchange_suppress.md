# Fix: suppress probe protection during tool change

## Patch file

`probe_protect_toolchange_suppress_grbl.patch` — apply with `git apply`
from inside the `grbl/` submodule (paths are submodule-relative).

## The bug

With probe protection enabled (`$` probing-options bit 5), a toolsetter
touch-off during a tool change false-trips **Alarm 13 ("Probe protection
triggered")**, aborting the change.

Stock grblHAL probe protection (core `probe.c`, recent) arms an
`IRQ_Mode_Change` watch on the probe input whenever the machine is *not*
in an active G38 cycle. When that input edges while not probing, the ISR
injects a `probe_triggered` control signal. In `control_interrupt_handler`
(`system.c`):

```c
} else if(signals.probe_triggered) {
    if(sys.probing_state == Probing_Off && (state_get() & (STATE_CYCLE|STATE_JOG))) {
        system_set_exec_state_flag(EXEC_STOP);
        sys.alarm_pending = Alarm_ProbeProtect;   // Alarm 13
    } else
        hal.probe.configure(false, false);
}
```

The trigger sequence, confirmed from a live wire trace:

1. The toolsetter touch-off's first `mc_probe_cycle` finds contact
   (`[PRB:...:1]`). The probe cycle ends → `probing_state = Probing_Off`,
   protection re-arms.
2. The **slow pull-off** (`mc_line` retract off the toolsetter, used when
   "fast probe pull off" is *not* set) runs in internal `STATE_CYCLE`,
   reported as `Tool` because `gc_state.tool_change` is set
   (`report.c`: `gc_state.tool_change && state == STATE_CYCLE`).
3. As the tool lifts, the probe input edges → injected `probe_triggered`.
4. `Probing_Off && STATE_CYCLE` is satisfied, with no tool-change exclusion
   → **Alarm 13**, mid-pull-off. The second (slow) probe never runs.

On this board the toolsetter and probe inputs are **hardware-XOR'd onto a
single line**, so:
- "Fast probe pull off" (`$` tool-change-options bit 2), which turns the
  pull-off into a protected probe-away cycle, is **not usable** — it would
  edge the same shared input anyway.
- The toolsetter touch-off itself unavoidably drives the protected input.

So protection must be suppressed for the whole tool-change window.

## The fix

Add `!gc_state.tool_change` to the alarm condition in
`control_interrupt_handler` (`system.c`):

```c
} else if(signals.probe_triggered) {
    if(sys.probing_state == Probing_Off && (state_get() & (STATE_CYCLE|STATE_JOG)) && !gc_state.tool_change) {
        ...
```

When a tool change is active the branch falls through to the existing
`else` (`hal.probe.configure(false, false)` re-arm, no alarm). `gc_state.tool_change`
spans the entire M6 (set on M6 parse, cleared after restore), so the whole
change is covered and full protection resumes the instant it completes.

This mirrors grblHAL's own idiom — the safety-door branch in the *same*
ISR already guards with `!gc_state.tool_change`. One condition, no new
state, no plugin.

## Tradeoff

No probe-crash protection *during* M6 motions. With a hardware-XOR'd
toolsetter+probe you cannot distinguish a legit toolsetter touch from a
probe crash during the change, so this is the only correct option. Scope
is just the M6 sequence.

## Verification

HW-validated on the Flexi-HAL: same toolsetter touch-off that previously
hit Alarm 13 mid-pull-off now completes the change with no alarm; probe
protection still fires normally outside M6. Build clean (`pio run -e flexi`).
