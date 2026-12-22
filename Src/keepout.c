/*
  keepout.c - keep-out (exclusion) zones for tool towers and the probe dock.

  M101 P0 opens the zones, M101 P1 restores the job zones, M101 P2 shrinks them to the
  tower and dock bodies (tool-change macro), $KO reports.
  Zones only add restrictions on top of the soft-limit envelope; they are active
  only while soft limits are enabled and X, Y and Z are homed. See keepout_plugin.md.

  Part of grblHAL - Public domain.
*/

#include "driver.h"

#if KEEPOUT_ENABLE

#include <math.h>
#include <stddef.h>
#include <string.h>

#include "grbl/hal.h"
#include "grbl/gcode.h"
#include "grbl/planner.h"
#include "grbl/report.h"
#include "grbl/state_machine.h"
#include "grbl/nuts_bolts.h"

#include "grbl/machine_limits.h"
#include "grbl/motion_control.h"
#include "grbl/protocol.h"
#include "grbl/stepper.h"

#include "keepout_geom.h"
#include "keepout_home.h"

#include "grbl/settings.h"
#include "grbl/nvs_buffer.h"
#include "grbl/task.h"

// Zones are built from the RapidChange settings below: [0] towers, [1] probe dock.
#define N_ZONES 2

static ko_box_t job_zones[N_ZONES], tc_zones[N_ZONES];

static const char *const zone_names[N_ZONES] = {
    "towers",
    "probe dock",
};

#define KO_JOG_BACKOFF      0.05f   // clipped jogs stop this far (mm) before the zone
#define KO_TWO_PI           6.28318530718f

typedef enum {
    KO_Open = 0,        // M101 P0
    KO_Job = 1,         // M101 P1, and the state every forced reset returns to
    KO_ToolChange = 2   // M101 P2
} ko_mode_t;

static volatile ko_mode_t mode = KO_Job;
static const void *mode_set_by_file = NULL; // stream file that ran M101 P0/P2, NULL if set from MDI
static bool in_arc_check = false;           // the core arc check calls check_travel_limits on bounding-box corners

static travel_limits_ptr prev_check_travel_limits;
static arc_limits_ptr prev_check_arc_travel_limits;
static apply_travel_limits_ptr prev_apply_travel_limits;
static user_mcode_ptrs_t user_mcode;
static on_reset_ptr prev_on_reset;
static on_state_change_ptr prev_on_state_change;
static on_execute_realtime_ptr prev_on_execute_realtime;
static on_program_completed_ptr prev_on_program_completed;
static on_file_end_ptr prev_on_file_end;
static on_report_options_ptr prev_on_report_options;
static on_unknown_sys_command_ptr prev_on_unknown_sys_command;
#ifndef KINEMATICS_API
static home_machine_ptr prev_home_machine;
static bool y_known = false;                // Y position could be trusted when homing was started
#endif

static void close_zones (void)
{
    mode = KO_Job;
    mode_set_by_file = NULL;
}

static bool xyz_homed (void)
{
    return (sys.homed.mask & 0b111) == 0b111;
}

static const ko_box_t *mode_zones (ko_mode_t m)
{
    return m == KO_ToolChange ? tc_zones : job_zones;
}

// Zone positions are only meaningful in homed machine coordinates; $20=0 turns zones off with soft limits.
// mode is read once so a reset from interrupt context cannot mix two box sets in one check.
static const ko_box_t *ko_active_zones (void)
{
    ko_mode_t m = mode;

    return m != KO_Open && sys.soft_limits.mask && xyz_homed() && state_get() != STATE_CHECK_MODE ? mode_zones(m) : NULL;
}

static void report_violation (const char *what, int zone)
{
    char msg[48];

    strcpy(msg, "Keepout: ");
    strcat(msg, what);
    strcat(msg, " ");
    strcat(msg, zone_names[zone]);
    report_message(msg, Message_Warning);
}

// Start of the segment is the planner position, i.e. the end of the last queued move.
static bool ko_check_travel_limits (float *target, axes_signals_t axes, bool is_cartesian, work_envelope_t *envelope)
{
    if(prev_check_travel_limits && !prev_check_travel_limits(target, axes, is_cartesian, envelope))
        return false;

    const ko_box_t *zones;

    if(in_arc_check || target == NULL || (zones = ko_active_zones()) == NULL)
        return true;

    float *pos = plan_get_position(), start[3], end[3];
    static const float no_inflate[3] = {0};
    int zone = 0;

    if(pos == NULL)
        return true;

    memcpy(start, pos, sizeof(start));
    memcpy(end, target, sizeof(end));

    if(ko_segment_violation_t(start, end, zones, N_ZONES, no_inflate, &zone) >= 0.0f) {
        report_violation("move enters", zone);
        return false;
    }

    return true;
}

