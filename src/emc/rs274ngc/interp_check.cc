/********************************************************************
* Description: interp_check.cc
*
*   Derived from a work by Thomas Kramer
*
* Author:
* License: GPL Version 2
* System: Linux
*
* Copyright (c) 2004 All rights reserved.
*
* Last change:
********************************************************************/
#include <rs274ngc/rs274ngc.hh>
#include "rs274ngc_return.hh"
#include "interp_internal.hh"
#include "rs274ngc_interp.hh"

/****************************************************************************/

/*! check_g_codes

Returned Value: int
   If any of the following errors occur, this returns the error shown.
   Otherwise, it returns INTERP_OK.
   1. NCE_DWELL_TIME_MISSING_WITH_G4
   2. NCE_MUST_USE_G0_OR_G1_WITH_G53
   3. NCE_CANNOT_USE_G53_INCREMENTAL
   4. NCE_LINE_WITH_G10_DOES_NOT_HAVE_L2
   5. NCE_P_VALUE_NOT_AN_INTEGER_WITH_G10_L2
   6. NCE_P_VALUE_OUT_OF_RANGE_WITH_G10_L2
   7. NCE_BUG_BAD_G_CODE_MODAL_GROUP_0

Side effects: none

Called by: check_items

This runs checks on g_codes from a block of RS274/NGC instructions.
Currently, all checks are on g_codes in modal group 0.

The read_g function checks for errors which would foul up the reading.
The enhance_block function checks for logical errors in the use of
axis values by G-codes in modal groups 0 and 1.
This function checks for additional logical errors in g_codes.

[Fanuc, page 45, note 4] says there is no maximum for how many g_codes
may be put on the same line, [NCMS] says nothing one way or the other,
so the test for that is not used.

We are suspending any implicit motion g_code when a g_code from our
group 0 is used.  The implicit motion g_code takes effect again
automatically after the line on which the group 0 g_code occurs.  It
is not clear what the intent of [Fanuc] is in this regard. The
alternative is to require that any implicit motion be explicitly
cancelled.

Not all checks on g_codes are included here. Those checks that are
sensitive to whether other g_codes on the same line have been executed
yet are made by the functions called by convert_g.

Our reference sources differ regarding what codes may be used for
dwell time.  [Fanuc, page 58] says use "p" or "x". [NCMS, page 23] says
use "p", "x", or "u". We are allowing "p" only, since it is consistent
with both sources and "x" would be confusing. However, "p" is also used
with G10, where it must be an integer, so reading "p" values is a bit
more trouble than would be nice.

*/

