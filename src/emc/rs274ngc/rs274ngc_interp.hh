//    Copyright 2009-2011, various authors
//
//    This program is free software; you can redistribute it and/or modify
//    it under the terms of the GNU General Public License as published by
//    the Free Software Foundation; either version 2 of the License, or
//    (at your option) any later version.
//
//    This program is distributed in the hope that it will be useful,
//    but WITHOUT ANY WARRANTY; without even the implied warranty of
//    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//    GNU General Public License for more details.
//
//    You should have received a copy of the GNU General Public License
//    along with this program; if not, write to the Free Software
//    Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#ifndef RS274NGC_INTERP_H
#define RS274NGC_INTERP_H
#include <stdio.h>		// FILE
#include <rs274ngc/rs274ngc.hh>
#include "interp_internal.hh"
#include "nml_intf/interp_return.hh"

class Interp : public InterpBase {

public:
 Interp();
 ~Interp() override;

/* Interface functions to call to tell the interpreter what to do.
   Return values indicate status of execution.
   These functions may change the state of the interpreter. */

// close the currently open NC code file
 int close() override;

// execute a line of NC code
 int execute(const char *command) override;
 int execute() override;

 int execute(const char *command, int line_no) override; //used for MDI calls to specify the pseudo MDI line number

// stop running
 int exit() override;

// get ready to run
 int init() override;
 void set_loop_on_main_m99(bool state) override;
 void set_in_startup_code(bool state) override;

// the tool in the spindle and #5400-#5413, from the canon
 int load_tool_state();

// open a file of NC code
 int open(const char *filename) override;

// read the mdi or the next line of the open NC code file
 int read(const char *mdi) override;
 int read() override;

// reset yourself
 int reset() override;

// restore interpreter variables from a file
 int restore_parameters(const std::string &filename);

// save interpreter variables to file
 int save_parameters(const std::string &filename,
                     const double parameters[]);

// synchronize your internal model with the external world
 int synch() override;

/* Interface functions to call to get information from the interpreter.
   If a function has a return value, the return value contains the information.
   If a function returns nothing, information is copied into one of the
   arguments to the function. These functions do not change the state of
   the interpreter. */

// copy active G-codes into array [0]..[15]
 void active_g_codes(int *codes) override;

// copy active M-codes into array [0]..[9]
 void active_m_codes(int *codes) override;

// copy active F, S settings into array [0]..[2]
 void active_settings(double *settings) override;

    // Update the state vectors from a state tag
    int active_modes(int *g_codes,
		     int *mcodes,
		     double *settings,
		     StateTag const &tag) override;

    // Print contents of state tag for debugging
    void print_state_tag(StateTag const &tag) override;

// the text of the error message whose number is error_code
 std::string error_text(int error_code) override;

 void setError(const char *fmt, ...) __attribute__((format(printf,2,3)));

// the name of the currently open file
 std::string file_name() override;

// return the length of the most recently read line
 size_t line_length() override;

// the text of the most recently read line
 std::string line_text() override;

// return the current sequence number (how many lines read)
 int sequence_number() override;

// the function name at the stack_index'th position of the function
// call stack at the time of the most recent error, empty past the end
 std::string stack_name(int stack_index) override;

// Get the parameter file name from the INI file.
 int ini_load(const char *filename) override;

 int line() override { return sequence_number(); }
 int call_level() override;
 int resolve_call_stack_depth(int node_id) override;
 int resolve_call_stack_frame(int node_id, int level, const char **filename,
                              const char **subname, int *line) override;

 std::string command() override { return line_text(); }

 std::string file() override { return file_name(); }

 int init_tool_parameters();
 int default_tool_parameters();
 int set_tool_parameters();
 void write_tool_parameters(const CANON_TOOL_TABLE &tool);

 int on_abort(int reason, const char *message) override;

    void set_loglevel(int level) override;

