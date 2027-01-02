/*
 * Copyright (C) 2013 Jeff Epler <jepler@unpythonic.net>
 *
 *  This program is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU General Public License
 *  as published by the Free Software Foundation; either version 2
 *  of the License, or (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#ifndef __LINUXCNC_RS274NGC_INTERP_BASE_HH
#define __LINUXCNC_RS274NGC_INTERP_BASE_HH

#include <stdio.h>
#include <string>
#include <boost/noncopyable.hpp>
#include <nml_intf/modal_state.hh>
#include <nml_intf/interp_codes.h>

// Most call levels the interpreter allows, the main program included.
#define INTERP_SUB_ROUTINE_LEVELS 10

// G-codes are symbolic to be dialect-independent in source code. The value is
// the code times ten, as active_g_codes() reports it.
enum GCodes
{
    G_0 = 0,
    G_1 = 10,
    G_2 = 20,
    G_3 = 30,
    G_4 = 40,
    G_5 = 50,
    G_5_1 = 51,
    G_5_2 = 52,
    G_5_3 = 53,
    G_6	= 60,
    G_6_1 = 61,
    G_6_2 = 62,
    G_6_3 = 63,
    G_7 = 70,
    G_8 = 80,
    G_10 = 100,
    G_12_1 = 121,
    G_13_1 = 131,
    G_17 = 170,
    G_17_1 = 171,
    G_18 = 180,
    G_18_1 = 181,
    G_19 = 190,
    G_19_1 = 191,
    G_20 = 200,
    G_21 = 210,
    G_28 = 280,
    G_28_1 = 281,
    G_28_2 = 282,   /* G-code homing cycle (home one/all joints) */
    G_28_5 = 285,
    G_30 = 300,
    G_30_1 = 301,
    G_30_5 = 305,
    G_33 = 330,
    G_33_1 = 331,
    G_38_2 = 382,
    G_38_3 = 383,
    G_38_4 = 384,
    G_38_5 = 385,
    G_40 = 400,
    G_41 = 410,
    G_41_1 = 411,
    G_42 = 420,
    G_42_1 = 421,
    G_43 = 430,
    G_43_1 = 431,
    G_43_2 = 432,
    G_43_4 = 434,
    G_43_5 = 435,
    G_49 = 490,
    G_50 = 500,
    G_51 = 510,
    G_52 = 520,
    G_53 = 530,
    G_53_1 = 531,
    G_53_2 = 532,
    G_53_3 = 533,
    G_53_4 = 534,
    G_53_5 = 535,
    G_53_6 = 536,
    G_53_7 = 537,
    G_54 = 540,
    G_55 = 550,
    G_56 = 560,
    G_57 = 570,
    G_58 = 580,
    G_59 = 590,
    G_59_1 = 591,
    G_59_2 = 592,
    G_59_3 = 593,
    G_68_2 = 682,
    G_68_3 = 683,
    G_68_4 = 684,
    G_69 = 690,
    G_61 = 610,
    G_61_1 = 611,
    G_64 = 640,
    G_70 = 700,
    G_71 = 710,
    G_71_1 = 711,
    G_71_2 = 712,
    G_72 = 720,
    G_72_1 = 721,
    G_72_2 = 722,
    G_73 = 730,
    G_74 = 740,
    G_76 = 760,
    G_80 = 800,
    G_81 = 810,
    G_82 = 820,
    G_83 = 830,
    G_84 = 840,
    G_85 = 850,
    G_86 = 860,
    G_87 = 870,
    G_88 = 880,
    G_89 = 890,
    G_90 = 900,
    G_90_1 = 901,
    G_91 = 910,
    G_91_1 = 911,
    G_92 = 920,
    G_92_1 = 921,
    G_92_2 = 922,
    G_92_3 = 923,
    G_93 = 930,
    G_94 = 940,
    G_95 = 950,
    G_96 = 960,
    G_97 = 970,
    G_98 = 980,
    G_99 = 990,
};

class InterpBase : boost::noncopyable {
public:
    virtual ~InterpBase();
    virtual std::string error_text(int errcode) = 0;
    virtual std::string line_text() = 0;
    virtual std::string file_name() = 0;
    // empty past the end of the call stack
    virtual std::string stack_name(int index) = 0;
    virtual size_t line_length() = 0;
    virtual int sequence_number() = 0;
    virtual int ini_load(const char *inifile) = 0;
    virtual int init() = 0;
    virtual int execute() = 0;
    virtual int execute(const char *line) = 0;
    virtual int execute(const char *line, int line_number) = 0;
    virtual int synch() = 0;
    virtual int exit() = 0;
    virtual int open(const char *filename) = 0;
    virtual int read() = 0;
    virtual int read(const char *line) = 0;
    virtual int close() = 0;
    virtual int reset() = 0;
    virtual int line() = 0;
    virtual int call_level() = 0;

    // Recover the subroutine call stack that was active when a block was
    // interpreted, identified by the call-stack node id its StateTag carries.
    // This lets task report the call stack of the move motion is *executing*,
    // which lags the interpreter by the whole read-ahead queue.
    // resolve_call_stack_depth() returns the depth (0 == main program), or 0 if
    // the id is no longer known.  resolve_call_stack_frame() fills in one frame
    // and returns 0 on success, -1 if the id or level cannot be resolved.
    // Interpreters that do not track subroutine calls keep these defaults.
    virtual int resolve_call_stack_depth(int /*node_id*/) { return 0; }
    virtual int resolve_call_stack_frame(int /*node_id*/, int /*level*/,
                                         const char ** /*filename*/,
                                         const char ** /*subname*/,
                                         int * /*line*/) { return -1; }
    virtual std::string command() = 0;
    virtual std::string file() = 0;
    virtual int on_abort(int reason, const char *message) = 0;
    virtual void active_g_codes(int active_gcodes[ACTIVE_G_CODES]) = 0;
    virtual void active_m_codes(int active_mcodes[ACTIVE_M_CODES]) = 0;
    virtual void active_settings(double active_settings[ACTIVE_SETTINGS]) = 0;
    virtual int active_modes(int g_codes[ACTIVE_G_CODES],
            int m_codes[ACTIVE_M_CODES],
            double settings[ACTIVE_SETTINGS],
            StateTag const &tag) = 0;
    virtual int restore_from_tag(StateTag const &tag) = 0;
    virtual void print_state_tag(StateTag const &tag) = 0;
    virtual void set_loglevel(int level) = 0;
    virtual void set_loop_on_main_m99(bool state) = 0;
    // true while the startup code runs at task init, when the motion
    // queue cannot drain yet: a kinematics switch there queues without
    // the drain-and-assert wait, which could never complete
    virtual void set_in_startup_code(bool) {};
    virtual FILE* get_stdout() { return stdout; };
    // true in milltask, false in a preview or standalone: #<_task>
    virtual void set_in_task(bool) {};
    // true while task skips to the start line of a run from line:
    // #<_task_skipping>
    virtual void set_task_skipping(bool) {};
};

InterpBase *interp_from_shlib(const char *shlib);
extern "C" InterpBase *makeInterp();

#endif