// mc_arc() validates the whole arc here once and then skips per-segment checks,
// so the arc itself has to be tested, not just its end point.
static bool ko_check_arc_travel_limits (coord_data_t *target, coord_data_t *position, point_2d_t center, float radius,
                                        plane_t plane, int32_t turns, work_envelope_t *envelope)
{
    bool ok;

    in_arc_check = true;
    if(prev_check_arc_travel_limits)
        ok = prev_check_arc_travel_limits(target, position, center, radius, plane, turns, envelope);
    else
        ok = prev_check_travel_limits == NULL || prev_check_travel_limits(target ? target->values : NULL, sys.soft_limits, true, envelope);
    in_arc_check = false;

    const ko_box_t *zones;

    if(!ok || target == NULL || position == NULL || (zones = ko_active_zones()) == NULL)
        return ok;

    if(plane.axis_0 > Z_AXIS || plane.axis_1 > Z_AXIS || plane.axis_linear > Z_AXIS)
        return true;

    float r0x = position->values[plane.axis_0] - center.x, r0y = position->values[plane.axis_1] - center.y;
    float r1x = target->values[plane.axis_0] - center.x, r1y = target->values[plane.axis_1] - center.y;
    float travel = atan2f(r0x * r1y - r0y * r1x, r0x * r1x + r0y * r1y);

    // Same direction and multi-turn handling as mc_arc().
    if(turns > 0) {
        if(travel <= ARC_ANGULAR_TRAVEL_EPSILON)
            travel += KO_TWO_PI;
    } else if(travel >= -ARC_ANGULAR_TRAVEL_EPSILON)
        travel -= KO_TWO_PI;
    if(labs(turns) > 1)
        travel += (turns > 0 ? KO_TWO_PI : -KO_TWO_PI) * (float)(labs(turns) - 1);

    int zone = 0;

    if(!ko_arc_allowed(position->values, target->values, center.x, center.y, radius,
                        plane.axis_0, plane.axis_1, plane.axis_linear, travel,
                         zones, N_ZONES, settings.arc_tolerance, &zone)) {
        report_violation("arc enters", zone);
        return false;
    }

    return true;
}

// Jogs are validated here only (mc_line skips the check for them), so clip instead of reject.
// position is NULL for probing moves; those are checked by mc_line instead.
static void ko_apply_travel_limits (float *target, float *position, work_envelope_t *envelope)
{
    if(prev_apply_travel_limits)
        prev_apply_travel_limits(target, position, envelope);

    const ko_box_t *zones;

    if(target == NULL || position == NULL || (zones = ko_active_zones()) == NULL)
        return;

    static const float no_inflate[3] = {0};
    int zone = 0;
    float t = ko_segment_violation_t(position, target, zones, N_ZONES, no_inflate, &zone);

    if(t < 0.0f)
        return;

    float dx = target[X_AXIS] - position[X_AXIS], dy = target[Y_AXIS] - position[Y_AXIS], dz = target[Z_AXIS] - position[Z_AXIS];
    float len = sqrtf(dx * dx + dy * dy + dz * dz);
    float t_clip = len > 0.0f ? t - KO_JOG_BACKOFF / len : 0.0f;

    if(t_clip < 0.0f)
        t_clip = 0.0f;

    uint_fast8_t idx = N_AXIS;
    do {
        idx--;
        target[idx] = position[idx] + (target[idx] - position[idx]) * t_clip;
    } while(idx);

    report_violation("jog clipped at", zone);
}

static user_mcode_type_t ko_mcode_check (user_mcode_t mcode)
{
    return mcode == UserMCode_Generic1
            ? UserMCode_Normal
            : (user_mcode.check ? user_mcode.check(mcode) : UserMCode_Unsupported);
}

static status_code_t ko_mcode_validate (parser_block_t *gc_block)
{
    status_code_t state = Status_Unhandled;

    if(gc_block->user_mcode == UserMCode_Generic1) {
        if(!gc_block->words.p)
            state = Status_GcodeValueWordMissing;
        else if(gc_block->values.p != 0.0f && gc_block->values.p != 1.0f && gc_block->values.p != 2.0f)
            state = Status_GcodeValueOutOfRange;
        else {
            state = Status_OK;
            gc_block->words.p = Off;
            // Wait for preceding moves so the switch happens in program order.
            gc_block->user_mcode_sync = true;
        }
    }

    return state == Status_Unhandled && user_mcode.validate ? user_mcode.validate(gc_block) : state;
}

static void ko_mcode_execute (uint_fast16_t state, parser_block_t *gc_block)
{
    if(gc_block->user_mcode != UserMCode_Generic1) {
        if(user_mcode.execute)
            user_mcode.execute(state, gc_block);
        return;
    }

    // A reset during the buffer sync must not be undone by a late M101 P0/P2.
    if(sys.abort || (state & (STATE_ALARM|STATE_ESTOP)))
        return;

    if(gc_block->values.p == 0.0f) {
        mode = KO_Open;
        mode_set_by_file = hal.stream.file;
        report_message("Keepout: zones OPEN", Message_Plain);
    } else if(gc_block->values.p == 2.0f) {
        mode = KO_ToolChange;
        mode_set_by_file = hal.stream.file;
        report_message("Keepout: tool-change zones", Message_Plain);
    } else {
        close_zones();
        report_message("Keepout: zones closed", Message_Plain);
    }
}

