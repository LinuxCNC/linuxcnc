/********************************************************************
 * Description: kinematics_user.c
 *   Non-RT loader for kinematics modules
 *
 * Loads a kinematics .so with dlopen, asks it to describe itself through
 * kinsDescribe(), and evaluates its kinematics through the parameter
 * block (see kins_module.h).  The block is filled from HAL: the RT
 * instance's own pins, read by name whenever the block is refreshed, so
 * the values are the live ones and nothing is made in HAL to get at them.
 * The tool is
 * the caller's where it has given one, since a planner knows what a
 * segment runs under better than the machine does; otherwise it comes
 * from motion's own tooloffset pins where motion is loaded, so that the
 * tool the module sees is the one motion has, whether or not the config
 * netted it to the module's pin.
 *
 * A module exporting no kinsDescribe() is not an error; the context comes
 * back flagged rt_only and answers nothing.
 *
 * Author: LinuxCNC
 * License: GPL Version 2
 * System: Linux
 *
 * Copyright (c) 2024 All rights reserved.
 ********************************************************************/

#include <kinematics_user.h>
#include <ctype.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "config.h"  /* EMC2_RTLIB_DIR, MODULE_EXT */

typedef int (*kins_describe_fn)(const char *coordinates, const char *sparm,
                                kins_module_info *info);

#define MAX_PINS (KINS_MAX_PARAMS + AXIS_COUNT)

struct KinematicsUserContext {
    int initialized;
    int rt_only;               /* 1 if the module exports no kinsDescribe() */
    KINEMATICS_TYPE kins_type;
    void *rt_handle;           /* dlopen handle */
    void *core_handle;         /* the core module it takes shared code from */
    kins_module_info info;
    kins_params params;
    kins_scratch scratch;
    int ktype;                 /* kinematics type being evaluated */
    int num_joints;
    char module_name[64];
    int comp_id;               /* the caller's component, which has HAL mapped */
    char pin_name[MAX_PINS][HAL_NAME_LEN + 1]; /* the RT instance's pins read here */
    int num_pins;
    int pin_of_param[KINS_MAX_PARAMS];   /* -1 if not read */
    int pin_of_tool[AXIS_COUNT];         /* motion.tooloffset.*, -1 if absent */
    int tool_param;                      /* the table's tool entry, -1 if none */
    int warned_tool;
    EmcPose caller_tool;                 /* from kinematicsUserSetTool() */
    int have_caller_tool;
    double motion_tool[AXIS_COUNT];      /* motion.tooloffset.*, as last read */
    int have_motion_tool;
    int hold;                            /* kinematicsUserHoldPins() */
    int held;                            /* and the pins read since */
    double last_joints[EMCMOT_MAX_JOINTS]; /* what the last inverse found */
};

/* ========================================================================
 * Pin reading
 * ======================================================================== */

/* The block is read from the RT instance's own pins by name at every
   refresh, so a pin netted later reads its signal; nothing is made in HAL
   to get at them. */
static int pin_value(const char *pin_name, hal_type_t type, double *out)
{
    hal_query_t q;

    memset(&q, 0, sizeof(q));
    q.name    = pin_name;
    q.qtype   = HAL_QTYPE_PIN;
    q.pp.type = type;
    if (hal_get_p(&q, NULL, NULL) != 0) return -1;
    switch (type) {
        case HAL_BOOL: *out = q.pp.value.b ? 1.0 : 0.0; break;
        case HAL_SINT: *out = q.pp.value.s; break;
        case HAL_UINT: *out = q.pp.value.u; break;
        default:      *out = q.pp.value.r; break;
    }
    return 0;
}

/* Does a pin of this name exist?  Silent: absence is an answer, not an error. */
static int pin_exists(const char *pin_name)
{
    hal_query_t q;
    memset(&q, 0, sizeof(q));
    q.name  = pin_name;
    q.qtype = HAL_QTYPE_PIN;
    return hal_getref_p(&q) == 0;
}

/* Note pin_name for reading, once it has answered with the type; returns
   its index, or -1. */
static int note_pin(KinematicsUserContext *ctx, const char *pin_name,
                    hal_type_t type)
{
    double value;

    if (pin_value(pin_name, type, &value) != 0) {
        fprintf(stderr, "kinematicsUserInit: no pin '%s' of the type expected\n",
                pin_name);
        return -1;
    }
    if (ctx->num_pins >= MAX_PINS) {
        fprintf(stderr, "kinematicsUserInit: too many pins to read\n");
        return -1;
    }
    snprintf(ctx->pin_name[ctx->num_pins], sizeof(ctx->pin_name[0]), "%s", pin_name);
    return ctx->num_pins++;
}

static hal_type_t hal_type_of(kins_param_type t)
{
    switch (t) {
        case KINS_PARAM_BOOL: return HAL_BOOL;
        case KINS_PARAM_SINT: return HAL_SINT;
        case KINS_PARAM_UINT: return HAL_UINT;
        default:              return HAL_REAL;
    }
}

/* Note every input of the table, and motion's tool where motion is there. */
static int note_all(KinematicsUserContext *ctx)
{
    static const char letter[AXIS_COUNT] = { 'x','y','z','a','b','c','u','v','w' };
    char name[HAL_NAME_LEN + 1];
    int i;

    for (i = 0; i < KINS_MAX_PARAMS; i++) ctx->pin_of_param[i] = -1;
    for (i = 0; i < AXIS_COUNT; i++) ctx->pin_of_tool[i] = -1;
    ctx->tool_param = -1;

    for (i = 0; i < ctx->info.nparams; i++) {
        const kins_param_desc *d = &ctx->info.params[i];
        if (d->dir == KINS_OUT) continue;
        if (d->tool) ctx->tool_param = i;
        snprintf(name, sizeof(name), "%s.%s", ctx->info.halprefix, d->name);
        ctx->pin_of_param[i] = note_pin(ctx, name, hal_type_of(d->type));
        if (ctx->pin_of_param[i] < 0) return -1;
    }

    /* motion publishes the tool it applies; take it from there when it is
       loaded, so the module sees the tool whether or not the config netted
       it through.  Under halrun with the module alone there is no motion,
       and the module's own tool entry is all there is. */
    for (i = 0; i < AXIS_COUNT; i++) {
        snprintf(name, sizeof(name), "motion.tooloffset.%c", letter[i]);
        if (!pin_exists(name)) continue;
        ctx->pin_of_tool[i] = note_pin(ctx, name, HAL_REAL);
        if (ctx->pin_of_tool[i] < 0) return -1;
    }
    return 0;
}

