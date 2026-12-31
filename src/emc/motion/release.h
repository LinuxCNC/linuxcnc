#ifndef RELEASE_H
#define RELEASE_H

/* Motion releases a joint (joint.N.release / joint.N.released): see
   release.c */

#include "motion.h"         // emcmot_joint_t

#ifdef __cplusplus
extern "C" {
#endif

void release_configure(int joint_num, unsigned axes, unsigned with);
int joint_is_released(int joint_num);
int release_joint_of_axis(int axis_num);

void release_update(double *pcmd_p[]);
void release_hold_at_fb(emcmot_joint_t *joint);
void release_after_pos_cmds(double *pcmd_p[]);

#ifdef __cplusplus
}
#endif

#endif /* RELEASE_H */