// Called from interrupt context: only plain stores here.
static void ko_on_reset (void)
{
    close_zones();

    if(prev_on_reset)
        prev_on_reset();
}

static void ko_on_state_change (sys_state_t state)
{
    if(state & (STATE_ALARM|STATE_ESTOP))
        close_zones();

#ifndef KINEMATICS_API
    // The core clears the homed flags right after this. With $22 set to keep them on reset they prove nothing.
    if(state == STATE_HOMING)
        y_known = sys.homed.y && !settings.homing.flags.keep_on_reset;
#endif

    if(prev_on_state_change)
        prev_on_state_change(state);
}

// A macro that left job mode and then ended or failed without M101 P1 leaves no stream file behind.
static void ko_on_execute_realtime (sys_state_t state)
{
    if(mode != KO_Job && mode_set_by_file && hal.stream.file == NULL)
        close_zones();

    if(prev_on_execute_realtime)
        prev_on_execute_realtime(state);
}

static status_code_t ko_on_file_end (vfs_file_t *file, status_code_t status)
{
    if(mode != KO_Job && mode_set_by_file && (const void *)file == mode_set_by_file)
        close_zones();

    return prev_on_file_end ? prev_on_file_end(file, status) : status;
}

static void ko_on_program_completed (program_flow_t program_flow, bool check_mode)
{
    if(!check_mode)
        close_zones();

    if(prev_on_program_completed)
        prev_on_program_completed(program_flow, check_mode);
}

static void write_range (char axis, float lo, float hi)
{
    char buf[2] = { axis, '\0' };

    hal.stream.write(" ");
    hal.stream.write(buf);
    if(lo <= KO_ANY_LO && hi >= KO_ANY_HI)
        hal.stream.write(" any");
    else if(lo <= KO_ANY_LO) {
        hal.stream.write("<=");
        hal.stream.write(ftoa(hi, 3));
    } else if(hi >= KO_ANY_HI) {
        hal.stream.write(">=");
        hal.stream.write(ftoa(lo, 3));
    } else {
        hal.stream.write(ftoa(lo, 3));
        hal.stream.write("..");
        hal.stream.write(ftoa(hi, 3));
    }
}

// Older parsers read only ON/OFF, so tool-change mode is a suffix to ON.
static void report_keepout (void)
{
    ko_mode_t m = mode;
    const ko_box_t *zones = mode_zones(m);

    hal.stream.write(m == KO_Open ? "[KO:OFF" : "[KO:ON");
    if(m == KO_ToolChange)
        hal.stream.write(" TC");
    if(m != KO_Open && ko_active_zones() == NULL)
        hal.stream.write(sys.soft_limits.mask ? " (idle: not homed)" : " (idle: soft limits off)");
    hal.stream.write("]" ASCII_EOL);

    for(int z = 0; z < N_ZONES; z++) {
        hal.stream.write("[KO ZONE:");
        hal.stream.write(uitoa(z));
        hal.stream.write(" ");
        hal.stream.write(zone_names[z]);
        write_range('X', zones[z].min[X_AXIS], zones[z].max[X_AXIS]);
        write_range('Y', zones[z].min[Y_AXIS], zones[z].max[Y_AXIS]);
        write_range('Z', zones[z].min[Z_AXIS], zones[z].max[Z_AXIS]);
        hal.stream.write("]" ASCII_EOL);
    }
}

static status_code_t ko_on_unknown_sys_command (sys_state_t state, char *line)
{
    if(!strcmp(line, "KO")) {
        report_keepout();
        return Status_OK;
    }

    return prev_on_unknown_sys_command ? prev_on_unknown_sys_command(state, line) : Status_Unhandled;
}

static void ko_on_report_options (bool newopt)
{
    if(prev_on_report_options)
        prev_on_report_options(newopt);

    if(!newopt)
        report_plugin("Keepout zones", "0.04");
}

/* ==================== RapidChange settings $900-$947 ====================
   Every machine number tc.macro and the zones use. 900-999 is the core's ATC range.
   tc.macro reads them with PRM[n] and checks $900 against the layout it was written for. */

#define RC_SETTINGS_VERSION 2
#define Group_RapidChange   ((setting_group_t)(Group_Unknown - 1))

