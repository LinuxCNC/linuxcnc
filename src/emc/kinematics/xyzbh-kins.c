/********************************************************************
* Description: xyzbh-kins.c
*   Switchable kinematics for a 4 axis mill with a tilting head:
*   X Y Z linear, B tilts the spindle about an axis parallel to Y
*   (travelling column or knee mill with a swivel head, no rotary table).
*
* License: GPL Version 2
*
* Notes:
*  1) switchkins types (see sparm below):
*       type 0: tool center point (TCP) kinematics, the tool tip stays
*               put while B tilts
*       type 1: identity (joints = axes)
*       type 2: userkins
*     With sparm=identityfirst types 0 and 1 are swapped, so the
*     machine starts without TCP. Switch with M428/M429 remaps as in
*     configs/sim/axis/vismach/xyzb-tilting-head.
*  2) Geometry, with L = pivot-length + tool-length:
*       pivot-length: spindle nose to the B pivot axis, at B = 0
*       tool-length:  the active tool length, connect motion.tooloffset.z
*     The tool tip relative to the joint position (the tip at B = 0):
*       x = jx + s * L * sin(b)
*       y = jy
*       z = jz + L * (1 - cos(b))
*     At B = 0 both types agree.
*  3) conventional-directions (as in maxkins) sets s: 0 (default) gives
*     s = +1, a positive B tilts the tip towards +X, the same sense as
*     5axiskins at C = 0, which is the opposite of the conventional
*     axis direction (see
*     https://linuxcnc.org/docs/html/gcode/machining-center.html).
*     1 gives s = -1, the conventional direction.
*  4) Coordinates XYZB are required, the others (A C U V W) may be
*     added with the coordinates module parameter and are mapped one
*     to one.
********************************************************************/

#include <rtapi.h>
#include <rtapi_math.h>
#include <rtapi_string.h>
#include <hal.h>
#include <emcmotcfg.h>

#include <switchkins.h>
#include "userkfuncs.h"

// the geometry, one pin each; the maths reads it from the block
static const kins_param_desc xyzbh_params[] = {
    { "pivot-length",            KINS_PARAM_REAL, KINS_IN, 0, {.r=150.0} },
    { "tool-length",             KINS_PARAM_REAL, KINS_IN, 1, {.r=0.0} },
    { "conventional-directions", KINS_PARAM_BOOL, KINS_IN, 0, {.b=0} },
};
enum { P_PIVOT_LENGTH, P_TOOL_LENGTH, P_CON };

// assignments of principal joints to axis letters, from the block
// (-1 means not defined)
#define JX (p->joint_of_axis[0])
#define JY (p->joint_of_axis[1])
#define JZ (p->joint_of_axis[2])
#define JA (p->joint_of_axis[3])
#define JB (p->joint_of_axis[4])
#define JC (p->joint_of_axis[5])
#define JU (p->joint_of_axis[6])
#define JV (p->joint_of_axis[7])
#define JW (p->joint_of_axis[8])

static double bdir(const kins_params *p)
{
    return p->geometry[P_CON] != 0 ? -1.0 : 1.0;
}

static double length(const kins_params *p)
{
    return p->geometry[P_PIVOT_LENGTH] + p->geometry[P_TOOL_LENGTH];
}

static int xyzbh_forward(const kins_params *p, kins_scratch *s,
                         const double *joints, EmcPose *pos,
                         const KINEMATICS_FORWARD_FLAGS *fflags,
                         KINEMATICS_INVERSE_FLAGS *iflags)
{
    (void)s; (void)fflags; (void)iflags;
    const double L = length(p);
    const double b = joints[JB] * TO_RAD;

    pos->tran.x = joints[JX] + bdir(p) * L * sin(b);
    pos->tran.y = joints[JY];
    pos->tran.z = joints[JZ] + L * (1.0 - cos(b));
    pos->b = joints[JB];

    pos->a = (JA != -1) ? joints[JA] : 0;
    pos->c = (JC != -1) ? joints[JC] : 0;
    pos->u = (JU != -1) ? joints[JU] : 0;
    pos->v = (JV != -1) ? joints[JV] : 0;
    pos->w = (JW != -1) ? joints[JW] : 0;
    return 0;
}

