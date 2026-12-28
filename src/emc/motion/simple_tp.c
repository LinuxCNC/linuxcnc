/********************************************************************
* Description: simple_tp.c
*   A simple single axis trajectory planner.  See simple_tp.h for API.
*
* Author: jmkasunich
* License: GPL Version 2
* Created on:
* System: Linux
*
* Copyright (c) 2004 All rights reserved.
********************************************************************/

#include <rtapi_math.h>

#include "simple_tp.h"
#include "mot_priv.h"

void simple_tp_update(simple_tp_t *tp, double period)
{
    if(tp->max_jerk <= 0.0001 || tp->max_acc <= 0.0 || GET_TRAJ_PLANNER_TYPE() == 0){
        return simple_tp_update_normal(tp, period);
    }
	
    simple_scurve_tp_update(tp,period);
	return;
}

void simple_tp_update_normal(simple_tp_t *tp, double period)
{
    double max_dv, tiny_dp, pos_err, vel_req;
    const double old_vel = tp->curr_vel;

    tp->active = 0;
    /* compute max change in velocity per servo period */
    max_dv = tp->max_acc * period;
    /* compute a tiny position range, to be treated as zero */
    tiny_dp = TINY_DP(tp->max_acc, period);
    /* calculate desired velocity */
    if (tp->enable) {
	/* planner enabled, request a velocity that tends to drive
	   pos_err to zero, but allows for stopping without position
	   overshoot */
	pos_err = tp->pos_cmd - tp->curr_pos;
	/* positive and negative errors require some sign flipping to
	   avoid sqrt(negative) */
	if (pos_err > tiny_dp) {
	    vel_req = -max_dv +
		       sqrt(2.0 * tp->max_acc * pos_err + max_dv * max_dv);
	    /* mark planner as active */
	    tp->active = 1;
	} else if (pos_err < -tiny_dp) {
	    vel_req =  max_dv -
		       sqrt(-2.0 * tp->max_acc * pos_err + max_dv * max_dv);
	    /* mark planner as active */
	    tp->active = 1;
	} else {
	    /* within 'tiny_dp' of desired pos, no need to move */
	    vel_req = 0.0;
	}
    } else {
	/* planner disabled, request zero velocity */
	vel_req = 0.0;
	/* and set command to present position to avoid movement when
	   next enabled */
	tp->pos_cmd = tp->curr_pos;
    }
    /* limit velocity request */
    if (vel_req > tp->max_vel) {
        vel_req = tp->max_vel;
    } else if (vel_req < -tp->max_vel) {
	vel_req = -tp->max_vel;
    }
    /* ramp velocity toward request at accel limit */
    if (vel_req > tp->curr_vel + max_dv) {
	tp->curr_vel += max_dv;
    } else if (vel_req < tp->curr_vel - max_dv) {
	tp->curr_vel -= max_dv;
    } else {
	tp->curr_vel = vel_req;
    }
    tp->curr_acc = (tp->curr_vel - old_vel) / period;
    /* check for still moving */
    if (tp->curr_vel != 0.0) {
	/* yes, mark planner active */
	tp->active = 1;
    }
    /* integrate velocity to get new position */
    tp->curr_pos += tp->curr_vel * period;
}

typedef struct {
    double p, v, a;     /* position, speed, acceleration */
} state_t;

static void advance(state_t *s, double jerk, double t)
{
    s->p += t * (s->v + t * (s->a / 2.0 + t * jerk / 6.0));
    s->v += t * (s->a + t * jerk / 2.0);
    s->a += t * jerk;
}

/* Follow the quickest ramp to the speed vel for a time t, and hold the speed
   once there. The ramp takes the acceleration to a peak, holds it if the
   peak is the limit, and takes it back to zero. */