/* The block sees the pins as they are now, and the tool of whoever
   knows it best: the caller, then motion, then the module's own pin.
   Held, it sees the pins as they read when the hold began. */
static void refresh(KinematicsUserContext *ctx)
{
    int i;
    int fresh = !ctx->hold || !ctx->held;

    /* a pin that stops answering, its module unloaded, keeps its last value */
    for (i = 0; fresh && i < ctx->info.nparams; i++) {
        int c = ctx->pin_of_param[i];
        double value;
        if (c < 0) continue;
        if (pin_value(ctx->pin_name[c], hal_type_of(ctx->info.params[i].type), &value) == 0) {
            ctx->params.geometry[i] = value;
        }
    }
    if (ctx->tool_param >= 0) {
        ctx->params.tool.tran.z = ctx->params.geometry[ctx->tool_param];
    }

    if (ctx->have_caller_tool) {
        ctx->params.tool = ctx->caller_tool;
        if (ctx->tool_param >= 0) {
            ctx->params.geometry[ctx->tool_param] = ctx->caller_tool.tran.z;
        }
        ctx->held = ctx->hold;
        return;
    }

    if (fresh) {
        ctx->have_motion_tool = 0;
        for (i = 0; i < AXIS_COUNT; i++) {
            int c = ctx->pin_of_tool[i];
            ctx->motion_tool[i] = 0.0;
            if (c < 0) continue;
            if (pin_value(ctx->pin_name[c], HAL_REAL, &ctx->motion_tool[i]) != 0) continue;
            ctx->have_motion_tool = 1;
        }
    }
    ctx->held = ctx->hold;
    if (!ctx->have_motion_tool) return;

    /* the module's pin and motion disagree: the config lost the tool
       somewhere between them.  Say so once; motion's value is the one
       being cut with.  A pin nobody set reads zero, which is not a
       disagreement. */
    if (ctx->tool_param >= 0 && !ctx->warned_tool
        && ctx->params.geometry[ctx->tool_param] != 0.0
        && fabs(ctx->motion_tool[AXIS_Z] - ctx->params.geometry[ctx->tool_param]) > 1e-9) {
        fprintf(stderr,
                "kinematics_user: %s.%s is %.6g but motion.tooloffset.z is %.6g;"
                " using motion's value\n",
                ctx->info.halprefix, ctx->info.params[ctx->tool_param].name,
                ctx->params.geometry[ctx->tool_param], ctx->motion_tool[AXIS_Z]);
        ctx->warned_tool = 1;
    }
    for (i = 0; i < AXIS_COUNT; i++) emcPoseSetAxis(&ctx->params.tool, i, ctx->motion_tool[i]);
    if (ctx->tool_param >= 0) {
        ctx->params.geometry[ctx->tool_param] = ctx->motion_tool[AXIS_Z];
    }
}

/* ========================================================================
 * Module loading
 * ======================================================================== */

/* The core module a module built out of tree takes the shared kinematics
   code from, named by what its dynamic symbols leave undefined; NULL for a
   module that needs none.  Read from the file, since a lazily loaded
   module cannot be asked what it has not yet bound. */
static const char *module_core(const char *path)
{
    const char *core = NULL;
    FILE *f;
    long size;
    unsigned char *buf;
    const ElfW(Ehdr) *eh;
    const ElfW(Shdr) *sh;
    int i;

    f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        return NULL;
    }
    buf = malloc(size);
    if (!buf || fread(buf, 1, size, f) != (size_t)size) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);

    eh = (const ElfW(Ehdr) *)buf;
    if ((size_t)size < sizeof(*eh) || memcmp(eh->e_ident, ELFMAG, SELFMAG)
        || eh->e_shoff + (size_t)eh->e_shnum * sizeof(ElfW(Shdr)) > (size_t)size) {
        free(buf);
        return NULL;
    }
    sh = (const ElfW(Shdr) *)(buf + eh->e_shoff);
    for (i = 0; i < eh->e_shnum && !core; i++) {
        const ElfW(Sym) *sym;
        const char *names;
        size_t n, k;
        if (sh[i].sh_type != SHT_DYNSYM || sh[i].sh_link >= eh->e_shnum) continue;
        if (sh[i].sh_offset + sh[i].sh_size > (size_t)size
            || sh[sh[i].sh_link].sh_offset + sh[sh[i].sh_link].sh_size > (size_t)size) break;
        sym = (const ElfW(Sym) *)(buf + sh[i].sh_offset);
        names = (const char *)(buf + sh[sh[i].sh_link].sh_offset);
        n = sh[i].sh_size / sizeof(ElfW(Sym));
        for (k = 0; k < n && !core; k++) {
            const char *name;
            if (sym[k].st_shndx != SHN_UNDEF
                || sym[k].st_name >= sh[sh[i].sh_link].sh_size) continue;
            name = names + sym[k].st_name;
            if (!strcmp(name, "switchkinsInit")) core = "switchkins_core";
            else if (!strcmp(name, "kinsSingleInit")) core = "kins_single_core";
        }
    }
    free(buf);
    return core;
}

static void unload_module(KinematicsUserContext *ctx)
{
    if (ctx->rt_handle) dlclose(ctx->rt_handle);
    if (ctx->core_handle) dlclose(ctx->core_handle);
    ctx->rt_handle = NULL;
    ctx->core_handle = NULL;
}