static int xyzbh_inverse(const kins_params *p, kins_scratch *s,
                         const EmcPose *pos, double *joints,
                         const KINEMATICS_INVERSE_FLAGS *iflags,
                         KINEMATICS_FORWARD_FLAGS *fflags)
{
    (void)s; (void)iflags; (void)fflags;
    const double L = length(p);
    const double b = pos->b * TO_RAD;
    EmcPose P;

    P.tran.x = pos->tran.x - bdir(p) * L * sin(b);
    P.tran.y = pos->tran.y;
    P.tran.z = pos->tran.z - L * (1.0 - cos(b));
    P.b = pos->b;
    P.a = (JA != -1) ? pos->a : 0;
    P.c = (JC != -1) ? pos->c : 0;
    P.u = (JU != -1) ? pos->u : 0;
    P.v = (JV != -1) ? pos->v : 0;
    P.w = (JW != -1) ? pos->w : 0;
    return kinsPoseToMappedJoints(p, &P, joints);
}

static int xyzbh_jacobian(const kins_params *p, const double *joints,
                          const EmcPose *pos,
                          double jac[EMCMOT_MAX_JOINTS][EMCMOT_MAX_AXIS],
                          const KINEMATICS_INVERSE_FLAGS *iflags)
{
    (void)joints; (void)iflags;
    const double L = length(p);
    const double b = pos->b * TO_RAD;
    double dP[EMCMOT_MAX_AXIS][EMCMOT_MAX_AXIS];
    int a;

    memset(dP, 0, sizeof(dP));
    // joints = pose - (s L sin b, 0, L (1 - cos b)), differentiated
    dP[0][0] = 1;
    dP[0][4] = -bdir(p) * L * cos(b) * TO_RAD;
    dP[1][1] = 1;
    dP[2][2] = 1;
    dP[2][4] = -L * sin(b) * TO_RAD;
    for (a = 3; a < EMCMOT_MAX_AXIS; a++) { dP[a][a] = 1; }
    return kinsJacobianFromMappedAxesP(p, (const double (*)[EMCMOT_MAX_AXIS])dP, jac);
}

// The head carries the tool and the work does not turn: the tool frame
// is a rotation about Y by -s*B, its third column the tool axis from the
// tip towards the holder.
static int xyzbh_tool_frame(const kins_params *p, const double *joints,
                            PmRotationMatrix *rot,
                            const KINEMATICS_FORWARD_FLAGS *fflags)
{
    (void)fflags;
    const double b = bdir(p) * joints[JB] * TO_RAD;
    const double sb = sin(b), cb = cos(b);

    rot->x.x =  cb;  rot->y.x = 0;  rot->z.x = -sb;
    rot->x.y =  0;   rot->y.y = 1;  rot->z.y =  0;
    rot->x.z =  sb;  rot->y.z = 0;  rot->z.z =  cb;
    return 0;
}

static const kins_ops xyzbh_ops = {
    .forward  = xyzbh_forward,
    .inverse  = xyzbh_inverse,
    .work     = kinsIdentityFrame,
    .tool     = xyzbh_tool_frame,
    .native   = &TOOL_FRAME_SPINDLE,
    .jacobian = xyzbh_jacobian,
    .primary  = 1,
};

int switchkinsSetup(kparms *kp,
                    KS *kset0, KS *kset1, KS *kset2,
                    KF *kfwd0, KF *kfwd1, KF *kfwd2,
                    KI *kinv0, KI *kinv1, KI *kinv2)
{
    (void)kset0; (void)kset1; (void)kset2;
    (void)kfwd0; (void)kfwd1; (void)kfwd2;
    (void)kinv0; (void)kinv1; (void)kinv2;
    kp->kinsname    = "xyzbh-kins"; // !!! must agree with filename
    kp->halprefix   = "xyzbh-kins"; // hal pin names
    kp->required_coordinates = "xyzb";
    kp->allow_duplicates     = 1;
    kp->max_joints           = EMCMOT_MAX_JOINTS;
    kp->params               = xyzbh_params;
    kp->nparams              = sizeof(xyzbh_params) / sizeof(xyzbh_params[0]);

    if (kp->sparm && strstr(kp->sparm, "identityfirst")) {
        rtapi_print_msg(RTAPI_MSG_INFO, "xyzbh-kins: switchkins-type 0 is IDENTITY\n");
        switchkinsRegisterOps(0, &KINS_IDENTITY_OPS);
        switchkinsRegisterOps(1, &xyzbh_ops);
    } else {
        rtapi_print_msg(RTAPI_MSG_INFO, "xyzbh-kins: switchkins-type 0 is %s\n", kp->kinsname);
        switchkinsRegisterOps(0, &xyzbh_ops);
        switchkinsRegisterOps(1, &KINS_IDENTITY_OPS);
    }
    switchkinsRegisterOps(2, &USERK_OPS);
    return 0;
}