typedef enum {
    RC_Version = 900,
    RC_Tower1X, RC_Tower2X, RC_Tower3X, RC_Tower4X, RC_TowerY,
    RC_LoadEngageZ, RC_LoadStartZ, RC_LoadRetractZ,
    RC_UnloadEngageZ, RC_UnloadStartZ, RC_UnloadRetractZ,
    RC_LoadRPM, RC_UnloadRPM, RC_LoadPlunges, RC_UnloadPlunges, RC_TowerFeed, RC_SpinUp, RC_SpinDown,
    RC_DockX, RC_DockStageY, RC_DockYOut, RC_DockYMid, RC_DockYIn, RC_DockZLow, RC_DockZStrip,
    RC_DockFeed, RC_DockClearFeed, RC_DockSlow, RC_DockDwell,
    RC_ProbeTool, RC_ProbeCheck, RC_ProbeOnState,
    RC_TsDistance, RC_TsSeekFeed, RC_TsLocateFeed, RC_TsRelease,
    RC_TowerZoneXMin, RC_TowerZoneXMax, RC_TowerZoneYMin, RC_TowerZoneYMax, RC_TowerZoneTopZ,
    RC_DockZoneXMin, RC_DockZoneXMax, RC_DockZoneYMin, RC_DockZoneYMax,
    RC_TowerBodyYMax, RC_DockBodyYMax,
    RC_SettingsEnd
} rc_setting_id_t;

_Static_assert(RC_SettingsEnd == 948, "RapidChange settings must stay inside $900-$947");

typedef struct {
    uint8_t version;
    uint8_t load_plunges;
    uint8_t unload_plunges;
    uint8_t probe_tool;
    uint8_t probe_check;
    uint8_t probe_on_state;
    float tower_x[4];
    float tower_y;
    float load_engage_z, load_start_z, load_retract_z;
    float unload_engage_z, unload_start_z, unload_retract_z;
    float load_rpm, unload_rpm, tower_feed, spinup_s, spindown_s;
    float dock_x, dock_stage_y, dock_y_out, dock_y_mid, dock_y_in, dock_z_low, dock_z_strip;
    float dock_feed, dock_clear_feed, dock_slow_mm, dock_dwell_s;
    float ts_distance, ts_seek_feed, ts_locate_feed, ts_release_mm;
    float tower_zone[KO_TOWER_ZONE_N];
    float dock_zone[KO_DOCK_ZONE_N];
    // Version 2 fields go after the version 1 layout so a version 1 block can be read in place.
    float tower_body_y_max;
    float dock_body_y_max;
} rc_settings_t;

#define RC_SETTINGS_V1_SIZE offsetof(rc_settings_t, tower_body_y_max)

_Static_assert(RC_SETTINGS_V1_SIZE == 168, "version 1 layout must stay a prefix of rc_settings_t");

static const rc_settings_t rc_defaults = {
    .version = RC_SETTINGS_VERSION,
    .load_plunges = 3,
    .unload_plunges = 1,
    .probe_tool = 32,
    .probe_check = 0,
    .probe_on_state = 0,
    .tower_x = { 122.3f, 188.7f, 254.9f, 321.4f },
    .tower_y = 11.1f,
    .load_engage_z = -67.3f, .load_start_z = -44.3f, .load_retract_z = -57.05f,
    .unload_engage_z = -65.05f, .unload_start_z = -42.05f, .unload_retract_z = -56.05f,
    .load_rpm = 1600.0f, .unload_rpm = 1800.0f, .tower_feed = 1500.0f, .spinup_s = 1.0f, .spindown_s = 3.0f,
    .dock_x = 42.4f, .dock_stage_y = 60.0f, .dock_y_out = 30.0f, .dock_y_mid = 23.0f, .dock_y_in = 7.0f,
    .dock_z_low = -48.5f, .dock_z_strip = -18.0f,
    .dock_feed = 300.0f, .dock_clear_feed = 1500.0f, .dock_slow_mm = 5.0f, .dock_dwell_s = 0.5f,
    .ts_distance = 30.0f, .ts_seek_feed = 200.0f, .ts_locate_feed = 25.0f, .ts_release_mm = 10.0f,
    .tower_zone = { 94.0f, 360.0f, 0.0f, 39.0f, 0.0f },
    .dock_zone = { 0.0f, 94.0f, 0.0f, 55.0f },
    .tower_body_y_max = 39.0f,
    .dock_body_y_max = 55.0f
};

static rc_settings_t rc;
static nvs_address_t nvs_address;

// Commits both box sets only if every box is valid, so job and tool-change boxes never come from different settings.
static bool rc_zones_from (const rc_settings_t *s)
{
    ko_box_t job[N_ZONES], tc[N_ZONES];

    if(!ko_zones_from_settings(s->tower_zone, s->dock_zone, job) ||
        !ko_tc_zones_from_settings(s->tower_zone, s->dock_zone, s->tower_body_y_max, s->dock_body_y_max, tc))
        return false;

    memcpy(job_zones, job, sizeof(job_zones));
    memcpy(tc_zones, tc, sizeof(tc_zones));

    return true;
}