int Interp::check_g_codes(block_pointer block,   //!< pointer to a block to be checked
                         setup_pointer settings)        //!< pointer to machine settings
{
  int mode0, mode1;
  int p_int;

  mode0 = block->g_modes[GM_MODAL_0];
  mode1 = block->g_modes[GM_MOTION];
  if (mode0 == -1) {
  } else if (mode0 == G_4) {
    CHKS((!block->p_flag), NCE_DWELL_TIME_MISSING_WITH_G4);
    CHKS((block->p_number < 0.0), NCE_NEGATIVE_P_WORD_USED);
    CHKS((mode1 == G_2 || mode1 == G_3), _("G4 not allowed with G2 or G3 because they both use P"));
  } else if (mode0 == G_10) {
    (block->p_number >= 0) ? p_int = (int) (block->p_number +0.5) :p_int = (int) (block->p_number -0.5);
    CHKS((block->l_number != 0 && block->l_number != 2 && block->l_number != 1 && block->l_number != 20 && block->l_number != 10 && block->l_number != 11), _("Line with G10 does not have L0, L1, L10, L11, L2, or L20"));
    CHKS((((block->p_number + 0.0001) - p_int) > 0.0002),  _("P value not an integer with G10"));
    CHKS((((block->l_number == 2 || block->l_number == 20) && ((p_int < 0) || (p_int > 9)))), _("P value out of range (0-9) with G10 L%d"), block->l_number);
    CHKS((((block->l_number == 1 || block->l_number == 10 || block->l_number == 11) && p_int < 1)), _("P value out of range with G10 L%d"), block->l_number);
  } else if (mode0 == G_28) {
  } else if (mode0 == G_30) {
  } else if (mode0 == G_28_5 || mode0 == G_30_5) {
    CHKS((block->radius_flag || block->theta_flag),
         _("Cannot use polar coordinates with G28.5 or G30.5"));
    CHKS(((block->g_modes[GM_DISTANCE_MODE] == G_91) ||
          ((block->g_modes[GM_DISTANCE_MODE] != G_90) &&
           (settings->distance_mode == DISTANCE_MODE::INCREMENTAL))),
         _("Cannot use G28.5 or G30.5 in incremental distance mode"));
  } else if (mode0 == G_5_3) {
      CHKS(((mode1 != G_5_2) && (mode1 != -1)), _("Between G5.2 and G5.3 codes, only additional G5.2 codes are allowed."));
  } else if (mode1 == G_5_2){
  } else if (mode1 == G_6_2){
  } else if (mode0 == G_28_1 || mode0 == G_30_1) {
  } else if (mode0 == G_28_2) {   // G-code homing
    CHKS((block->x_flag || block->y_flag || block->z_flag || block->a_flag || block->b_flag ||
          block->c_flag || block->u_flag || block->v_flag || block->w_flag ||
          block->radius_flag || block->theta_flag),
         _("Cannot use axis words with G28.2"));
  } else if (mode0 == G_52) {
  } else if (mode0 == G_53) {
    CHKS(((block->motion_to_be != G_0) && (block->motion_to_be != G_1)),
        NCE_MUST_USE_G0_OR_G1_WITH_G53);
    CHKS(((block->g_modes[GM_DISTANCE_MODE] == G_91) ||
         ((block->g_modes[GM_DISTANCE_MODE] != G_90) &&
          (settings->distance_mode == DISTANCE_MODE::INCREMENTAL))),
        NCE_CANNOT_USE_G53_INCREMENTAL);
  } else if (mode0 == G_92) {
  } else if (mode0 == G_53_1 || mode0 == G_53_2 || mode0 == G_53_6) {
    CHKS((block->x_flag || block->y_flag || block->z_flag || block->a_flag || block->b_flag ||
          block->c_flag || block->u_flag || block->v_flag || block->w_flag ||
          block->radius_flag || block->theta_flag),
         _("Cannot use axis words with G53.1, G53.2 or G53.6"));
  } else if (mode0 == G_53_3) {
    CHKS((block->a_flag || block->b_flag || block->c_flag || block->u_flag || block->v_flag || block->w_flag),
         _("Only X, Y and Z words can be used with G53.3"));
  } else if (mode0 == G_53_4 || mode0 == G_53_5 || mode0 == G_53_7) {
    CHKS(((block->motion_to_be != G_0) && (block->motion_to_be != G_1)),
         _("G53.4, G53.5 and G53.7 need G0 or G1"));
    if (mode0 == G_53_5 || mode0 == G_53_7) {
      CHKS((block->radius_flag || block->theta_flag),
           _("Cannot use polar coordinates with G53.5 or G53.7"));
      CHKS(((block->g_modes[GM_DISTANCE_MODE] == G_91) ||
            ((block->g_modes[GM_DISTANCE_MODE] != G_90) &&
             (settings->distance_mode == DISTANCE_MODE::INCREMENTAL))),
           _("Cannot use G53.5 or G53.7 in incremental distance mode"));
    }
    if (mode0 == G_53_7) {
      CHKS((block->x_flag || block->y_flag || block->z_flag || block->a_flag || block->b_flag ||
            block->c_flag || block->u_flag || block->v_flag || block->w_flag),
           _("G53.7 takes joint words, J<n>=<value>, not axis words; G53.5 takes the axis words"));
      CHKS((block->j_flag), _("Cannot use a J word with G53.7; a joint is J<n>=<value>"));
    }
  } else if (mode0 == G_12_1){
    // kins-switch
    CHKS((!block->p_flag), NCE_P_WORD_MISSING_WITH_G121);
  } else if (mode0 == G_13_1){
    // kins-switch cancel: no words, the kinematics goes back to 0
  } else
    ERS(NCE_BUG_BAD_G_CODE_MODAL_GROUP_0);
  return INTERP_OK;
}