static int load_module(KinematicsUserContext *ctx,
                       const char *module_name,
                       const char *coordinates,
                       const char *sparm)
{
    char module_path[512];
    void *handle, *hal_lib;
    const char *core;
    kins_describe_fn describe;

    snprintf(module_path, sizeof(module_path),
             "%s/%s%s", EMC2_RTLIB_DIR, module_name, MODULE_EXT);

    /* A module calls rtapi_print() and the rest of the HAL library, and a
       program holding that library under a shared object of its own (a GUI
       holds it under the interpreter it loaded) keeps those symbols out of
       the scope a module resolves against: the module loads and then dies
       at the first call it cannot bind.  Failing here is not itself an
       error, since a program that links the library has them in reach. */
    hal_lib = dlopen("liblinuxcnchal.so.0", RTLD_LAZY | RTLD_GLOBAL);
    if (!hal_lib) {
        fprintf(stderr, "kinematicsUserInit: dlopen 'liblinuxcnchal.so.0':"
                " %s\n", dlerror());
    }

    /* A module built out of tree takes the shared kinematics code from
       switchkins_core or kins_single_core, as it does in RT; that core goes
       in scope for it and goes with it.  Only such a module brings a core
       in, so the core never stands in for code a module carries itself.
       The core goes first: the module takes data from it as well, the
       identity ops, and data binds as the module loads, lazily or not,
       where a program holding this library under a shared object of its
       own (a GUI again) has no other copy in scope. */
    core = module_core(module_path);
    if (core) {
        char core_path[512];
        snprintf(core_path, sizeof(core_path),
                 "%s/%s%s", EMC2_RTLIB_DIR, core, MODULE_EXT);
        ctx->core_handle = dlopen(core_path, RTLD_LAZY | RTLD_GLOBAL);
        if (!ctx->core_handle) {
            fprintf(stderr, "kinematicsUserInit: '%s' needs %s: %s\n",
                    module_name, core, dlerror());
            ctx->rt_only = 1;
            return -1;
        }
    }

    /* lazily: a halcompile component references hal_export_funct() and
       the rest of what its rtapi_app_main() needs, which only the realtime
       HAL library provides, and nothing here calls that main.  What is
       called, kinsDescribe() and the ops, resolves when it is called.  A
       module that does not load here at all is one only RT can run. */
    handle = dlopen(module_path, RTLD_LAZY | RTLD_LOCAL);
    if (!handle) {
        fprintf(stderr, "kinematicsUserInit: dlopen '%s': %s\n",
                module_path, dlerror());
        unload_module(ctx);
        ctx->rt_only = 1;
        return -1;
    }
    ctx->rt_handle = handle;

    describe = (kins_describe_fn)dlsym(handle, "kinsDescribe");
    if (!describe) {
        fprintf(stderr, "kinematicsUserInit: '%s' exports no kinsDescribe;"
                " it cannot be evaluated outside RT\n", module_name);
        unload_module(ctx);
        ctx->rt_only = 1;
        return -1;
    }

    if (describe(coordinates, sparm, &ctx->info) != 0) {
        fprintf(stderr, "kinematicsUserInit: kinsDescribe failed for '%s'\n",
                module_name);
        unload_module(ctx);
        ctx->rt_only = 1;
        return -1;
    }

    if (ctx->info.ntypes < 1 || !ctx->info.ops[0]) {
        fprintf(stderr, "kinematicsUserInit: '%s' has no type 0 in the"
                " parameter block form\n", module_name);
        unload_module(ctx);
        ctx->rt_only = 1;
        return -1;
    }

    if (kinsParamsInit(&ctx->params, &ctx->info, coordinates) != 0) {
        fprintf(stderr, "kinematicsUserInit: '%s' refuses coordinates '%s'\n",
                module_name, coordinates ? coordinates : "(default)");
        unload_module(ctx);
        ctx->rt_only = 1;
        return -1;
    }
    kinsScratchInit(&ctx->scratch);

    ctx->ktype = 0;
    ctx->kins_type = ctx->info.ops[0]->identity ? KINEMATICS_IDENTITY
                                                : KINEMATICS_BOTH;
    return 0;
}

/* ========================================================================
 * Public API
 * ======================================================================== */

KinematicsUserContext* kinematicsUserInitSparm(const char* kins_type,
                                               int num_joints,
                                               const char* coordinates,
                                               const char* sparm,
                                               int comp_id,
                                               const char* prefix)
{
    KinematicsUserContext *ctx;

    if (!kins_type || num_joints < 1 || num_joints > KINEMATICS_USER_MAX_JOINTS
        || comp_id < 0 || !prefix) {
        fprintf(stderr, "kinematicsUserInit: invalid arguments\n");
        return NULL;
    }

    ctx = (KinematicsUserContext *)calloc(1, sizeof(KinematicsUserContext));
    if (!ctx) return NULL;

    ctx->num_joints = num_joints;
    ctx->comp_id    = comp_id;
    (void)prefix;
    strncpy(ctx->module_name, kins_type, sizeof(ctx->module_name) - 1);

    if (load_module(ctx, kins_type, coordinates, sparm) == 0) {
        if (note_all(ctx) != 0) {
            fprintf(stderr, "kinematicsUserInit: cannot read the pins of '%s'\n",
                    kins_type);
            ctx->rt_only = 1;
        }
    }

    ctx->initialized = 1;
    return ctx;
}

KinematicsUserContext* kinematicsUserInit(const char* kins_type,
                                          int num_joints,
                                          const char* coordinates,
                                          int comp_id,
                                          const char* prefix)
{
    return kinematicsUserInitSparm(kins_type, num_joints, coordinates, NULL,
                                   comp_id, prefix);
}