static void rc_build_zones (void)
{
    if(!rc_zones_from(&rc))
        rc_zones_from(&rc_defaults);
}

static float *rc_zone_value (setting_id_t id)
{
    int n = (int)id;

    if(n >= RC_TowerZoneXMin && n <= RC_TowerZoneTopZ)
        return &rc.tower_zone[n - RC_TowerZoneXMin];
    if(n >= RC_DockZoneXMin && n <= RC_DockZoneYMax)
        return &rc.dock_zone[n - RC_DockZoneXMin];
    if(n == RC_TowerBodyYMax)
        return &rc.tower_body_y_max;
    if(n == RC_DockBodyYMax)
        return &rc.dock_body_y_max;

    return NULL;
}

// A box that would be empty or inverted rejects the write, so protection is never silently dropped.
static status_code_t rc_set_zone (setting_id_t id, float value)
{
    float *field = rc_zone_value(id), prev;

    if(field == NULL)
        return Status_SettingDisabled;

    prev = *field;
    *field = value;
    if(!rc_zones_from(&rc)) {
        *field = prev;
        return Status_SettingValueOutOfRange;
    }

    return Status_OK;
}

static float rc_get_zone (setting_id_t id)
{
    float *field = rc_zone_value(id);

    return field ? *field : 0.0f;
}

static status_code_t rc_set_version (setting_id_t id, uint_fast16_t value)
{
    return value == RC_SETTINGS_VERSION ? Status_OK : Status_SettingValueOutOfRange;
}

static uint32_t rc_get_version (setting_id_t id)
{
    return RC_SETTINGS_VERSION;
}

static const setting_group_detail_t rc_groups[] = {
    { Group_Root, Group_RapidChange, "RapidChange" }
};

#define RC_POS(id, name, field) { id, Group_RapidChange, name, "mm", Format_Decimal, "-###0.000", "-1000", "1000", Setting_NonCore, &rc.field, NULL, NULL }
#define RC_FEED(id, name, field) { id, Group_RapidChange, name, "mm/min", Format_Decimal, "####0", "1", "10000", Setting_NonCore, &rc.field, NULL, NULL }
#define RC_SECS(id, name, field) { id, Group_RapidChange, name, "s", Format_Decimal, "#0.00", "0", "60", Setting_NonCore, &rc.field, NULL, NULL }
#define RC_ZONE(id, name) { id, Group_RapidChange, name, "mm", Format_Decimal, "-###0.000", "-10000", "10000", Setting_NonCoreFn, rc_set_zone, rc_get_zone, NULL }