/****************************************************************************/

/*! check_items

Returned Value: int
   If any one of check_g_codes, check_m_codes, and check_other_codes
   returns an error code, this returns that code.
   Otherwise, it returns INTERP_OK.

Side effects: none

Called by: parse_line

This runs checks on a block of RS274 code.

The functions named read_XXXX check for errors which would foul up the
reading. This function checks for additional logical errors.

A block has an array of g_codes, which are initialized to -1
(meaning no code). This calls check_g_codes to check the g_codes.

A block has an array of m_codes, which are initialized to -1
(meaning no code). This calls check_m_codes to check the m_codes.

Items in the block which are not m or g codes are checked by
check_other_codes.

*/

int Interp::check_items(block_pointer block,     //!< pointer to a block to be checked
                       setup_pointer settings)  //!< pointer to machine settings
{

  CHP(check_g_codes(block, settings));
  CHP(check_m_codes(block));
  CHP(check_other_codes(block));
  return INTERP_OK;
}

/****************************************************************************/

/*! check_m_codes

Returned Value: int
   If any of the following errors occur, this returns the error code shown.
   Otherwise, it returns INTERP_OK.
   1. There are too many m codes in the block: NCE_TOO_MANY_M_CODES_ON_LINE

Side effects: none

Called by: check_items

This runs checks on m_codes from a block of RS274/NGC instructions.

The read_m function checks for errors which would foul up the
reading. This function checks for additional errors in m_codes.

*/

int Interp::check_m_codes(block_pointer block)   //!< pointer to a block to be checked
{

  CHKS((block->m_count > MAX_EMS), NCE_TOO_MANY_M_CODES_ON_LINE);
  return INTERP_OK;
}

/****************************************************************************/

/*! check_other_codes

Returned Value: int
   If any of the following errors occur, this returns the error code shown.
   Otherwise, it returns INTERP_OK.
   1. An A-axis value is given with a canned cycle (g80 to g89):
      NCE_CANNOT_PUT_AN_A_IN_CANNED_CYCLE
   2. A B-axis value is given with a canned cycle (g80 to g89):
      NCE_CANNOT_PUT_A_B_IN_CANNED_CYCLE
   3. A C-axis value is given with a canned cycle (g80 to g89):
      NCE_CANNOT_PUT_A_C_IN_CANNED_CYCLE
   4. A d word is in a block with no cutter_radius_compensation_on command:
      NCE_D_WORD_WITH_NO_G41_OR_G42
   5. An h_number is in a block with no tool length offset setting:
      NCE_H_WORD_WITH_NO_G43
   6. An i_number is in a block with no G-code that uses it:
      NCE_I_WORD_WITH_NO_G2_OR_G3_OR_G87_TO_USE_IT
   7. A j_number is in a block with no G-code that uses it:
      NCE_J_WORD_WITH_NO_G2_OR_G3_OR_G87_TO_USE_IT
   8. A k_number is in a block with no G-code that uses it:
      NCE_K_WORD_WITH_NO_G2_OR_G3_OR_G87_TO_USE_IT
   9. A l_number is in a block with no G-code that uses it:
      NCE_L_WORD_WITH_NO_CANNED_CYCLE_OR_G10
  10. A p_number is in a block with no G-code that uses it:
      NCE_P_WORD_WITH_NO_G4_G10_G64_G82_G86_G88_G89
  11. A q_number is in a block with no G-code that uses it:
      NCE_Q_WORD_WITH_NO_G83_OR_M66
  12. An r_number is in a block with no G-code that uses it:
      NCE_R_WORD_WITH_NO_G_CODE_THAT_USES_IT
  13. A k word is missing from a G33 block:
      NCE_K_WORD_MISSING_WITH_G33
  14. An e word is in a block with no G76 or M66 to use it:
      NCE_E_WORD_WITH_NO_G76_OR_M66_TO_USE_IT

Side effects: none

Called by: check_items

This runs checks on codes from a block of RS274/NGC code which are
not m or g codes.

The functions named read_XXXX check for errors which would foul up the
reading. This function checks for additional logical errors in codes.

*/