int kinematicsUserSetType(KinematicsUserContext* ctx, int ktype)
{
    if (!ctx || !ctx->initialized || ctx->rt_only) return -1;
    if (ktype < 0 || ktype >= ctx->info.ntypes || !ctx->info.ops[ktype]) {
        return -1;
    }
    ctx->ktype = ktype;
    ctx->params.ktype = ktype;
    kinsScratchInit(&ctx->scratch);
    ctx->kins_type = ctx->info.ops[ktype]->identity ? KINEMATICS_IDENTITY
                                                    : KINEMATICS_BOTH;
    return 0;
}

int kinematicsUserGetNumTypes(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized || ctx->rt_only) return 0;
    return ctx->info.ntypes;
}

int kinematicsUserSetTool(KinematicsUserContext* ctx, const EmcPose* tool)
{
    if (!ctx || !ctx->initialized || ctx->rt_only) return -1;
    if (tool) {
        ctx->caller_tool = *tool;
        ctx->have_caller_tool = 1;
    } else {
        ctx->have_caller_tool = 0;
        /* motion's tool, which a hold begun with the caller's never read */
        ctx->held = 0;
    }
    return 0;
}

int kinematicsUserHoldPins(KinematicsUserContext* ctx, int hold)
{
    if (!ctx || !ctx->initialized || ctx->rt_only) return -1;
    ctx->hold = hold != 0;
    ctx->held = 0;
    return 0;
}

int kinematicsUserInverse(KinematicsUserContext* ctx,
                          const EmcPose* world,
                          double* joints)
{
    KINEMATICS_INVERSE_FLAGS iflags = 0;
    KINEMATICS_FORWARD_FLAGS fflags = 0;
    double j[EMCMOT_MAX_JOINTS];
    int i;

    if (!ctx || !ctx->initialized || !world || !joints) return -1;
    if (ctx->rt_only) return -1;

    refresh(ctx);
    /* the joints go in as well as out: motion hands a module where the
       machine is, and some read that (a nutating head takes its rotary
       angles from it), so the caller's array is the seed */
    for (i = 0; i < EMCMOT_MAX_JOINTS; i++) {
        j[i] = (i < ctx->num_joints) ? joints[i] : 0.0;
    }
    if (kinsOpsInverse(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch,
                       world, j, &iflags, &fflags) != 0) {
        return -1;
    }
    for (i = 0; i < ctx->num_joints; i++) joints[i] = j[i];
    memcpy(ctx->last_joints, j, sizeof(ctx->last_joints));
    return 0;
}

int kinematicsUserForward(KinematicsUserContext* ctx,
                          const double* joints,
                          EmcPose* world)
{
    KINEMATICS_INVERSE_FLAGS iflags = 0;
    KINEMATICS_FORWARD_FLAGS fflags = 0;
    double j[EMCMOT_MAX_JOINTS];
    int i;

    if (!ctx || !ctx->initialized || !joints || !world) return -1;
    if (ctx->rt_only) return -1;

    refresh(ctx);
    for (i = 0; i < EMCMOT_MAX_JOINTS; i++) {
        j[i] = (i < ctx->num_joints) ? joints[i] : 0.0;
    }
    /* the caller's world is the seed, as motion hands every module its
       last pose: a forward that iterates starts from it, and one with two
       names for a pose, a rotary by any number of turns, takes the one
       nearest it */
    return kinsOpsForward(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch,
                          j, world, &fflags, &iflags);
}

int kinematicsUserJacobian(KinematicsUserContext* ctx,
                           const EmcPose* world,
                           double J[KINEMATICS_USER_MAX_JOINTS][AXIS_COUNT])
{
    KINEMATICS_INVERSE_FLAGS iflags = 0;
    KINEMATICS_FORWARD_FLAGS fflags = 0;
    double j[EMCMOT_MAX_JOINTS];

    if (!ctx || !ctx->initialized || !world || !J) return -1;
    if (ctx->rt_only) return -1;

    refresh(ctx);
    /* the joints at this pose, on the branch the last inverse was on */
    memcpy(j, ctx->last_joints, sizeof(j));
    if (kinsOpsInverse(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch,
                       world, j, &iflags, &fflags) != 0) {
        return -1;
    }
    return kinematicsUserJacobianAt(ctx, j, world, J);
}

int kinematicsUserJacobianAt(KinematicsUserContext* ctx,
                             const double* joints,
                             const EmcPose* world,
                             double J[KINEMATICS_USER_MAX_JOINTS][AXIS_COUNT])
{
    KINEMATICS_INVERSE_FLAGS iflags = 0;
    double jac[EMCMOT_MAX_JOINTS][EMCMOT_MAX_AXIS];
    double j[EMCMOT_MAX_JOINTS] = {0};
    int r, a;

    if (!ctx || !ctx->initialized || !joints || !world || !J) return -1;
    if (ctx->rt_only) return -1;

    refresh(ctx);
    for (r = 0; r < KINEMATICS_USER_MAX_JOINTS; r++) j[r] = joints[r];
    if (kinsOpsJacobian(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch,
                        j, world, jac, &iflags) != 0) {
        return -1;
    }
    for (r = 0; r < KINEMATICS_USER_MAX_JOINTS; r++) {
        for (a = 0; a < AXIS_COUNT; a++) J[r][a] = jac[r][a];
    }
    return 0;
}

int kinematicsUserIsIdentity(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized || ctx->rt_only) return 0;
    return ctx->info.ops[ctx->ktype]->identity;
}

int kinematicsUserPoseFrames(KinematicsUserContext* ctx)
{
    const kins_ops *ops;

    if (!ctx || !ctx->initialized || ctx->rt_only) return 0;
    ops = ctx->info.ops[ctx->ktype];
    return !ops->tool && ops->pose_tool;
}

int kinematicsUserGetNumJoints(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized) return 0;
    return ctx->num_joints;
}

KINEMATICS_TYPE kinematicsUserGetType(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized) return KINEMATICS_IDENTITY;
    return ctx->kins_type;
}

const char* kinematicsUserGetModuleName(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized) return "unknown";
    return ctx->module_name;
}