static const setting_detail_t rc_settings[] = {
    { RC_Version, Group_RapidChange, "RC settings version", NULL, Format_Int8, "##0", NULL, NULL, Setting_NonCoreFn, rc_set_version, rc_get_version, NULL },
    RC_POS(RC_Tower1X, "RC tower 1 X", tower_x[0]),
    RC_POS(RC_Tower2X, "RC tower 2 X", tower_x[1]),
    RC_POS(RC_Tower3X, "RC tower 3 X", tower_x[2]),
    RC_POS(RC_Tower4X, "RC tower 4 X", tower_x[3]),
    RC_POS(RC_TowerY, "RC tower Y", tower_y),
    RC_POS(RC_LoadEngageZ, "RC load engage Z", load_engage_z),
    RC_POS(RC_LoadStartZ, "RC load start Z", load_start_z),
    RC_POS(RC_LoadRetractZ, "RC load retract Z", load_retract_z),
    RC_POS(RC_UnloadEngageZ, "RC unload engage Z", unload_engage_z),
    RC_POS(RC_UnloadStartZ, "RC unload start Z", unload_start_z),
    RC_POS(RC_UnloadRetractZ, "RC unload retract Z", unload_retract_z),
    { RC_LoadRPM, Group_RapidChange, "RC load spindle speed", "RPM", Format_Decimal, "####0", "0", "30000", Setting_NonCore, &rc.load_rpm, NULL, NULL },
    { RC_UnloadRPM, Group_RapidChange, "RC unload spindle speed", "RPM", Format_Decimal, "####0", "0", "30000", Setting_NonCore, &rc.unload_rpm, NULL, NULL },
    { RC_LoadPlunges, Group_RapidChange, "RC load plunges", NULL, Format_Int8, "#0", "1", "10", Setting_NonCore, &rc.load_plunges, NULL, NULL },
    { RC_UnloadPlunges, Group_RapidChange, "RC unload plunges", NULL, Format_Int8, "#0", "1", "10", Setting_NonCore, &rc.unload_plunges, NULL, NULL },
    RC_FEED(RC_TowerFeed, "RC tower Z feed rate", tower_feed),
    RC_SECS(RC_SpinUp, "RC spindle spin-up delay", spinup_s),
    RC_SECS(RC_SpinDown, "RC spindle spin-down delay", spindown_s),
    RC_POS(RC_DockX, "RC dock X", dock_x),
    RC_POS(RC_DockStageY, "RC dock stage Y", dock_stage_y),
    RC_POS(RC_DockYOut, "RC dock Y out", dock_y_out),
    RC_POS(RC_DockYMid, "RC dock Y mid", dock_y_mid),
    RC_POS(RC_DockYIn, "RC dock Y in", dock_y_in),
    RC_POS(RC_DockZLow, "RC dock Z low", dock_z_low),
    RC_POS(RC_DockZStrip, "RC dock Z strip", dock_z_strip),
    RC_FEED(RC_DockFeed, "RC dock feed rate", dock_feed),
    RC_FEED(RC_DockClearFeed, "RC dock clear feed rate", dock_clear_feed),
    { RC_DockSlow, Group_RapidChange, "RC dock slow approach", "mm", Format_Decimal, "#0.000", "0", "50", Setting_NonCore, &rc.dock_slow_mm, NULL, NULL },
    RC_SECS(RC_DockDwell, "RC dock dwell", dock_dwell_s),
    { RC_ProbeTool, Group_RapidChange, "RC probe tool number", NULL, Format_Int8, "##0", "5", "255", Setting_NonCore, &rc.probe_tool, NULL, NULL },
    { RC_ProbeCheck, Group_RapidChange, "RC probe check", NULL, Format_Int8, "0", "0", "1", Setting_NonCore, &rc.probe_check, NULL, NULL },
    { RC_ProbeOnState, Group_RapidChange, "RC probe on-spindle state", NULL, Format_Int8, "0", "0", "1", Setting_NonCore, &rc.probe_on_state, NULL, NULL },
    { RC_TsDistance, Group_RapidChange, "RC toolsetter distance", "mm", Format_Decimal, "##0.0", "1", "200", Setting_NonCore, &rc.ts_distance, NULL, NULL },
    RC_FEED(RC_TsSeekFeed, "RC toolsetter seek feed rate", ts_seek_feed),
    RC_FEED(RC_TsLocateFeed, "RC toolsetter locate feed rate", ts_locate_feed),
    { RC_TsRelease, Group_RapidChange, "RC toolsetter release distance", "mm", Format_Decimal, "##0.0", "0.1", "100", Setting_NonCore, &rc.ts_release_mm, NULL, NULL },
    RC_ZONE(RC_TowerZoneXMin, "RC tower zone X min"),
    RC_ZONE(RC_TowerZoneXMax, "RC tower zone X max"),
    RC_ZONE(RC_TowerZoneYMin, "RC tower zone Y min"),
    RC_ZONE(RC_TowerZoneYMax, "RC tower zone Y max"),
    RC_ZONE(RC_TowerZoneTopZ, "RC tower zone top Z"),
    RC_ZONE(RC_DockZoneXMin, "RC dock zone X min"),
    RC_ZONE(RC_DockZoneXMax, "RC dock zone X max"),
    RC_ZONE(RC_DockZoneYMin, "RC dock zone Y min"),
    RC_ZONE(RC_DockZoneYMax, "RC dock zone Y max"),
    RC_ZONE(RC_TowerBodyYMax, "RC tower body Y max"),
    RC_ZONE(RC_DockBodyYMax, "RC dock body Y max")
};

_Static_assert(sizeof(rc_settings) / sizeof(setting_detail_t) == RC_SettingsEnd - RC_Version, "one setting per id");

static const setting_descr_t rc_settings_descr[] = {
    { RC_Version, "Layout version of the RapidChange settings, read only. tc.macro refuses to run when it does not match." },
    { RC_TowerY, "Machine Y of all tower pockets." },
    { RC_LoadPlunges, "Number of engage/retract plunges when loading a tool, spindle running." },
    { RC_DockX, "Machine X of the probe dock; the dock is entered from X dock X, Y dock stage Y, along Y only." },
    { RC_DockSlow, "Slow final approach onto the parked probe starts this far above dock Z low." },
    { RC_ProbeCheck, "1 = check the probe input after every dock pickup or drop and before a probe load. 0 = ask the operator instead." },
    { RC_ProbeOnState, "Probe state that means the probe is on the spindle: 0 = clear, 1 = triggered." },
    { RC_TsDistance, "tc.macro copy of the toolsetter search distance, $342 is hidden in ATC mode." },
    { RC_TowerZoneTopZ, "Keep-out: the tower zone covers everything below this Z. Travel exactly at this Z stays legal." },
    { RC_DockZoneXMax, "Keep-out: dock zone X max, all Z. tc.macro also routes XY travel below this X via Y dock stage Y." },
    { RC_TowerBodyYMax, "Keep-out, M101 P2 only: tower zone Y max shrunk to the tower bodies. Must be above tower zone Y min." },
    { RC_DockBodyYMax, "Keep-out, M101 P2 only: dock zone Y max shrunk to the dock body. Must be above dock zone Y min." }
};