static void ramp(state_t *s, double vel, double max_acc, double max_jerk, double t)
{
    /* the speed reached if the acceleration went straight to zero */
    double end_vel = s->v + s->a * fabs(s->a) / (2.0 * max_jerk);
    double dir = vel < end_vel ? -1.0 : 1.0;
    double sq = dir * max_jerk * (vel - s->v) + s->a * s->a / 2.0;
    double peak = sq > 0.0 ? sqrt(sq) : 0.0;
    double jerk, t1, t2 = 0.0, t3;

    if (peak > max_acc) {
        peak = max_acc;
        t2 = 1.0;       /* its length follows below */
    }
    t3 = peak / max_jerk;
    peak *= dir;
    jerk = peak < s->a ? -max_jerk : max_jerk;
    t1 = (peak - s->a) / jerk;
    if (t2 > 0.0) {
        t2 = (vel - s->v - t1 * (s->a + peak) / 2.0) / peak - t3 / 2.0;
        if (t2 < 0.0) t2 = 0.0;
    }

    if (t <= t1) {
        advance(s, jerk, t);
        return;
    }
    advance(s, jerk, t1);
    s->a = peak;
    t -= t1;
    if (t <= t2) {
        advance(s, 0.0, t);
        return;
    }
    advance(s, 0.0, t2);
    t -= t2;
    if (t < t3) {
        advance(s, -dir * max_jerk, t);
        return;
    }
    advance(s, -dir * max_jerk, t3);
    s->v = vel;
    s->a = 0.0;
    s->p += vel * (t - t3);
}

/* the position where a stop begun in state s comes to rest */
static double rest_pos(state_t s, double max_acc, double max_jerk)
{
    ramp(&s, 0.0, max_acc, max_jerk, 1e9);
    return s.p;
}

/* Where would a stop begun now come to rest? Short of the target: ramp to
   max_vel towards it. Past the target: ramp the other way. On it: stop.
   When the time to stop falls inside the period, the period is split there,
   so the axis lands on the target within the acceleration and jerk limits. */
void simple_scurve_tp_update(simple_tp_t *tp, double period)
{
    const double max_acc = tp->max_acc, max_jerk = tp->max_jerk;
    const double tiny_dp = TINY_DP(max_acc, period);
    const state_t now = {0.0, tp->curr_vel, tp->curr_acc};
    state_t next = now;
    double pos_err, left;

    if (!tp->enable) {
        /* stop, and stay there when next enabled */
        tp->pos_cmd = tp->curr_pos;
    }
    pos_err = tp->pos_cmd - tp->curr_pos;
    if (now.v == 0.0 && now.a == 0.0 && fabs(pos_err) <= tiny_dp) {
        tp->active = 0;
        tp->curr_jerk = 0.0;
        return;
    }

    /* aim inside tiny_dp, short of the target: a position on a soft limit
       counts as over it */
    if (pos_err > 0.0) {
        pos_err -= 0.5 * tiny_dp;
    } else if (pos_err < 0.0) {
        pos_err += 0.5 * tiny_dp;
    }

    left = tp->enable ? pos_err - rest_pos(now, max_acc, max_jerk) : 0.0;
    if (fabs(left) <= 0.01 * tiny_dp) {
        ramp(&next, 0.0, max_acc, max_jerk, period);
    } else {
        const double vel = left > 0.0 ? tp->max_vel : -tp->max_vel;
        double left_end;

        ramp(&next, vel, max_acc, max_jerk, period);
        left_end = pos_err - rest_pos(next, max_acc, max_jerk);
        if (left * left_end < 0.0) {
            /* the stop is due at t, between lo and hi: false position,
               halving the weight of an end that stays (Illinois) */
            double lo = 0.0, hi = period, at_lo = left, at_hi = left_end;
            double t = 0.0;
            int i, side = 0;

            for (i = 0; i < 20; i++) {
                double at_t;
                t = (lo * at_hi - hi * at_lo) / (at_hi - at_lo);
                next = now;
                ramp(&next, vel, max_acc, max_jerk, t);
                at_t = pos_err - rest_pos(next, max_acc, max_jerk);
                if (fabs(at_t) <= 0.001 * tiny_dp) {
                    break;
                }
                if (at_t * left > 0.0) {
                    lo = t;
                    at_lo = at_t;
                    if (side > 0) at_hi /= 2.0;
                    side = 1;
                } else {
                    hi = t;
                    at_hi = at_t;
                    if (side < 0) at_lo /= 2.0;
                    side = -1;
                }
            }
            ramp(&next, 0.0, max_acc, max_jerk, period - t);
        }
    }

    tp->curr_jerk = (next.a - tp->curr_acc) / period;
    tp->curr_acc = next.a;
    tp->curr_vel = next.v;
    tp->curr_pos += next.p;
    if (!tp->enable) {
        tp->pos_cmd = tp->curr_pos;
    }
    tp->active = next.v != 0.0 || next.a != 0.0
                 || fabs(tp->pos_cmd - tp->curr_pos) > tiny_dp;
}