int kinematicsUserRefreshParams(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized || ctx->rt_only) return -1;
    ctx->held = 0;
    refresh(ctx);
    return 0;
}

const kins_params* kinematicsUserParams(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized || ctx->rt_only) return NULL;
    refresh(ctx);
    return &ctx->params;
}

int kinematicsUserIsRtOnly(KinematicsUserContext* ctx)
{
    if (!ctx || !ctx->initialized) return 1;
    return ctx->rt_only;
}

/* ========================================================================
 * Frames and the tool frame inverse
 *
 * toolFrameSolve() drives a pair of frame functions that take joints alone,
 * the shape the RT modules export; the block form takes the parameters as
 * well.  The context the solver is running for is parked in a file static
 * for the duration of the call, which is fine for the single threaded
 * callers this has (the interpreter, a planner), and would not be for two
 * threads solving at once.
 * ======================================================================== */

static KinematicsUserContext *frame_ctx;

static int frame_work(const double *joint, PmRotationMatrix *rot,
                      const KINEMATICS_FORWARD_FLAGS *fflags)
{
    KinematicsUserContext *ctx = frame_ctx;
    return kinsOpsWorkFrame(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch, joint, rot, fflags);
}

static int frame_tool(const double *joint, PmRotationMatrix *rot,
                      const KINEMATICS_FORWARD_FLAGS *fflags)
{
    KinematicsUserContext *ctx = frame_ctx;
    return kinsOpsToolFrame(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch, joint, rot, fflags);
}

static void pad_joints(KinematicsUserContext *ctx, const double *in, double *out)
{
    int i;
    for (i = 0; i < EMCMOT_MAX_JOINTS; i++) {
        out[i] = (i < ctx->num_joints) ? in[i] : 0.0;
    }
}

int kinematicsUserWorkFrame(KinematicsUserContext* ctx, const double* joints,
                            PmRotationMatrix* rot)
{
    KINEMATICS_FORWARD_FLAGS fflags = 0;
    double j[EMCMOT_MAX_JOINTS];

    if (!ctx || !ctx->initialized || ctx->rt_only || !joints || !rot) return -1;
    refresh(ctx);
    pad_joints(ctx, joints, j);
    return kinsOpsWorkFrame(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch, j, rot, &fflags);
}

int kinematicsUserToolFrame(KinematicsUserContext* ctx, const double* joints,
                            PmRotationMatrix* rot)
{
    KINEMATICS_FORWARD_FLAGS fflags = 0;
    double j[EMCMOT_MAX_JOINTS];

    if (!ctx || !ctx->initialized || ctx->rt_only || !joints || !rot) return -1;
    refresh(ctx);
    pad_joints(ctx, joints, j);
    return kinsOpsToolFrame(ctx->info.ops[ctx->ktype], &ctx->params, &ctx->scratch, j, rot, &fflags);
}

/* ------------------------------------------------------------------------
 * The orientation on a type with pose frames
 *
 * A parallel machine orients the tool with the angles of its pose, and no
 * joint of it turns anything.  So the solve runs over the letters that
 * orient, toolFrameSolve() unchanged with a letter where it expects a
 * joint, the rest of the pose held where the machine stands.
 * ------------------------------------------------------------------------ */

static struct {
    KinematicsUserContext *ctx;
    const kins_ops *ops;
    EmcPose at;                 // the pose the letters are set into
    int letter[3];              // axis numbers, 3 A to 8 W
    int n;
} by_letter;

static double *pose_axis(EmcPose *p, int a)
{
    switch (a) {
    case 0: return &p->tran.x;
    case 1: return &p->tran.y;
    case 2: return &p->tran.z;
    case 3: return &p->a;
    case 4: return &p->b;
    case 5: return &p->c;
    case 6: return &p->u;
    case 7: return &p->v;
    default: return &p->w;
    }
}

static void letters_pose(const double *v, EmcPose *pos)
{
    *pos = by_letter.at;
    for (int i = 0; i < by_letter.n; i++) { *pose_axis(pos, by_letter.letter[i]) = v[i]; }
}

static int letter_work(const double *v, PmRotationMatrix *rot,
                       const KINEMATICS_FORWARD_FLAGS *fflags)
{
    EmcPose pos;
    letters_pose(v, &pos);
    return kinsOpsWorkFrameAt(by_letter.ops, &by_letter.ctx->params, NULL, &pos, rot, fflags);
}

static int letter_tool(const double *v, PmRotationMatrix *rot,
                       const KINEMATICS_FORWARD_FLAGS *fflags)
{
    EmcPose pos;
    letters_pose(v, &pos);
    return kinsOpsToolFrameAt(by_letter.ops, &by_letter.ctx->params, NULL, &pos, rot, fflags);
}

// the tool frame in work coordinates at a pose
static int pose_in_work(const double *v, PmRotationMatrix *m)
{
    KINEMATICS_FORWARD_FLAGS fflags = 0;
    PmRotationMatrix w, t;

    if (letter_work(v, &w, &fflags) || letter_tool(v, &t, &fflags)) { return -1; }
    return toolFrameInWork(&w, &t, m);
}

// v turned about the unit axis k by the angle whose sine and cosine are given
static PmCartesian turn_about(const PmCartesian *k, double sn, double cs, const PmCartesian *v)
{
    const double along = k->x * v->x + k->y * v->y + k->z * v->z;
    PmCartesian r;

    r.x = v->x * cs + (k->y * v->z - k->z * v->y) * sn + k->x * along * (1.0 - cs);
    r.y = v->y * cs + (k->z * v->x - k->x * v->z) * sn + k->y * along * (1.0 - cs);
    r.z = v->z * cs + (k->x * v->y - k->y * v->x) * sn + k->z * along * (1.0 - cs);
    return r;
}