    // for now, public - for boost.python access
 int find_named_param(const char *nameBuf, int *status, double *value);
 int store_named_param(setup_pointer settings,const char *nameBuf, double value, int override_readonly = 0);
 int add_named_param(const char *nameBuf, int attr = 0);
 int fetch_ini_param( const char *nameBuf, int *status, double *value);
 int fetch_hal_param( const char *nameBuf, int *status, double *value);
 double inicheck();

    // common combination of add_named_param and store_named_param
    // int assign_named_param(const char *nameBuf, int attr = 0, double value = 0.0);
    remap_pointer remapping(const char *code);
    remap_pointer remapping(const char letter, int number = -1);
 // Tools are looked up by number through the canon; the interpreter keeps
 // no copy of the tool table.
 int find_tool_pocket(setup_pointer settings, int toolno, int *pocket);
 CANON_TOOL_TABLE get_tool(int toolno);
 int find_tool(setup_pointer settings, int toolno, CANON_TOOL_TABLE *tool);
 int tool_pocket(int toolno, bool selected);
 bool tool_loaded(int toolno) const;
 CANON_TOOL_TABLE loaded_tool();

/* Function prototypes for all  functions */

 int arc_data_comp_ijk(int move,
         CANON_PLANE plane,
         CUTTER_COMP side,
         double tool_radius,
         double current_x,
         double current_y,
         double end_x,
         double end_y,
         int ij_absolute,
         double i_number,
         double j_number,
         int p_number,
         double *center_x,
         double *center_y,
         int *turn,
         double radius_tolerance,
         double spiral_abs_tolerance,
         double spiral_rel_tolerance);

 int arc_data_comp_r(int move,
         CANON_PLANE plane,
         CUTTER_COMP side,
         double tool_radius,
         double current_x,
         double current_y,
         double end_x,
         double end_y,
         double big_radius,
         int p_number,
         double *center_x,
         double *center_y,
         int *turn,
         double radius_tolerance);

 int arc_data_ijk(int move,
         CANON_PLANE plane,
         double current_x,
         double current_y,
         double end_x,
         double end_y,
         int ij_absolute,
         double i_number,
         double j_number,
         int p_number,
         double *center_x,
         double *center_y,
         int *turn,
         double radius_tolerance,
         double spiral_abs_tolerance,
         double spiral_rel_tolerance);

 int arc_data_r(int move,
         CANON_PLANE plane,
         double current_x,
         double current_y,
         double end_x,
         double end_y,
         double radius,
         int p_number,
         double *center_x,
         double *center_y,
         int *turn,
         double radius_tolerance);
 int check_g_codes(block_pointer block, setup_pointer settings);
 int check_items(block_pointer block, setup_pointer settings);
 int check_m_codes(block_pointer block);
 int check_other_codes(block_pointer block);
 int check_spindle_sync_feed(setup_pointer settings, double pitch,
                             const char *code, const double delta[9],
                             double min_radius);
 int close_and_downcase(char *line);
 void nurbs_reset_global_variables(void);
 int convert_nurbs(int move, block_pointer block, setup_pointer settings);
 int convert_spline(int move, block_pointer block, setup_pointer settings);
 int convert_g7x(int move, block_pointer block, setup_pointer settings);
 int comp_get_current(setup_pointer settings, double *x, double *y, double *z);
 int comp_set_current(setup_pointer settings, double x, double y, double z);
 int comp_get_programmed(setup_pointer settings, double *x, double *y, double *z);
 int comp_set_programmed(setup_pointer settings, double x, double y, double z);
 int convert_arc(int move, block_pointer block, setup_pointer settings);
 int convert_arc2(int move, block_pointer block,
                  setup_pointer settings,
                  double *current1, double *current2, double *current3,
                  double end1, double end2, double end3,
                  double AA_end, double BB_end, double CC_end,
                  double u_end, double v_end, double w_end,
                  double offset1, double offset2);

 int convert_arc_comp1(int move, block_pointer block,
                       setup_pointer settings,
                       double end_x, double end_y, double end_z,
                       double offset_x, double offset_y,
                       double AA_end, double BB_end, double CC_end,
                       double u_end, double v_end, double w_end);

