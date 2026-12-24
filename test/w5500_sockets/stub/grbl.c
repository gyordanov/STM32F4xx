// What the networking code and the WebUI refer to of the grblHAL core and do not need here.
#include "driver.h"

#include "grbl/settings.h"
#include "grbl/state_machine.h"
#include "sdcard/fs_stream.h"
#include "sdcard/sdcard.h"
#include "grbl/motion_control.h"

system_t sys;
settings_t settings;
parser_state_t gc_state;
const settings_restore_t settings_all = {0};

sys_state_t machine_state = STATE_IDLE;
sys_state_t state_get (void) { return machine_state; }
uint8_t system_n_axis (void) { return 4; }
status_code_t system_execute_line (char *line, stream_write_ptr write) { return Status_OK; }
void mc_reset (void) {}
void gc_filestream_changed (vfs_file_t *file) {}
stream_job_t *stream_get_job_info (void) { return NULL; }
status_code_t stream_file (sys_state_t state, char *fname) { return Status_OK; }

void report_plugin (const char *name, const char *version) {}
void report_add_realtime (report_tracking_t report) {}
report_tracking_flags_t report_get_rt_flags_all (void) { return (report_tracking_flags_t){0}; }
void report_realtime_status (stream_write_ptr stream_write, status_report_tracking_t *report) {}
void report_gcode_modes (stream_write_ptr stream_write) {}

void settings_restore (settings_restore_t restore_flags) {}
setting_details_t *settings_get_details (void) { return NULL; }
bool settings_iterator (const setting_detail_t *setting, setting_output_ptr callback, void *data) { return false; }
status_code_t settings_store_setting (setting_id_t setting, char *svalue) { return Status_OK; }
const setting_detail_t *setting_get_details (setting_id_t id, setting_details_t **set) { return NULL; }
const setting_group_detail_t *setting_get_group_details (setting_group_t id) { return NULL; }
char *setting_get_value (const setting_detail_t *setting, uint_fast16_t offset) { return ""; }
uint32_t setting_get_int_value (const setting_detail_t *setting, uint_fast16_t offset) { return 0; }
bool setting_is_list (const setting_detail_t *setting) { return false; }
bool setting_is_integer (const setting_detail_t *setting) { return false; }

bool protocol_execute_realtime (void) { return true; }
bool protocol_exec_rt_system (void) { return true; }
bool state_door_reopened (void) { return false; }
struct fatfs *sdcard_getfs (void) { return NULL; }