static int pose_frame_inverse(KinematicsUserContext *ctx,
                              const PmCartesian *axis_in_work,
                              const PmCartesian *x_in_work,
                              const double *seed,
                              double *solutions,
                              int max_solutions,
                              int *free_directions,
                              double *tool_spin)
{
    static const char letters[] = "XYZABCUVW";
    const kins_ops *ops = ctx->info.ops[ctx->ktype];
    double now[3], roots[TOOL_FRAME_MAX_SOLUTIONS * 3], dist[TOOL_FRAME_MAX_SOLUTIONS];
    double joints[TOOL_FRAME_MAX_SOLUTIONS][EMCMOT_MAX_JOINTS];
    double spins[TOOL_FRAME_MAX_SOLUTIONS];
    PmRotationMatrix m;
    PmCartesian z, x, k, *want_x = NULL;
    double len, sn, cs;
    int n, found, kept = 0;

    if (!axis_in_work || !solutions || max_solutions <= 0) return -1;
    n = ops->orient ? (int)strlen(ops->orient) : 0;
    if (n < 2 || n > 3) return -1;
    by_letter.ctx = ctx;
    by_letter.ops = ops;
    by_letter.n = n;
    for (int i = 0; i < n; i++) {
        const char *at = strchr(letters, toupper((unsigned char)ops->orient[i]));
        if (!at || at - letters < 3) return -1;
        by_letter.letter[i] = (int)(at - letters);
    }
    if (kinsOpsPoseOfJoints(ops, &ctx->params, &ctx->scratch, seed, &by_letter.at)) return -1;
    for (int i = 0; i < n; i++) { now[i] = *pose_axis(&by_letter.at, by_letter.letter[i]); }

    z = *axis_in_work;
    len = sqrt(z.x * z.x + z.y * z.y + z.z * z.z);
    if (len < 1e-12) return -1;
    z.x /= len; z.y /= len; z.z /= len;

    // three letters reach a whole frame, and the axis alone leaves the turn
    // about it to them: the shortest rotation from where the platform
    // stands, which turns nothing about the tool, names that turn
    if (n == 3) {
        if (pose_in_work(now, &m)) return -1;
        k.x = m.z.y * z.z - m.z.z * z.y;
        k.y = m.z.z * z.x - m.z.x * z.z;
        k.z = m.z.x * z.y - m.z.y * z.x;
        sn = sqrt(k.x * k.x + k.y * k.y + k.z * k.z);
        cs = m.z.x * z.x + m.z.y * z.y + m.z.z * z.z;
        if (sn > 1e-12) {
            k.x /= sn; k.y /= sn; k.z /= sn;
            x = turn_about(&k, sn, cs, &m.x);
        } else {
            // there already, or straight over, a half turn about x
            x = m.x;
        }
        want_x = &x;
    }

    found = toolFrameSolve(letter_work, letter_tool, n, &z, want_x, now, 0,
                           roots, TOOL_FRAME_MAX_SOLUTIONS, NULL, NULL);
    if (found <= 0) return found;

    // each root on the turn nearest where the machine stands, to joints;
    // roots that give the same joints are one place under other angles,
    // and the nearer angles name it
    for (int r = 0; r < found; r++) {
        KINEMATICS_INVERSE_FLAGS ifl = 0;
        KINEMATICS_FORWARD_FLAGS ffl = 0;
        double *v = &roots[r * 3], q[EMCMOT_MAX_JOINTS], d = 0.0;
        EmcPose pos;
        int same = -1;

        for (int i = 0; i < n; i++) {
            v[i] += 360.0 * floor((now[i] - v[i]) / 360.0 + 0.5);
            d += fabs(v[i] - now[i]);
        }
        letters_pose(v, &pos);
        pad_joints(ctx, seed, q);
        if (kinsOpsInverse(ops, &ctx->params, &ctx->scratch, &pos, q, &ifl, &ffl) != 0) continue;
        for (int o = 0; o < kept && same < 0; o++) {
            int all = 1;
            for (int j = 0; j < ctx->num_joints; j++) {
                if (fabs(joints[o][j] - q[j]) > 1e-9 * (1.0 + fabs(q[j]))) all = 0;
            }
            if (all) same = o;
        }
        if (same >= 0 && dist[same] <= d) continue;
        if (same < 0) {
            if (kept >= max_solutions) continue;
            same = kept++;
        }
        dist[same] = d;
        memcpy(joints[same], q, sizeof(q));
        spins[same] = 0.0;
        if (x_in_work && pose_in_work(v, &m) == 0) {
            spins[same] = atan2(m.y.x * x_in_work->x + m.y.y * x_in_work->y + m.y.z * x_in_work->z,
                                m.x.x * x_in_work->x + m.x.y * x_in_work->y + m.x.z * x_in_work->z);
        }
        // the letters of the pose these joints are, for the forward after
        roots[same * 3 + 0] = v[0];
        roots[same * 3 + 1] = v[1];
        roots[same * 3 + 2] = n > 2 ? v[2] : 0.0;
    }

    // nearest first, and its inverse the last answer, so a forward of its
    // joints starts from its pose
    for (int i = 1; i < kept; i++) {
        for (int j = i; j > 0 && dist[j - 1] > dist[j]; j--) {
            double t = dist[j]; dist[j] = dist[j - 1]; dist[j - 1] = t;
            t = spins[j]; spins[j] = spins[j - 1]; spins[j - 1] = t;
            for (int l = 0; l < 3; l++) {
                t = roots[j * 3 + l]; roots[j * 3 + l] = roots[(j - 1) * 3 + l]; roots[(j - 1) * 3 + l] = t;
            }
            for (int l = 0; l < EMCMOT_MAX_JOINTS; l++) {
                t = joints[j][l]; joints[j][l] = joints[j - 1][l]; joints[j - 1][l] = t;
            }
        }
    }
    if (kept > 0) {
        KINEMATICS_INVERSE_FLAGS ifl = 0;
        KINEMATICS_FORWARD_FLAGS ffl = 0;
        double q[EMCMOT_MAX_JOINTS];
        EmcPose pos;

        letters_pose(&roots[0], &pos);
        memcpy(q, joints[0], sizeof(q));
        kinsOpsInverse(ops, &ctx->params, &ctx->scratch, &pos, q, &ifl, &ffl);
    }

    // the joints place the axis; the turn about it that brings tool x to
    // the one asked for is the spin, as on a head, and with nowhere to put
    // it a request for x that needs one is not reached
    found = 0;
    for (int i = 0; i < kept; i++) {
        if (x_in_work && !tool_spin && fabs(spins[i]) > 1e-9) continue;
        for (int j = 0; j < ctx->num_joints; j++) {
            solutions[found * ctx->num_joints + j] = joints[i][j];
        }
        if (free_directions) free_directions[found] = 0;
        if (tool_spin) tool_spin[found] = spins[i];
        found++;
    }
    return found;
}