int Interp::check_other_codes(block_pointer block)       //!< pointer to a block of RS274/NGC instructions
{
  int motion;

  motion = block->motion_to_be;

  // bypass ALL checks, argspec takes care of that
  if (is_user_defined_g_code(motion)) {
      return INTERP_OK;
  }
  // bypass ALL checks, argspec takes care of that
  if (is_any_m_code_remapped(block, &(_setup))) {
      return INTERP_OK;
    }
  if (block->a_flag) {
    CHKS(is_a_cycle(motion), NCE_CANNOT_PUT_AN_A_IN_CANNED_CYCLE);
  }
  if (block->b_flag) {
    CHKS(is_a_cycle(motion), NCE_CANNOT_PUT_A_B_IN_CANNED_CYCLE);
  }
  if (block->c_flag) {
    CHKS(is_a_cycle(motion), NCE_CANNOT_PUT_A_C_IN_CANNED_CYCLE);
  }
  if (block->d_flag) {
    CHKS(((block->g_modes[7] != G_41) && (block->g_modes[7] != G_42) &&
        (block->g_modes[7] != G_41_1) && (block->g_modes[7] != G_42_1) &&
        (motion != G_70) && (motion != G_71) && (motion != G_71_1) &&
        (motion != G_71_2) && (motion != G_72) && (motion != G_72_1) &&
        (motion != G_72_2) && (motion != G_73) && (motion != G_83) &&
        (block->g_modes[14] != G_96) &&
        (motion != G_33) && (motion != G_76)),
        _("D word with no G41, G41.1, G42, G42.1, G71, G71.1, G71.2 G73, G83, G96, G33 or G76 to use it"));
  }

  if (block->dollar_flag) {
      CHKS(((motion != G_76) && (motion != G_33) && (motion != G_33_1) &&
      (motion != G_74) && (motion != G_84) && (motion != G_86) &&
      (block->g_modes[GM_FEED_MODE] != G_95) &&
      (block->g_modes[GM_SPINDLE_MODE] != G_96) &&
      (block->g_modes[GM_SPINDLE_MODE] != G_97) &&
      (block->m_modes[7] != 3) && (block->m_modes[7] != 4) &&
      (block->m_modes[7] != 5) && (block->m_modes[7] != 19) &&
      (block->m_modes[9] != 51) && (! block->s_flag)),
      _("$ (spindle selection) word with no M3, M4, M5, M19, M51, G33, G33.1, G74, G76, G84, G86, G95, G96 or G97 to use it"));
  }

  if (block->e_flag) {
    CHKS(((motion != G_76) && (motion != G_33) && (motion != G_33_1) &&
      (motion != G_70) && (block->m_modes[5] != 66) &&
      (block->m_modes[5] != 67) && (block->m_modes[5] != 68) &&
      (block->g_modes[GM_CONTROL_MODE] != G_64)),
       _("E word with no G64, G70, G76, M66, M67 or M68 to use it"));
    /* a block has one E word; G64 and another user would share it */
    CHKS((block->g_modes[GM_CONTROL_MODE] == G_64) &&
         ((motion == G_76) || (motion == G_33) || (motion == G_33_1) ||
          (motion == G_70) || (block->m_modes[5] == 66) ||
          (block->m_modes[5] == 67) || (block->m_modes[5] == 68)),
        _("E word is ambiguous on a line with G64 and another code that uses E - use separate lines"));
    CHKS((block->g_modes[GM_CONTROL_MODE] == G_64) && (block->e_number < 0.0),
        _("G64 E angular tolerance must not be negative"));
  }

  if (block->h_flag) {
    CHKS((block->g_modes[GM_TOOL_LENGTH_OFFSET] != G_43 && motion != G_76 && block->g_modes[GM_TOOL_LENGTH_OFFSET] != G_43_2 && block->g_modes[GM_TOOL_LENGTH_OFFSET] != G_43_4 && block->g_modes[GM_TOOL_LENGTH_OFFSET] != G_43_5),
      _("H word with no G43, G43.4, G43.5 or G76 to use it"));
  }

  // G68.2 and G68.4 take I J K, P and Q; G68.3 only R, X Y Z; G69 nothing
  int plane_words = block->g_modes[GM_WORK_PLANE] == G_68_2 || block->g_modes[GM_WORK_PLANE] == G_68_4;
  int plane_r = plane_words || block->g_modes[GM_WORK_PLANE] == G_68_3;

  // under G43.5 the I J K of a G0 or G1 line are the tool axis: on the
  // line that puts G43.5 in effect, and on the lines after it that do
  // not change the tool length mode
  int tool_vector = (block->g_modes[GM_TOOL_LENGTH_OFFSET] == G_43_5
                     || (_setup.tool_vector && block->g_modes[GM_TOOL_LENGTH_OFFSET] == -1))
                    && (motion == G_0 || motion == G_1);

  if (block->i_flag && !tool_vector) {    /* could still be useless if yz_plane arc */
    CHKS(((motion != G_2) && (motion != G_3) && (motion != G_5) && (motion != G_5_1) &&
					(motion != G_6) && (motion != G_6_1) &&
          (motion != G_71) && (motion != G_71_1) && (motion != G_71_2) &&
          (motion != G_72) && (motion != G_72_1) && (motion != G_72_2) &&
          (motion != G_76) && (motion != G_87) && (motion != G_33_1) && (block->g_modes[GM_MODAL_0] != G_10) &&
          !plane_words),
        _("I word with no G2, G3, G5, G5.1, G6, G6.1, G10, G33.1, G68.2, G68.4, G76, or G87 to use it"));
  }

  if (block->j_flag && !tool_vector) {    /* could still be useless if xz_plane arc */
    CHKS(((motion != G_2) && (motion != G_3) && (motion != G_5) && (motion != G_5_1) &&
					(motion != G_6) && (motion != G_6_1) &&
          (motion != G_76) && (motion != G_87) && (block->g_modes[GM_MODAL_0] != G_10) &&
          !plane_words),
        _("J word with no G2, G3, G5, G5.1, G6, G6.1, G10, G68.2, G68.4, G76 or G87 to use it"));
  }

  for (int n = 0; n < EMCMOT_MAX_JOINTS; n++) {
    if (block->joint_flag[n]) {
      CHKS((block->g_modes[GM_MODAL_0] != G_53_7), _("J%d= word with no G53.7 to use it"), n);
      break;
    }
  }

  if (block->k_flag && !tool_vector) {    /* could still be useless if xy_plane arc */
    CHKS(((motion != G_2) && (motion != G_3) && (motion != G_6_2) && (motion != G_33) && (motion != G_33_1) && (motion != G_76) && (motion != G_87) &&
          !plane_words),
        _("K word with no G2, G3, G6.2, G33, G33.1, G68.2, G68.4, G76, or G87 to use it"));
  }

  if (block->l_number != -1) {
    CHKS((((motion < G_81) || (motion > G_89)) && (motion != G_76) &&
         (motion != G_5_2) && (motion != G_6_2) && (motion != G_73) &&
         (block->g_modes[GM_MODAL_0] != G_10) &&
         (block->g_modes[GM_CUTTER_COMP] != G_41) && (block->g_modes[GM_CUTTER_COMP] != G_41_1) &&
         (block->g_modes[GM_CUTTER_COMP] != G_42) && (block->g_modes[GM_CUTTER_COMP] != G_42_1) &&
	 (block->m_modes[5] != 66) &&
	 (block->o_type != M_98)  // m98 repeat
	 ),
         _("L word with no G10, cutter compensation, canned cycle, "
	   "digital/analog input, M98 or NURBS code"));
  }

  if (block->p_flag) {
      CHKS(((block->g_modes[GM_MODAL_0] != G_10) && (block->g_modes[GM_MODAL_0] != G_4) && (block->g_modes[GM_CONTROL_MODE] != G_64 && (block->g_modes[GM_MODAL_0] != G_12_1)) &&
          !plane_words &&
          (block->g_modes[GM_MODAL_0] != G_53_1) && (block->g_modes[GM_MODAL_0] != G_53_2) && (block->g_modes[GM_MODAL_0] != G_53_3) && (block->g_modes[GM_MODAL_0] != G_53_6) &&
          (motion != G_76) && (motion != G_82) && (motion != G_86) && (motion != G_88) &&
          (motion != G_89) && (motion != G_5) && (motion != G_5_2) &&
          (motion != G_70) &&
					(motion != G_6) && (motion != G_6_2) &&
          (motion != G_2) && (motion != G_3) &&
	  (motion != G_74) && (motion != G_84) &&
	  (block->g_modes[GM_MODAL_0] != G_28_2) &&
          (block->m_modes[9] != 50) && (block->m_modes[9] != 51) && (block->m_modes[9] != 52) &&
          (block->m_modes[9] != 53) && (block->m_modes[5] != 62) && (block->m_modes[5] != 63) &&
          (block->m_modes[5] != 64) && (block->m_modes[5] != 65) && (block->m_modes[5] != 66) &&
          (block->m_modes[7] != 19) && (block->user_m != 1) &&
          (block->o_type != M_98)),
          _("P word with no G2 G3 G4 G10 G12.1 G53.1 G53.2 G53.3 G53.6 G64 G68.2 G68.4 G5 G5.2 G6, G6.2, G76 G82 G86 G88 G89"
            " G28.2"
            " or M50 M51 M52 M53 M62 M63 M64 M65 M66 M98 "
            "or user M code to use it"));
      int p_value = round_to_int(block->p_number);
      CHKS(((motion == G_2 || motion == G_3 || (block->m_modes[7] == 19)) &&
	    fabs(p_value - block->p_number) > 0.001),
	   _("P value not an integer with M19 G2 or G3"));
      CHKS((block->m_modes[7] == 19) && ((p_value > 5) || p_value < 0),
	   _("P value must be 0,1,2,3,4 or 5 with M19"));
      CHKS(((motion == G_2 || motion == G_3) && round_to_int(block->p_number) < 1),
          _("P value should be 1 or greater with G2 or G3"));
  }

  if (block->q_number != -1.0) {
      CHKS((motion != G_83) && (motion != G_73) && (motion != G_5) && (motion != G_6) && (motion != G_6_2) && (block->user_m != 1) && (motion != G_76) &&
	   (block->m_modes[5] != 66) && (block->m_modes[5] != 67) && (block->m_modes[5] != 68) &&
	   (block->g_modes[GM_MODAL_0] != G_10) && (block->m_modes[6] != 61) && (block->g_modes[GM_CONTROL_MODE] != G_64) &&
	   !plane_words &&
	   (block->g_modes[GM_MODAL_0] != G_53_1) && (block->g_modes[GM_MODAL_0] != G_53_2) && (block->g_modes[GM_MODAL_0] != G_53_3) && (block->g_modes[GM_MODAL_0] != G_53_6) &&
	   (motion != G_70) &&
	   (motion != G_71) && (motion != G_71_1) && (motion != G_71_2) &&
	   (motion != G_72) && (motion != G_72_1) && (motion != G_72_2) &&
	   (block->m_modes[7] != 19),
	   _("Q word with no G5, G6, G10, G53.1, G53.2, G53.3, G53.6, G64, G68.2, G68.4, G73, G76, G83, M19, M66, M67, M68 or user M code that uses it"));
  }

  if (block->r_flag) {
    CHKS(((motion != G_2) && (motion != G_3) && (motion != G_76) && (motion != G_6_2) &&
         (motion != G_71) && (motion != G_71_1) && (motion != G_71_2) &&
         (motion != G_72) && (motion != G_72_1) && (motion != G_72_2) &&
         ((motion < G_81) || (motion > G_89)) && (motion != G_73) &&
	 (motion != G_74) &&
         (block->g_modes[GM_CUTTER_COMP] != G_41_1) && (block->g_modes[GM_CUTTER_COMP] != G_42_1) &&
         (block->g_modes[GM_MODAL_0] != G_10) && (block->m_modes[7] != 19) &&
         !plane_r &&
         (block->g_modes[GM_CONTROL_MODE] != G_64) ), /* G64_R_PLANNER: R selects planner on G64 */
        NCE_R_WORD_WITH_NO_G_CODE_THAT_USES_IT);
    /* G64_R_PLANNER: a block has one shared R word; with G64 it is the planner
     * dial, with M19 the spindle orient angle. Both would consume the same
     * value, so the combination is refused. */
    CHKS((block->g_modes[GM_CONTROL_MODE] == G_64) && (block->m_modes[7] == 19),
        _("R word is ambiguous on a line with both G64 and M19 - use separate lines"));
    CHKS((block->m_modes[7] == 19) && ((block->r_number > 360.0) || (block->r_number < 0.0)),
	   _("R value must be within 0..360 with M19"));
  }

  if (!block->s_flag) {
    CHKS((block->g_modes[GM_SPINDLE_MODE] == G_96), NCE_S_WORD_MISSING_WITH_G96);
  }

  if (motion == G_33 || motion == G_33_1) {
    CHKS((!block->k_flag), NCE_K_WORD_MISSING_WITH_G33);
    CHKS((block->f_flag), NCE_F_WORD_USED_WITH_G33);
  }

  if (motion == G_76) {
    // pitch
    CHKS((!block->p_flag), NCE_P_WORD_MISSING_WITH_G76);
    CHKS((block->p_number < 0.0), NCE_NEGATIVE_P_WORD_USED);
    CHKS((block->h_flag && block->h_number < 0), NCE_NEGATIVE_H_WORD_USED);

    CHKS((!block->i_flag || !block->j_flag || !block->k_flag),
            NCE_I_J_OR_K_WORDS_MISSING_WITH_G76);
  }

  return INTERP_OK;
}

