/********************************************************************
* Description: tp.h
*   Trajectory planner based on TC elements
*
*   Derived from a work by Fred Proctor & Will Shackleford
*
* Author:
* License: GPL Version 2
* System: Linux
*
* Copyright (c) 2004 All rights reserved.
*
********************************************************************/
#ifndef TP_H
#define TP_H

#include <posemath.h>

#include "tc_types.h"
#include "tp_types.h"
#include "tcq.h"

// functions not used by motmod:
int tpAddCurrentPos(TP_STRUCT * const tp, EmcPose const * const disp);
int tpSetCurrentPos(TP_STRUCT * const tp, EmcPose const * const pos);
void tpToggleDIOs(TC_STRUCT * const tc); //gets called when a new tc is
                                         //taken from the queue. it checks
                                         //and toggles all needed DIO's
int tpIsMoving(TP_STRUCT const * const tp);
int tpInit(TP_STRUCT * const tp);

// functions used by motmod:
int tpCreate(TP_STRUCT * const tp, int _queueSize,int id);
int tpClear(TP_STRUCT * const tp);
int tpClearDIOs(TP_STRUCT * const tp);
int tpSetCycleTime(TP_STRUCT * tp, double secs);
int tpSetVmax(TP_STRUCT * tp, double vmax, double ini_maxvel);
int tpSetVlimit(TP_STRUCT * tp, double limit);
int tpSetAmax(TP_STRUCT * tp, double amax);
int tpSetId(TP_STRUCT * tp, int id);
int tpGetExecId(TP_STRUCT * tp);
struct state_tag_t tpGetExecTag(TP_STRUCT * const tp);
int tpSetTermCond(TP_STRUCT * tp, int cond, double tolerance);
int tpSetPos(TP_STRUCT * tp, EmcPose const * const pos);
int tpRunCycle(TP_STRUCT * tp, long period);
int tpPause(TP_STRUCT * tp);
int tpResume(TP_STRUCT * tp);
int tpAbort(TP_STRUCT * tp);
int tpAddRigidTap(TP_STRUCT * const tp,
        EmcPose end,
        double vel,
        double ini_maxvel,
        double acc,
        double ini_maxjerk,
        unsigned char enables,
        double scale,
        struct state_tag_t tag);
int tpAddLine(TP_STRUCT * const tp, EmcPose end, int canon_motion_type,
	      double vel, double ini_maxvel, double acc, double ini_maxjerk,
              double vlimit_scale, const double *warp, const double *steer,
              unsigned char enables, char atspeed, int indexrotary,
              struct state_tag_t tag);
int tpAddCircle(TP_STRUCT * const tp, EmcPose end, PmCartesian center,
		PmCartesian normal, int turn, int canon_motion_type, double vel,
		double ini_maxvel, double acc, double ini_maxjerk,
                double vlimit_scale, unsigned char enables,
		char atspeed, struct state_tag_t tag);
int tpGetPos(TP_STRUCT const  * const tp, EmcPose * const pos);
int tpGetGoalPos(TP_STRUCT const * const tp, EmcPose * const pos);
int tpAddJointLine(TP_STRUCT * const tp, const double *start, const double *end,
        int num_joints, EmcPose world_end, int path_type,
        const EmcPose *path_start, const EmcPose *path_end, double path_length,
        int canon_motion_type,
        double vel, double ini_maxvel, double acc, double ini_maxjerk,
        double seconds, unsigned char enables, struct state_tag_t tag);
int tpGetJointPos(TP_STRUCT const * const tp, double * const joints);
int tpGetJointPath(TP_STRUCT const * const tp, EmcPose * const pose);
void tpSetJointPos(TP_STRUCT * const tp, const double * const joints);
int tpPeekJointStart(TP_STRUCT const * const tp, double * const start,
        double * const end, EmcPose * const world_start);
int tpRebaseJointStart(TP_STRUCT * const tp, const double *start,
        EmcPose world_start, double vel, double ini_maxvel, double acc,
        double ini_maxjerk);
int tpGetSteer(TP_STRUCT const * const tp, int * const joint, double * const at);
int tpTakeJointEnd(TP_STRUCT * const tp, double * const joints);
int tpJointSegmentsQueued(TP_STRUCT const * const tp);
int tpGetQueueEndJoints(TP_STRUCT const * const tp, double * const joints);
int tpIsDone(TP_STRUCT * const tp);
int tpQueueDepth(TP_STRUCT * const tp);
int tpActiveDepth(TP_STRUCT * const tp);
int tpGetMotionType(TP_STRUCT * const tp);
int tpSetSpindleSync(TP_STRUCT * const tp, int spindle, double sync, int wait, double angular_offset_degrees);

int tpSetAout(TP_STRUCT * const tp, unsigned char index, double start, double end);
int tpSetDout(TP_STRUCT * const tp, int index, unsigned char start, unsigned char end); //gets called to place DIO toggles on the TC queue

int tpSetRunDir(TP_STRUCT * const tp, tc_direction_t dir);

//---------------------------------------------------------------------
// Module interface
void tpMotFunctions(void(*pDioWrite)(int,char)
                   ,void(*pAioWrite)(int,double)
                   ,void(*pSetRotaryUnlock)(int,int)
                   ,int( *pGetRotaryUnlock)(int)
                   ,double(*paxis_get_vel_limit)(int)
                   ,double(*paxis_get_acc_limit)(int)
                   );

// These are here so we don't need to include "motion/motion.h"
// because that feels very wrong. The real solution is to untangle
// motion controller and trajectory planner sources. Only the shared
// data should be exposed to each other.
typedef struct emcmot_status_t emcmot_status_t;
typedef struct emcmot_config_t emcmot_config_t;

void tpMotData(emcmot_status_t *
              ,emcmot_config_t *
              );
//---------------------------------------------------------------------

#endif				/* TP_H */