static void rc_settings_save (void)
{
    hal.nvs.memcpy_to_nvs(nvs_address, (uint8_t *)&rc, sizeof(rc_settings_t), true);
}

static void rc_settings_restore (void)
{
    memcpy(&rc, &rc_defaults, sizeof(rc_settings_t));
    rc_settings_save();
    rc_build_zones();
}

// A version 1 block sits at the same address with its checksum right after the version 1 layout.
// A tool-change box that the old Y min would invert falls back to the job box rather than dropping the user's values.
static bool rc_settings_upgrade_v1 (void)
{
    if(hal.nvs.memcpy_from_nvs((uint8_t *)&rc, nvs_address, RC_SETTINGS_V1_SIZE, true) != NVS_TransferResult_OK || rc.version != 1)
        return false;

    rc.version = RC_SETTINGS_VERSION;
    rc.tower_body_y_max = rc_defaults.tower_body_y_max;
    rc.dock_body_y_max = rc_defaults.dock_body_y_max;
    if(!(rc.tower_body_y_max > rc.tower_zone[2]))
        rc.tower_body_y_max = rc.tower_zone[3];
    if(!(rc.dock_body_y_max > rc.dock_zone[2]))
        rc.dock_body_y_max = rc.dock_zone[3];

    if(!rc_zones_from(&rc))
        return false;

    rc_settings_save();

    return true;
}

static void rc_settings_load (void)
{
    if(hal.nvs.memcpy_from_nvs((uint8_t *)&rc, nvs_address, sizeof(rc_settings_t), true) == NVS_TransferResult_OK &&
        rc.version == RC_SETTINGS_VERSION && rc_zones_from(&rc))
        return;

    if(!rc_settings_upgrade_v1())
        rc_settings_restore();
}

static void rc_settings_init (void)
{
    static setting_details_t setting_details = {
        .groups = rc_groups,
        .n_groups = sizeof(rc_groups) / sizeof(setting_group_detail_t),
        .settings = rc_settings,
        .n_settings = sizeof(rc_settings) / sizeof(setting_detail_t),
        .descriptions = rc_settings_descr,
        .n_descriptions = sizeof(rc_settings_descr) / sizeof(setting_descr_t),
        .load = rc_settings_load,
        .restore = rc_settings_restore,
        .save = rc_settings_save
    };

    memcpy(&rc, &rc_defaults, sizeof(rc_settings_t));
    rc_build_zones();

    if((nvs_address = nvs_alloc(sizeof(rc_settings_t))))
        settings_register(&setting_details);
    else
        task_run_on_startup(report_warning, "Keepout: no NVS space, RapidChange settings unavailable, default zones active");
}

#ifndef KINEMATICS_API

static bool home_y_pressed (void)
{
    home_signals_t signals = hal.homing.get_state();

    return signals.a.y || signals.b.y;
}

// As limits_pull_off() in the core, but ends early on the switch condition.
static bool home_y_move (float distance, ko_home_stop_t stop, float *moved)
{
    bool ok = true;
    int32_t start = sys.position[Y_AXIS];
    rt_exec_t rt_exec;
    coord_data_t target;
    plan_line_data_t plan_data;

    *moved = 0.0f;

    plan_data_init(&plan_data);
    plan_data.condition.system_motion = On;
    plan_data.condition.no_feed_override = On;
    plan_data.condition.coolant = gc_state.modal.coolant;
    plan_data.line_number = DEFAULT_HOMING_CYCLE_LINE_NUMBER;
    plan_data.feed_rate = hal.homing.get_feedrate((axes_signals_t){Y_AXIS_BIT}, HomingMode_Seek);

    system_convert_array_steps_to_mpos(target.values, sys.position);
    target.values[Y_AXIS] += distance;

    if(!plan_buffer_line(target.values, &plan_data))
        return true; // shorter than a step

    sys.step_control.flags = 0;
    sys.step_control.execute_sys_motion = On;
    sys.homing_axis_lock.mask = Y_AXIS_BIT;

    st_prep_buffer();
    st_wake_up();

    while(true) {

        if(stop != KO_StopNever && home_y_pressed() == (stop == KO_StopPressed)) {
            sys.homing_axis_lock.mask = 0;
            break;
        }

        st_prep_buffer();

        rt_exec = sys.rt_exec_state;

        if(rt_exec & (EXEC_SAFETY_DOOR|EXEC_RESET)) {
            system_set_exec_alarm(rt_exec & EXEC_RESET ? Alarm_HomingFailReset : Alarm_HomingFailDoor);
            mc_reset();
            protocol_execute_realtime();
            ok = false;
            break;
        }

        if(rt_exec & EXEC_CYCLE_COMPLETE)
            break;

        if((rt_exec & EXEC_STATUS_REPORT) && settings.status_report.when_homing) {
            system_clear_exec_state_flag(EXEC_STATUS_REPORT);
            report_realtime_status(hal.stream.write_all, &hal.stream.report);
        }

        task_execute(false);
    }

    if(ok) {
        st_reset();
        system_clear_exec_state_flag(EXEC_CYCLE_COMPLETE);
        sys.step_control.flags = 0;
        hal.delay_ms(settings.homing.debounce_delay, NULL);
        *moved = fabsf((float)(sys.position[Y_AXIS] - start) / settings.axis[Y_AXIS].steps_per_mm);
    }

    return ok;
}