/****************************************************************************/

/*! check_spindle_sync_feed

Returned Value: int
   Returns an error if any axis of the move would have to run faster than its
   maximum velocity to hold the commanded pitch at the commanded spindle speed.
   Otherwise returns INTERP_OK.

Side effects: none

Called by:
   Interp::convert_straight (G33, G33.1)
   Interp::convert_threading_cycle (G76)

Nothing downstream rejects a feed the machine cannot deliver: the planner
clamps the velocity, the axis falls behind, and the thread is cut wrong.

The bound is the per-axis maximum, not the traj maximum, because the max
velocity slider is deliberately not applied to position-synchronized moves (see
tpGetMaxTargetVel).  The feed is projected onto each axis by its share of the
move length, as the planner distributes it.  Rotary axes are ignored: a pitch
is a linear distance per revolution.

Using the commanded S word means the error names the offending line and does
not depend on the spindle already running.  Skipped for any axis whose limit is
unavailable (the standalone interpreter reports zero).

In constant surface speed mode the S word is a surface speed, so the spindle
speed depends on where the tool is.  The worst case over the move is the speed
at its smallest radius, capped the same way motion caps it: by the G96 D word,
and by [SPINDLE_n]MAX_FORWARD_VELOCITY.  If the move reaches the centre of
rotation and neither cap is configured the speed is unbounded and the check is
skipped.

*/