int kinematicsUserToolFrameInverse(KinematicsUserContext* ctx,
                                   const PmCartesian* axis_in_work,
                                   const PmCartesian* x_in_work,
                                   const double* seed,
                                   unsigned int held,
                                   double* solutions,
                                   int max_solutions,
                                   int* free_directions,
                                   double* tool_spin)
{
    double j[EMCMOT_MAX_JOINTS];
    int found;

    if (!ctx || !ctx->initialized || ctx->rt_only || !seed) return -1;
    if (kinematicsUserPoseFrames(ctx)) {
        refresh(ctx);
        pad_joints(ctx, seed, j);
        return pose_frame_inverse(ctx, axis_in_work, x_in_work, j, solutions,
                                  max_solutions, free_directions, tool_spin);
    }
    if (!ctx->info.ops[ctx->ktype]->work || !ctx->info.ops[ctx->ktype]->tool) return -1;
    refresh(ctx);
    pad_joints(ctx, seed, j);
    frame_ctx = ctx;
    found = toolFrameSolve(frame_work, frame_tool, ctx->num_joints,
                           axis_in_work, x_in_work, j, held,
                           solutions, max_solutions, free_directions, tool_spin);
    frame_ctx = NULL;
    return found;
}

int kinematicsUserWorkJoints(KinematicsUserContext* ctx, const double* seed,
                             unsigned int* mask)
{
    double j[EMCMOT_MAX_JOINTS];
    int r;

    if (!ctx || !ctx->initialized || ctx->rt_only || !seed || !mask) return -1;
    if (!ctx->info.ops[ctx->ktype]->work) return -1;
    refresh(ctx);
    pad_joints(ctx, seed, j);
    frame_ctx = ctx;
    r = toolFrameWorkJoints(frame_work, ctx->num_joints, j, mask);
    frame_ctx = NULL;
    return r;
}

int kinematicsUserOrientJoints(KinematicsUserContext* ctx, const double* seed,
                               int* primary, int* secondary)
{
    double j[EMCMOT_MAX_JOINTS];
    int r;

    if (!ctx || !ctx->initialized || ctx->rt_only || !seed || !primary || !secondary) return -1;
    if (!ctx->info.ops[ctx->ktype]->tool) return -1;
    refresh(ctx);
    pad_joints(ctx, seed, j);
    frame_ctx = ctx;
    r = toolFrameOrientJoints(frame_tool, ctx->num_joints, j, primary, secondary);
    frame_ctx = NULL;
    return r;
}

int kinematicsUserPoseJoint(KinematicsUserContext* ctx, const double* seed,
                            int* joint)
{
    double j[EMCMOT_MAX_JOINTS];
    unsigned int table_mask = 0, head_mask = 0;
    int primary = -1, secondary = -1, r = -1;

    if (!ctx || !ctx->initialized || ctx->rt_only || !seed || !joint) return -1;
    *joint = -1;
    if (!ctx->info.ops[ctx->ktype]->tool || !ctx->info.ops[ctx->ktype]->work) return -1;
    refresh(ctx);
    pad_joints(ctx, seed, j);
    frame_ctx = ctx;
    if (toolFrameWorkJoints(frame_work, ctx->num_joints, j, &table_mask) == 0
        && toolFrameWorkJoints(frame_tool, ctx->num_joints, j, &head_mask) == 0
        && !(table_mask & head_mask)) {
        int tables = __builtin_popcount(table_mask), heads = __builtin_popcount(head_mask);
        // the first rotary met going from the tool to the work; a table
        // behind two heads is the one Q0 holds still
        if (heads == 2) {
            r = toolFrameOrientJoints(frame_tool, ctx->num_joints, j, &primary, &secondary);
            *joint = secondary;
        } else if (heads == 1 && tables > 0) {
            *joint = __builtin_ctz(head_mask);
            r = 0;
        } else if (heads == 0 && tables == 2) {
            r = toolFrameOrientJoints(frame_work, ctx->num_joints, j, &primary, &secondary);
            *joint = primary;
        }
    }
    frame_ctx = NULL;
    if (r != 0) { *joint = -1; }
    return r;
}

// the letter of joint j: the principal one, else any that maps to it
static int joint_letter(const kins_params *p, int j)
{
    int a;

    for (a = 0; a < EMCMOT_MAX_AXIS; a++) {
        if (p->joint_of_axis[a] == j) { return a; }
    }
    for (a = 0; a < EMCMOT_MAX_AXIS; a++) {
        if (p->joints_of_axis[a] & (1u << j)) { return a; }
    }
    return -1;
}