// X sweeps across the towers and the probe dock on its way home, so get Y behind them first.
static bool ko_home_machine (axes_signals_t cycle, axes_signals_t auto_square)
{
    static const ko_home_io_t io = { .pressed = home_y_pressed, .move = home_y_move };

    // Zone positions only make sense with Y homing to machine Y0, positive space.
    if(!cycle.x || !settings.homing.dir_mask.y || !settings.homing.flags.force_set_origin)
        return prev_home_machine(cycle, auto_square);

    ko_home_result_t result;
    axes_signals_t first = cycle, last = {0}, square = auto_square, moving = cycle;
    ko_home_y_t y = {
        .known = y_known,
        .y = (float)sys.position[Y_AXIS] / settings.axis[Y_AXIS].steps_per_mm,
        .travel = fabsf(settings.axis[Y_AXIS].max_travel),
        .pulloff = limits_homing_pulloff(NULL)->values[Y_AXIS]
    };

    // An unknown start can be as far below Y0 as the front switch is.
    y.clear = max(job_zones[0].max[Y_AXIS], job_zones[1].max[Y_AXIS]) + KO_HOME_MARGIN + y.pulloff;

    moving.y = On;
    hal.limits.enable(settings.limits.flags.hard_enabled, moving);  // a Y switch hit is not a hard limit here
    result = ko_home_clear_y(&io, &y);

    if(result != KO_HomeOk) {
        if(result != KO_HomeAborted) {
            report_message(result == KO_HomeAmbiguous
                            ? "Homing: Y switch is pressed, front or back unknown - move Y off it first"
                            : (result == KO_HomeStuck ? "Homing: Y switch does not release" : "Homing: false Y switch signal"), Message_Warning);
            system_set_exec_alarm(result == KO_HomeAmbiguous ? Alarm_LimitsEngaged : (result == KO_HomeStuck ? Alarm_FailPulloff : Alarm_HomingFail));
            mc_reset();
            protocol_execute_realtime();
        }
        return false;
    }

    hal.limits.enable(settings.limits.flags.hard_enabled, cycle);

    // Homed together, Y would come back into the zones while X is still crossing them.
    if(cycle.y) {
        first.y = Off;
        last.y = On;
        square.mask &= first.mask;
        auto_square.mask &= last.mask;
    }

    return prev_home_machine(first, square) && (!last.mask || prev_home_machine(last, auto_square));
}

#endif // KINEMATICS_API

void keepout_init (void)
{
    rc_settings_init();

#ifndef KINEMATICS_API
    prev_home_machine = grbl.home_machine;
    grbl.home_machine = ko_home_machine;
#endif

    prev_check_travel_limits = grbl.check_travel_limits;
    grbl.check_travel_limits = ko_check_travel_limits;

    prev_check_arc_travel_limits = grbl.check_arc_travel_limits;
    grbl.check_arc_travel_limits = ko_check_arc_travel_limits;

    prev_apply_travel_limits = grbl.apply_travel_limits;
    grbl.apply_travel_limits = ko_apply_travel_limits;

    memcpy(&user_mcode, &grbl.user_mcode, sizeof(user_mcode_ptrs_t));
    grbl.user_mcode.check = ko_mcode_check;
    grbl.user_mcode.validate = ko_mcode_validate;
    grbl.user_mcode.execute = ko_mcode_execute;

    prev_on_reset = grbl.on_reset;
    grbl.on_reset = ko_on_reset;

    prev_on_state_change = grbl.on_state_change;
    grbl.on_state_change = ko_on_state_change;

    prev_on_execute_realtime = grbl.on_execute_realtime;
    grbl.on_execute_realtime = ko_on_execute_realtime;

    prev_on_program_completed = grbl.on_program_completed;
    grbl.on_program_completed = ko_on_program_completed;

    prev_on_file_end = grbl.on_file_end;
    grbl.on_file_end = ko_on_file_end;

    prev_on_report_options = grbl.on_report_options;
    grbl.on_report_options = ko_on_report_options;

    prev_on_unknown_sys_command = grbl.on_unknown_sys_command;
    grbl.on_unknown_sys_command = ko_on_unknown_sys_command;
}

#endif // KEEPOUT_ENABLE