 int convert_arc_comp2(int move, block_pointer block,
                       setup_pointer settings,
                       double end_x, double end_y, double end_z,
                       double offset_x, double offset_y,
                       double AA_end, double BB_end, double CC_end,
                       double u_end, double v_end, double w_end);
 char arc_axis1(CANON_PLANE plane);
 char arc_axis2(CANON_PLANE plane);
 int convert_axis_offsets(int g_code, block_pointer block,
                                setup_pointer settings);
 int convert_param_comment(const char *comment, std::string &expanded);
    int convert_comment(char *comment, bool enqueue = true);
 int convert_control_mode(int g_code, double tolerance, double naivecam_tolerance,
                          double r_word, bool r_present, /* G64_R_PLANNER */
                          setup_pointer settings);
 int convert_adaptive_mode(int g_code, setup_pointer settings);

 int convert_coordinate_system(int g_code, setup_pointer settings);
 int convert_cutter_compensation(int g_code, block_pointer block,
                                       setup_pointer settings);
 int convert_cutter_compensation_off(setup_pointer settings);
 int convert_cutter_compensation_on(CUTTER_COMP side, block_pointer block,
                                          setup_pointer settings);
 int convert_cycle(int motion, block_pointer block,
                         setup_pointer settings);
 int convert_cycle_g81(block_pointer block, CANON_PLANE plane, double x, double y,
                             double clear_z, double bottom_z);
 int convert_cycle_g82(block_pointer block, CANON_PLANE plane, double x, double y,
                             double clear_z, double bottom_z, double dwell);
 int convert_cycle_g73(block_pointer block, CANON_PLANE plane, double x, double y,
                             double r, double clear_z, double bottom_z,
                             double delta);
 int convert_cycle_g83(block_pointer block, CANON_PLANE plane, double x, double y,
                             double r, double clear_z, double bottom_z,
                             double delta);
 int convert_cycle_g74_g84(block_pointer block, CANON_PLANE plane, double x, double y,
                             double clear_z, double bottom_z,
                             CANON_DIRECTION direction, CANON_SPEED_FEED_MODE mode,
                             int motion, double dwell, int spindle);
 int convert_cycle_g85(block_pointer block, CANON_PLANE plane, double x, double y,
                             double r, double clear_z, double bottom_z);
 int convert_cycle_g86(block_pointer block, CANON_PLANE plane, double x, double y,
                             double clear_z, double bottom_z, double dwell,
                             CANON_DIRECTION direction, int spindle);
 int convert_cycle_g87(block_pointer block, CANON_PLANE plane, double x, double offset_x,
                             double y, double offset_y, double r,
                             double clear_z, double middle_z, double bottom_z,
                             CANON_DIRECTION direction, int spindle);
 int convert_cycle_g88(block_pointer block, CANON_PLANE plane, double x, double y,
                             double bottom_z, double dwell,
                             CANON_DIRECTION direction, int spindle);
 int convert_cycle_g89(block_pointer block, CANON_PLANE plane, double x, double y,
                             double clear_z, double bottom_z, double dwell);
 int convert_cycle_xy(int motion, block_pointer block,
                            setup_pointer settings);
 int convert_cycle_yz(int motion, block_pointer block,
                            setup_pointer settings);
 int convert_cycle_zx(int motion, block_pointer block,
                            setup_pointer settings);
 int convert_cycle_uv(int motion, block_pointer block,
                            setup_pointer settings);
 int convert_cycle_vw(int motion, block_pointer block,
                            setup_pointer settings);
 int convert_cycle_wu(int motion, block_pointer block,
                            setup_pointer settings);
 int convert_distance_mode(int g_code, setup_pointer settings);
 int convert_ijk_distance_mode(int g_code, setup_pointer settings);
 int convert_lathe_diameter_mode(int g_code, block_pointer block, setup_pointer settings);
 int convert_dwell(setup_pointer settings, double time);
 int convert_feed_mode(int g_code, setup_pointer settings);
 int convert_feed_rate(block_pointer block, setup_pointer settings);
    int convert_g(block_pointer block, setup_pointer settings);
 int convert_home(int move, block_pointer block,
                        setup_pointer settings);
 int convert_savehome(int move, block_pointer block,
                        setup_pointer settings);
 int convert_home_cycle(block_pointer block,              // G28.2
                        setup_pointer settings);
 int convert_length_units(int g_code, setup_pointer settings);
    int convert_m(block_pointer block, setup_pointer settings);
 int convert_modal_0(int code, block_pointer block,
                           setup_pointer settings);
 int convert_g92_is_applied(int code, block_pointer block, setup_pointer settings);
 int convert_motion(int motion, block_pointer block,
                          setup_pointer settings);
 int convert_probe(block_pointer block, int g_code, setup_pointer settings);
 int convert_retract_mode(int g_code, setup_pointer settings);
 int convert_setup(block_pointer block, setup_pointer settings);
 int convert_setup_tool(block_pointer block, setup_pointer settings);
 int convert_set_plane(int g_code, setup_pointer settings);
 int convert_speed(int spindle, block_pointer block, setup_pointer settings);
 int convert_spindle_mode(int spindle, block_pointer block, setup_pointer settings);
 int convert_stop(block_pointer block, setup_pointer settings);
 int convert_straight(int move, block_pointer block,
                            setup_pointer settings);
 int convert_straight_comp1(int move, block_pointer block,
                            setup_pointer settings,
                            double px, double py, double end_z,
                            double AA_end, double BB_end, double CC_end,
                            double u_end, double v_end, double w_end);
 int convert_straight_comp2(int move, block_pointer block,
                            setup_pointer settings,
                            double px, double py, double end_z,
                            double AA_end, double BB_end, double CC_end,
                            double u_end, double v_end, double w_end);
 int convert_threading_cycle(block_pointer block, setup_pointer settings,
                             double end_x, double end_y, double end_z);
 int convert_tool_change(setup_pointer settings);
 int convert_tool_length_offset(int g_code, block_pointer block,
                                      setup_pointer settings);
 int convert_tool_select(block_pointer block, setup_pointer settings);
 int convert_kins_switch(int code, block_pointer block, setup_pointer settings);
 int convert_work_plane(int g_code, block_pointer block, setup_pointer settings);
 int work_plane_build(block_pointer block, setup_pointer settings,
                      double origin[3], double rotation[3][3], int *complete);
 int work_plane_set(setup_pointer settings, int code,
                    const double origin[3], const double rotation[3][3]);
 int work_plane_cancel(setup_pointer settings, bool tell_canon_anyway = false);
 int work_plane_check_sequence(block_pointer block, setup_pointer settings);
 int work_plane_local(block_pointer block, setup_pointer settings);
 int work_plane_restore(setup_pointer settings);
 int convert_work_plane_from_tool(block_pointer block, setup_pointer settings);
 int convert_orient_tool(int code, block_pointer block, setup_pointer settings);
 int orient_solve(setup_pointer settings, void *ctx, const PmCartesian *axis, const PmCartesian *xdir,
                  int p, int q, const double *now, double *joints, const char *name);
 int tool_vector_ends(block_pointer block, setup_pointer settings, double *rotary_end[6]);
 int kins_check_orient(setup_pointer s);
 void kins_orient(setup_pointer s, int axes[3], int head[3]);
 int convert_ptp_joints(int code, int move, block_pointer block, setup_pointer settings);
 int convert_home_slides(int code, block_pointer block, setup_pointer settings);
 int convert_savehome_slides(int code, setup_pointer settings);
 void machine_frame_codes(block_pointer block, setup_pointer settings);
 int letters_name_joints(const char *name, setup_pointer settings, const struct kins_params *params,
                         int njoints);
 int slide_joints(const char *name, setup_pointer settings, void *ctx, const struct kins_params *params,
                  int njoints, const int flags[9], const double words[9], double *joints);
 int slide_words(const char *name, setup_pointer settings, void *ctx, const struct kins_params *params,
                 int njoints, int undeclared, const int flags[9], const double words[9], double *joints);
 int machine_frame_joints(const char *name, setup_pointer settings, void *ctx,
                          const int flags[9], const double words[9], double *joints);
 int ptp_joint_move(const char *name, int move, block_pointer block, setup_pointer settings,
                    void *ctx, const double *joints);
 int ptp_seconds(block_pointer block, setup_pointer settings,
                 double x, double y, double z, double a, double b, double c,
                 double u, double v, double w, double *seconds);
 int kins_load(setup_pointer settings);
 int kins_context(setup_pointer settings, void **ctx);
 int kins_here(setup_pointer settings, void **ctx);
 int part_kins_type(setup_pointer settings);
 void *kins_preview(setup_pointer settings);
 bool kins_part_ready(setup_pointer settings);
 bool kins_carry(setup_pointer settings, int from, int to, const double world[9], double out[9]);
 bool kins_on_part(setup_pointer settings, const double world[9], double part[9]);
 void switch_joints(setup_pointer settings, double *joints, bool *have);
 void switch_point(setup_pointer settings, const double *joints);
 bool kins_machine_frame(setup_pointer settings);
 int tool_offset_point(setup_pointer settings, const EmcPose *offset, const double *standing,
                       EmcPose *point, bool *known);
 void kins_set_tool(void *ctx, const EmcPose *offset);
 void kins_release(setup_pointer settings);
 void current_machine_pose(setup_pointer settings, EmcPose *pose);
 void machine_pose_to_program(setup_pointer settings, const EmcPose *pose, double prog[9]);
 int current_joints(setup_pointer settings, void *ctx, double *joints);
 int snap_primary_type(setup_pointer settings);
 int snap_standing(setup_pointer settings, double *joints, bool *have, bool from_machine);
 int snap_from_machine(setup_pointer settings, const double *joints);
 int snap_take(setup_pointer settings, const double *joints);
 int snap_before_switch(setup_pointer settings, double *joints, bool *have);
 int snap_after_switch(setup_pointer settings, const double *joints, bool have);
 void work_plane_defined(setup_pointer settings, double origin[3], double rotation[9]);
 void work_plane_sent(setup_pointer settings, double origin[3], double rotation[9]);
 void work_plane_send(setup_pointer settings);
 void g68_apply(setup_pointer settings, double *x, double *y, double *z);
 void g68_remove(setup_pointer settings, double *x, double *y, double *z);
 void g68_unrotate(setup_pointer settings, double *x, double *y, double *z);
 static void g5x_rotate(setup_pointer settings, int system, double *x, double *y, double *z);
 static void g5x_unrotate(setup_pointer settings, int system, double *x, double *y, double *z);
 static bool g5x_tilted(setup_pointer settings, int system);
 void g5x_rotation_load(setup_pointer settings);
 void g5x_rotation_send(setup_pointer settings);
 void program_to_world_xyz(setup_pointer settings, double px, double py, double pz,
                           double *wx, double *wy, double *wz);
 void world_to_program_xyz(setup_pointer settings, double wx, double wy, double wz,
                           double *px, double *py, double *pz);
 int update_tag(StateTag &tag);
 int cycle_feed(block_pointer block, CANON_PLANE plane, double end1,
                double end2, double end3);
 int cycle_traverse(block_pointer block, CANON_PLANE plane, double end1, double end2,
                          double end3);
 int enhance_block(block_pointer block, setup_pointer settings);
 int _execute(const char *command = NULL);
 int execute_binary(double *left, int operation, double *right);
 int execute_binary1(double *left, int operation, double *right);
 int execute_binary2(double *left, int operation, double *right);
    int execute_block(block_pointer block, setup_pointer settings);
 int execute_unary(double *double_ptr, int operation);
 double find_arc_length(double x1, double y1, double z1,
                              double center_x, double center_y, int turn,
                              double x2, double y2, double z2);
 int find_current_in_system(setup_pointer s, int system, double *x, double *y, double *z,
                            double *a, double *b, double *c,
                            double *u, double *v, double *w);
 int find_current_in_system_without_tlo(setup_pointer s, int system, double *x, double *y, double *z,
                            double *a, double *b, double *c,
                            double *u, double *v, double *w);
 int find_ends(block_pointer block, setup_pointer settings,
               double *px, double *py, double *pz,
               double *AA_p, double *BB_p, double *CC_p,
               double *u_p, double *v_p, double *w_p);
 int find_relative(double x1, double y1, double z1,
                   double AA_1, double BB_1, double CC_1,
                   double u_1, double v_1, double w_1,
                   double *x2, double *y2, double *z2,
                   double *AA_2, double *BB_2, double *CC_2,
                   double *u_2, double *v_2, double *w_2,
                   setup_pointer settings);
 double find_straight_length(double x2, double y2, double z2,
                             double AA_2, double BB_2, double CC_2,
                             double u_w, double v_2, double w_2,
                             double x1, double y1, double z1,
                             double AA_1, double BB_1, double CC_1,
                             double u_1, double v_1, double w_1);
 double find_turn(double x1, double y1, double center_x,
                        double center_y, int turn, double x2, double y2);
 int init_block(block_pointer block);
 int inverse_time_rate_arc(double x1, double y1, double z1,
                                 double cx, double cy, int turn, double x2,
                                 double y2, double z2, block_pointer block,
                                 setup_pointer settings);
 int inverse_time_rate_straight(double end_x, double end_y, double end_z,
                                double AA_end, double BB_end, double CC_end,
                                double u_end, double v_end, double w_end,
                                block_pointer block,
                                setup_pointer settings);
 int move_endpoint_and_flush(setup_pointer, double, double);
 int parse_line(char *line, block_pointer block,
                      setup_pointer settings);
 int precedence(int an_operator);
 int _read(const char *command);
 int read_a(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_atan(char *line, int *counter, double *double_ptr,
                     double *parameters);
 int read_atsign(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_b(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_c(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_carat(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_comment(char *line, int *counter, block_pointer block,
                        double *parameters);
 int read_semicolon(char *line, int *counter, block_pointer block,
                        double *parameters);
 int read_d(char *line, int *counter, block_pointer block,
                  double *parameters);
int read_dollar(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_e(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_f(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_g(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_h(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_i(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_integer_unsigned(char *line, int *counter, int *integer_ptr);
 int read_integer_value(char *line, int *counter, int *integer_ptr,
                              double *parameters);
 int read_items(block_pointer block, char *line, double *parameters);
 int read_j(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_k(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_l(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_n_number(char *line, int *counter, block_pointer block);
 int read_m(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_o(char *line, int *counter, block_pointer block,
                  double *parameters);


 int read_one_item(char *line, int *counter, block_pointer block,
                   double *parameters);
 int read_operation(char *line, int *counter, int *operation);
 int read_operation_unary(char *line, int *counter, int *operation);
 int read_p(char *line, int *counter, block_pointer block,
                  double *parameters);



 int lookup_named_param(const char *nameBuf, double index, double *value);
    int init_readonly_param(const char *nameBuf, double value, int attr);
    int free_named_parameters(context_pointer frame);
 int save_settings(setup_pointer settings);
 int restore_settings(setup_pointer settings, int from_level);
 int restore_from_tag(StateTag const &tag) override;
 int gen_settings(
     int *int_current, int *int_saved,
     double *float_current, double *float_saved,
     std::string &cmd,
     bool include_spindle_speed);
 int gen_m_codes(int *current, int *saved, std::string &cmd);
    int gen_restore_cmd(int *current_g,
			int *current_m,
			double *current_settings,
			StateTag const &saved,
			std::string &cmd);
 int read_name(char *line, int *counter, char *nameBuf);
 int read_named_parameter(char *line, int *counter, double *double_ptr,
                          double *parameters, bool check_exists);
 int read_parameter(char *line, int *counter, double *double_ptr,
                          double *parameters, bool check_exists);
 int read_parameter_setting(char *line, int *counter,
                                  block_pointer block, double *parameters);
 int read_bracketed_parameter(char *line, int *counter, double *double_ptr,
                          double *parameters, bool check_exists);
 int read_named_parameter_setting(char *line, int *counter,
                                  char **param, double *parameters);
 int read_q(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_r(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_real_expression(char *line, int *counter,
                                double *hold2, double *parameters);
 int read_real_number(char *line, int *counter, double *double_ptr);
 int read_real_value(char *line, int *counter, double *double_ptr,
                           double *parameters);
 int read_s(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_t(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_text(const char *command, FILE * inport, char *raw_line,
                     char *line, int *length);
 int read_unary(char *line, int *counter, double *double_ptr,
                      double *parameters);
 int read_u(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_v(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_w(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_x(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_y(char *line, int *counter, block_pointer block,
                  double *parameters);
 int read_z(char *line, int *counter, block_pointer block,
                  double *parameters);
 int refresh_actual_position(setup_pointer settings);
 void get_abs_position(setup_pointer settings, double abs_pos[9]);
 static void rotate(double *x, double *y, double t);
 int set_probe_data(setup_pointer settings);
 int write_g_codes(block_pointer block, setup_pointer settings);
 int write_m_codes(block_pointer block, setup_pointer settings);
 int write_settings(setup_pointer settings);
 int write_state_tag(block_pointer block, setup_pointer settings,
		     StateTag &state);
 int write_canon_state_tag(block_pointer block, setup_pointer settings);
 int unwrap_rotary(double *, double, double, double, char);

  // O_word stuff

 int findFile( // ARGUMENTS
		     const std::string &direct,  // the directory to start looking in
		     std::string_view target,    // the name of the file to find
		     std::string &foundFileDirect); // the directory it was found in

 int control_save_offset(    /* ARGUMENTS                   */
			 // int line,                  /* (o-word) line number        */
  block_pointer block,       /* pointer to a block of RS274/NGC instructions */
  setup_pointer settings);   /* pointer to machine settings */

 int control_save_offset(
  block_pointer block,
  const char *o_name,        /* o_name key */
  setup_pointer settings);

 int control_find_oword(     /* ARGUMENTS                   */
  const char *o_name,        /* o-word name                 */
  setup_pointer settings,    /* pointer to machine settings */
  offset_pointer *ppo);

 int control_find_oword(     /* ARGUMENTS                   */
  block_pointer block,       /* block pointer to get (o-word) name        */
  setup_pointer settings,    /* pointer to machine settings */
  offset_pointer *ppo);
//  int *o_index);             /* the index of o-word (returned) */

 int control_back_to(        /* ARGUMENTS                   */
  block_pointer block, // pointer to block
  setup_pointer settings);   /* pointer to machine settings */

 // establish a new subroutine context
 int enter_context(setup_pointer settings, block_pointer block);
 // leave current subroutine context
 int leave_context(setup_pointer settings, bool restore = true);

 // call-stack node bookkeeping, backing resolve_call_stack_*()
 int push_call_stack_node(setup_pointer settings, const char *filename,
                          const char *subName, int sequence_number);
 call_stack_node *find_call_stack_node(int node_id);
 int walk_call_stack(int node_id, call_stack_node **frames, int max_frames);

    //int call_fsm(setup_pointer settings, int event);
    //int execute_pycall(setup_pointer settings, const char *name, int call_phase);
 int execute_call(setup_pointer settings, context_pointer current_frame, int call_type);
 int execute_return(setup_pointer settings,  context_pointer current_frame, int call_type);
 void loop_to_beginning(setup_pointer settings);
    //int execute_remap(setup_pointer settings, int call_phase);   // remap call state machine
    int handler_returned( setup_pointer settings,
			  context_pointer active_frame, const char *name, bool osub);
int read_inputs(setup_pointer settings);

 int convert_control_functions( /* ARGUMENTS           */
  block_pointer block,       /* pointer to a block of RS274/NGC instructions */
  setup_pointer settings);   /* pointer to machine settings */


 // parse a REMAP= descriptor from the INI file
 int parse_remap(const char *inistring, int lineno);

 // step through parsed block and collect remapped items in
 // block.remappings set
    int find_remappings(block_pointer block, setup_pointer settings);

 // establish a new remapping context
 int enter_remap(void);
 // leave current remapping context
 int leave_remap(void);

 // callback when remapping handler done
 int remap_finished( int status);

 int report_error(setup_pointer settings,int status,const char *text);

 //  add named params/param dict if argspec given
 // present optional words to the subroutine's local variables and Py dict
    int add_parameters(setup_pointer settings, block_pointer cblock,
		       std::string *posarglist);

 int init_named_parameters();
    int init_python_predef_parameter(const char *name);

    bool remap_in_progress(const char *code);
    int convert_remapped_code(block_pointer block,
			       setup_pointer settings,
			      int phase,
			      char letter,
			      int number = -1);

    bool is_pycallable(setup_pointer settings, const char *module, const char *funcname);

#define OWORD_MODULE "oword"
#define REMAP_MODULE "remap"
#define NAMEDPARAMS_MODULE "namedparams"
    // describes intended use, and hence parameter and return value
    // interpretation
    enum py_calltype { PY_OWORDCALL,
		       PY_FINISH_OWORDCALL,
		       PY_PROLOG,
		       PY_FINISH_PROLOG,
		       PY_BODY,
		       PY_FINISH_BODY,
		       PY_EPILOG,
		       PY_FINISH_EPILOG,
		       PY_INTERNAL,
		       PY_EXECUTE,
		       PY_PLUGIN_CALL
    };
    int pycall(setup_pointer settings,
	       context_pointer frame,
	       const char *module,
	       const char *funcname,
	       int calltype);
    int py_execute(const char *cmd, bool as_file = false); // for (py, ....) comments
    int py_reload();
    FILE *find_ngc_file(setup_pointer settings, std::string_view basename, std::string *foundhere = nullptr);

    const std::string &getSavedError() const { return saved_error_; }
    // set error message text without going through printf format interpretation
    int setSavedError(std::string_view msg);

    int unwind_call(int status, const char *file, int line, const char *function);


 int convert_straight_indexer(int anum, int jnum, block* blk, setup* settings);
 int issue_straight_index(int anum, int jnum, double end, int lineno, setup* settings);

 void doLog(unsigned int flags, const char *file, int line,
	    const char *fmt, ...) __attribute__((format(printf,5,6)));

 /* State Tags Helpers */
 int tag_straight(block_pointer block, double x, double y);
 int tag_arc(block_pointer block, double x, double y, double z, double center_x, double center_y, double center_z, int move, CANON_PLANE plane);
       
 const char *interp_status(int status);

    //technically this violates encapsulation rules but is needed for
    // the Python introspection module

 FILE *log_file;

 read_function_pointer _readers[256];
 static const read_function_pointer default_readers[256];

 setup _setup;

 enum {
     AXIS_MASK_X =   1, AXIS_MASK_Y =   2, AXIS_MASK_Z =   4,
     AXIS_MASK_A =   8, AXIS_MASK_B =  16, AXIS_MASK_C =  32,
     AXIS_MASK_U =  64, AXIS_MASK_V = 128, AXIS_MASK_W = 256,
 };

 InterpReturn check_g74_g84_spindle(GCodes motion, CANON_DIRECTION dir);

private:
    std::string saved_error_;  // text of the last error, set by setError

    [[nodiscard]] static bool is_parameter_readonly(int index);

    [[nodiscard]] static bool is_any_m_code_remapped(block_pointer block, setup_pointer settings);
    [[nodiscard]] static bool is_user_defined_m_code(block_pointer block, setup_pointer settings,
                                                     int m_group);
    [[nodiscard]] static bool is_m_code_remappable(int m_code);
    [[nodiscard]] static bool is_g_code_remappable(int g_code);
    [[nodiscard]] bool is_user_defined_g_code(int g_code);

    static const int gees[];
    static const int ems[];
    static const int required_parameters[];
    static const int readonly_parameters[];
    static const int n_readonly_parameters;
};

#endif
