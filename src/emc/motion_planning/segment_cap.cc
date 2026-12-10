/********************************************************************
 * Description: segment_cap.cc
 *   The velocity and acceleration cap a segment gets from the joint
 *   limits through the rates of the kinematics module's inverse along
 *   it, and the first place along it a joint would leave its travel.
 *
 * Author: LinuxCNC
 * License: GPL Version 2
 * System: Linux
 *
 * Copyright (c) 2026 All rights reserved.
 ********************************************************************/

#include "segment_cap.hh"
#include <cmath>

namespace motion_planning {

/* the samples and the points read between them where a joint swings */
enum { CAP_POINTS = 4 * SEGMENT_CAP_MAX_SAMPLES };

/* at each point: the joints, the rate of every joint per unit of path
   parameter, the path parameter, and whether the module answered there */
static double q[CAP_POINTS][KINEMATICS_USER_MAX_JOINTS];
static double g[CAP_POINTS][KINEMATICS_USER_MAX_JOINTS];
static double s[CAP_POINTS];
static bool ok[CAP_POINTS];
/* and whether some joint there bends more over the rate's step than its
   rate shows: it jumps, or turns sharply, close to the point */
static bool bent[CAP_POINTS];
/* and the gap its rates were read against */
static double spaced[CAP_POINTS];

/* two points closer than this share of the segment are one place to the
   path: a joint moving between them jumps */
static const double SWING_HAIR = 1e-9;
/* a rate below this share of the fastest a joint goes along the segment
   is not looked into */
static const double SWING_SHARE = 0.1;
/* a joint whose cap comes within this factor of the lowest the samples
   show is worth reading closer */
static const double SPLIT_RATIO = 4.0;
/* the segment is cut into stretches whose points cap it within GRADE_RUN
   of each other, read until neighbours are within GRADE_STEP, as far as
   GRADE_POINTS more points and stretches of GRADE_HAIR of it go */
static const double GRADE_STEP = 1.4;
static const double GRADE_RUN = 2.0;
static const double GRADE_HAIR = 2e-6;
enum { GRADE_POINTS = 160 };

/* a hair past a limit is the inverse rounding, not travel */
static const double TRAVEL_HAIR = 1e-6;
/* a joint past its limit by more than this stops motion on its soft
   limit, at the endpoint check or as it runs */
static const double LIMIT_HAIR = 1e-12;

/* the step of the rate's difference against the gap to the next point:
   a share of it, at most the modules' own step, at least a step the
   inverse still resolves */
static const double RATE_SHARE = 0.25;
static const double RATE_FLOOR = 1e-7;

static bool finite_joints(const double *v, int njoints)
{
    for (int j = 0; j < njoints; j++) {
        if (!std::isfinite(v[j])) { return false; }
    }
    return true;
}

/* The rate from the slopes either side of a point over step h: their
   mean where they agree within half, else the smaller; bend is set where
   they disagree by more than a hair over the step */
static double pick_rate(double before, double after, double h, bool *bend)
{
    if (fabs(after - before) <= 0.5 * fmax(fabs(after), fabs(before))) {
        return 0.5 * (after + before);
    }
    if (fabs(after - before) * h > TRAVEL_HAIR) { *bend = true; }
    return fabs(after) < fabs(before) ? after : before;
}

/* the inverse at fraction f, seeded from what joints holds */
static bool inverse_at(KinematicsUserContext *ctx, SegmentPoseFn pose_at, void *arg,
                       int njoints, double f, double *joints)
{
    EmcPose p;
    pose_at(f, &p, arg);
    return kinematicsUserInverse(ctx, &p, joints) == 0 && finite_joints(joints, njoints);
}

/* The joints at fraction f of a segment, the inverse seeded from what
   joints holds through the point a step before, and the rate of each
   there per unit of path parameter: a difference of the inverse along the
   path over a step tied to gap, the distance to the next point.  Where
   the slopes before and after the point disagree by more than half, the
   smaller is taken: across a pole one of them reads a jump between
   solutions, never the rate.  At a segment end, where a joint free at a
   pole is whatever the seed held, the chord next to the one at the end
   is.  The rate may read low there, where the points either side show
   the move, but never high; bend says where the slopes disagree by more
   than a hair, so that the points are drawn in to show it.  False where
   the module cannot answer. */
static bool sample_at(KinematicsUserContext *ctx, double length, SegmentPoseFn pose_at,
                      void *arg, int njoints, double f, double gap,
                      double *joints, double *rate, bool *bend)
{
    double h = fmin(RATE_SHARE * gap, KINS_JACOBIAN_STEP);
    double qa[KINEMATICS_USER_MAX_JOINTS], qb[KINEMATICS_USER_MAX_JOINTS];
    bool bends = h >= RATE_FLOOR, *seen = bends ? bend : &bends;
    double df;
    int j;

    /* a step wider than its share of the gap cannot be resolved by
       points drawn closer: it says nothing of a bend */
    *bend = false;
    if (h < RATE_FLOOR) { h = RATE_FLOOR; }
    if (h > 0.5 * length) { h = 0.5 * length; }
    df = h / length;
    for (j = 0; j < njoints; j++) { qa[j] = joints[j]; }
    if (f - df >= 0.0) {
        /* before the point, then the point from it, then after it */
        if (!inverse_at(ctx, pose_at, arg, njoints, f - df, qa)) { return false; }
        for (j = 0; j < njoints; j++) { joints[j] = qa[j]; }
        if (!inverse_at(ctx, pose_at, arg, njoints, f, joints)) { return false; }
        if (f + df <= 1.0) {
            for (j = 0; j < njoints; j++) { qb[j] = joints[j]; }
            if (!inverse_at(ctx, pose_at, arg, njoints, f + df, qb)) { return false; }
            for (j = 0; j < njoints; j++) {
                double back = (joints[j] - qa[j]) / h, ahead = (qb[j] - joints[j]) / h;
                rate[j] = pick_rate(back, ahead, h, seen);
            }
        } else {
            /* the end: the chord before the one into it, which leaves out
               the end's own joints, arbitrary at a pole */
            for (j = 0; j < njoints; j++) { qb[j] = qa[j]; }
            if (!inverse_at(ctx, pose_at, arg, njoints, f - 2.0 * df, qb)) { return false; }
            for (j = 0; j < njoints; j++) {
                double last = (joints[j] - qa[j]) / h, before = (qa[j] - qb[j]) / h;
                pick_rate(before, last, h, seen);
                rate[j] = before;
            }
        }
    } else {
        /* the start: the chord after the one out of it */
        if (!inverse_at(ctx, pose_at, arg, njoints, f, joints)) { return false; }
        for (j = 0; j < njoints; j++) { qa[j] = joints[j]; }
        if (!inverse_at(ctx, pose_at, arg, njoints, f + df, qa)) { return false; }
        for (j = 0; j < njoints; j++) { qb[j] = qa[j]; }
        if (!inverse_at(ctx, pose_at, arg, njoints, f + 2.0 * df, qb)) { return false; }
        for (j = 0; j < njoints; j++) {
            double first = (qa[j] - joints[j]) / h, after = (qb[j] - qa[j]) / h;
            pick_rate(first, after, h, seen);
            rate[j] = after;
        }
    }
    for (j = 0; j < njoints; j++) {
        if (!std::isfinite(rate[j])) { return false; }
    }
    return true;
}

//----------------------------------------------------------------------
// The travel.  Every joint is followed from sample to sample against its
// MIN_LIMIT and MAX_LIMIT, the samples themselves and, between two, the
// cubic through their positions and rates, which is where the joint goes
// between them as long as the samples are close enough to see its turns.
// The cubic only says where to look: a joint is reported past a limit
// where the inverse puts it there, never on the cubic's word.
//----------------------------------------------------------------------

/* the share of its bulge past both ends the cubic may be out by at its
   peak; a peak that close to the limit is read through the inverse */
static const double TRAVEL_DOUBT = 0.05;
/* how deep a stretch is split at its peaks, and how many points beyond
   the samples a segment may be read at in all */
enum { TRAVEL_DEPTH = 6, TRAVEL_READS = 32 };

enum { WATCH_MAX = 1, WATCH_MIN = 2 };
enum { TRAVEL_CLEAR, TRAVEL_CROSSED, TRAVEL_UNSURE };

/* a point the joints are known at */
struct TravelPoint {
    double s;
    double q[KINEMATICS_USER_MAX_JOINTS];
    double g[KINEMATICS_USER_MAX_JOINTS];
};

static void travel_load(TravelPoint *p, int k, int njoints)
{
    p->s = s[k];
    for (int j = 0; j < njoints; j++) {
        p->q[j] = q[k][j];
        p->g[j] = g[k][j];
    }
}

/* whether some joint moves between two points further than its rates at
   them account for: the inverse has changed branch, or the joint swings
   through more between the two than either shows */
static bool travel_jumped(const TravelPoint &a, const TravelPoint &b, int njoints)
{
    double ds = b.s - a.s;

    for (int j = 0; j < njoints; j++) {
        double moved = b.q[j] - a.q[j];
        double trapezoid = 0.5 * (a.g[j] + b.g[j]) * ds;
        double rate = fmax(fabs(a.g[j]), fabs(b.g[j])) * ds;
        if (fabs(moved - trapezoid) > rate + TRAVEL_HAIR) { return true; }
    }
    return false;
}

/* whether a followed joint is past its travel at a point, and if so the
   first one, into out */
static bool travel_past(const TravelPoint &p, const SegmentCapLimits *lim,
                        const int *watch, int njoints, double length, SegmentCap *out)
{
    for (int j = 0; j < njoints; j++) {
        int side = 0;
        if ((watch[j] & WATCH_MAX) && p.q[j] > lim->max[j] + LIMIT_HAIR) { side = 1; }
        if ((watch[j] & WATCH_MIN) && p.q[j] < lim->min[j] - LIMIT_HAIR) { side = -1; }
        if (side) {
            out->travel_joint = j;
            out->travel_side = side;
            out->travel_at = p.s / length;
            out->travel_pos = p.q[j];
            return true;
        }
    }
    return false;
}

/* The peak toward one side of the cubic through two points, the joint at
   qa and qb, its rates there scaled to the stretch ma and mb: where it is,
   u inside (0, 1), its value, and how far it bulges past both ends.  False
   where the cubic has no peak inside the stretch on that side. */
static bool travel_peak(double qa, double ma, double qb, double mb, int side,
                        double *u, double *peak, double *bulge)
{
    /* p(t) = qa + ma t + c2 t^2 + c3 t^3, p'(t) = 3 c3 t^2 + 2 c2 t + ma */
    double c2 = 3.0 * (qb - qa) - 2.0 * ma - mb;
    double c3 = 2.0 * (qa - qb) + ma + mb;
    double roots[2];
    int i, n = 0;
    bool found = false;

    if (c3 == 0.0) {
        if (c2 != 0.0) { roots[n++] = -ma / (2.0 * c2); }
    } else {
        double disc = c2 * c2 - 3.0 * c3 * ma;
        if (disc >= 0.0) {
            /* the pair that keeps its digits */
            double r = c2 >= 0.0 ? -(c2 + sqrt(disc)) : -(c2 - sqrt(disc));
            roots[n++] = r / (3.0 * c3);
            if (r != 0.0) { roots[n++] = ma / r; }
        }
    }
    for (i = 0; i < n; i++) {
        double t = roots[i], v;
        if (!(t > 0.0 && t < 1.0)) { continue; }
        v = qa + t * (ma + t * (c2 + t * c3));
        if (!found || side * (v - *peak) > 0.0) {
            *u = t;
            *peak = v;
            found = true;
        }
    }
    if (!found) { return false; }
    *bulge = side * (*peak - (side > 0 ? fmax(qa, qb) : fmin(qa, qb)));
    return *bulge > 0.0;
}

/* how many points the top of a joint found past its travel is read at */
enum { TRAVEL_TOP_READS = 6 };

/* A joint found past its travel at m, between a and b: read on at the
   peak of the cubic on the side of m it rises toward, so that how far
   past is the top, not the first point found there. */
static void travel_top(KinematicsUserContext *ctx, double length, SegmentPoseFn pose_at,
                       void *arg, int njoints, TravelPoint a, TravelPoint m, TravelPoint b,
                       SegmentCap *out)
{
    static TravelPoint t;
    const int j = out->travel_joint, side = out->travel_side;
    int k, i;

    for (k = 0; k < TRAVEL_TOP_READS; k++) {
        const TravelPoint &lo = side * m.g[j] > 0.0 ? m : a;
        const TravelPoint &hi = side * m.g[j] > 0.0 ? b : m;
        double ds = hi.s - lo.s, u, peak, bulge;
        bool bend;
        if (ds <= 0.0 || !travel_peak(lo.q[j], lo.g[j] * ds, hi.q[j], hi.g[j] * ds, side, &u, &peak, &bulge)) {
            return;
        }
        t.s = lo.s + u * ds;
        for (i = 0; i < njoints; i++) { t.q[i] = lo.q[i]; }
        if (!sample_at(ctx, length, pose_at, arg, njoints, t.s / length, ds, t.q, t.g, &bend)
            || side * (t.q[j] - m.q[j]) <= 0.0) {
            return;
        }
        if (side * m.g[j] > 0.0) { a = m; } else { b = m; }
        m = t;
        out->travel_at = m.s / length;
        out->travel_pos = m.q[j];
    }
}

/* What lies between two points: where the cubic between them peaks past a
   limit, or close enough that it may be wrong, the inverse is read at the
   peak; a joint past a limit there is CROSSED, else each half is looked at
   the same way.  UNSURE where the module cannot answer at a peak or a
   joint jumps to it. */
static int travel_between(KinematicsUserContext *ctx, const SegmentCapLimits *lim,
                          double length, SegmentPoseFn pose_at, void *arg,
                          int njoints, const int *watch,
                          const TravelPoint &a, const TravelPoint &b,
                          int *reads, SegmentCap *out)
{
    struct Stretch {
        TravelPoint a, b;
        int depth;
    };
    /* split depth first, the half nearer the start on top */
    static Stretch stack[TRAVEL_DEPTH + 2];
    static TravelPoint m;
    int n = 0, j, side;

    stack[n].a = a;
    stack[n].b = b;
    stack[n++].depth = 0;
    while (n > 0) {
        const Stretch st = stack[--n];
        double ds = st.b.s - st.a.s;
        double worst = 0.0, at = -1.0;

        for (j = 0; j < njoints; j++) {
            for (side = 1; side >= -1; side -= 2) {
                double limit, u, peak, bulge, past;
                if (!(watch[j] & (side > 0 ? WATCH_MAX : WATCH_MIN))) { continue; }
                if (!travel_peak(st.a.q[j], st.a.g[j] * ds, st.b.q[j], st.b.g[j] * ds,
                                 side, &u, &peak, &bulge)) {
                    continue;
                }
                /* how far past the limit the true peak can be */
                limit = side > 0 ? lim->max[j] : lim->min[j];
                past = side * (peak - limit) + TRAVEL_DOUBT * bulge - LIMIT_HAIR;
                if (past > worst) {
                    worst = past;
                    at = u;
                }
            }
        }
        if (at < 0.0) { continue; }
        /* out of reads: what is left is let through */
        if (*reads <= 0) { return TRAVEL_CLEAR; }
        (*reads)--;
        m.s = st.a.s + at * ds;
        for (j = 0; j < njoints; j++) { m.q[j] = st.a.q[j]; }
        bool bend;
        if (!sample_at(ctx, length, pose_at, arg, njoints, m.s / length, ds, m.q, m.g, &bend)
            || travel_jumped(st.a, m, njoints) || travel_jumped(m, st.b, njoints)) {
            return TRAVEL_UNSURE;
        }
        if (travel_past(m, lim, watch, njoints, length, out)) {
            travel_top(ctx, length, pose_at, arg, njoints, st.a, m, st.b, out);
            return TRAVEL_CROSSED;
        }
        if (st.depth < TRAVEL_DEPTH) {
            stack[n].a = m;
            stack[n].b = st.b;
            stack[n++].depth = st.depth + 1;
            stack[n].a = st.a;
            stack[n].b = m;
            stack[n++].depth = st.depth + 1;
        }
    }
    return TRAVEL_CLEAR;
}

/* the first place along the sampled segment a joint leaves its travel */
static void travel(KinematicsUserContext *ctx, const SegmentCapLimits *lim,
                   double length, int n, SegmentPoseFn pose_at, void *arg,
                   int njoints, SegmentCap *out)
{
    static int watch[KINEMATICS_USER_MAX_JOINTS];
    static TravelPoint a, b;
    int k, j, any = 0, reads = TRAVEL_READS;

    if (!ok[0]) { return; }
    /* a side of the travel the joint starts past is not followed: the move
       may be the one bringing it back */
    for (j = 0; j < njoints; j++) {
        watch[j] = 0;
        if (std::isfinite(lim->max[j]) && q[0][j] <= lim->max[j] + LIMIT_HAIR) { watch[j] |= WATCH_MAX; }
        if (std::isfinite(lim->min[j]) && q[0][j] >= lim->min[j] - LIMIT_HAIR) { watch[j] |= WATCH_MIN; }
        any |= watch[j];
    }
    if (!any) { return; }
    travel_load(&a, 0, njoints);
    for (k = 1; k < n; k++) {
        if (!ok[k]) { return; }
        travel_load(&b, k, njoints);
        if (travel_jumped(a, b, njoints)) { return; }
        if (travel_between(ctx, lim, length, pose_at, arg, njoints, watch,
                           a, b, &reads, out) != TRAVEL_CLEAR) {
            return;
        }
        if (travel_past(b, lim, watch, njoints, length, out)) {
            /* a sample past: on to the highest of the samples it rises
               through, then its top lies before that one or toward the
               next */
            static TravelPoint c;
            const int j = out->travel_joint, side = out->travel_side;
            c = b;
            while (k + 1 < n && ok[k + 1]) {
                travel_load(&c, k + 1, njoints);
                if (travel_jumped(b, c, njoints) || side * (c.q[j] - b.q[j]) <= 0.0) { break; }
                a = b;
                b = c;
                k++;
            }
            if (side * (c.q[j] - b.q[j]) > 0.0 || travel_jumped(b, c, njoints)) { c = b; }
            out->travel_at = b.s / length;
            out->travel_pos = b.q[j];
            travel_top(ctx, length, pose_at, arg, njoints, a, b, c, out);
            return;
        }
        a = b;
    }
}

/* how far joint j moves between points a and b beyond what their rates
   account for, as the travel's test reads it: 0 where they do */
static double swing_excess(int a, int b, int j)
{
    double ds = s[b] - s[a];
    double moved = q[b][j] - q[a][j];
    double trapezoid = 0.5 * (g[a][j] + g[b][j]) * ds;
    double rate = fmax(fabs(g[a][j]), fabs(g[b][j])) * ds;
    double excess = fabs(moved - trapezoid) - rate - TRAVEL_HAIR;
    return excess > 0.0 ? excess : 0.0;
}

/* whether a joint may swing between points a and b further than the two
   show: it moves further than their rates account for, or its rate
   changes by more than half between them while it is a good share of the
   fastest the joint goes and fast enough to cap the move (from matters),
   as where it peaks beside a pole and comes back, ending where it started.
   A rate too slow to cap anything is left alone: beside a pole a joint
   that does not move reads as the difference of large Jacobian terms, and
   their rounding would otherwise be chased down to a hair. */
static bool swing_between(int a, int b, int njoints, const double *fastest,
                          const double *matters)
{
    for (int j = 0; j < njoints; j++) {
        double ga = fabs(g[a][j]), gb = fabs(g[b][j]), top = fmax(ga, gb);
        if (swing_excess(a, b, j) > 0.0) { return true; }
        if (fastest && top > SWING_SHARE * fastest[j] && top > matters[j]
            && fabs(g[b][j] - g[a][j]) > 0.5 * top) {
            return true;
        }
    }
    return false;
}

/* a point read halfway between points k and k + 1, seeded from k; the
   ones after it move up */
static int insert_mid(KinematicsUserContext *ctx, double length,
                      SegmentPoseFn pose_at, void *arg, int njoints, int n, int k)
{
    double gap;
    int i, j;

    for (i = n; i > k + 1; i--) {
        s[i] = s[i - 1];
        ok[i] = ok[i - 1];
        bent[i] = bent[i - 1];
        spaced[i] = spaced[i - 1];
        for (j = 0; j < njoints; j++) {
            q[i][j] = q[i - 1][j];
            g[i][j] = g[i - 1][j];
        }
    }
    s[k + 1] = 0.5 * (s[k] + s[k + 2]);
    gap = s[k + 2] - s[k + 1];
    for (j = 0; j < njoints; j++) { q[k + 1][j] = q[k][j]; }
    spaced[k + 1] = gap;
    ok[k + 1] = sample_at(ctx, length, pose_at, arg, njoints, s[k + 1] / length, gap, q[k + 1], g[k + 1], &bent[k + 1]);
    /* the point before read again against its nearer neighbour, from its
       own joints, so that rates side by side are read alike, and the one
       after seeded from the new point, so the chain stays on the branch
       it took */
    if (ok[k] && gap < spaced[k]) {
        spaced[k] = gap;
        ok[k] = sample_at(ctx, length, pose_at, arg, njoints, s[k] / length, gap, q[k], g[k], &bent[k]);
    }
    if (ok[k + 1] && ok[k + 2]) {
        for (j = 0; j < njoints; j++) { q[k + 2][j] = q[k + 1][j]; }
        if (gap < spaced[k + 2]) { spaced[k + 2] = gap; }
        ok[k + 2] = sample_at(ctx, length, pose_at, arg, njoints, s[k + 2] / length, spaced[k + 2], q[k + 2], g[k + 2], &bent[k + 2]);
    }
    return n + 1;
}

/* the fastest point of joint j, -1 for none */
static int fastest_point(int n, int j)
{
    int k, m = -1;

    for (k = 0; k < n; k++) {
        if (ok[k] && (m < 0 || fabs(g[k][j]) > fabs(g[m][j]))) { m = k; }
    }
    return m;
}

/* how far a peak may still rise for its search to stop, and how many
   halvings it gets */
static const double PEAK_RISE = 1e-3;
enum { PEAK_STEPS = 40 };

/* Read the inverse between two points a joint swings between, until the
   rates account for the move or the points are one place to the path,
   while there is room.  Each new point is seeded from the one before it,
   so the refined segment stays on the branch the samples are on. */
static int refine(KinematicsUserContext *ctx, const SegmentCapLimits *lim,
                  double length, SegmentPoseFn pose_at, void *arg, int njoints, int n)
{
    double fastest[KINEMATICS_USER_MAX_JOINTS] = {0};
    double matters[KINEMATICS_USER_MAX_JOINTS];
    double smooth = SEGMENT_CAP_NONE;
    bool more = true;
    int k, j;

    for (k = 0; k < n; k++) {
        if (!ok[k]) { continue; }
        for (j = 0; j < njoints; j++) {
            fastest[j] = fmax(fastest[j], fabs(g[k][j]));
            if (fabs(g[k][j]) > 0.0 && lim->vel[j] / fabs(g[k][j]) < smooth) { smooth = lim->vel[j] / fabs(g[k][j]); }
        }
    }
    /* the rate at which a joint would cap the move within the split
       ratio of what the samples cap it at */
    for (j = 0; j < njoints; j++) { matters[j] = lim->vel[j] / (SPLIT_RATIO * smooth); }
    while (more && n < CAP_POINTS) {
        more = false;
        for (k = 0; k + 1 < n && n < CAP_POINTS; k++) {
            if (!ok[k] || !ok[k + 1]) { continue; }
            if (!bent[k] && !bent[k + 1] && !swing_between(k, k + 1, njoints, fastest, matters)) { continue; }
            if (s[k + 1] - s[k] <= SWING_HAIR * length) { continue; }
            n = insert_mid(ctx, length, pose_at, arg, njoints, n, k);
            if (ok[k + 1]) {
                for (j = 0; j < njoints; j++) { fastest[j] = fmax(fastest[j], fabs(g[k + 1][j])); }
            }
            more = true;
            k++;    /* the pair just made is looked at on the next pass */
        }
    }
    /* Two points either side of a sharp peak, beside a pole, read alike,
       and nothing above says to look between them: the stretches next to
       a joint's fastest point are halved until its peak stops rising. */
    for (j = 0; j < njoints; j++) {
        int step, m;
        if (fastest[j] <= matters[j]) { continue; }
        for (step = 0; step < PEAK_STEPS && n + 2 <= CAP_POINTS; step++) {
            double before;
            bool split = false;
            m = fastest_point(n, j);
            if (m < 0) { break; }
            before = fabs(g[m][j]);
            if (m + 1 < n && ok[m + 1] && s[m + 1] - s[m] > SWING_HAIR * length) {
                n = insert_mid(ctx, length, pose_at, arg, njoints, n, m);
                split = true;
            }
            if (m > 0 && ok[m - 1] && s[m] - s[m - 1] > SWING_HAIR * length) {
                n = insert_mid(ctx, length, pose_at, arg, njoints, n, m - 1);
                split = true;
            }
            m = fastest_point(n, j);
            if (!split || fabs(g[m][j]) <= before * (1.0 + PEAK_RISE)) { break; }
        }
    }
    return n;
}

/* the most the rate of every joint changes per unit of parameter on
   either side of a point, how much it can bulge past the points on
   either side, and the cap each point sets */
static double h[CAP_POINTS][KINEMATICS_USER_MAX_JOINTS];
static double bulge[CAP_POINTS][KINEMATICS_USER_MAX_JOINTS];
static double local[CAP_POINTS];

/* the caps the n points set, each its own and the segment's the lowest,
   and the first jump among them */
static void caps(const SegmentCapLimits *lim, double length, int n, int njoints,
                 SegmentCap *out)
{
    const double tiny = 1e-12;
    int k, j, prev;

    out->vel = SEGMENT_CAP_NONE;
    out->acc = SEGMENT_CAP_NONE;
    out->vel_joint = -1;
    out->acc_joint = -1;
    out->vel_at = 0.0;
    out->jump = 0;
    out->jump_at = 0.0;
    for (k = 0; k < n; k++) {
        local[k] = SEGMENT_CAP_NONE;
        for (j = 0; j < njoints; j++) {
            h[k][j] = 0.0;
            bulge[k][j] = 0.0;
        }
    }

    /* how far the rate can rise between two points: the parabola through
       three in a row bulges by a quarter of how far the middle one is off
       the chord of the outer two, and a peak between points is covered by
       charging that to all three */
    for (k = 1; k + 1 < n; k++) {
        if (!ok[k - 1] || !ok[k] || !ok[k + 1]) { continue; }
        double w = (s[k] - s[k - 1]) / (s[k + 1] - s[k - 1]);
        for (j = 0; j < njoints; j++) {
            double chord = g[k - 1][j] + w * (g[k + 1][j] - g[k - 1][j]);
            double b = fabs(chord - g[k][j]) / 4.0;
            if (b > bulge[k][j]) { bulge[k][j] = b; }
            if (b > bulge[k - 1][j]) { bulge[k - 1][j] = b; }
            if (b > bulge[k + 1][j]) { bulge[k + 1][j] = b; }
        }
    }

    /* the joint velocity limits.  What a joint moves between neighbours
       over the stretch is a reading of its rate too, and the larger one
       is taken */
    for (k = 0; k < n; k++) {
        if (!ok[k]) { continue; }
        for (j = 0; j < njoints; j++) {
            double rate = fabs(g[k][j]);
            if (k > 0 && ok[k - 1] && swing_excess(k - 1, k, j) <= 0.0) {
                rate = fmax(rate, fabs(q[k][j] - q[k - 1][j]) / (s[k] - s[k - 1]));
            }
            if (k + 1 < n && ok[k + 1] && swing_excess(k, k + 1, j) <= 0.0) {
                rate = fmax(rate, fabs(q[k + 1][j] - q[k][j]) / (s[k + 1] - s[k]));
            }
            rate += bulge[k][j];
            if (rate > tiny && lim->vel[j] / rate < local[k]) { local[k] = lim->vel[j] / rate; }
            if (rate > tiny && lim->vel[j] / rate < out->vel) {
                out->vel = lim->vel[j] / rate;
                out->vel_joint = j;
                out->vel_at = s[k] / length;
            }
        }
    }

    /* a joint still moving between two points further than their rates
       account for jumps there: it has to cover the move while the path
       covers the stretch between them */
    for (k = 0; k + 1 < n; k++) {
        double ds = s[k + 1] - s[k];
        bool jumps = false;
        if (!ok[k] || !ok[k + 1]) { continue; }
        for (j = 0; j < njoints; j++) {
            double moved = fabs(q[k + 1][j] - q[k][j]);
            double cap;
            if (swing_excess(k, k + 1, j) <= 0.0 || moved < tiny) { continue; }
            cap = lim->vel[j] * ds / moved;
            if (cap < local[k]) { local[k] = cap; }
            if (cap < out->vel) {
                out->vel = cap;
                out->vel_joint = j;
                out->vel_at = s[k] / length;
            }
            if (ds <= SWING_HAIR * length) { jumps = true; }
        }
        if (jumps && !out->jump) {
            out->jump = 1;
            out->jump_at = s[k] / length;
            for (j = 0; j < njoints; j++) {
                out->jump_joints[j] = swing_excess(k, k + 1, j) > 0.0 ? q[k + 1][j] : q[k][j];
            }
        }
    }

    /* how the rates change along the segment, read between neighbours
       and charged to both */
    for (prev = -1, k = 0; k < n; k++) {
        if (!ok[k]) { continue; }
        if (prev >= 0) {
            for (j = 0; j < njoints; j++) {
                double dh = fabs(g[k][j] - g[prev][j]) / (s[k] - s[prev]);
                if (dh > h[k][j]) { h[k][j] = dh; }
                if (dh > h[prev][j]) { h[prev][j] = dh; }
            }
        }
        prev = k;
    }

    /* the changing rate at the capped velocity takes at most half a
       joint's acceleration budget */
    for (k = 0; k < n; k++) {
        if (!ok[k]) { continue; }
        for (j = 0; j < njoints; j++) {
            if (h[k][j] > tiny) {
                double cap = sqrt(lim->acc[j] / (2.0 * h[k][j]));
                if (cap < local[k]) { local[k] = cap; }
                if (cap < out->vel) {
                    out->vel = cap;
                    out->vel_joint = j;
                    out->vel_at = s[k] / length;
                }
            }
        }
    }

    /* the joint acceleration limits, less what the changing rate takes */
    for (k = 0; k < n; k++) {
        if (!ok[k]) { continue; }
        for (j = 0; j < njoints; j++) {
            double rate = fabs(g[k][j]) + bulge[k][j];
            if (rate > tiny) {
                double cap = (lim->acc[j] - h[k][j] * out->vel * out->vel) / rate;
                if (cap < out->acc) {
                    out->acc = cap;
                    out->acc_joint = j;
                }
            }
        }
    }

}

/* Read the inverse between neighbours whose caps are further apart than
   a stretch may hold, below the velocity the move would run at anyway,
   so that the caps are known as they rise away from the slowest point. */
static int grade(KinematicsUserContext *ctx, const SegmentCapLimits *lim,
                 double length, SegmentPoseFn pose_at, void *arg, int njoints,
                 int n, double free_vel, SegmentCap *out)
{
    int added, k;

    for (added = 0; added < GRADE_POINTS && n < CAP_POINTS && !out->jump; added++) {
        double worst = GRADE_STEP;
        int at = -1;
        for (k = 0; k + 1 < n; k++) {
            double a = fmin(local[k], free_vel), b = fmin(local[k + 1], free_vel);
            if (!ok[k] || !ok[k + 1] || s[k + 1] - s[k] < 2.0 * GRADE_HAIR * length) { continue; }
            if (fmax(a, b) > worst * fmin(a, b)) {
                worst = fmax(a, b) / fmin(a, b);
                at = k;
            }
        }
        if (at < 0) { break; }
        n = insert_mid(ctx, length, pose_at, arg, njoints, n, at);
        caps(lim, length, n, njoints, out);
    }
    return n;
}

/* Where to cut the segment: a stretch runs on while its points cap it
   within a factor of each other, a wider one where that makes more
   stretches than there is room for. */
static void cuts(double length, int n, double free_vel, SegmentCap *out)
{
    double run = GRADE_RUN;

    do {
        double lo = 0.0, hi = 0.0, start = 0.0;
        int k, last = -1;
        bool full = false;
        out->cuts = 0;
        for (k = 0; k < n && !full; k++) {
            double cap = fmin(local[k], free_vel);
            if (!ok[k]) { continue; }
            /* the stretch ends at the point before, which starts the next */
            if (last >= 0 && fmax(hi, cap) > run * fmin(lo, cap)
                && s[last] - start > GRADE_HAIR * length
                && length - s[last] > GRADE_HAIR * length) {
                if (out->cuts < SEGMENT_CAP_MAX_CUTS) {
                    out->cut_at[out->cuts++] = s[last] / length;
                } else {
                    full = true;
                }
                start = s[last];
                lo = hi = fmin(local[last], free_vel);
            }
            lo = last < 0 ? cap : fmin(lo, cap);
            hi = last < 0 ? cap : fmax(hi, cap);
            last = k;
        }
        if (!full) { break; }
        run *= 1.5;
    } while (run < SEGMENT_CAP_NONE);
}

/* a swing is worth following by the joint's angle over this much of it */
static const double WARP_LEAST = 1.0;

/* the first point from m, going by step, where joint j is no faster than
   a share of its rate at m; -1 for none */
static int slower_point(int n, int j, int m, int step, double share)
{
    for (int k = m + step; k >= 0 && k < n; k += step) {
        if (ok[k] && fabs(g[k][j]) <= share * fabs(g[m][j])) { return k; }
    }
    return -1;
}

/* A joint that swings beside a pole turns as the arctangent of the path
   parameter: fast over a width at the middle, half a turn in all.  Read
   by the angle of that arctangent instead, the joint turns evenly and
   the other joints hardly move, until far enough out that they set the
   pace again.  Where the joint that sets the cap peaks so, find the
   middle and the width, and the stretch round the peak over which the
   points allow the path more velocity read by the angle than by the
   parameter.  The inverse of such a rate is a parabola in the parameter:
   the middle and the width are those of the one through the peak and a
   point where the rate is half of it either side, or half and a quarter
   on the one side there is, where the segment starts or ends in the
   swing. */
static void warp(const SegmentCapLimits *lim, double length, int n, int njoints,
                 double free_vel, SegmentCap *out)
{
    static double s_kept[CAP_POINTS], local_kept[CAP_POINTS], grow[CAP_POINTS];
    static double g_kept[CAP_POINTS][KINEMATICS_USER_MAX_JOINTS];
    SegmentCap read;
    int j = out->vel_joint, m = fastest_point(n, j);
    int p[3], k, i, lo, hi;
    double u[3], a, b, mid, width, from, to;

    if (m < 0 || local[m] >= free_vel) { return; }
    p[0] = slower_point(n, j, m, -1, 0.5);
    p[1] = m;
    p[2] = slower_point(n, j, m, 1, 0.5);
    if (p[0] < 0 && p[2] >= 0) {
        p[0] = m;
        p[1] = p[2];
        p[2] = slower_point(n, j, m, 1, 0.25);
    } else if (p[2] < 0 && p[0] >= 0) {
        p[2] = m;
        p[1] = p[0];
        p[0] = slower_point(n, j, m, -1, 0.25);
    }
    if (p[0] < 0 || p[2] < 0 || p[0] == p[1] || p[1] == p[2]) { return; }
    for (i = 0; i < 3; i++) {
        if (fabs(g[p[i]][j]) <= 0.0) { return; }
        u[i] = 1.0 / fabs(g[p[i]][j]);
    }
    b = (u[1] - u[0]) / (s[p[1]] - s[p[0]]);
    a = ((u[2] - u[1]) / (s[p[2]] - s[p[1]]) - b) / (s[p[2]] - s[p[0]]);
    if (!(a > 0.0)) { return; }
    /* u = a (s - mid)^2 + a width^2 */
    mid = 0.5 * (s[p[0]] + s[p[1]] - b / a);
    width = (u[0] - a * (s[p[0]] - mid) * (s[p[0]] - mid)) / a;
    if (!(width > 0.0)) { return; }
    width = sqrt(width);

    /* the same points read by the angle: where each is, and every rate
       per unit of it */
    for (k = 0; k < n; k++) {
        double x = (s[k] - mid) / width;
        s_kept[k] = s[k];
        local_kept[k] = local[k];
        grow[k] = width * (1.0 + x * x);
        s[k] = atan(x);
        for (i = 0; i < njoints; i++) {
            g_kept[k][i] = g[k][i];
            g[k][i] *= grow[k];
        }
    }
    caps(lim, s[n - 1] - s[0], n, njoints, &read);
    for (lo = m; lo > 0 && ok[lo - 1] && local_kept[lo - 1] < free_vel
                 && local[lo - 1] * grow[lo - 1] > local_kept[lo - 1]; lo--) {}
    for (hi = m; hi + 1 < n && ok[hi + 1] && local_kept[hi + 1] < free_vel
                 && local[hi + 1] * grow[hi + 1] > local_kept[hi + 1]; hi++) {}
    from = s[lo];
    to = s[hi];
    for (k = 0; k < n; k++) {
        s[k] = s_kept[k];
        local[k] = local_kept[k];
        for (i = 0; i < njoints; i++) { g[k][i] = g_kept[k][i]; }
    }
    /* The path is as fast per unit of the angle's progress as along the
       plain segment at the angle it is matched at.  Inside the segment the
       stretch is taken as far one side of the middle as the other, so
       that it is matched where it starts and where it ends; one that
       starts or ends with the segment is matched at its other end, and
       the segment stops there anyway. */
    out->warp_lo = s[lo] / length;
    out->warp_hi = s[hi] / length;
    if (lo > 0 && hi < n - 1) {
        double reach = fmin(-from, to);
        if (reach <= 0.0) { return; }
        from = -reach;
        to = reach;
        out->warp_match = reach;
        out->warp_lo = (mid - width * tan(reach)) / length;
        out->warp_hi = (mid + width * tan(reach)) / length;
    } else if (lo > 0) {
        out->warp_match = from;
        out->warp_hi = 1.0;
    } else if (hi < n - 1) {
        out->warp_match = to;
        out->warp_lo = 0.0;
    } else {
        out->warp_match = fabs(from) > fabs(to) ? from : to;
        out->warp_lo = 0.0;
        out->warp_hi = 1.0;
    }
    if (to - from < WARP_LEAST) { return; }
    out->warp = 1;
    out->warp_at = mid / length;
    out->warp_width = width / length;
    out->warp_from = from;
    out->warp_to = to;
}

int segmentCap(KinematicsUserContext *ctx, const SegmentCapLimits *lim,
               double length, int samples, SegmentPoseFn pose_at, void *arg,
               double *joints, SegmentCap *out, double free_vel)
{
    int K = samples < 2 ? 2 : samples;
    int njoints, n;
    int k, j, answered = 0;

    out->vel = SEGMENT_CAP_NONE;
    out->acc = SEGMENT_CAP_NONE;
    out->vel_joint = -1;
    out->acc_joint = -1;
    out->vel_at = 0.0;
    out->samples = 0;
    out->unanswered = 0;
    out->travel_joint = -1;
    out->travel_side = 0;
    out->travel_at = 0.0;
    out->travel_pos = 0.0;
    out->cuts = 0;
    out->warp = 0;
    out->warp_at = 0.0;
    out->warp_width = 0.0;
    out->warp_from = 0.0;
    out->warp_to = 0.0;
    out->warp_match = 0.0;
    out->warp_lo = 0.0;
    out->warp_hi = 0.0;
    out->jump = 0;
    out->jump_at = 0.0;
    if (!ctx || !lim || !pose_at || !joints || length <= 0.0) { return -1; }
    if (K > SEGMENT_CAP_MAX_SAMPLES) { K = SEGMENT_CAP_MAX_SAMPLES; }
    njoints = lim->joints;
    if (njoints > KINEMATICS_USER_MAX_JOINTS) { njoints = KINEMATICS_USER_MAX_JOINTS; }
    out->samples = K;

    for (k = 0; k < K; k++) {
        double f = (double)k / (double)(K - 1);

        s[k] = f * length;
        spaced[k] = length / (K - 1);
        /* the joints at the sample, seeded from the sample before so the
           whole segment stays on one solution branch, and their rates on
           that branch */
        ok[k] = sample_at(ctx, length, pose_at, arg, njoints, f, spaced[k], joints, g[k], &bent[k]);
        if (!ok[k]) {
            out->unanswered++;
            continue;
        }
        for (j = 0; j < njoints; j++) { q[k][j] = joints[j]; }
        answered++;
    }
    if (!answered) { return -1; }
    n = refine(ctx, lim, length, pose_at, arg, njoints, K);
    /* a jump at the very end is the next segment's, which starts on this
       side of it: the point past it is left out, and the joints handed on
       are from before it */
    if (n > 2 && ok[n - 2] && ok[n - 1] && s[n - 1] - s[n - 2] <= SWING_HAIR * length
        && swing_between(n - 2, n - 1, njoints, NULL, NULL)) {
        n--;
    }
    caps(lim, length, n, njoints, out);
    /* only for a segment that is to be cut */
    if (free_vel < SEGMENT_CAP_NONE) {
        n = grade(ctx, lim, length, pose_at, arg, njoints, n, free_vel, out);
        if (out->vel_joint >= 0 && !out->jump) {
            cuts(length, n, free_vel, out);
            warp(lim, length, n, njoints, free_vel, out);
        }
    }

    /* the joints at the end, or the last point the module answered at */
    for (k = n - 1; k > 0 && !ok[k]; k--) {}
    for (j = 0; j < njoints; j++) { joints[j] = q[k][j]; }

    /* and the travel, on the same points */
    travel(ctx, lim, length, n, pose_at, arg, njoints, out);
    return 0;
} // segmentCap()

void segmentLinePose(double f, EmcPose *pose, void *arg)
{
    const SegmentLine *line = (const SegmentLine *)arg;

    pose->tran.x = line->start.tran.x + f * (line->end.tran.x - line->start.tran.x);
    pose->tran.y = line->start.tran.y + f * (line->end.tran.y - line->start.tran.y);
    pose->tran.z = line->start.tran.z + f * (line->end.tran.z - line->start.tran.z);
    pose->a = line->start.a + f * (line->end.a - line->start.a);
    pose->b = line->start.b + f * (line->end.b - line->start.b);
    pose->c = line->start.c + f * (line->end.c - line->start.c);
    pose->u = line->start.u + f * (line->end.u - line->start.u);
    pose->v = line->start.v + f * (line->end.v - line->start.v);
    pose->w = line->start.w + f * (line->end.w - line->start.w);
}

void segmentArcPose(double f, EmcPose *pose, void *arg)
{
    const SegmentArc *arc = (const SegmentArc *)arg;
    PmCartesian p;

    segmentLinePose(f, pose, (void *)&arc->ends);
    if (arc->line) { return; }
    pmCirclePoint(&arc->circle, f * arc->circle.angle, &p);
    pose->tran.x = arc->scale * p.x;
    pose->tran.y = arc->scale * p.y;
    pose->tran.z = arc->scale * p.z;
}

int segmentSamples(const EmcPose *start, const EmcPose *end, double sweep_deg,
                   unsigned angular)
{
    const double turn[6] = {end->a - start->a, end->b - start->b, end->c - start->c,
                            end->u - start->u, end->v - start->v, end->w - start->w};
    double rot = 0.0;
    for (int n = 0; n < 6; n++) {
        if (angular & (1u << (n + 3))) { rot = fmax(rot, fabs(turn[n])); }
    }
    double lin = sqrt(pow(end->tran.x - start->tran.x, 2) + pow(end->tran.y - start->tran.y, 2)
                      + pow(end->tran.z - start->tran.z, 2));
    int n = 3 + (int)ceil(rot / 10.0) + (int)ceil(lin / 50.0) + (int)ceil(sweep_deg / 10.0);

    return n > SEGMENT_CAP_MAX_SAMPLES ? SEGMENT_CAP_MAX_SAMPLES : n;
}

} // namespace motion_planning