/* Fastest the spindle will turn during the move, in RPM, or zero if that
   cannot be bounded.  MIN_FORWARD_VELOCITY is not applied: motion raises a
   speed below it, so ignoring it can only make this too low, and too low
   passes a move the runtime overrun check still catches. */
static double sync_worst_case_rpm(setup_pointer settings, int spindle,
                                  double min_radius)
{
  double speed = settings->speed[spindle];
  double rpm;

  if (speed <= 0.0)
    return 0.0;

  if (settings->spindle_mode[spindle] == SPINDLE_MODE::CONSTANT_RPM) {
    rpm = speed;
  } else if (min_radius > 0.0) {
    /* surface speed is metres or feet per minute against a radius in program
       units, the css_factor motion works from (see SET_SPINDLE_SPEED) */
    double per_unit = (settings->length_units == CANON_UNITS_INCHES) ? 12.0 : 1000.0;
    rpm = per_unit / (2.0 * M_PI) * speed / min_radius;
    if (settings->css_maximum[spindle] > 0.0)
      rpm = fmin(rpm, settings->css_maximum[spindle]);   /* G96 D word */
  } else {
    /* the move reaches the centre of rotation, so only the caps bound it */
    rpm = settings->css_maximum[spindle];
  }

  double ini_cap = GET_EXTERNAL_SPINDLE_MAX_VELOCITY(spindle);
  if (ini_cap > 0.0 && (rpm <= 0.0 || rpm > ini_cap))
    rpm = ini_cap;

  return rpm;
}