int kinematicsUserOrientAxes(KinematicsUserContext* ctx, const double* seed,
                             int axes[3], int head[3])
{
    static const char letters[] = "XYZABCUVW";
    const kins_ops *ops;
    double j[EMCMOT_MAX_JOINTS];
    unsigned int table_mask = 0, head_mask = 0;
    int joints[2] = {-1, -1};
    int i, r = -1;

    if (!axes || !head) return -1;
    for (i = 0; i < 3; i++) { axes[i] = head[i] = -1; }
    if (!ctx || !ctx->initialized || ctx->rt_only || !seed) return -1;
    ops = ctx->info.ops[ctx->ktype];
    // a parallel machine orients with the letters of its pose, a head's
    if (!ops->tool && ops->pose_tool) {
        int n = ops->orient ? (int)strlen(ops->orient) : 0;
        if (n < 2 || n > 3) return -1;
        for (i = 0; i < n; i++) {
            const char *at = strchr(letters, toupper((unsigned char)ops->orient[i]));
            if (!at) {
                for (i = 0; i < 3; i++) { axes[i] = head[i] = -1; }
                return -1;
            }
            axes[i] = (int)(at - letters);
            head[i] = 1;
        }
        return n;
    }
    if (!ops->tool || !ops->work) return -1;
    refresh(ctx);
    pad_joints(ctx, seed, j);
    frame_ctx = ctx;
    if (toolFrameWorkJoints(frame_work, ctx->num_joints, j, &table_mask) == 0
        && toolFrameWorkJoints(frame_tool, ctx->num_joints, j, &head_mask) == 0
        && !(table_mask & head_mask)) {
        int tables = __builtin_popcount(table_mask), heads = __builtin_popcount(head_mask);
        if (heads == 2 && tables == 0) {
            r = toolFrameOrientJoints(frame_tool, ctx->num_joints, j, &joints[0], &joints[1]);
            head[0] = head[1] = 1;
        } else if (tables == 2 && heads == 0) {
            r = toolFrameOrientJoints(frame_work, ctx->num_joints, j, &joints[0], &joints[1]);
            head[0] = head[1] = 0;
        } else if (tables == 1 && heads == 1) {
            joints[0] = __builtin_ctz(table_mask);
            joints[1] = __builtin_ctz(head_mask);
            head[0] = 0;
            head[1] = 1;
            r = 0;
        } else if (tables + heads == 3) {
            // three rotaries: the tables first, each group in joint order
            int n = 0, jn;
            for (jn = 0; jn < ctx->num_joints; jn++) {
                if (table_mask & (1u << jn)) { axes[n] = jn; head[n++] = 0; }
            }
            for (jn = 0; jn < ctx->num_joints; jn++) {
                if (head_mask & (1u << jn)) { axes[n] = jn; head[n++] = 1; }
            }
            frame_ctx = NULL;
            for (n = 0; n < 3; n++) {
                if (ops->orient && strlen(ops->orient) >= 3) {
                    const char *at = strchr(letters, toupper((unsigned char)ops->orient[n]));
                    axes[n] = at ? (int)(at - letters) : -1;
                } else {
                    axes[n] = joint_letter(&ctx->params, axes[n]);
                }
            }
            if (axes[0] < 0 || axes[1] < 0 || axes[2] < 0) {
                for (i = 0; i < 3; i++) { axes[i] = head[i] = -1; }
                return -1;
            }
            return 3;
        } else if (heads > 3 && tables == 0) {
            // an arm: the wrist is one of many joints that turn the tool,
            // and the pose gives the orientation as A B C
            for (i = 0; i < 3; i++) { axes[i] = 3 + i; head[i] = 1; }
            frame_ctx = NULL;
            return 3;
        }
    }
    frame_ctx = NULL;
    for (i = 0; i < 2 && r == 0; i++) {
        if (ops->orient && ops->orient[0] && ops->orient[1]) {
            const char *at = strchr(letters, toupper((unsigned char)ops->orient[i]));
            axes[i] = at ? (int)(at - letters) : -1;
        } else {
            axes[i] = joint_letter(&ctx->params, joints[i]);
        }
        if (axes[i] < 0) { r = -1; }
    }
    if (r != 0) {
        axes[0] = axes[1] = head[0] = head[1] = -1;
        return -1;
    }
    return 2;
}

int kinematicsUserSplitString(const char* kinematics, char* module, char* coords,
                              char* sparm, size_t len)
{
    char buf[256], *tok, *save = NULL;

    if (!module || !coords || !sparm || len == 0) return -1;
    module[0] = coords[0] = sparm[0] = '\0';
    if (!kinematics) return -1;
    snprintf(buf, sizeof(buf), "%s", kinematics);
    for (tok = strtok_r(buf, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save)) {
        if (!module[0]) {
            snprintf(module, len, "%s", tok);
        } else if (!strncmp(tok, "coordinates=", 12)) {
            snprintf(coords, len, "%s", tok + 12);
        } else if (!strncmp(tok, "sparm=", 6)) {
            snprintf(sparm, len, "%s", tok + 6);
        }
        /* kinstype= and anything else is the RT loader's business */
    }
    return module[0] ? 0 : -1;
}

KinematicsUserContext* kinematicsUserInitString(const char* kinematics,
                                                int num_joints,
                                                int comp_id,
                                                const char* prefix)
{
    char module[64], coords[64], sparm[64];

    if (kinematicsUserSplitString(kinematics, module, coords, sparm, sizeof(module)) != 0) return NULL;
    return kinematicsUserInitSparm(module, num_joints,
                                   coords[0] ? coords : NULL,
                                   sparm[0] ? sparm : NULL,
                                   comp_id, prefix);
}

void kinematicsUserFree(KinematicsUserContext* ctx)
{
    if (!ctx) return;

    unload_module(ctx);
    free(ctx);
}

const KinematicsUserOps kinematicsUserOps = {
    kinematicsUserSetType,
    kinematicsUserSetTool,
    kinematicsUserInverse,
    kinematicsUserForward,
    kinematicsUserParams,
    kinematicsUserIsIdentity,
    kinematicsUserGetNumJoints,
    kinematicsUserWorkFrame,
    kinematicsUserToolFrame,
    kinematicsUserToolFrameInverse,
    kinematicsUserWorkJoints,
    kinematicsUserPoseJoint,
    toolFrameInWork,
    kinematicsUserFree,
    kinematicsUserGetNumTypes,
    kinematicsUserOrientAxes,
    kinematicsUserHoldPins,
    kinematicsUserPoseFrames,
};