int Interp::check_spindle_sync_feed(setup_pointer settings,  //!< pointer to machine settings
                                    double pitch,            //!< program units per revolution
                                    const char *code,        //!< G code name, for the message
                                    const double delta[9],   //!< move, program units, XYZABCUVW
                                    double min_radius)       //!< smallest cutting radius of the move
{
  static const char axis_name[] = "XYZABCUVW";
  int spindle = settings->active_spindle;
  bool css = settings->spindle_mode[spindle] == SPINDLE_MODE::CONSTANT_SURFACE;

  double speed = sync_worst_case_rpm(settings, spindle, min_radius);
  if (speed <= 0.0 || pitch == 0.0)
    return INTERP_OK;

  double length = 0.0;
  for (int ax = 0; ax < 9; ax++) {
    if (axisKindsAngular(settings->axis_kinds, ax))
      continue;                 /* rotary */
    length += delta[ax] * delta[ax];
  }
  length = sqrt(length);
  if (length <= 0.0)
    return INTERP_OK;

  /* program units per minute along the path */
  double required_rate = fabs(pitch) * speed;

  for (int ax = 0; ax < 9; ax++) {
    if (axisKindsAngular(settings->axis_kinds, ax))
      continue;
    if (delta[ax] == 0.0)
      continue;
    double max_rate = GET_EXTERNAL_AXIS_MAX_VELOCITY(ax);
    if (max_rate <= 0.0)
      continue;
    double axis_rate = required_rate * fabs(delta[ax]) / length;
    if (css) {
      CHKS((axis_rate > max_rate),
           _("%s pitch %g reaches spindle speed %g in constant surface speed "
             "mode and needs %g per minute on the %c axis, which exceeds its "
             "maximum velocity of %g"),
           code, fabs(pitch), speed, axis_rate, axis_name[ax], max_rate);
    } else {
      CHKS((axis_rate > max_rate),
           _("%s pitch %g at spindle speed %g needs %g per minute on the %c axis, "
             "which exceeds its maximum velocity of %g"),
           code, fabs(pitch), speed, axis_rate, axis_name[ax], max_rate);
    }
  }

  return INTERP_OK;
}
