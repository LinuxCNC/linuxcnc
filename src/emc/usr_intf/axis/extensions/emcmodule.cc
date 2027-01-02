//    This is a component of AXIS, a front-end for LinuxCNC
//    Copyright 2004, 2005, 2006 Jeff Epler <jepler@unpythonic.net> and
//    Chris Radek <chris@timeguy.com>
//    Copyright 2026 B.Stultiens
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

#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <stdio.h>
#include <stdlib.h>
#include <structseq.h>
#include <pthread.h>
#include <structmember.h>
#include "config.h"
#include <rcs_status.hh>
#include <nml_intf/emc.hh>
#include <nml_intf/emc_nml.hh>
#include <nml_intf/debugflags.h>
#include <kinematics.h>
#include "config.h"
#include <inifile.hh>
#include "timeutil.hh"
#include <libnml/nml/nml_oi.hh>
#include <libnml/cms/cms.hh>
#include "libnml/rcs/rcs_print.hh"
#include <sys/types.h>
#include <unistd.h>

#include "tooldata/tooldata.hh"

#include <cmath>

#include <algorithm>
#include <vector>

using namespace linuxcnc;

#define LOCAL_SPINDLE_FORWARD (1)
#define LOCAL_SPINDLE_REVERSE (-1)
#define LOCAL_SPINDLE_OFF (0)
#define LOCAL_SPINDLE_INCREASE (10)
#define LOCAL_SPINDLE_DECREASE (11)
#define LOCAL_SPINDLE_CONSTANT (12)

#define LOCAL_MIST_ON (1)
#define LOCAL_MIST_OFF (0)

#define LOCAL_FLOOD_ON (1)
#define LOCAL_FLOOD_OFF (0)

#define LOCAL_BRAKE_ENGAGE (1)
#define LOCAL_BRAKE_RELEASE (0)

#define LOCAL_JOG_STOP (0)
#define LOCAL_JOG_CONTINUOUS (1)
#define LOCAL_JOG_INCREMENT (2)

#define LOCAL_AUTO_RUN (0)
#define LOCAL_AUTO_PAUSE (1)
#define LOCAL_AUTO_RESUME (2)
#define LOCAL_AUTO_STEP (3)
#define LOCAL_AUTO_REVERSE (4)
#define LOCAL_AUTO_FORWARD (5)

struct pyIniFile {
    PyObject_HEAD
    // The 'inifile' member is a pointer because we don't
    // have C++ constructor semantics here
    std::string *inifile;
};

struct pyStatChannel {
    PyObject_HEAD
    RCS_STAT_CHANNEL *c;
    EMC_STAT status;
};

struct pyCommandChannel {
    PyObject_HEAD
    RCS_CMD_CHANNEL *c;
    RCS_STAT_CHANNEL *s;
    int serial;
};

struct pyErrorChannel {
    PyObject_HEAD
    NML *c;
};

static PyObject *m = NULL, *error = NULL;

static int Ini_init(pyIniFile *self, PyObject *a, PyObject * /*k*/) {
    const char *inifile = NULL;
    if(!PyArg_ParseTuple(a, "s", &inifile)) return -1;

    if(!inifile)
        return -1;

    self->inifile = new std::string(inifile);

    IniFile ini(self->inifile); // Test open (will parse and cache the file)
    if (!ini) {
        PyErr_Format( error, "inifile.open(%s) failed", inifile);
        return -1;
    }
    return 0;
}

//
// PyBool linuxcnc.ini.hasvariable(string:section, string:variable [, int:num])
//
// Find [section]variable and return true if found. The 'section' may be an
// empty string and the first occurrence of 'variable' in any section is
// searched.
//
static PyObject *Ini_has_variable(pyIniFile *self, PyObject *args)
{
    const char *sect, *var;
    int num = 1;
    if(!PyArg_ParseTuple(args, "ss|i:hasvariable", &sect, &var, &num))
        return NULL;

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    return PyBool_FromLong((long)ini.hasVariable(num, var, sect));
}

//
// PyBool linuxcnc.ini.hassection(string:section)
//
// Find [section] and return true if found.
//
static PyObject *Ini_has_section(pyIniFile *self, PyObject *args)
{
    const char *sect;
    if(!PyArg_ParseTuple(args, "s:hassection", &sect))
        return NULL;

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    return PyBool_FromLong((long)ini.hasSection(sect));
}

//
// The prototype of PyArg_ParseTupleAndKeywords() was originally using char**
// for the keyword array. This is obviously problematic and was changed in 3.13
// to const. C++ will generate an error when demoting const to non-const
// pointers. We need to support multiple python versions and make this
// patchwork to support them all.
#if PY_VERSION_HEX >= 0x030d00f0	// 3.13
#define PARSE_KW_CONST const
#else
#define PARSE_KW_CONST
#endif

static PARSE_KW_CONST char kw_empty[] = "";
static PARSE_KW_CONST char kw_fallback[] = "fallback";
static PARSE_KW_CONST char *kw_eeefn[] = { kw_empty, kw_empty, kw_empty, kw_fallback, NULL };
static PARSE_KW_CONST char *kw_efn[]   = { kw_empty, kw_fallback, NULL };

#undef PARSE_KW_CONST

//
// PyBool|None linuxcnc.ini.getbool(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert it to boolean. Valid boolean values are
// (case insensitive) {true, yes, on, 1} and {false, no, off, 0}.
// The optional named argument fallback= defines the object to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_bool(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getbool", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findBool(num, var, sect))
        return PyBool_FromLong(*v);

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyLong|None linuxcnc.ini.getsint(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert it to a signed integer.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_sint(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getsint", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findSInt(num, var, sect))
        return PyLong_FromLongLong(*v);

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyLong|None linuxcnc.ini.getuint(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert it to an unsigned integer.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_uint(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getuint", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findUInt(num, var, sect))
        return PyLong_FromUnsignedLongLong(*v);

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyFloat|None linuxcnc.ini.getreal(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert it to an unsigned integer.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_real(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getreal", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findReal(num, var, sect))
        return PyFloat_FromDouble(*v);

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyString|None linuxcnc.ini.getstring(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert it to a string.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_string(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getstring", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findString(num, var, sect))
        return PyUnicode_FromString(v->c_str());

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyList(PyTuple(variable,value)) linuxcnc.ini.getsection([string:section])
//
// Returns a list of tuples containing variable name and value from the named
// section or all variables from all sections if no section given.
//
static PyObject *Ini_get_variables(pyIniFile *self, PyObject *args)
{
    const char *sect = "";
    if(!PyArg_ParseTuple(args, "|s:getvariables", &sect)) return NULL;

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    PyObject *list = PyList_New(0);
    if(!list)
        return NULL;

    for(auto const &v : ini.findVariables(sect)) {
        PyObject *var = PyUnicode_FromString(v.first.c_str());
        if(!var) {
            Py_DECREF(list);
            return NULL;
        }
        PyObject *val = PyUnicode_FromString(v.second.c_str());
        if(!val) {
            Py_DECREF(var);
            Py_DECREF(list);
            return NULL;
        }
        PyObject *tup = PyTuple_New(2);
        if(!tup) {
            Py_DECREF(val);
            Py_DECREF(var);
            Py_DECREF(list);
            return NULL;
        }
        PyTuple_SET_ITEM(tup, 0, var);
        PyTuple_SET_ITEM(tup, 1, val);
        int r = PyList_Append(list, tup);
        Py_DECREF(tup);     // the list holds its own reference
        if(r < 0) {
            Py_DECREF(list);
            return NULL;
        }
    }
    return list;
}

//
// PyList linuxcnc.ini.sections()
//
// Returns a list of section names from the ini-file.
//
static PyObject *Ini_get_sections(pyIniFile *self, PyObject *)
{
    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    PyObject *list = PyList_New(0);
    if(!list)
        return NULL;

    for(auto const &v : ini.findSections()) {
        PyObject *val = PyUnicode_FromString(v.c_str());
        if(!val) {
            Py_DECREF(list);
            return NULL;
        }
        int r = PyList_Append(list, val);
        Py_DECREF(val);     // the list holds its own reference
        if(r < 0) {
            Py_DECREF(list);
            return NULL;
        }
    }
    return list;
}

//
// PyList linuxcnc.ini.findall(string:section [, string:variable])
//
// Return a list of [section]variable entries where the variable name is the
// same for all entries found. If the section string is empty (''), then all
// variables of that name are returned.
//
static PyObject *Ini_findall(pyIniFile *self, PyObject *args) {
    const char *sect;
    const char *var = "";
    int num = 1;
    if(!PyArg_ParseTuple(args, "s|s:findall", &sect, &var)) return NULL;

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    PyObject *result = PyList_New(0);
    if(!result)
        return NULL;

    while(auto const &out = ini.findString(num, var, sect)) {
        PyObject *val = PyUnicode_FromString(out.value().c_str());
        if(!val) {
            Py_DECREF(result);
            return NULL;
        }
        int r = PyList_Append(result, val);
        Py_DECREF(val);     // the list holds its own reference
        if(r < 0) {
            Py_DECREF(result);
            return NULL;
        }
        num++;
    }
    return result;
}

//
// PyTuple(filename, lineno) linuxcnc.ini.lineof(string:section, string:variable [, int:num])
//
// Return a (filname,linenr) tuple containing the filename and line number of
// the [section]variable. Optionally you can request the num'th instance of the
// variable.
//
static PyObject *Ini_lineof(pyIniFile *self, PyObject *args) {
    const char *sect;
    const char *var = "";
    int num = 1;
    if(!PyArg_ParseTuple(args, "ss|i:lineof", &sect, &var, &num)) return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    PyObject *result = PyTuple_New(2);
    if(!result)
        return NULL;

    auto v = ini.lineOf(num, var, sect);
    if(v.second < 0) {
        // Set to (None, None)
        PyTuple_SET_ITEM(result, 0, Py_None);
        PyTuple_SET_ITEM(result, 1, Py_None);
    } else {
        PyObject *fname = PyUnicode_FromString(v.first.c_str());
        if(!fname) {
            Py_DECREF(result);
            return NULL;
        }
        PyObject *lineno = PyLong_FromLong(v.second);
        if(!lineno) {
            Py_DECREF(fname);
            Py_DECREF(result);
            return NULL;
        }
        PyTuple_SET_ITEM(result, 0, fname);
        PyTuple_SET_ITEM(result, 1, lineno);
    }
    return result;
}

//
// PyFloat|None linuxcnc.ini.maplinearunits(string:enumstr [, fallback=val])
//
// Use argument enumstr and convert the enumeration to its numerical value.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_map_linearunits(pyIniFile * /*self*/, PyObject *args, PyObject *kwargs)
{
    const char *str;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "s|$O:maplinearunits", kw_efn, &str, &def))
        return NULL;

    if(auto v = IniFile::mapLinearUnits(str))
        return PyFloat_FromDouble(*v);

    // Not found, a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyFloat|None linuxcnc.ini.mapangularunits(string:enumstr [, fallback=val])
//
// Use argument enumstr and convert the enumeration to its numerical value.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_map_angularunits(pyIniFile * /*self*/, PyObject *args, PyObject *kwargs)
{
    const char *str;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "s|$O:mapangularunits", kw_efn, &str, &def))
        return NULL;

    if(auto v = IniFile::mapAngularUnits(str))
        return PyFloat_FromDouble(*v);

    // Not found, a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyFloat|None linuxcnc.ini.mapjointtype(string:enumstr [, fallback=val])
//
// Use argument enumstr and convert the enumeration to its numerical value.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_map_jointtype(pyIniFile * /*self*/, PyObject *args, PyObject *kwargs)
{
    const char *str;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "s|$O:mapjointtype", kw_efn, &str, &def))
        return NULL;

    if(auto v = IniFile::mapJointType(str))
        return PyLong_FromLong((long)*v);

    // Not found, a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyFloat|None linuxcnc.ini.getlinearunits(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert the enumeration to its numerical value.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_linearunits(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getlinearunits", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findLinearUnits(num, var, sect))
        return PyFloat_FromDouble(*v);

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyFloat|None linuxcnc.ini.getangularunits(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert the enumeration to its numerical value.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_angularunits(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getangularunits", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findAngularUnits(num, var, sect))
        return PyFloat_FromDouble(*v);

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

//
// PyFloat|None linuxcnc.ini.getjointtype(string:section, string:variable [, int:num] [, fallback=val])
//
// Find [section]variable and convert the enumeration to its numerical value.
// The optional named argument fallback= defines the value to return when the
// variable is not found or invalid. The optional named option num= selects the
// num'th variable of the section (default to 1).
//
static PyObject *Ini_get_jointtype(pyIniFile *self, PyObject *args, PyObject *kwargs)
{
    const char *sect, *var;
    int num = 1;
    PyObject *def = Py_None;
    if(!PyArg_ParseTupleAndKeywords(args, kwargs, "ss|i$O:getjointtype", kw_eeefn, &sect, &var, &num, &def))
        return NULL;

    if(num < 1) {
        PyErr_Format(error, "Argument 'num' must be >= 1");
        return NULL;
    }

    IniFile ini(self->inifile);
    if(!ini) {
        PyErr_Format(error, "Internal: ini-file could not be reopened");
        return NULL;
    }

    if(auto v = ini.findJointType(num, var, sect))
        return PyLong_FromLong((long)*v);

    // Not found or error
    // We have a fallback set by argument or as None
    Py_INCREF(def);
    return def;
}

static void Ini_dealloc(pyIniFile *self) {
    if(self->inifile) {
        delete self->inifile;
        self->inifile = NULL;
    }
    PyObject_Del(self);
}

//
// This #pragma sucks...
// In C++ casting PyCFunctionWithKeywords to PyCFunction results in a warning
// about 'cast between incompatible function types'. However, this is the way
// it is done interfacing to the C API of Python.
// We disable the diagnostic warning temporarily here so we are not bothered.
// The alternative, creating an overlapping PyMethodDef structure with a
// unionized ml_meth field with all possible function signatures, is possible
// but not Python version secure.
//
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-function-type"
static PyMethodDef Ini_methods[] = {
    {"hassection", (PyCFunction)Ini_has_section, METH_VARARGS,
        "PyBool hassection(section)\n"
        "Returns a boolean indicating whether or not the given section was found "
        "in the ini-file." },
    {"hasvariable", (PyCFunction)Ini_has_variable, METH_VARARGS,
        "PyBool hasvariable(section, variable [, num])\n"
        "Returns a boolean indicating whether or not the given [section]variable "
        "was found in the ini-file. The first occurrence of the variable name will "
        "be searched if the section name is empty. The optional num argument may "
        "be used to test whether the num'th variable of that name exists in the "
        "section." },
    {"getbool", (PyCFunction)Ini_get_bool, METH_VARARGS|METH_KEYWORDS,
        "PyBool|None getbool(section, variable [, num] [, fallback=])\n"
        "Returns the value of the variable converted to boolean if it was a valid "
        "boolean. The return value is None if the variable was not found or an "
        "invalid boolean value was detected and no fallback= was provided. The "
        "optional num argument may be used to select the num'th variable of that "
        "name in the section." },
    {"getsint", (PyCFunction)Ini_get_sint, METH_VARARGS|METH_KEYWORDS,
        "PyInt|None getsint(section, variable [, num] [, fallback=])\n"
        "Returns the value of the variable converted to signed integer if it was a "
        "valid integer. The return value is None if the variable was not found or "
        "an invalid value was detected and no fallback= was provided. The optional "
        "num argument may be used to select the num'th variable of that name in "
        "the section." },
    {"getint", (PyCFunction)Ini_get_sint, METH_VARARGS|METH_KEYWORDS,
        "PyInt|None getint(section, variable [, num] [, fallback=])\n"
        "Alias of getsint" },
    {"getuint", (PyCFunction)Ini_get_uint, METH_VARARGS|METH_KEYWORDS,
        "PyInt|None getuint(section, variable [, num] [, fallback=])\n"
        "Returns the value of the variable converted to unsigned integer if it was "
        "a valid unsigned integer. The return value is None if the variable was "
        "not found or an invalid value was detected and no fallback= was provided. "
        "The optional num argument may be used to select the num'th variable of "
        "that name in the section." },
    {"getreal", (PyCFunction)Ini_get_real, METH_VARARGS|METH_KEYWORDS,
        "PyFloat|None getreal(section, variable [, num] [, fallback=])\n"
        "Returns the value of the variable converted to floating point real if it "
        "was a valid real. The return value is None if the variable was not found "
        "or an invalid value was detected and no fallback= was provided. The "
        "optional num argument may be used to select the num'th variable of that "
        "name in the section." },
    {"getfloat", (PyCFunction)Ini_get_real, METH_VARARGS|METH_KEYWORDS,
        "PyFloat|None getfloat(section, variable [, num] [, fallback=])\n"
        "Alias of getreal()." },
    {"getstring", (PyCFunction)Ini_get_string, METH_VARARGS|METH_KEYWORDS,
        "PyString|None getstring(section, variable [, num] [, fallback=])\n"
        "Returns the value of the variable as a string if it exists. "
        "The return value is None if the variable was not found and no fallback= "
        "was provided. The optional num argument may be used to select the num'th "
        "variable of that name in the section." },
    {"getsections", (PyCFunction)Ini_get_sections, METH_VARARGS,
        "PyList getsections()\n"
        "Returns a list of section names. " },
    {"getvariables", (PyCFunction)Ini_get_variables, METH_VARARGS,
        "PyList(PyTuple(name,value)) getvariables([section])\n"
        "Returns a list of (name,value) tuples of all variables in the named "
        "section or the variables from all sections if the section name is not "
        "specified." },
    {"find", (PyCFunction)Ini_get_string, METH_VARARGS|METH_KEYWORDS,
        "PyString|None find(section, variable [, num] [, fallback=])\n"
        "Alias of getstring()" },
    {"findall", (PyCFunction)Ini_findall, METH_VARARGS,
        "PyList findall(section [,variable])\n"
        "Find value(s) from named section in inifile as a list matching the "
        "variable name." },
    {"lineof", (PyCFunction)Ini_lineof, METH_VARARGS,
        "PyTuple(filename,lineno) lineof(section, variable [, num])\n"
        "Returns a tuple with the filename and line number of the num'th "
        "variable in the section. The first matching section variable is "
        "returned if num if not provided. The tuple (None, None) is returned "
        "if the variable is not found." },
    {"maplinearunits", (PyCFunction)Ini_map_linearunits, METH_VARARGS|METH_KEYWORDS,
        "PyFloat|None maplinearunits(enumstr [, fallback=])\n"
        "Take the enumeration string argument and try to convert. "
        "Returns the value associated with enumerated type defined by "
        "[mm, metric, in, inch, imperial]." },
    {"mapangularunits", (PyCFunction)Ini_map_angularunits, METH_VARARGS|METH_KEYWORDS,
        "PyFloat|None mapangularunits(enumstr [, fallback=])\n"
        "Take the enumeration string argument and try to convert. "
        "Returns the value associated with enumerated type defined by "
        "[deg, degree, grad, gon, rad, radian]." },
    {"mapjointtype", (PyCFunction)Ini_map_jointtype, METH_VARARGS|METH_KEYWORDS,
        "PyInt|None mapjointtype(enumstr [, fallback=])\n"
        "Take the enumeration string argument and try to convert. "
        "Returns the value associated with enumerated type defined by "
        "[LINEAR, ANGULAR]." },
    {"getlinearunits", (PyCFunction)Ini_get_linearunits, METH_VARARGS|METH_KEYWORDS,
        "PyFloat|None getlinearunits(section, variable [, num] [, fallback=])\n"
        "Get the ini variable from the section and convert the enumerated type. "
        "The optional num argument may be used to select the num'th variable of "
        "that name in the section. Returns the value associated with enumerated "
        "type defined by [mm, metric, in, inch, imperial]." },
    {"getangularunits", (PyCFunction)Ini_get_angularunits, METH_VARARGS|METH_KEYWORDS,
        "PyFloat|None getangularunits(section, variable [, num] [, fallback=])\n"
        "Get the ini variable from the section and convert the enumerated type. "
        "The optional num argument may be used to select the num'th variable of "
        "that name in the section. Returns the value associated with enumerated "
        "type defined by [deg, degree, grad, gon, rad, radian]." },
    {"getjointtype", (PyCFunction)Ini_get_jointtype, METH_VARARGS|METH_KEYWORDS,
        "PyInt|None getjointtype(section, variable [, num] [, fallback=])\n"
        "Get the ini variable from the section and convert the enumerated type. "
        "The optional num argument may be used to select the num'th variable of "
        "that name in the section. Returns the value associated with enumerated "
        "type defined by [LINEAR, ANGULAR]." },
    {}
};
#pragma GCC diagnostic pop

static const char linuxcncinidoc[] =
    "LinuxCNC INI-file reader, parser and query module.\n"
    "Instantiate with:\n"
    "  cfg = linuxcnc.ini('path_to_ini_file.ini')\n"
    "\n"
    "Available methods:\n"
    "  PyBool hassection(section)\n"
    "  PyBool hasvariable(section, variable)\n"
    "  PyBool|None getbool(section, variable [, num] [, fallback=])\n"
    "  PyInt|None getsint(section, variable [, num] [, fallback=])\n"
    "  PyInt|None getuint(section, variable [, num] [, fallback=])\n"
    "  PyFloat|None getreal(section, variable [, num] [, fallback=])\n"
    "  PyString|None getstring(section, variable [, num] [, fallback=])\n"
    "  PyList getsections()\n"
    "  PyList(PyTuple(name,value)) getvariables([section])\n"
    "  PyList findall(section [,variable])\n"
    "  PyTuple(filename,lineno) lineof(section, variable [, num])\n"
    "  PyFloat|None getlinearunits(section, variable [, num] [, fallback=])\n"
    "  PyFloat|None getangularunits(section, variable [, num] [, fallback=])\n"
    "  PyInt|None getjointtype(section, variable [, num] [, fallback=])\n"
    "  PyFloat|None maplinearunits(enumstr [, fallback=])\n"
    "  PyFloat|None mapangularunits(enumstr [, fallback=])\n"
    "  PyInt|None mapjointtype(enumstr [, fallback=])\n"
    "\n"
    "Several convenience methods are provided as aliases to above methods:\n"
    "  PyInt|None getint(section, variable [, num] [, fallback=])\n"
    "  PyFloat|None getfloat(section, variable [, num] [, fallback=])\n"
    "  PyString|None find(section, variable [, num] [, fallback=])\n"
    "\n"
    "Method documentation is provided with each method.\n"
    ;

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
static PyTypeObject Ini_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "linuxcnc.ini",              /*tp_name*/
    sizeof(pyIniFile),      /*tp_basicsize*/
    0,                      /*tp_itemsize*/
    /* methods */
    (destructor)Ini_dealloc,/*tp_dealloc*/
    0,                      /*tp_print*/
    0,                      /*tp_getattr*/
    0,                      /*tp_setattr*/
    0,                      /*tp_compare*/
    0,                      /*tp_repr*/
    0,                      /*tp_as_number*/
    0,                      /*tp_as_sequence*/
    0,                      /*tp_as_mapping*/
    0,                      /*tp_hash*/
    0,                      /*tp_call*/
    0,                      /*tp_str*/
    0,                      /*tp_getattro*/
    0,                      /*tp_setattro*/
    0,                      /*tp_as_buffer*/
    Py_TPFLAGS_DEFAULT,     /*tp_flags*/
    linuxcncinidoc,         /*tp_doc*/
    0,                      /*tp_traverse*/
    0,                      /*tp_clear*/
    0,                      /*tp_richcompare*/
    0,                      /*tp_weaklistoffset*/
    0,                      /*tp_iter*/
    0,                      /*tp_iternext*/
    Ini_methods,            /*tp_methods*/
    0,                      /*tp_members*/
    0,                      /*tp_getset*/
    0,                      /*tp_base*/
    0,                      /*tp_dict*/
    0,                      /*tp_descr_get*/
    0,                      /*tp_descr_set*/
    0,                      /*tp_dictoffset*/
    (initproc)Ini_init,     /*tp_init*/
    0,                      /*tp_alloc*/
    PyType_GenericNew,      /*tp_new*/
    0,                      /*tp_free*/
    0,                      /*tp_is_gc*/
    0,                      /*tp_bases*/
    0,                      /*tp_mro*/
    0,                      /*tp_cache*/
    0,                      /*tp_subclasses*/
    0,                      /*tp_weaklink*/
    0,                      /*tp_del*/
    0,                      /*tp_version_tag*/
    0,                      /*tp_finalize*/
#if PY_VERSION_HEX >= 0x030800f0	// 3.8
    0,                      /*tp_vectorcall*/
#if PY_VERSION_HEX >= 0x030c00f0	// 3.12
    0,                      /*tp_watched*/
#if PY_VERSION_HEX >= 0x030d00f0	// 3.13
    0,                      /*tp_versions_used*/
#endif
#endif
#endif
};
#pragma GCC diagnostic pop

#define EMC_COMMAND_TIMEOUT 5.0   // how long to wait until timeout
#define EMC_COMMAND_DELAY   0.001 // how long to sleep between checks

static RCS_STATUS emcWaitCommandComplete(pyCommandChannel *s, double timeout) {
    double start = etime();

    do {
        double now = etime();
        if(s->s->peek() == EMC_STAT_TYPE) {
           EMC_STAT *stat = (EMC_STAT*)s->s->get_address();
           int serial_diff = stat->echo_serial_number - s->serial;
           // the status shows a motion or IO error for one cycle only
           bool failed = stat->task.failedSerial == s->serial;
           if (serial_diff > 0) {
                return failed ? RCS_STATUS::ERROR : RCS_STATUS::DONE;
           }
           if (serial_diff == 0 &&
               ( stat->status == RCS_STATUS::DONE || stat->status == RCS_STATUS::ERROR )) {
                return failed ? RCS_STATUS::ERROR : stat->status;
           }
        }
        // only the sleep runs without the GIL, the buffer of s->s is shared
        Py_BEGIN_ALLOW_THREADS
        esleep(fmin(timeout - (now - start), EMC_COMMAND_DELAY));
        Py_END_ALLOW_THREADS
    } while (etime() - start < timeout);
    return RCS_STATUS::UNINITIALIZED;
}

static int emcSendCommand(pyCommandChannel *s, RCS_CMD_MSG & cmd) {
    if (s->c->write(&cmd)) {
        return -1;
    }
    s->serial = cmd.serial_number;

    double start = etime();
    while (etime() - start < EMC_COMMAND_TIMEOUT) {
        // peek() copies the newest status into the buffer: read it after
        if(s->s->peek() == EMC_STAT_TYPE) {
            EMC_STAT *stat = (EMC_STAT*)s->s->get_address();
            if(stat->echo_serial_number - s->serial >= 0) {
                return 0;
            }
        }
        esleep(EMC_COMMAND_DELAY);
    }
    return -1;
}

static const char *get_nmlfile(void) {
    PyObject *fileobj = PyObject_GetAttrString(m, "nmlfile");
    if(fileobj == NULL) return NULL;
    return PyUnicode_AsUTF8(fileobj);
}

static int Stat_init(pyStatChannel *self, PyObject * /*a*/, PyObject * /*k*/) {
    const char *file = get_nmlfile();
    if(file == NULL) return -1;

    RCS_STAT_CHANNEL *c =
        new RCS_STAT_CHANNEL(emcFormat, "emcStatus", "xemc", file);
    if(!c) {
        PyErr_Format( error, "new RCS_STAT_CHANNEL failed");
        return -1;
    }

    self->c = c;
    return 0;
}

static void Stat_dealloc(PyObject *self) {
    delete reinterpret_cast<pyStatChannel *>(self)->c;
    PyObject_Del(self);
}

static bool check_stat(RCS_STAT_CHANNEL *emcStatusBuffer) {
    if(!emcStatusBuffer->valid()) {
        PyErr_Format( error, "emcStatusBuffer invalid err=%d", emcStatusBuffer->error_type);
        return false;
    }
    return true;
}

static bool initialized=0;

static PyObject *poll(pyStatChannel *s, PyObject * /*o*/) {
#ifdef TOOL_NML //{
    if (!initialized) {
      //fprintf(stderr,"%8d tool_nml_register\n",getpid());
      tool_nml_register( (CANON_TOOL_TABLE*)&s->status.io.tool.toolTable);
      initialized=1;
    }
#else //}{
    // task creates the mmap file; a GUI may poll before that, so retry
    // the attach on every poll until it succeeds. Until then
    // initialized stays 0 and the tool accessors report no data.
    static bool warned = 0;
    if (!initialized) {
        if (tool_mmap_user() == 0) {
            initialized=1;
            if (warned) {
                fprintf(stderr,"poll(): tool mmap available now\n");
            }
        } else if (!warned) {
            warned = 1;
            fprintf(stderr,"poll(): tool mmap not available yet, retrying\n");
        }
    }
#endif //}
    if(!check_stat(s->c)) return NULL;
    if(s->c->peek() == EMC_STAT_TYPE) {
        EMC_STAT *emcStatus = static_cast<EMC_STAT*>(s->c->get_address());
        memcpy((char*)&s->status, emcStatus, sizeof(EMC_STAT));
    }
    Py_INCREF(Py_None);
    return Py_None;
}

static void dict_add(PyObject *d, const char *name, unsigned char v) {
    PyObject *o;
    PyDict_SetItemString(d, name, o = PyLong_FromLong(v));
    Py_XDECREF(o);
}
static void dict_add(PyObject *d, const char *name, double v) {
    PyObject *o;
    PyDict_SetItemString(d, name, o = PyFloat_FromDouble(v));
    Py_XDECREF(o);
}
static void dict_add(PyObject *d, const char *name, bool v) {
    PyObject *o;
    PyDict_SetItemString(d, name, o = PyBool_FromLong((long)v));
    Py_XDECREF(o);
}
static void dict_add(PyObject *d, const char *name, int v) {
    PyObject *o;
    PyDict_SetItemString(d, name, o = PyLong_FromLong((long)v));
    Py_XDECREF(o);
}

static PyObject *toolinfo(pyStatChannel * /*s*/, PyObject *o) {
    /*Note: this method uses the tooldata interface and is included
    **      as a Stat method for convenience.
    **      pyStatChannel is not used but an initial stat poll()
    **      is required for initialization of mmap
    */
    PyObject *res = PyDict_New();
    CANON_TOOL_TABLE tdata = tooldata_entry_init();
    int toolno;
    if (!initialized) {
        PyErr_Format(PyExc_ValueError,"toolinfo: NOT READY (initial poll reqd)\n");
        return NULL;
    }
    if(!PyArg_ParseTuple(o, "i", &toolno)) return NULL;

#define TOOL_0_EXCEPTION
#ifdef  TOOL_0_EXCEPTION
    /* toolno == 0 is not supported here because it would likely be too confusing
    ** (ref docs/code/code-notes.adoc):
    **   nonrandom toolchanger: tool 0 means "no tool"
    **      random toolchanger: tool 0 is like any other *but* conventionally means "no tool"
    **
    ** tool_in_spindle data is available using idx=0 with
    **     linuxcnc.stat.tool_table[idx]
    */
    if (toolno == 0) {
        PyErr_Format(PyExc_ValueError,"toolinfo: for tool in spindle: use linuxcnc.stat.loaded_tool");
        return NULL;
    }
#endif

    int idx  = tooldata_find_index_for_tool(toolno);

    if (tooldata_get(&tdata,idx) != IDX_OK) {
        PyErr_Format(PyExc_ValueError,"toolinfo: NO tooldata for toolno=%d",toolno);
        return NULL;
    }
    dict_add(res,     "toolno", tdata.toolno);
    dict_add(res,   "pocketno", tdata.pocketno);
    dict_add(res,   "diameter", tdata.diameter);
    dict_add(res, "frontangle", tdata.frontangle);
    dict_add(res,  "backangle", tdata.backangle);
    dict_add(res,"orientation", tdata.orientation);
    dict_add(res,    "xoffset", tdata.offset.tran.x);
    dict_add(res,    "yoffset", tdata.offset.tran.y);
    dict_add(res,    "zoffset", tdata.offset.tran.z);
    dict_add(res,    "aoffset", tdata.offset.a);
    dict_add(res,    "boffset", tdata.offset.b);
    dict_add(res,    "coffset", tdata.offset.c);
    dict_add(res,    "uoffset", tdata.offset.u);
    dict_add(res,    "voffset", tdata.offset.v);
    dict_add(res,    "woffset", tdata.offset.w);

    PyDict_SetItemString(res, "comment", o= PyUnicode_FromString(tdata.comment));
    Py_DECREF(o);

    return res;
}

static PyMethodDef Stat_methods[] = {
    {"poll", (PyCFunction)poll, METH_NOARGS, "Update current machine state"},
    {"toolinfo", (PyCFunction)toolinfo, METH_VARARGS,
         "toolinfo(toolnumber):\n"
         "   returns dict for toolnumber parameters (pocket,offsets,etc)\n"
         "   ValueError Exception if toolnumber not available"
    },
    {}
};

/* This definition of offsetof avoids the g++ warning
 * 'invalid offsetof from non-POD type'.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"

#define O(x) offsetof(pyStatChannel,status.x)
static PyMemberDef Stat_members[] = {
// stat
    { "echo_serial_number", T_INT, O(echo_serial_number), READONLY, NULL},
    { "state", T_INT, O(status), READONLY, NULL},

// task
    { "task_mode", T_INT, O(task.mode), READONLY, NULL},
    { "task_state", T_INT, O(task.state), READONLY,
        "Current Task state.  Possible values:\n"
        "    STATE_ESTOP: E-Stop is active.\n"
        "    STATE_ESTOP_RESET: E-Stop is reset (cleared) but machine is off.\n"
        "    STATE_OFF: Same as STATE_ESTOP_RESET, this one is not used.\n"
        "    STATE_ON: Machine is out of E-Stop and is powered on.\n"
    },
    { "exec_state", T_INT, O(task.execState), READONLY, NULL},
    { "interp_state", T_INT, O(task.interpState), READONLY, NULL},
    { "call_level", T_INT, O(task.callLevel), READONLY, NULL},
    { "read_line", T_INT, O(task.readLine), READONLY, NULL},
    { "motion_line", T_INT, O(task.motionLine), READONLY, NULL},
    { "current_line", T_INT, O(task.currentLine), READONLY, NULL},
    { "file", T_STRING_INPLACE, O(task.file), READONLY, NULL},
    { "command", T_STRING_INPLACE, O(task.command), READONLY, NULL},
    { "program_units", T_INT, O(task.programUnits), READONLY, NULL},
    { "interpreter_errcode", T_INT, O(task.interpreter_errcode), READONLY, NULL},
    { "optional_stop", T_BOOL, O(task.optional_stop_state), READONLY, NULL},
    { "block_delete", T_BOOL, O(task.block_delete_state), READONLY, NULL},
    { "task_paused", T_INT, O(task.task_paused), READONLY, NULL},
    { "input_timeout", T_BOOL, O(task.input_timeout), READONLY, NULL},
    { "rotation_xy", T_DOUBLE, O(task.rotation_xy), READONLY, NULL},
    { "g68_active", T_INT, O(task.g68_active), READONLY, "A tilted work plane (G68.2) is in effect."},
    { "ini_filename", T_STRING_INPLACE, O(task.ini_filename), READONLY, NULL},
    { "delay_left", T_DOUBLE, O(task.delayLeft), READONLY, NULL},
    { "queued_mdi_commands", T_INT, O(task.queuedMDIcommands), READONLY,
        "Number of MDI commands queued waiting to run." },
    { "failed_serial", T_INT, O(task.failedSerial), READONLY,
        "Serial number of the last command that ended in an error, -1 for none." },

//   EMC_TRAJ_STAT traj
    { "linear_units", T_DOUBLE, O(motion.traj.linearUnits), READONLY, NULL},
    { "angular_units", T_DOUBLE, O(motion.traj.angularUnits), READONLY, NULL},
    { "cycle_time", T_DOUBLE, O(motion.traj.cycleTime), READONLY, NULL},
    { "joints", T_INT, O(motion.traj.joints), READONLY, NULL},
    { "spindles", T_INT, O(motion.traj.spindles), READONLY, NULL},
    { "axis_mask", T_INT, O(motion.traj.axis_mask), READONLY, NULL},
    { "motion_mode", T_INT, O(motion.traj.mode), READONLY,
        "The current mode of the Motion controller. One of TRAJ_MODE_FREE,\n"
        "TRAJ_MODE_COORD, or TRAJ_MODE_TELEOP." },
    { "enabled", T_BOOL, O(motion.traj.enabled), READONLY, NULL},
    { "inpos", T_BOOL, O(motion.traj.inpos), READONLY, NULL},
    { "queue", T_INT, O(motion.traj.queue), READONLY, NULL},
    { "active_queue", T_INT, O(motion.traj.activeQueue), READONLY, NULL},
    { "queue_full", T_BOOL, O(motion.traj.queueFull), READONLY, NULL},
    { "motion_id", T_INT, O(motion.traj.id), READONLY, NULL},
    { "paused", T_BOOL, O(motion.traj.paused), READONLY, NULL},
    { "single_stepping", T_BOOL, O(motion.traj.single_stepping), READONLY, NULL},
    { "feedrate", T_DOUBLE, O(motion.traj.scale), READONLY, NULL},
    { "rapidrate", T_DOUBLE, O(motion.traj.rapid_scale), READONLY, NULL},
    { "velocity", T_DOUBLE, O(motion.traj.velocity), READONLY, NULL},
    { "acceleration", T_DOUBLE, O(motion.traj.acceleration), READONLY, NULL},
    { "max_velocity", T_DOUBLE, O(motion.traj.maxVelocity), READONLY, NULL},
    { "max_acceleration", T_DOUBLE, O(motion.traj.maxAcceleration), READONLY, NULL},
    { "probe_tripped", T_BOOL, O(motion.traj.probe_tripped), READONLY, NULL},
    { "probing", T_BOOL, O(motion.traj.probing), READONLY, NULL},
    { "probe_val", T_INT, O(motion.traj.probeval), READONLY, NULL},
    { "kinematics_type", T_INT, O(motion.traj.kinematics_type), READONLY, NULL},
    { "kins_type", T_INT, O(motion.traj.switchkins_type), READONLY,
        "The kinematics type motion runs, as G12.1 selects it and motion.kins-type\n"
        "reports it; 0 for a module that switches nothing." },
    { "motion_type", T_INT, O(motion.traj.motion_type), READONLY,
        "The type of the currently executing motion (one of MOTION_TYPE_TRAVERSE,\n"
        "MOTION_TYPE_FEED, MOTION_TYPE_ARC, MOTION_TYPE_TOOLCHANGE,\n"
        "MOTION_TYPE_PROBING, or MOTION_TYPE_INDEXROTARY), or 0 if no motion is\n"
        "currently taking place."},
    { "distance_to_go", T_DOUBLE, O(motion.traj.distance_to_go), READONLY, NULL},
    { "current_vel", T_DOUBLE, O(motion.traj.current_vel), READONLY, NULL},
    { "spindle_sync_mode", T_INT, O(motion.traj.spindle_sync_mode), READONLY,
        "How the motion in progress follows the spindle: SPINDLE_SYNC_NONE,\n"
        "SPINDLE_SYNC_VELOCITY (G95 feed per revolution) or SPINDLE_SYNC_POSITION\n"
        "(G33, G33.1, G76)."},
    { "spindle_sync_pitch", T_DOUBLE, O(motion.traj.spindle_sync_pitch), READONLY,
        "Machine units the motion in progress advances per spindle revolution,\n"
        "0 when it is not synchronized."},
    { "spindle_sync_index_pulse_angle_offset", T_DOUBLE,
        O(motion.traj.spindle_sync_index_pulse_angle_offset), READONLY,
        "Degrees past the spindle index pulse the synchronized motion in\n"
        "progress started at (the D word of G33 or G76), 0 when there is none."},
    { "feed_override_enabled", T_BOOL, O(motion.traj.feed_override_enabled), READONLY, NULL},
    { "adaptive_feed_enabled", T_BOOL, O(motion.traj.adaptive_feed_enabled), READONLY, NULL},
    { "feed_hold_enabled", T_BOOL, O(motion.traj.feed_hold_enabled), READONLY, NULL},
    { "num_extrajoints", T_INT, O(motion.numExtraJoints), READONLY, NULL},


// EMC_SPINDLE_STAT motion.spindle
    // MOVED TO THE "spindle" TUPLE OF DICTS

// io
// EMC_TOOL_STAT io.tool
    { "pocket_prepped", T_INT, O(io.tool.pocketPrepped), READONLY,
        "The pocket number of the tool prepped for tool change by the last\n"
        "T-word, or -1 if no tool is prepped. 0 after T0 on a non-random\n"
        "toolchanger."
    },
    { "tool_prepped", T_INT, O(io.tool.toolPrepped), READONLY,
        "The tool number of the tool prepped for tool change by the last\n"
        "T-word, or -1 if no tool is prepped."
    },
    { "tool_table_serial", T_INT, O(io.tool.toolTableSerial), READONLY,
        "Counts the changes to the tool table. It is not the same after a\n"
        "tool change, a changed tool offset or a reloaded tool table."
    },
    { "tool_in_spindle", T_INT, O(io.tool.toolInSpindle), READONLY,
        "The tool number of the currently loaded tool, or 0 if no tool is loaded."
    },
    { "tool_from_pocket", T_INT, O(io.tool.toolFromPocket), READONLY,
        "The pocket number that the currently loaded tool was retrieved from,\n"
        "or 0 if no tool is loaded."
    },

// EMC_COOLANT_STAT io.cooland
    { "mist", T_INT, O(io.coolant.mist), READONLY, NULL},
    { "flood", T_INT, O(io.coolant.flood), READONLY, NULL},

// EMC_AUX_STAT     io.aux
    { "estop", T_INT, O(io.aux.estop), READONLY, NULL},

    { "debug", T_INT, O(debug), READONLY, NULL},
    {}
};
#undef O
#pragma GCC diagnostic pop

static PyObject *int_array(int *arr, int sz) {
    PyObject *res = PyTuple_New(sz);
    for(int i = 0; i < sz; i++) {
        PyTuple_SET_ITEM(res, i, PyLong_FromLong(arr[i]));
    }
    return res;
}

static PyObject *double_array(double *arr, int sz) {
    PyObject *res = PyTuple_New(sz);
    for(int i = 0; i < sz; i++) {
        PyTuple_SET_ITEM(res, i, PyFloat_FromDouble(arr[i]));
    }
    return res;
}

static PyObject *pose(const EmcPose &p) {
    PyObject *res = PyTuple_New(9);
    PyTuple_SET_ITEM(res, 0, PyFloat_FromDouble(p.tran.x));
    PyTuple_SET_ITEM(res, 1, PyFloat_FromDouble(p.tran.y));
    PyTuple_SET_ITEM(res, 2, PyFloat_FromDouble(p.tran.z));
    PyTuple_SET_ITEM(res, 3, PyFloat_FromDouble(p.a));
    PyTuple_SET_ITEM(res, 4, PyFloat_FromDouble(p.b));
    PyTuple_SET_ITEM(res, 5, PyFloat_FromDouble(p.c));
    PyTuple_SET_ITEM(res, 6, PyFloat_FromDouble(p.u));
    PyTuple_SET_ITEM(res, 7, PyFloat_FromDouble(p.v));
    PyTuple_SET_ITEM(res, 8, PyFloat_FromDouble(p.w));
    return res;
}

static PyObject *Stat_g5x_index(pyStatChannel *s, void *) {
    return PyLong_FromLong(s->status.task.g5x_index);
}

static PyObject *Stat_g5x_offset(pyStatChannel *s, void *) {
    return pose(s->status.task.g5x_offset);
}

static PyObject *Stat_g92_offset(pyStatChannel *s, void *) {
    return pose(s->status.task.g92_offset);
}

static PyObject *Stat_tool_offset(pyStatChannel *s, void *) {
    return pose(s->status.task.toolOffset);
}

static PyObject *Stat_g68_offset(pyStatChannel *s, void *) {
    return pose(s->status.task.g68_offset);
}

static PyObject *Stat_g68_rotation(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(9);
    for (int i = 0; i < 9; i++) {
        PyTuple_SET_ITEM(res, i, PyFloat_FromDouble(s->status.task.g68_rotation[i]));
    }
    return res;
}

static PyObject *Stat_kins_type_flags(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(SWITCHKINS_MAX_TYPES);
    for (int i = 0; i < SWITCHKINS_MAX_TYPES; i++) {
        PyTuple_SET_ITEM(res, i, PyLong_FromLong(s->status.motion.traj.switchkins_flags[i]));
    }
    return res;
}

static PyObject *Stat_position(pyStatChannel *s, void *) {
    return pose(s->status.motion.traj.position);
}

static PyObject *Stat_dtg(pyStatChannel *s, void *) {
    return pose(s->status.motion.traj.dtg);
}

static PyObject *Stat_actual(pyStatChannel *s, void *) {
    return pose(s->status.motion.traj.actualPosition);
}

static PyObject *Stat_joint_position(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(EMCMOT_MAX_JOINTS);
    for(int i=0; i<EMCMOT_MAX_JOINTS; i++) {
        PyTuple_SetItem(res, i,
                PyFloat_FromDouble(s->status.motion.joint[i].output));
    }
    return res;
}

static PyObject *Stat_joint_actual(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(EMCMOT_MAX_JOINTS);
    for(int i=0; i<EMCMOT_MAX_JOINTS; i++) {
        PyTuple_SetItem(res, i,
                PyFloat_FromDouble(s->status.motion.joint[i].input));
    }
    return res;
}

static PyObject *Stat_probed(pyStatChannel *s, void *) {
    return pose(s->status.motion.traj.probedPosition);
}

static PyObject *Stat_activegcodes(pyStatChannel *s, void *) {
    return int_array(s->status.task.activeGCodes, ACTIVE_G_CODES);
}

static PyObject *Stat_activemcodes(pyStatChannel *s, void *) {
    return int_array(s->status.task.activeMCodes, ACTIVE_M_CODES);
}

static PyObject *Stat_activesettings(pyStatChannel *s, void *) {
   return double_array(s->status.task.activeSettings, ACTIVE_SETTINGS);
}

static PyObject *Stat_din(pyStatChannel *s, void *) {
    return int_array(s->status.motion.synch_di, EMCMOT_MAX_AIO);
}

static PyObject *Stat_dout(pyStatChannel *s, void *) {
    return int_array(s->status.motion.synch_do, EMCMOT_MAX_AIO);
}

static PyObject *Stat_limit(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(EMCMOT_MAX_JOINTS);
    for(int i = 0; i < EMCMOT_MAX_JOINTS; i++) {
        int v = 0;
        if(s->status.motion.joint[i].minHardLimit) v |= 1;
        if(s->status.motion.joint[i].maxHardLimit) v |= 2;
        if(s->status.motion.joint[i].minSoftLimit) v |= 4;
        if(s->status.motion.joint[i].maxSoftLimit) v |= 8;
        PyTuple_SET_ITEM(res, i, PyLong_FromLong(v));
    }
    return res;
}

static PyObject *Stat_homed(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(EMCMOT_MAX_JOINTS);
    for(int i = 0; i < EMCMOT_MAX_JOINTS; i++) {
        PyTuple_SET_ITEM(res, i, PyLong_FromLong(s->status.motion.joint[i].homed));
    }
    return res;
}

static PyObject *Stat_ain(pyStatChannel *s, void *) {
    return double_array(s->status.motion.analog_input, EMCMOT_MAX_AIO);
}

static PyObject *Stat_aout(pyStatChannel *s, void *) {
    return double_array(s->status.motion.analog_output, EMCMOT_MAX_AIO);
}

static PyObject *Stat_misc_error(pyStatChannel *s, void *){
  return int_array(s->status.motion.misc_error, EMCMOT_MAX_MISC_ERROR);
}

#define F(x) F2(#x, x)
#define F2(y,x) dict_add(res, y, s->status.motion.joint[jointno].x)
static PyObject *Stat_joint_one(pyStatChannel *s, int jointno) {
    PyObject *res = PyDict_New();
    F(jointType);
    F(units);
    F(backlash);
    F2("min_position_limit", minPositionLimit);
    F2("max_position_limit", maxPositionLimit);
    F2("max_ferror", maxFerror);
    F2("min_ferror", minFerror);
    F2("ferror_current", ferrorCurrent);
    F2("ferror_highmark", ferrorHighMark);
    F(output);
    F(input);
    F(velocity);
    F(inpos);
    F(homing);
    F(homed);
    F(fault);
    F(enabled);
    F2("min_soft_limit", minSoftLimit);
    F2("max_soft_limit", maxSoftLimit);
    F2("min_hard_limit", minHardLimit);
    F2("max_hard_limit", maxHardLimit);
    F2("override_limits", overrideLimits);
    return res;
}
#undef F
#undef F2

static PyObject *Stat_joint(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(EMCMOT_MAX_JOINTS);
    for(int i=0; i<EMCMOT_MAX_JOINTS; i++) {
        PyTuple_SetItem(res, i, Stat_joint_one(s, i));
    }
    return res;
}

#define F(x) F2(#x, x)
#define F2(y,x) dict_add(res, y, s->status.motion.axis[axisno].x)
static PyObject *Stat_axis_one(pyStatChannel *s, int axisno) {
    PyObject *res = PyDict_New();
    F(velocity);
    F2("min_position_limit", minPositionLimit);
    F2("max_position_limit", maxPositionLimit);
    return res;
}

#undef F
#undef F2

static PyObject *Stat_axis(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(EMCMOT_MAX_AXIS);
    for(int i=0; i<EMCMOT_MAX_AXIS; i++) {
        PyTuple_SetItem(res, i, Stat_axis_one(s, i));
    }
    return res;
}

#define F(x) F2(#x, x)
#define F2(y,x) dict_add(res, y, s->status.motion.spindle[spindleno].x)
static PyObject *Stat_spindle_one(pyStatChannel *s, int spindleno) {
    PyObject *res = PyDict_New();
    F(brake);
    F(direction);
    F(enabled);
    F2("override_enabled", spindle_override_enabled);
    F(speed);
    F2("override", spindle_scale);
    F(homed);
    F(orient_state);
    F(orient_fault);
    return res;
}
#undef F
#undef F2

static PyObject *Stat_spindle(pyStatChannel *s, void *) {
    PyObject *res = PyTuple_New(EMCMOT_MAX_SPINDLES);
    for(int i=0; i<EMCMOT_MAX_SPINDLES; i++) {
        PyTuple_SetItem(res, i, Stat_spindle_one(s, i));
    }
    return res;
}

static PyStructSequence_Field tool_fields[] = {
    {(char*)"id", NULL},
    {(char*)"xoffset", NULL},
    {(char*)"yoffset", NULL},
    {(char*)"zoffset", NULL},
    {(char*)"aoffset", NULL},
    {(char*)"boffset", NULL},
    {(char*)"coffset", NULL},
    {(char*)"uoffset", NULL},
    {(char*)"voffset", NULL},
    {(char*)"woffset", NULL},
    {(char*)"diameter", NULL},
    {(char*)"frontangle", NULL},
    {(char*)"backangle", NULL},
    {(char*)"orientation", NULL},
    {(char*)"pocketno", NULL},
    {},
};

static PyStructSequence_Desc tool_result_desc = {
    (char*)"tool_result", /* name */
    (char*)"", /* doc */
    tool_fields,
    15
};

static PyTypeObject ToolResultType;

static PyObject *tool_result(const CANON_TOOL_TABLE &t) {
    PyObject *tool = PyStructSequence_New(&ToolResultType);
    PyStructSequence_SET_ITEM(tool,  0, PyLong_FromLong(t.toolno));
    PyStructSequence_SET_ITEM(tool,  1, PyFloat_FromDouble(t.offset.tran.x));
    PyStructSequence_SET_ITEM(tool,  2, PyFloat_FromDouble(t.offset.tran.y));
    PyStructSequence_SET_ITEM(tool,  3, PyFloat_FromDouble(t.offset.tran.z));
    PyStructSequence_SET_ITEM(tool,  4, PyFloat_FromDouble(t.offset.a));
    PyStructSequence_SET_ITEM(tool,  5, PyFloat_FromDouble(t.offset.b));
    PyStructSequence_SET_ITEM(tool,  6, PyFloat_FromDouble(t.offset.c));
    PyStructSequence_SET_ITEM(tool,  7, PyFloat_FromDouble(t.offset.u));
    PyStructSequence_SET_ITEM(tool,  8, PyFloat_FromDouble(t.offset.v));
    PyStructSequence_SET_ITEM(tool,  9, PyFloat_FromDouble(t.offset.w));
    PyStructSequence_SET_ITEM(tool, 10, PyFloat_FromDouble(t.diameter));
    PyStructSequence_SET_ITEM(tool, 11, PyFloat_FromDouble(t.frontangle));
    PyStructSequence_SET_ITEM(tool, 12, PyFloat_FromDouble(t.backangle));
    PyStructSequence_SET_ITEM(tool, 13, PyLong_FromLong(t.orientation));
    PyStructSequence_SET_ITEM(tool, 14, PyLong_FromLong(t.pocketno));
    return tool;
}

// The spindle's tool table entry, the loaded tool's data. It comes with the
// status message, unlike tool_table.
static PyObject *Stat_loaded_tool(pyStatChannel *s, void *) {
    return tool_result(s->status.io.tool.toolTableCurrent);
}

static PyObject *Stat_tool_table(pyStatChannel * /*s*/, void *) {
    PyObject *res;
    int j = 0;

    if (!initialized) {
        // invalid until initialized (by poll())
        res = PyTuple_New(0);
        return res;
    }

    // one copy of the whole table, so it is never one that is half written
    std::vector<CANON_TOOL_TABLE> table(CANON_POCKETS_MAX);
    int idxmax = tooldata_get_all(table.data(), table.size());
    if (idxmax < 0) idxmax = 0;
    res = PyTuple_New(idxmax);
    for(int idx=0; idx < idxmax; idx++) {
        PyTuple_SetItem(res, j, tool_result(table[idx]));
        j++;
    }
    return res;
}

static PyObject *Stat_call_stack(pyStatChannel *s, void *) {
    int lvl = s->status.task.callLevel;
    if (lvl < 0) lvl = 0;
    if (lvl > EMC_MAX_CALL_STACK) lvl = EMC_MAX_CALL_STACK;
    // A tuple of callLevel dicts, empty while in the main program.
    // frame[i] = "at line L of filename F we called subroutine S", with i == 0
    // being the call made from the main program.
    PyObject *res = PyTuple_New(lvl);
    if (res == NULL) return NULL;
    for (int i = 0; i < lvl; i++) {
        const EmcCallFrame &f = s->status.task.callStack[i];
        // Py_BuildValue owns the refcounting; PyDict_SetItemString does not
        // steal references, so building the dict by hand leaks one object per
        // key on every poll.
        PyObject *d = Py_BuildValue("{s:s, s:s, s:i}",
                                    "filename", f.filename,
                                    "subname", f.subname,
                                    "line", f.line);
        if (d == NULL) {
            Py_DECREF(res);
            return NULL;
        }
        PyTuple_SET_ITEM(res, i, d);
    }
    return res;
}

static PyObject *Stat_heartbeat(pyStatChannel *s, void *) {
#if PY_VERSION_HEX >= 0x030e00f0  // 3.14
    return PyLong_FromUInt64(s->status.motion.heartbeat);
#else
    return PyLong_FromUnsignedLongLong(s->status.motion.heartbeat);
#endif
}

static PyObject *Stat_taskbeat(pyStatChannel *s, void *) {
#if PY_VERSION_HEX >= 0x030e00f0  // 3.14
    return PyLong_FromUInt64(s->status.task.taskbeat);
#else
    return PyLong_FromUnsignedLongLong(s->status.task.taskbeat);
#endif
}

static PyGetSetDef Stat_getsetlist[] = {
    {(char*)"actual_position", (getter)Stat_actual, NULL, NULL, NULL},
    {(char*)"ain", (getter)Stat_ain, NULL, NULL, NULL},
    {(char*)"aout", (getter)Stat_aout, NULL, NULL, NULL},
    {(char*)"joint", (getter)Stat_joint, NULL, NULL, NULL},
    {(char*)"axis", (getter)Stat_axis, NULL, NULL, NULL},
    {(char*)"spindle", (getter)Stat_spindle, NULL, NULL, NULL},
    {(char*)"din", (getter)Stat_din, NULL, NULL, NULL},
    {(char*)"dout", (getter)Stat_dout, NULL, NULL, NULL},
    {(char*)"gcodes", (getter)Stat_activegcodes, NULL, NULL, NULL},
    {(char*)"homed", (getter)Stat_homed, (setter)NULL,
        (char*)"An array of integers indicating the 'homed' status of each joint (0 or 1).", NULL
    },
    {(char*)"limit", (getter)Stat_limit, NULL, NULL, NULL},
    {(char*)"mcodes", (getter)Stat_activemcodes, NULL, NULL, NULL},
    {(char*)"misc_error", (getter)Stat_misc_error, NULL, NULL, NULL},
    {(char*)"g5x_offset", (getter)Stat_g5x_offset, NULL, NULL, NULL},
    {(char*)"g5x_index", (getter)Stat_g5x_index, NULL, NULL, NULL},
    {(char*)"g92_offset", (getter)Stat_g92_offset, NULL, NULL, NULL},
    {(char*)"g68_offset", (getter)Stat_g68_offset, NULL,
        (char*)"Origin of the tilted work plane (G68.2), in the coordinate system it was defined in.", NULL},
    {(char*)"g68_rotation", (getter)Stat_g68_rotation, NULL,
        (char*)"Rotation matrix of the tilted work plane (G68.2), nine values row by row.", NULL},
    {(char*)"kins_type_flags", (getter)Stat_kins_type_flags, NULL,
        (char*)"What the module declares each kinematics type to be, one entry per type: KINSTYPE_ flags, or -1 for a type it does not provide.", NULL},
    {(char*)"position", (getter)Stat_position, NULL, NULL, NULL},
    {(char*)"dtg", (getter)Stat_dtg, NULL, NULL, NULL},
    {(char*)"joint_position", (getter)Stat_joint_position, NULL, NULL, NULL},
    {(char*)"joint_actual_position", (getter)Stat_joint_actual, NULL, NULL, NULL},
    {(char*)"probed_position", (getter)Stat_probed, NULL, NULL, NULL},
    {(char*)"settings", (getter)Stat_activesettings, (setter)NULL,
        (char*)"This is an array containing the Interp active settings: sequence number,\n"
        "feed rate, spindle speed, and G64 blend and naive CAM tolerances.", NULL
    },
    {(char*)"tool_offset", (getter)Stat_tool_offset, NULL, NULL, NULL},
    {(char*)"loaded_tool", (getter)Stat_loaded_tool, (setter)NULL,
        (char*)"The tool table entry of the tool in the spindle, like an entry of tool_table.", NULL
    },
    {(char*)"tool_table", (getter)Stat_tool_table, (setter)NULL,
        (char*)"The tooltable, expressed as a list of tools.  Each tool is a dict with the\n"
        "tool id (tool number), diameter, offsets, etc.", NULL
    },
    {(char*)"call_stack", (getter)Stat_call_stack, NULL,
        (char*)"Subroutine call stack of the move motion is currently executing, as a\n"
               "tuple of call_level dicts (empty while in the main program).  Index 0 is\n"
               "the call made from the main program, the last entry is the innermost\n"
               "subroutine.  Each dict has 'filename', 'subname' and 'line' keys, giving\n"
               "the call site and the name of the subroutine called there.\n"
               "Like motion_line, this lags the interpreter, which reads ahead.", NULL
    },
    {(char*)"heartbeat", (getter)Stat_heartbeat, NULL,
        (char*)"Motion controller heartbeat counter. Increments every servo cycle.", NULL
    },
    {(char*)"taskbeat", (getter)Stat_taskbeat, NULL,
        (char*)"Task main loop heartbeat counter. Increments every task cycle.", NULL
    },
    {}
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
static PyTypeObject Stat_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "linuxcnc.stat",             /*tp_name*/
    sizeof(pyStatChannel),  /*tp_basicsize*/
    0,                      /*tp_itemsize*/
    /* methods */
    (destructor)Stat_dealloc, /*tp_dealloc*/
    0,                      /*tp_print*/
    0,                      /*tp_getattr*/
    0,                      /*tp_setattr*/
    0,                      /*tp_compare*/
    0,                      /*tp_repr*/
    0,                      /*tp_as_number*/
    0,                      /*tp_as_sequence*/
    0,                      /*tp_as_mapping*/
    0,                      /*tp_hash*/
    0,                      /*tp_call*/
    0,                      /*tp_str*/
    0,                      /*tp_getattro*/
    0,                      /*tp_setattro*/
    0,                      /*tp_as_buffer*/
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,     /*tp_flags*/ // need to make sure we need Py_TPFLAGS_BASETYPE here
    0,                      /*tp_doc*/
    0,                      /*tp_traverse*/
    0,                      /*tp_clear*/
    0,                      /*tp_richcompare*/
    0,                      /*tp_weaklistoffset*/
    0,                      /*tp_iter*/
    0,                      /*tp_iternext*/
    Stat_methods,           /*tp_methods*/
    Stat_members,           /*tp_members*/
    Stat_getsetlist,        /*tp_getset*/
    0,                      /*tp_base*/
    0,                      /*tp_dict*/
    0,                      /*tp_descr_get*/
    0,                      /*tp_descr_set*/
    0,                      /*tp_dictoffset*/
    (initproc)Stat_init,    /*tp_init*/
    0,                      /*tp_alloc*/
    PyType_GenericNew,      /*tp_new*/
    0,                      /*tp_free*/
    0,                      /*tp_is_gc*/
    0,                      /*tp_bases*/
    0,                      /*tp_mro*/
    0,                      /*tp_cache*/
    0,                      /*tp_subclasses*/
    0,                      /*tp_weaklink*/
    0,                      /*tp_del*/
    0,                      /*tp_version_tag*/
    0,                      /*tp_finalize*/
#if PY_VERSION_HEX >= 0x030800f0	// 3.8
    0,                      /*tp_vectorcall*/
#if PY_VERSION_HEX >= 0x030c00f0	// 3.12
    0,                      /*tp_watched*/
#if PY_VERSION_HEX >= 0x030d00f0	// 3.13
    0,                      /*tp_versions_used*/
#endif
#endif
#endif
};
#pragma GCC diagnostic pop

static int Command_init(pyCommandChannel *self, PyObject * /*a*/, PyObject * /*k*/) {
    const char *file = get_nmlfile();
    if(file == NULL) return -1;

    RCS_CMD_CHANNEL *c =
        new RCS_CMD_CHANNEL(emcFormat, "emcCommand", "xemc", file);
    if(!c) {
        PyErr_Format( error, "new RCS_CMD_CHANNEL failed");
        return -1;
    }
    RCS_STAT_CHANNEL *s =
        new RCS_STAT_CHANNEL(emcFormat, "emcStatus", "xemc", file);
    if(!s) {
	delete s;
        PyErr_Format( error, "new RCS_STAT_CHANNEL failed");
        return -1;
    }

    self->s = s;
    self->c = c;
    return 0;
}

static void Command_dealloc(PyObject *self) {
    delete reinterpret_cast<pyCommandChannel *>(self)->c;
    PyObject_Del(self);
}

static PyObject *block_delete(pyCommandChannel *s, PyObject *o) {
    int t;
    EMC_TASK_PLAN_SET_BLOCK_DELETE m;

    if(!PyArg_ParseTuple(o, "i", &t)) return NULL;
    m.state = t;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *optional_stop(pyCommandChannel *s, PyObject *o) {
    int t;
    EMC_TASK_PLAN_SET_OPTIONAL_STOP m;

    if(!PyArg_ParseTuple(o, "i", &t)) return NULL;
    m.state = t;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *mode(pyCommandChannel *s, PyObject *o) {
    EMC_TASK_SET_MODE m;
    if(!PyArg_ParseTuple(o, "i", &m.mode)) return NULL;
    switch(m.mode) {
        case EMC_TASK_MODE::MDI:
        case EMC_TASK_MODE::MANUAL:
        case EMC_TASK_MODE::AUTO:
            break;
        default:
            PyErr_Format(PyExc_ValueError,"Mode should be MODE_MDI, MODE_MANUAL, or MODE_AUTO");
            return NULL;
    }
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *task_plan_synch(pyCommandChannel *s, PyObject *) {
    EMC_TASK_PLAN_SYNCH synch;
    emcSendCommand(s, synch);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *maxvel(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_MAX_VELOCITY m;
    if(!PyArg_ParseTuple(o, "d", &m.velocity)) return NULL;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *feedrate(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_SCALE m;
    if(!PyArg_ParseTuple(o, "d", &m.scale)) return NULL;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *rapidrate(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_RAPID_SCALE m;
    if(!PyArg_ParseTuple(o, "d", &m.scale)) return NULL;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *spindleoverride(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_SPINDLE_SCALE m;
    m.spindle = 0;
    if(!PyArg_ParseTuple(o, "d|i", &m.scale, &m.spindle)) return NULL;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *spindle(pyCommandChannel *s, PyObject *o) {
    int dir;
    double arg1 = 0,arg2 = 0;
    int arg3 = 0;
    if(!PyArg_ParseTuple(o, "i|ddi", &dir, &arg1, &arg2, &arg3)) return NULL;
    switch(dir) {
        case LOCAL_SPINDLE_FORWARD:
        case LOCAL_SPINDLE_REVERSE:
        {
            EMC_SPINDLE_ON m;
            m.speed = dir * arg1;
            m.spindle = (int)arg2;
            m.wait_for_spindle_at_speed = arg3;
            emcSendCommand(s, m);
        }
            break;
        case LOCAL_SPINDLE_INCREASE:
        {
            EMC_SPINDLE_INCREASE m;
            m.spindle = (int)arg1;
            emcSendCommand(s, m);
        }
            break;
        case LOCAL_SPINDLE_DECREASE:
        {
            EMC_SPINDLE_DECREASE m;
            m.spindle = (int)arg1;
            emcSendCommand(s, m);
        }
            break;
        case LOCAL_SPINDLE_CONSTANT:
        {
            EMC_SPINDLE_CONSTANT m;
            m.spindle = (int)arg1;
            emcSendCommand(s, m);
        }
            break;
        case LOCAL_SPINDLE_OFF:
        {
            EMC_SPINDLE_OFF m;
            m.spindle = (int)arg1;
            emcSendCommand(s, m);
        }
            break;
        default:
            PyErr_Format(PyExc_ValueError,"Spindle direction should be SPINDLE_FORWARD, SPINDLE_REVERSE, SPINDLE_OFF, SPINDLE_INCREASE, SPINDLE_DECREASE, or SPINDLE_CONSTANT");
            return NULL;
    }
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *mdi(pyCommandChannel *s, PyObject *o) {
    EMC_TASK_PLAN_EXECUTE m;
    char *cmd;
    Py_ssize_t len;
    if(!PyArg_ParseTuple(o, "s#", &cmd, &len)) return NULL;
    if(unsigned(len) > sizeof(m.command) - 1) {
        PyErr_Format(PyExc_ValueError, "MDI commands limited to %zu characters", sizeof(m.command) - 1);
        return NULL;
    }
    strcpy(m.command, cmd);
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *state(pyCommandChannel *s, PyObject *o) {
    EMC_TASK_SET_STATE m;
    if(!PyArg_ParseTuple(o, "i", &m.state)) return NULL;
    switch(m.state){
        case EMC_TASK_STATE::ESTOP:
        case EMC_TASK_STATE::ESTOP_RESET:
        case EMC_TASK_STATE::ON:
        case EMC_TASK_STATE::OFF:
            break;
        default:
            PyErr_Format(PyExc_ValueError,"Machine state should be STATE_ESTOP, STATE_ESTOP_RESET, STATE_ON, or STATE_OFF");
            return NULL;
    }
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *tool_offset(pyCommandChannel *s, PyObject *o) {
    EMC_TOOL_SET_OFFSET m;
    if(!PyArg_ParseTuple(o, "idddddi", &m.toolno, &m.offset.tran.z, &m.offset.tran.x, &m.diameter,
                         &m.frontangle, &m.backangle, &m.orientation))
        return NULL;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *mist(pyCommandChannel *s, PyObject *o) {
    int dir;
    if(!PyArg_ParseTuple(o, "i", &dir)) return NULL;
    switch(dir) {
        case LOCAL_MIST_ON:
        {
            EMC_COOLANT_MIST_ON m;
            emcSendCommand(s, m);
        }
            break;
        case LOCAL_MIST_OFF:
        {
            EMC_COOLANT_MIST_OFF m;
            emcSendCommand(s, m);
        }
            break;
        default:
            PyErr_Format(PyExc_ValueError,"Mist should be MIST_ON or MIST_OFF");
            return NULL;
    }
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *flood(pyCommandChannel *s, PyObject *o) {
    int dir;
    if(!PyArg_ParseTuple(o, "i", &dir)) return NULL;
    switch(dir) {
        case LOCAL_FLOOD_ON:
        {
            EMC_COOLANT_FLOOD_ON m;
            emcSendCommand(s, m);
        }
            break;
        case LOCAL_FLOOD_OFF:
        {
            EMC_COOLANT_FLOOD_OFF m;
            emcSendCommand(s, m);
        }
            break;
        default:
            PyErr_Format(PyExc_ValueError,"FLOOD should be FLOOD_ON or FLOOD_OFF");
            return NULL;
    }
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *brake(pyCommandChannel *s, PyObject *o) {
    int dir;
    int spindle = 0;
    if(!PyArg_ParseTuple(o, "i|i", &dir, &spindle)) return NULL;
    switch(dir) {
        case LOCAL_BRAKE_ENGAGE:
        {
            EMC_SPINDLE_BRAKE_ENGAGE m;
            m.spindle = spindle;
            emcSendCommand(s, m);
        }
            break;
        case LOCAL_BRAKE_RELEASE:
        {
            EMC_SPINDLE_BRAKE_RELEASE m;
            m.spindle = spindle;
            emcSendCommand(s, m);
        }
            break;
        default:
            PyErr_Format(PyExc_ValueError,"BRAKE should be BRAKE_ENGAGE or BRAKE_RELEASE");
            return NULL;
    }
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *load_tool_table(pyCommandChannel *s, PyObject * /*o*/) {
    EMC_TOOL_LOAD_TOOL_TABLE m;
    m.file[0] = '\0'; // don't override the INI file
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *emcabort(pyCommandChannel *s, PyObject * /*o*/) {
    EMC_TASK_ABORT m;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *override_limits(pyCommandChannel *s, PyObject * /*o*/) {
    EMC_JOINT_OVERRIDE_LIMITS m;
    m.joint = 0; // same number for all
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *home(pyCommandChannel *s, PyObject *o) {
    EMC_JOINT_HOME m;
    if(!PyArg_ParseTuple(o, "i", &m.joint)) return NULL;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *unhome(pyCommandChannel *s, PyObject *o) {
    EMC_JOINT_UNHOME m;
    if(!PyArg_ParseTuple(o, "i", &m.joint)) return NULL;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

// jog(JOG_STOP,       jjogmode, ja_value)
// jog(JOG_CONTINUOUS, jjogmode, ja_value, speed)
// jog(JOG_INCREMENT,  jjogmode, ja_value, speed, increment)
static PyObject *jog(pyCommandChannel *s, PyObject *o) {
    int fn;
    int ja_value,jjogmode;
    double vel, inc;

    if(!PyArg_ParseTuple(o, "iii|dd", &fn, &jjogmode, &ja_value, &vel, &inc)) {
        return NULL;
    }

    if(fn == LOCAL_JOG_STOP) {
        if(PyTuple_Size(o) != 3) {
            PyErr_Format( PyExc_TypeError,
                "jog(JOG_STOP, ...) takes 3 arguments (%lu given)",
                (unsigned long)PyTuple_Size(o));
            return NULL;
        }
        EMC_JOG_STOP abort;
        abort.joint_or_axis = ja_value;
        abort.jjogmode = jjogmode;
        emcSendCommand(s, abort);
    } else if(fn == LOCAL_JOG_CONTINUOUS) {
        if(PyTuple_Size(o) != 4) {
            PyErr_Format( PyExc_TypeError,
                "jog(JOG_CONTINUOUS, ...) takes 4 arguments (%lu given)",
                (unsigned long)PyTuple_Size(o));
            return NULL;
        }
        EMC_JOG_CONT cont;
        cont.joint_or_axis = ja_value;
        cont.vel = vel;
        cont.jjogmode = jjogmode;
        emcSendCommand(s, cont);
    } else if(fn == LOCAL_JOG_INCREMENT) {
        if(PyTuple_Size(o) != 5) {
            PyErr_Format( PyExc_TypeError,
                "jog(JOG_INCREMENT, ...) takes 5 arguments (%lu given)",
                (unsigned long)PyTuple_Size(o));
            return NULL;
        }

        EMC_JOG_INCR incr;
        incr.joint_or_axis = ja_value;
        incr.vel = vel;
        incr.incr = inc;
        incr.jjogmode = jjogmode;
        emcSendCommand(s, incr);
    } else {
        PyErr_Format( PyExc_TypeError, "jog() first argument must be JOG_xxx");
        return NULL;
    }

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *reset_interpreter(pyCommandChannel *s, PyObject * /*o*/) {
    EMC_TASK_PLAN_INIT m;
    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *program_open(pyCommandChannel *s, PyObject *o) {
    EMC_TASK_PLAN_CLOSE m0;
    emcSendCommand(s, m0);

    EMC_TASK_PLAN_OPEN m;
    char *file;
    Py_ssize_t len;

    if(!PyArg_ParseTuple(o, "s#", &file, &len)) return NULL;
    if(unsigned(len) > sizeof(m.file) - 1) {
        PyErr_Format(PyExc_ValueError, "File name limited to %zu characters", sizeof(m.file) - 1);
        return NULL;
    }
    strcpy(m.file, file);
    /* clear optional fields */
    m.remote_buffersize = 0;
    m.remote_filesize = 0;

    /* send file in chunks to linuxcnc via remote_buffer for remote processes */
    if(s->s->cms->ProcessType == CMS_REMOTE_TYPE && strcmp(s->s->cms->ProcessName, "emc") != 0) {
        /* open file */
        FILE *fd;
        if(!(fd = fopen(file, "r"))) {
            PyErr_Format(PyExc_OSError, "fopen(%s) error: %s", file, strerror(errno));
            return PyErr_SetFromErrno(PyExc_OSError);
        }
        /* get filesize */
        if(fseek(fd, 0L, SEEK_END) != 0) {
            fclose(fd);
            PyErr_Format(PyExc_OSError, "fseek(%s) error: %s", file, strerror(errno));
            return PyErr_SetFromErrno(PyExc_OSError);
        }
        long ftpos = ftell(fd);
        m.remote_filesize = ftpos;
        if(ftpos < 0) {
            fclose(fd);
            PyErr_Format(PyExc_OSError, "ftell(%s) error: %s", file, strerror(errno));
            return PyErr_SetFromErrno(PyExc_OSError);
        }
        if(fseek(fd, 0L, SEEK_SET) != 0) {
            fclose(fd);
            PyErr_Format(PyExc_OSError, "fseek(%s) error: %s", file, strerror(errno));
            return PyErr_SetFromErrno(PyExc_OSError);
        }

        /* send complete file content in chunks of sizeof(msg.remote_buffer) */
        while(!(feof(fd))) {
            size_t bytes_read = fread(&m.remote_buffer, 1, sizeof(m.remote_buffer), fd);
            /* read error? */
            if(bytes_read <= 0 && ferror(fd)) {
                PyErr_Format(PyExc_OSError, "fread(%s) error: %s", file, strerror(errno));
                return PyErr_SetFromErrno(PyExc_OSError);
            }
            /* save amount of bytes written to buffer */
            m.remote_buffersize = bytes_read;
            /* send chunk */
            if(emcSendCommand(s, m) < 0) {
                 PyErr_Format(PyExc_OSError, "emcSendCommand() error: %s", strerror(errno));
                 return PyErr_SetFromErrno(PyExc_OSError);
            }
        }
        fclose(fd);
        Py_INCREF(Py_None);
        return Py_None;
    }

    emcSendCommand(s, m);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *emcauto(pyCommandChannel *s, PyObject *o) {
    int fn;
    EMC_TASK_PLAN_RUN run;
    EMC_TASK_PLAN_PAUSE pause;
    EMC_TASK_PLAN_REVERSE reverse;
    EMC_TASK_PLAN_FORWARD forward;
    EMC_TASK_PLAN_RESUME resume;
    EMC_TASK_PLAN_STEP step;

    if(PyArg_ParseTuple(o, "ii", &fn, &run.line) && fn == LOCAL_AUTO_RUN) {
        emcSendCommand(s, run);
    } else {
        PyErr_Clear();
        if(!PyArg_ParseTuple(o, "i", &fn)) return NULL;
        switch(fn) {
        case LOCAL_AUTO_PAUSE:
            emcSendCommand(s, pause);
            break;
        case LOCAL_AUTO_RESUME:
            emcSendCommand(s, resume);
            break;
        case LOCAL_AUTO_STEP:
            emcSendCommand(s, step);
            break;
        case LOCAL_AUTO_REVERSE:
            emcSendCommand(s, reverse);
            break;
        case LOCAL_AUTO_FORWARD:
            emcSendCommand(s, forward);
            break;
        default:
            PyErr_Format(error, "Unexpected argument '%d' to command.auto", fn);
            return NULL;
        }
    }
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *debug(pyCommandChannel *s, PyObject *o) {
    EMC_SET_DEBUG d;

    if(!PyArg_ParseTuple(o, "i", &d.debug)) return NULL;
    emcSendCommand(s, d);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *teleop(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_TELEOP_ENABLE en;

    if(!PyArg_ParseTuple(o, "i", &en.enable)) return NULL;

    emcSendCommand(s, en);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_traj_mode(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_MODE mo;

    if(!PyArg_ParseTuple(o, "i", &mo.mode)) return NULL;

    emcSendCommand(s, mo);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_min_limit(pyCommandChannel *s, PyObject *o) {
    EMC_JOINT_SET_MIN_POSITION_LIMIT m;
    if(!PyArg_ParseTuple(o, "id", &m.joint, &m.limit))
        return NULL;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_max_limit(pyCommandChannel *s, PyObject *o) {
    EMC_JOINT_SET_MAX_POSITION_LIMIT m;
    if(!PyArg_ParseTuple(o, "id", &m.joint, &m.limit))
        return NULL;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_feed_override(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_FO_ENABLE m;
    if(!PyArg_ParseTuple(o, "b", &m.mode))
        return NULL;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_spindle_override(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_SO_ENABLE m;
    m.spindle = 0;
    if(!PyArg_ParseTuple(o, "b|i", &m.mode, &m.spindle))
        return NULL;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_feed_hold(pyCommandChannel *s, PyObject *o) {
    EMC_TRAJ_SET_FH_ENABLE m;
    if(!PyArg_ParseTuple(o, "b", &m.mode))
        return NULL;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_adaptive_feed(pyCommandChannel *s, PyObject *o) {
    EMC_MOTION_ADAPTIVE m;
    if(!PyArg_ParseTuple(o, "b", &m.status))
        return NULL;

    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_digital_output(pyCommandChannel *s, PyObject *o) {
    EMC_MOTION_SET_DOUT m;
    if(!PyArg_ParseTuple(o, "bb", &m.index, &m.start))
        return NULL;

    m.now = 1;
    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *set_analog_output(pyCommandChannel *s, PyObject *o) {
    EMC_MOTION_SET_AOUT m;
    if(!PyArg_ParseTuple(o, "bd", &m.index, &m.start))
        return NULL;

    m.now = 1;
    emcSendCommand(s, m);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *wait_complete(pyCommandChannel *s, PyObject *o) {
    double timeout = EMC_COMMAND_TIMEOUT;
    if (!PyArg_ParseTuple(o, "|d:emc.command.wait_complete", &timeout))
        return NULL;
    return PyLong_FromLong((int)emcWaitCommandComplete(s, timeout));
}

static PyObject *error_msg(pyCommandChannel *s,  PyObject *args ) {
    char *m;
    EMC_OPERATOR_ERROR operator_error_msg;

    if(!PyArg_ParseTuple(args, "s", &m)) return NULL;

    strncpy(operator_error_msg.error, m, LINELEN);
    operator_error_msg.error[LINELEN - 1] = 0;
    emcSendCommand(s, operator_error_msg);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *text_msg(pyCommandChannel *s,  PyObject *args ) {
    char *m;
    EMC_OPERATOR_TEXT operator_text_msg;

    if(!PyArg_ParseTuple(args, "s", &m)) return NULL;

    strncpy(operator_text_msg.text, m, LINELEN);
    operator_text_msg.text[LINELEN - 1] = 0;
    emcSendCommand(s, operator_text_msg);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *display_msg(pyCommandChannel *s,  PyObject *args ) {
    char *m;
    EMC_OPERATOR_DISPLAY operator_display_msg;

    if(!PyArg_ParseTuple(args, "s", &m)) return NULL;

    strncpy(operator_display_msg.display, m, LINELEN);
    operator_display_msg.display[LINELEN - 1] = 0;
    emcSendCommand(s, operator_display_msg);

    Py_INCREF(Py_None);
    return Py_None;
}

static PyMemberDef Command_members[] = {
    {(char*)"serial", T_INT, offsetof(pyCommandChannel, serial), READONLY, NULL},
    {}
};

static PyMethodDef Command_methods[] = {
    {"debug", (PyCFunction)debug, METH_VARARGS, NULL},
    {"teleop_enable", (PyCFunction)teleop, METH_VARARGS, NULL},
    {"traj_mode", (PyCFunction)set_traj_mode, METH_VARARGS, NULL},
    {"wait_complete", (PyCFunction)wait_complete, METH_VARARGS, NULL},
    {"state", (PyCFunction)state, METH_VARARGS,
        "state(NEW_STATE) - Set the machine E-Stop & Power-On state.\n"
        "Possible values for `NEW_STATE` are:\n"
        "    STATE_ESTOP: Power off and enter E-Stop mode.\n"
        "    STATE_ESTOP_RESET: Reset (leave) E-Stop mode, but remain powered off.\n"
        "    STATE_ON: Power on (only works from STATE_ESTOP_RESET state).\n"
        "    STATE_OFF: Power off (only works from STATE_ON state).\n"
    },
    {"mdi", (PyCFunction)mdi, METH_VARARGS, NULL},
    {"mode", (PyCFunction)mode, METH_VARARGS, NULL},
    {"feedrate", (PyCFunction)feedrate, METH_VARARGS, NULL},
    {"rapidrate", (PyCFunction)rapidrate, METH_VARARGS, NULL},
    {"maxvel", (PyCFunction)maxvel, METH_VARARGS, NULL},
    {"spindleoverride", (PyCFunction)spindleoverride, METH_VARARGS, NULL},
    {"spindle", (PyCFunction)spindle, METH_VARARGS, NULL},
    {"tool_offset", (PyCFunction)tool_offset, METH_VARARGS, NULL},
    {"mist", (PyCFunction)mist, METH_VARARGS, NULL},
    {"flood", (PyCFunction)flood, METH_VARARGS, NULL},
    {"brake", (PyCFunction)brake, METH_VARARGS, NULL},
    {"load_tool_table", (PyCFunction)load_tool_table, METH_NOARGS, NULL},
    {"abort", (PyCFunction)emcabort, METH_NOARGS, NULL},
    {"task_plan_synch", (PyCFunction)task_plan_synch, METH_NOARGS, NULL},
    {"override_limits", (PyCFunction)override_limits, METH_NOARGS, NULL},
    {"home", (PyCFunction)home, METH_VARARGS,
        "home(JOINT) - Home the specified joint.\n"
        "JOINT can be a valid joint number (0-9), or -1 to home all joints.\n"
    },
    {"unhome", (PyCFunction)unhome, METH_VARARGS, NULL},
    {"jog", (PyCFunction)jog, METH_VARARGS,
        "jog(JOG_CONTINUOUS, joint_flag, index, speed)\n"
        "jog(JOG_INCREMENT, joint_flag, index, speed, increment)\n"
        "jog(JOG_STOP, joint_flag, index)\n"
        "\n"
        "Start or stop a continuous or incremental jog of a joint or an axis.\n"
        "\n"
        "    joint_flag: True to jog a joint, False to jog an axis\n"
        "    index: the index of the joint or axis to jog\n"
        "    speed: jog speed\n"
        "    increment: distance to jog\n"
    },
    {"reset_interpreter", (PyCFunction)reset_interpreter, METH_NOARGS, NULL},
    {"program_open", (PyCFunction)program_open, METH_VARARGS, NULL},
    {"auto", (PyCFunction)emcauto, METH_VARARGS, NULL},
    {"set_optional_stop", (PyCFunction)optional_stop, METH_VARARGS, NULL},
    {"set_block_delete", (PyCFunction)block_delete, METH_VARARGS, NULL},
    {"set_min_limit", (PyCFunction)set_min_limit, METH_VARARGS, NULL},
    {"set_max_limit", (PyCFunction)set_max_limit, METH_VARARGS, NULL},
    {"set_feed_override", (PyCFunction)set_feed_override, METH_VARARGS, NULL},
    {"set_spindle_override", (PyCFunction)set_spindle_override, METH_VARARGS, NULL},
    {"set_feed_hold", (PyCFunction)set_feed_hold, METH_VARARGS, NULL},
    {"set_adaptive_feed", (PyCFunction)set_adaptive_feed, METH_VARARGS, NULL},
    {"set_digital_output", (PyCFunction)set_digital_output, METH_VARARGS, NULL},
    {"set_analog_output", (PyCFunction)set_analog_output, METH_VARARGS, NULL},
    {"error_msg", (PyCFunction)error_msg, METH_VARARGS, "Send operator error message"},
    {"text_msg", (PyCFunction)text_msg, METH_VARARGS, "Send operator text message"},
    {"display_msg", (PyCFunction)display_msg, METH_VARARGS, "Send operator display message"},
    {}
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
static PyTypeObject Command_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "linuxcnc.command",          /*tp_name*/
    sizeof(pyCommandChannel),/*tp_basicsize*/
    0,                      /*tp_itemsize*/
    /* methods */
    (destructor)Command_dealloc,        /*tp_dealloc*/
    0,                      /*tp_print*/
    0,                      /*tp_getattr*/
    0,                      /*tp_setattr*/
    0,                      /*tp_compare*/
    0,                      /*tp_repr*/
    0,                      /*tp_as_number*/
    0,                      /*tp_as_sequence*/
    0,                      /*tp_as_mapping*/
    0,                      /*tp_hash*/
    0,                      /*tp_call*/
    0,                      /*tp_str*/
    0,                      /*tp_getattro*/
    0,                      /*tp_setattro*/
    0,                      /*tp_as_buffer*/
    Py_TPFLAGS_DEFAULT,     /*tp_flags*/
    0,                      /*tp_doc*/
    0,                      /*tp_traverse*/
    0,                      /*tp_clear*/
    0,                      /*tp_richcompare*/
    0,                      /*tp_weaklistoffset*/
    0,                      /*tp_iter*/
    0,                      /*tp_iternext*/
    Command_methods,        /*tp_methods*/
    Command_members,        /*tp_members*/
    0,                      /*tp_getset*/
    0,                      /*tp_base*/
    0,                      /*tp_dict*/
    0,                      /*tp_descr_get*/
    0,                      /*tp_descr_set*/
    0,                      /*tp_dictoffset*/
    (initproc)Command_init, /*tp_init*/
    0,                      /*tp_alloc*/
    PyType_GenericNew,      /*tp_new*/
    0,                      /*tp_free*/
    0,                      /*tp_is_gc*/
    0,                      /*tp_bases*/
    0,                      /*tp_mro*/
    0,                      /*tp_cache*/
    0,                      /*tp_subclasses*/
    0,                      /*tp_weaklink*/
    0,                      /*tp_del*/
    0,                      /*tp_version_tag*/
    0,                      /*tp_finalize*/
#if PY_VERSION_HEX >= 0x030800f0	// 3.8
    0,                      /*tp_vectorcall*/
#if PY_VERSION_HEX >= 0x030c00f0	// 3.12
    0,                      /*tp_watched*/
#if PY_VERSION_HEX >= 0x030d00f0	// 3.13
    0,                      /*tp_versions_used*/
#endif
#endif
#endif
};
#pragma GCC diagnostic pop

static int Error_init(pyErrorChannel *self, PyObject * /*a*/, PyObject * /*k*/) {
    const char *file = get_nmlfile();
    if(file == NULL) return -1;

    NML *c = new NML(emcFormat, "emcError", "xemc", file);
    if(!c) {
        PyErr_Format( error, "new NML failed");
        return -1;
    }

    self->c = c;
    return 0;
}

static PyObject* Error_poll(pyErrorChannel *s, PyObject *) {
    if(!s->c->valid()) {
        PyErr_Format( error, "Error buffer invalid" );
        return NULL;
    }
    NMLTYPE type = s->c->read();
    if(type == 0) {
        Py_INCREF(Py_None);
        return Py_None;
    }
    PyObject *r = PyTuple_New(2);
    PyTuple_SET_ITEM(r, 0, PyLong_FromLong(type));
#define PASTE(a,b) a ## b
#define _TYPECASE(tag, type, f) \
    case tag: { \
        char error_string[LINELEN]; \
        strncpy(error_string, ((type*)s->c->get_address())->f, LINELEN-1); \
        error_string[LINELEN-1] = 0; \
        PyTuple_SET_ITEM(r, 1, PyUnicode_FromString(error_string)); \
        break; \
    }
#define TYPECASE(x, f) _TYPECASE(PASTE(x, _TYPE), x, f)
    switch(type) {
        TYPECASE(EMC_OPERATOR_ERROR, error)
        TYPECASE(EMC_OPERATOR_TEXT, text)
        TYPECASE(EMC_OPERATOR_DISPLAY, display)
        TYPECASE(NML_ERROR, error)
        TYPECASE(NML_TEXT, text)
        TYPECASE(NML_DISPLAY, display)
    default:
        {
            char error_string[256];
            snprintf(error_string, sizeof(error_string), "unrecognized error %" PRId32, type);
            PyTuple_SET_ITEM(r, 1, PyUnicode_FromString(error_string));
            break;
        }
    }
    return r;
}

static void Error_dealloc(PyObject *self) {
    delete reinterpret_cast<pyErrorChannel *>(self)->c;
    PyObject_Del(self);
}

static PyMethodDef Error_methods[] = {
    {"poll", (PyCFunction)Error_poll, METH_NOARGS, "Poll for errors"},
    {}
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
static PyTypeObject Error_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "linuxcnc.error_channel",    /*tp_name*/
    sizeof(pyErrorChannel), /*tp_basicsize*/
    0,                      /*tp_itemsize*/
    /* methods */
    (destructor)Error_dealloc,        /*tp_dealloc*/
    0,                      /*tp_print*/
    0,                      /*tp_getattr*/
    0,                      /*tp_setattr*/
    0,                      /*tp_compare*/
    0,                      /*tp_repr*/
    0,                      /*tp_as_number*/
    0,                      /*tp_as_sequence*/
    0,                      /*tp_as_mapping*/
    0,                      /*tp_hash*/
    0,                      /*tp_call*/
    0,                      /*tp_str*/
    0,                      /*tp_getattro*/
    0,                      /*tp_setattro*/
    0,                      /*tp_as_buffer*/
    Py_TPFLAGS_DEFAULT,     /*tp_flags*/
    0,                      /*tp_doc*/
    0,                      /*tp_traverse*/
    0,                      /*tp_clear*/
    0,                      /*tp_richcompare*/
    0,                      /*tp_weaklistoffset*/
    0,                      /*tp_iter*/
    0,                      /*tp_iternext*/
    Error_methods,          /*tp_methods*/
    0,                      /*tp_members*/
    0,                      /*tp_getset*/
    0,                      /*tp_base*/
    0,                      /*tp_dict*/
    0,                      /*tp_descr_get*/
    0,                      /*tp_descr_set*/
    0,                      /*tp_dictoffset*/
    (initproc)Error_init,   /*tp_init*/
    0,                      /*tp_alloc*/
    PyType_GenericNew,      /*tp_new*/
    0,                      /*tp_free*/
    0,                      /*tp_is_gc*/
    0,                      /*tp_bases*/
    0,                      /*tp_mro*/
    0,                      /*tp_cache*/
    0,                      /*tp_subclasses*/
    0,                      /*tp_weaklink*/
    0,                      /*tp_del*/
    0,                      /*tp_version_tag*/
    0,                      /*tp_finalize*/
#if PY_VERSION_HEX >= 0x030800f0	// 3.8
    0,                      /*tp_vectorcall*/
#if PY_VERSION_HEX >= 0x030c00f0	// 3.12
    0,                      /*tp_watched*/
#if PY_VERSION_HEX >= 0x030d00f0	// 3.13
    0,                      /*tp_versions_used*/
#endif
#endif
#endif
};
#pragma GCC diagnostic pop

#define AXIS_MASK_A 0x08
#define AXIS_MASK_B 0x10
#define AXIS_MASK_C 0x20
static struct rotation_offsets {
    double x;
    double y;
    double z;
    unsigned int axis_mask;
    unsigned int respect_offsets;
} roffsets;

static void rotate_z(double pt[3], double a) {
    double theta = a * M_PI / 180;
    double c = cos(theta), s = sin(theta);
    double tx, ty;
    if (roffsets.respect_offsets) {
        tx = (pt[0]-roffsets.x) * c - (pt[1]-roffsets.y) * s;
        ty = (pt[0]-roffsets.x) * s + (pt[1]-roffsets.y) * c;
    } else {
        tx = pt[0] * c - pt[1] * s;
        ty = pt[0] * s + pt[1] * c;
    }

    pt[0] = tx; pt[1] = ty;
}

static void rotate_y(double pt[3], double a) {
    double theta = a * M_PI / 180;
    double c = cos(theta), s = sin(theta);
    double tx, tz;
    if (roffsets.respect_offsets) {
        tx = (pt[0]-roffsets.x) * c - (pt[2]-roffsets.z) * s;
        tz = (pt[0]-roffsets.x) * s + (pt[2]-roffsets.z) * c;
    } else {
        tx = pt[0] * c - pt[2] * s;
        tz = pt[0] * s + pt[2] * c;
    }

    pt[0] = tx; pt[2] = tz;
}

static void rotate_x(double pt[3], double a) {
    double theta = a * M_PI / 180;
    double c = cos(theta), s = sin(theta);
    double ty, tz;
    if (roffsets.respect_offsets) {
        ty = (pt[1]-roffsets.y) * c - (pt[2]-roffsets.z) * s;
        tz = (pt[1]-roffsets.y) * s + (pt[2]-roffsets.z) * c;
    } else {
        ty = pt[1] * c - pt[2] * s;
        tz = pt[1] * s + pt[2] * c;
    }

    pt[1] = ty; pt[2] = tz;
}

static void translate(double pt[3], double ox, double oy, double oz) {
    pt[0] += ox;
    pt[1] += oy;
    pt[2] += oz;
}

static void vertex9(const double pt[9], double p[3], const char *geometry) {
    double sign = 1;

    p[0] = 0;
    p[1] = 0;
    p[2] = 0;

    for(; *geometry; geometry++) {
        switch(*geometry) {
            case '-': sign = -1; break;
            case 'X': translate(p, pt[0] * sign, 0, 0); sign=1; break;
            case 'Y': translate(p, 0, pt[1] * sign, 0); sign=1; break;
            case 'Z': translate(p, 0, 0, pt[2] * sign); sign=1; break;
            case 'U': translate(p, pt[6] * sign, 0, 0); sign=1; break;
            case 'V': translate(p, 0, pt[7] * sign, 0); sign=1; break;
            case 'W': translate(p, 0, 0, pt[8] * sign); sign=1; break;
            case 'A': if (roffsets.axis_mask & AXIS_MASK_A) {
                          rotate_x(p, pt[3] * sign);
                      }
                      sign=1; break;
            case 'B': if (roffsets.axis_mask & AXIS_MASK_B) {
                          rotate_y(p, pt[4] * sign);
                      }
                      sign=1; break;
            case 'C': if (roffsets.axis_mask & AXIS_MASK_C) {
                          rotate_z(p, pt[5] * sign);
                      }
                      sign=1; break;

        }
    }
}

// Retired: this emitted immediate-mode OpenGL vertices, which the 3.3 core
// profile used for preview rendering does not have.  The name, signature,
// argument checking, and return value are kept for out-of-tree callers; it no
// longer draws.  Replacement: rs274.glcanon_scene.
static PyObject *pyline9(PyObject * /*s*/, PyObject *o) {
    static bool warned = false;
    double pt1[9], pt2[9];
    const char *geometry;

    if(!PyArg_ParseTuple(o, "s(ddddddddd)(ddddddddd):line9",
            &geometry,
            &pt1[0], &pt1[1], &pt1[2],
            &pt1[3], &pt1[4], &pt1[5],
            &pt1[6], &pt1[7], &pt1[8],
            &pt2[0], &pt2[1], &pt2[2],
            &pt2[3], &pt2[4], &pt2[5],
            &pt2[6], &pt2[7], &pt2[8]))
        return NULL;

    if(!warned) {
        warned = true;
        if(PyErr_WarnEx(PyExc_DeprecationWarning,
                    "linuxcnc.line9() no longer draws; use rs274.glcanon_scene",
                    1) < 0)
            return NULL;
    }

    Py_RETURN_NONE;
}

static PyObject *pyvertex9(PyObject * /*s*/, PyObject *o) {
    double pt1[9], pt[3];
    char *geometry;
    if(!PyArg_ParseTuple(o, "s(ddddddddd):vertex9",
            &geometry,
            &pt1[0], &pt1[1], &pt1[2],
            &pt1[3], &pt1[4], &pt1[5],
            &pt1[6], &pt1[7], &pt1[8]))
        return NULL;

    vertex9(pt1, pt, geometry);
    return Py_BuildValue("(ddd)", pt[0], pt[1], pt[2]);
}

static PyObject *pygui_respect_offsets (PyObject * /*s*/, PyObject *o) {
    char* coords;

    if(!PyArg_ParseTuple(o, "si",&coords, &roffsets.respect_offsets)) {
        return NULL;
    }
    if (roffsets.respect_offsets) {
        // GEOMETRY rotations only if letters (ABC) included in [TRAJ]COORDINATES
        if (strchr(coords,'A')) roffsets.axis_mask |= AXIS_MASK_A;
        if (strchr(coords,'B')) roffsets.axis_mask |= AXIS_MASK_B;
        if (strchr(coords,'C')) roffsets.axis_mask |= AXIS_MASK_C;
    }

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *pygui_rot_offsets(PyObject * /*s*/, PyObject *o) {
    if(!PyArg_ParseTuple(o, "ddd", &roffsets.x,&roffsets.y,&roffsets.z)) {
        return NULL;
    }
    Py_INCREF(Py_None);
    return Py_None;
}

// Retired: this drew with immediate-mode OpenGL (glBegin/glVertex*/glEnd),
// invalid in the 3.3 core profile now used for preview rendering.  The name,
// signature, argument checking, and return value are kept for out-of-tree
// callers; it no longer draws.  Replacement: rs274.glcanon_scene.
static PyObject *pydraw_lines(PyObject * /*s*/, PyObject *o) {
    static bool warned = false;
    PyListObject *li;
    int for_selection = 0;
    int i;
    int n;
    double p1[9], p2[9];
    char *geometry;

    if(!PyArg_ParseTuple(o, "sO!|i:draw_lines",
			    &geometry, &PyList_Type, &li, &for_selection))
        return NULL;

    for(i=0; i<PyList_GET_SIZE(li); i++) {
        PyObject *it = PyList_GET_ITEM(li, i);
        PyObject *dummy1, *dummy2, *dummy3;
        if(!PyArg_ParseTuple(it, "i(ddddddddd)(ddddddddd)|OOO", &n,
                    p1+0, p1+1, p1+2,
                    p1+3, p1+4, p1+5,
                    p1+6, p1+7, p1+8,
                    p2+0, p2+1, p2+2,
                    p2+3, p2+4, p2+5,
                    p2+6, p2+7, p2+8,
                    &dummy1, &dummy2, &dummy3))
            return NULL;
    }

    if(!warned) {
        warned = true;
        if(PyErr_WarnEx(PyExc_DeprecationWarning,
                    "linuxcnc.draw_lines() no longer draws; use rs274.glcanon_scene",
                    1) < 0)
            return NULL;
    }

    Py_INCREF(Py_None);
    return Py_None;
}

// Retired: this drew with immediate-mode OpenGL (glBegin/glVertex*/glEnd),
// invalid in the 3.3 core profile now used for preview rendering.  The name,
// signature, argument checking, and return value are kept for out-of-tree
// callers; it no longer draws.  Replacement: rs274.glcanon_scene.
static PyObject *pydraw_dwells(PyObject * /*s*/, PyObject *o) {
    static bool warned = false;
    PyListObject *li;
    int for_selection = 0, is_lathe = 0, i, n;
    double alpha;
    char *geometry;

    if(!PyArg_ParseTuple(o, "sO!dii:draw_dwells", &geometry, &PyList_Type, &li, &alpha, &for_selection, &is_lathe))
        return NULL;

    for(i=0; i<PyList_GET_SIZE(li); i++) {
        PyObject *it = PyList_GET_ITEM(li, i);
        double red, green, blue, x, y, z;
        int axis;
        if(!PyArg_ParseTuple(it, "i(ddd)dddi", &n, &red, &green, &blue, &x, &y, &z, &axis)) {
            return NULL;
        }
    }

    if(!warned) {
        warned = true;
        if(PyErr_WarnEx(PyExc_DeprecationWarning,
                    "linuxcnc.draw_dwells() no longer draws; use rs274.glcanon_scene",
                    1) < 0)
            return NULL;
    }

    Py_INCREF(Py_None);
    return Py_None;
}

struct color {
    unsigned char r, g, b, a;
    bool operator==(const color &o) const {
        return r == o.r && g == o.g && b == o.b && a == o.a;
    }
    bool operator!=(const color &o) const {
        return r != o.r || g != o.g || b != o.b || a != o.a;
    }
} color;

struct logger_point {
    float x, y, z;
    struct color c;
    float rx, ry, rz; // or uvw
    struct color c2;
};

// The spindle synch a logged point was taken under, kept beside p (same
// index) when the logger is made with sync=True; see Logger_get_sync_points.
struct logger_sync {
    unsigned char mode;         // stat.spindle_sync_mode
    unsigned char pad[3];
    float pitch;                // stat.spindle_sync_pitch
    float index_pulse_angle_offset; // stat.spindle_sync_index_pulse_angle_offset
};
static_assert(sizeof(struct logger_sync) == 12, "logger_sync layout is documented");

#define NUMCOLORS (6)
#define MAX_POINTS (100000)
typedef struct {
    PyObject_HEAD
    int npts, mpts, lpts;
    struct logger_point *p;
    struct logger_sync *sp;     // NULL unless made with sync=True
    struct color colors[NUMCOLORS];
    bool exit, clear, changed;
    char *geometry;
    int is_xyuv;
    double foam_z, foam_w;
    pyStatChannel *st;
} pyPositionLogger;

static const double epsilon = 1e-4; // 1-cos(1 deg) ~= 1e-4
static const double tiny = 1e-10;

static inline bool colinear(float xa, float ya, float za, float xb, float yb, float zb, float xc, float yc, float zc) {
    double dx1 = xa-xb, dx2 = xb-xc;
    double dy1 = ya-yb, dy2 = yb-yc;
    double dz1 = za-zb, dz2 = zb-zc;
    double dp = sqrt(dx1*dx1 + dy1*dy1 + dz1*dz1);
    double dq = sqrt(dx2*dx2 + dy2*dy2 + dz2*dz2);
    if( fabs(dp) < tiny || fabs(dq) < tiny ) return true;
    double dot = (dx1*dx2 + dy1*dy2 + dz1*dz2) / dp / dq;
    if( fabs(1-dot) < epsilon) return true;
    return false;
}

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

static void LOCK() { pthread_mutex_lock(&mutex); }
static void UNLOCK() { pthread_mutex_unlock(&mutex); }

static int Logger_init(pyPositionLogger *self, PyObject *a, PyObject *k) {
    char *geometry;
    struct color *c = self->colors;
    // The positional arguments stay as they were; sync is keyword only.
    bool sync = false;
    if(k) {
        PyObject *key, *value;
        Py_ssize_t pos = 0;
        while(PyDict_Next(k, &pos, &key, &value)) {
            if(!PyUnicode_Check(key) || PyUnicode_CompareWithASCIIString(key, "sync")) {
                PyErr_Format(PyExc_TypeError,
                        "positionlogger() got an unexpected keyword argument '%S'", key);
                return -1;
            }
            int t = PyObject_IsTrue(value);
            if(t < 0) return -1;
            sync = t;
        }
    }
    self->p = (logger_point*)malloc(sizeof(self->p[0])); // Will be realloc'ed
    self->sp = sync ? (logger_sync*)malloc(sizeof(self->sp[0])) : NULL;
    self->npts = self->mpts = 0;
    self->exit = self->clear = 0;
    self->changed = 1;
    self->st = NULL;
    self->is_xyuv = 0;
    self->foam_z = 0;
    self->foam_w = 1.5;  // temporarily hard-code
    if(!PyArg_ParseTuple(a, "O!(BBBB)(BBBB)(BBBB)(BBBB)(BBBB)(BBBB)s|i",
            &Stat_Type, &self->st,
            &c[0].r,&c[0].g, &c[0].b, &c[0].a,
            &c[1].r,&c[1].g, &c[1].b, &c[1].a,
            &c[2].r,&c[2].g, &c[2].b, &c[2].a,
            &c[3].r,&c[3].g, &c[3].b, &c[3].a,
            &c[4].r,&c[4].g, &c[4].b, &c[4].a,
            &c[5].r,&c[5].g, &c[5].b, &c[5].a,
            &geometry, &self->is_xyuv
            ))
        return -1;
    Py_INCREF(self->st);
    self->geometry = strdup(geometry);
    return 0;
}

static void Logger_dealloc(pyPositionLogger *s) {
    free(s->p);
    free(s->sp);
    Py_XDECREF(s->st);
    free(s->geometry);
    PyObject_Del(s);
}

static PyObject *Logger_set_depth(pyPositionLogger *s, PyObject *o) {
    double z, w;
    if(!PyArg_ParseTuple(o, "dd:logger.set_depth", &z, &w)) return NULL;
    s->foam_z = z;
    s->foam_w = w;
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *Logger_set_colors(pyPositionLogger *s, PyObject *a) {
    struct color *c = s->colors;
    if(!PyArg_ParseTuple(a, "(BBBB)(BBBB)(BBBB)(BBBB)(BBBB)(BBBB)",
            &c[0].r,&c[0].g, &c[0].b, &c[0].a,
            &c[1].r,&c[1].g, &c[1].b, &c[1].a,
            &c[2].r,&c[2].g, &c[2].b, &c[2].a,
            &c[3].r,&c[3].g, &c[3].b, &c[3].a,
            &c[4].r,&c[4].g, &c[4].b, &c[4].a,
            &c[5].r,&c[5].g, &c[5].b, &c[5].a
            ))
        return NULL;

    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *Logger_get_colors(pyPositionLogger *s, PyObject *) {
    struct color *c = s->colors;
    PyObject *result = NULL;
        result = Py_BuildValue("(BBBB)(BBBB)(BBBB)(BBBB)(BBBB)(BBBB)",
             c[0].r,c[0].g,c[0].b,c[0].a,
             c[1].r,c[1].g,c[1].b,c[1].a,
             c[2].r,c[2].g,c[2].b,c[2].a,
             c[3].r,c[3].g,c[3].b,c[3].a,
             c[4].r,c[4].g,c[4].b,c[4].a,
             c[5].r,c[5].g,c[5].b,c[5].a);
    return result;
    }

static double dist2(double x1, double y1, double x2, double y2) {
    double dx = x2-x1;
    double dy = y2-y1;
    return dx*dx + dy*dy;
}

static PyObject *Logger_start(pyPositionLogger *s, PyObject *o) {
    double interval;
    struct timespec ts;

    if(!PyArg_ParseTuple(o, "d:logger.start", &interval)) return NULL;
    ts.tv_sec = (int)interval;
    ts.tv_nsec = (long int)(1e9 * (interval - ts.tv_sec));

    Py_INCREF(s->st);

    s->exit = 0;
    s->clear = 0;
    s->npts = 0;

    Py_BEGIN_ALLOW_THREADS
    while(!s->exit) {
        if(s->clear) {
            s->npts = 0;
            s->lpts = 0;
            s->clear = 0;
        }
        if(s->st->c->valid() && s->st->c->peek() == EMC_STAT_TYPE) {
            EMC_STAT *status = static_cast<EMC_STAT*>(s->st->c->get_address());
            int colornum = status->motion.traj.motion_type;
            if(colornum < 0 || colornum >= NUMCOLORS) colornum = 0;
            struct color c = s->colors[colornum];
            struct logger_point *op = &s->p[s->npts-1];
            struct logger_point *oop = &s->p[s->npts-2];
            bool add_point = s->npts < 2 || c != op->c;
            struct logger_sync sy = {};
            if(s->sp) {
                sy.mode = status->motion.traj.spindle_sync_mode;
                sy.pitch = status->motion.traj.spindle_sync_pitch;
                sy.index_pulse_angle_offset =
                    status->motion.traj.spindle_sync_index_pulse_angle_offset;
                // A synch starting or changing starts a point of its own,
                // so the start of a synched move, where its phase is set,
                // is not merged into a colinear move before it.
                if(s->npts) {
                    const struct logger_sync &osy = s->sp[s->npts-1];
                    add_point = add_point || sy.mode != osy.mode
                        || sy.pitch != osy.pitch
                        || sy.index_pulse_angle_offset != osy.index_pulse_angle_offset;
                }
            }
            double x, y, z, rx, ry, rz;
            if(s->is_xyuv) {
                x = status->motion.traj.position.tran.x - status->task.toolOffset.tran.x,
                y = status->motion.traj.position.tran.y - status->task.toolOffset.tran.y,
                z = s->foam_z;
                rx = status->motion.traj.position.u - status->task.toolOffset.u,
                ry = status->motion.traj.position.v - status->task.toolOffset.v,
                rz = s->foam_w;
                /* TODO .01, the distance at which a preview line is dropped,
                 * should either be dependent on units or configurable, because
                 * 0.1 is inappropriate for mm systems
                 */
                add_point = add_point || (dist2(x, y, oop->x, oop->y) > .01)
                    || (dist2(rx, ry, oop->rx, oop->ry) > .01);
                add_point = add_point || !colinear( x, y, z,
                                op->x, op->y, op->z,
                                oop->x, oop->y, oop->z);
                add_point = add_point || !colinear( rx, ry, rz,
                                op->rx, op->ry, op->rz,
                                oop->rx, oop->ry, oop->rz);
            } else {
                double pt[9] = {
                    status->motion.traj.position.tran.x - status->task.toolOffset.tran.x,
                    status->motion.traj.position.tran.y - status->task.toolOffset.tran.y,
                    status->motion.traj.position.tran.z - status->task.toolOffset.tran.z,
                    status->motion.traj.position.a - status->task.toolOffset.a,
                    status->motion.traj.position.b - status->task.toolOffset.b,
                    status->motion.traj.position.c - status->task.toolOffset.c,
                    status->motion.traj.position.u - status->task.toolOffset.u,
                    status->motion.traj.position.v - status->task.toolOffset.v,
                    status->motion.traj.position.w - status->task.toolOffset.w};

                double p[3];
                vertex9(pt, p, s->geometry);
                x = p[0]; y = p[1]; z = p[2];
                rx = pt[3]; ry = -pt[4]; rz = pt[5];

                add_point = add_point || !colinear( x, y, z,
                                op->x, op->y, op->z,
                                oop->x, oop->y, oop->z);
            }
            if(add_point) {
                // 1 or 2 points may be added, make room whenever
                // fewer than 2 are left
                bool changed_color = s->npts && c != op->c;
                if(s->npts+2 > s->mpts) {
                    LOCK();
                    if(s->mpts >= MAX_POINTS) {
                        int adjust = MAX_POINTS / 10;
                        if(adjust < 2) adjust = 2;
                        s->npts -= adjust;
                        memmove(s->p, s->p + adjust,
                                sizeof(struct logger_point) * s->npts);
                        if(s->sp)
                            memmove(s->sp, s->sp + adjust,
                                    sizeof(struct logger_sync) * s->npts);
                    } else {
                        s->mpts = 2 * s->mpts + 2;
                        s->changed = 1;
                        s->p = (struct logger_point*) realloc(s->p,
                                    sizeof(struct logger_point) * s->mpts);
                        if(s->sp)
                            s->sp = (struct logger_sync*) realloc(s->sp,
                                        sizeof(struct logger_sync) * s->mpts);
                    }
                    UNLOCK();
                    op = &s->p[s->npts-1];
                    oop = &s->p[s->npts-2];
                }
                if(changed_color) {
                    {
                    struct logger_point &np = s->p[s->npts];
                    np.x = op->x; np.y = op->y; np.z = op->z;
                    np.rx = rx; np.ry = ry; np.rz = rz;
                    np.c = np.c2 = c;
                    }
                    {
                    struct logger_point &np = s->p[s->npts+1];
                    np.x = x; np.y = y; np.z = z;
                    np.rx = rx; np.ry = ry; np.rz = rz;
                    np.c = np.c2 = c;
                    }
                    if(s->sp) s->sp[s->npts] = s->sp[s->npts+1] = sy;
                    s->npts += 2;
                } else {
                    struct logger_point &np = s->p[s->npts];
                    np.x = x; np.y = y; np.z = z;
                    np.rx = rx; np.ry = ry; np.rz = rz;
                    np.c = np.c2 = c;
                    if(s->sp) s->sp[s->npts] = sy;
                    s->npts++;
                }
            } else {
                struct logger_point &np = s->p[s->npts-1];
                np.x = x; np.y = y; np.z = z;
                np.rx = rx; np.ry = ry; np.rz = rz;
            }
        }
        nanosleep(&ts, NULL);
    }
    Py_END_ALLOW_THREADS
    Py_DECREF(s->st);
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject* Logger_clear(pyPositionLogger *s, PyObject * /*o*/) {
    s->clear = true;
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject* Logger_stop(pyPositionLogger *s, PyObject * /*o*/) {
    s->exit = true;
    Py_INCREF(Py_None);
    return Py_None;
}

// Retired: this plotted the backplot through the fixed-function client-state
// vertex arrays (glVertexPointer/glColorPointer/glDrawArrays), which the 3.3
// core profile does not have.  The name and return value are kept for
// out-of-tree callers; it no longer draws.  Replacement: points(), which hands
// the same buffer to the core renderer for VBO upload — and which advances
// lpts, so the tool marker still tracks the plotted line.
static PyObject* Logger_call(pyPositionLogger * /*s*/, PyObject * /*o*/) {
    static bool warned = false;
    if(!warned) {
        warned = true;
        if(PyErr_WarnEx(PyExc_DeprecationWarning,
                    "positionlogger.call() no longer draws; use positionlogger.points()",
                    1) < 0)
            return NULL;
    }
    Py_INCREF(Py_None);
    return Py_None;
}

static PyObject *Logger_last(pyPositionLogger *s, PyObject *o) {
    int flag=1;
    if(!PyArg_ParseTuple(o, "|i:emc.positionlogger.last", &flag)) return NULL;
    PyObject *result = NULL;
    LOCK();
    int idx = flag ? s->lpts : s->npts;
    if(!idx) {
        Py_INCREF(Py_None);
        result = Py_None;
    } else {
        result = PyTuple_New(6);
        struct logger_point &p = s->p[idx-1];
        PyTuple_SET_ITEM(result, 0, PyFloat_FromDouble(p.x));
        PyTuple_SET_ITEM(result, 1, PyFloat_FromDouble(p.y));
        PyTuple_SET_ITEM(result, 2, PyFloat_FromDouble(p.z));
        PyTuple_SET_ITEM(result, 3, PyFloat_FromDouble(p.rx));
        PyTuple_SET_ITEM(result, 4, PyFloat_FromDouble(p.ry));
        PyTuple_SET_ITEM(result, 5, PyFloat_FromDouble(p.rz));
    }
    UNLOCK();
    return result;
}

// Additive accessor for the OpenGL 3.3 core renderer: hand Python a private
// copy of the logged-point ring buffer so it can upload changed ranges to a
// VBO, instead of the deprecated immediate-mode Logger_call. The copy is taken
// under the same lock that guards realloc/memmove of s->p in the sampler
// thread. Returns (bytes, npts, is_xyuv); each point is a `struct logger_point`
// (see the matching numpy dtype in rs274.glcanon_bake.LOGGER_DTYPE).
//
// This is the core renderer's draw-time handoff of the plotted points, so it
// advances lpts to npts exactly as Logger_call did. Logger_last(flag=1) reads
// lpts to report the last *drawn* point (used to position the tool marker so it
// stays in sync with the plotted line); without this, lpts stays 0 and the tool
// marker snaps to the origin whenever the live plot is shown.
static PyObject *Logger_get_points(pyPositionLogger *s, PyObject * /*o*/) {
    LOCK();
    int npts = s->npts;
    if(npts < 0) npts = 0;
    Py_ssize_t nbytes = (Py_ssize_t)npts * (Py_ssize_t)sizeof(struct logger_point);
    PyObject *buf = PyBytes_FromStringAndSize((const char*)s->p, nbytes);
    int is_xyuv = s->is_xyuv;
    s->lpts = s->npts;
    UNLOCK();
    if(!buf) return NULL;
    return Py_BuildValue("Nii", buf, npts, is_xyuv);
}

// The spindle synch of each point points() returns, same indices, for a
// logger made with sync=True; None otherwise. Returns (bytes, npts); each
// entry is a `struct logger_sync`, 12 bytes: uint8 mode, 3 pad bytes,
// float32 pitch, float32 index_pulse_angle_offset (numpy: [('mode','u1'),
// ('pad','u1',3), ('pitch','f4'), ('index_pulse_angle_offset','f4')]). An
// entry is the state the point was taken under, so it describes the line
// that ends at that point. Does not advance lpts: points() does that.
static PyObject *Logger_get_sync_points(pyPositionLogger *s, PyObject * /*o*/) {
    LOCK();
    if(!s->sp) {
        UNLOCK();
        Py_RETURN_NONE;
    }
    int npts = s->npts;
    if(npts < 0) npts = 0;
    Py_ssize_t nbytes = (Py_ssize_t)npts * (Py_ssize_t)sizeof(struct logger_sync);
    PyObject *buf = PyBytes_FromStringAndSize((const char*)s->sp, nbytes);
    UNLOCK();
    if(!buf) return NULL;
    return Py_BuildValue("Ni", buf, npts);
}

static PyMemberDef Logger_members[] = {
    {(char*)"npts", T_INT, offsetof(pyPositionLogger, npts), READONLY, NULL},
    {},
};

static PyMethodDef Logger_methods[] = {
    {"start", (PyCFunction)Logger_start, METH_VARARGS,
        "Start the position logger and run every ARG seconds"},
    {"clear", (PyCFunction)Logger_clear, METH_NOARGS,
        "Clear the position logger"},
    {"stop", (PyCFunction)Logger_stop, METH_NOARGS,
        "Stop the position logger"},
    {"call", (PyCFunction)Logger_call, METH_NOARGS,
        "Plot the backplot now"},
    {"points", (PyCFunction)Logger_get_points, METH_NOARGS,
        "Return (bytes, npts, is_xyuv): a copy of the logged point buffer for "
        "VBO upload by the core renderer"},
    {"sync_points", (PyCFunction)Logger_get_sync_points, METH_NOARGS,
        "Return (bytes, npts): the spindle synch of each point of points(), "
        "12 bytes each (uint8 mode, 3 pad, float32 pitch, "
        "float32 index_pulse_angle_offset), "
        "or None unless the logger was made with sync=True"},
    {"set_depth", (PyCFunction)Logger_set_depth, METH_VARARGS,
        "set the Z and W depths for foam cutter"},
    {"set_colors", (PyCFunction)Logger_set_colors, METH_VARARGS,
        "set the plotting colors"},
    {"get_colors", (PyCFunction)Logger_get_colors, METH_NOARGS,
        "get the plotting colors"},
    {"last", (PyCFunction)Logger_last, METH_VARARGS,
        "Return the most recent point on the plot or None"},
    {},
};

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
static PyTypeObject PositionLoggerType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    "linuxcnc.positionlogger",   /*tp_name*/
    sizeof(pyPositionLogger), /*tp_basicsize*/
    0,                      /*tp_itemsize*/
    /* methods */
    (destructor)Logger_dealloc, /*tp_dealloc*/
    0,                      /*tp_print*/
    0,                      /*tp_getattr*/
    0,                      /*tp_setattr*/
    0,                      /*tp_compare*/
    0,                      /*tp_repr*/
    0,                      /*tp_as_number*/
    0,                      /*tp_as_sequence*/
    0,                      /*tp_as_mapping*/
    0,                      /*tp_hash*/
    0,                      /*tp_call*/
    0,                      /*tp_str*/
    0,                      /*tp_getattro*/
    0,                      /*tp_setattro*/
    0,                      /*tp_as_buffer*/
    Py_TPFLAGS_DEFAULT,     /*tp_flags*/
    0,                      /*tp_doc*/
    0,                      /*tp_traverse*/
    0,                      /*tp_clear*/
    0,                      /*tp_richcompare*/
    0,                      /*tp_weaklistoffset*/
    0,                      /*tp_iter*/
    0,                      /*tp_iternext*/
    Logger_methods,         /*tp_methods*/
    Logger_members,         /*tp_members*/
    0,                      /*tp_getset*/
    0,                      /*tp_base*/
    0,                      /*tp_dict*/
    0,                      /*tp_descr_get*/
    0,                      /*tp_descr_set*/
    0,                      /*tp_dictoffset*/
    (initproc)Logger_init,  /*tp_init*/
    0,                      /*tp_alloc*/
    PyType_GenericNew,      /*tp_new*/
    0,                      /*tp_free*/
    0,                      /*tp_is_gc*/
    0,                      /*tp_bases*/
    0,                      /*tp_mro*/
    0,                      /*tp_cache*/
    0,                      /*tp_subclasses*/
    0,                      /*tp_weaklink*/
    0,                      /*tp_del*/
    0,                      /*tp_version_tag*/
    0,                      /*tp_finalize*/
#if PY_VERSION_HEX >= 0x030800f0	// 3.8
    0,                      /*tp_vectorcall*/
#if PY_VERSION_HEX >= 0x030c00f0	// 3.12
    0,                      /*tp_watched*/
#if PY_VERSION_HEX >= 0x030d00f0	// 3.13
    0,                      /*tp_versions_used*/
#endif
#endif
#endif
};
#pragma GCC diagnostic pop

static PyMethodDef emc_methods[] = {
#define METH(name, doc) { #name, (PyCFunction) py##name, METH_VARARGS, doc }
METH(draw_lines, "Retired: no longer draws, use rs274.glcanon_scene"),
METH(draw_dwells, "Retired: no longer draws, use rs274.glcanon_scene"),
METH(line9, "Retired: no longer draws, use rs274.glcanon_scene"),
METH(vertex9, "Get the 3d location for a 9d point"),
METH(gui_rot_offsets, "Set x,y,z offsets for A,B,C rotations"),
METH(gui_respect_offsets, "Enable rotations about g5x,g92 offsets"),
    {}
#undef METH
};

/* ENUM defines an integer constant with the same name as the C constant.
 * ENUMX defines an integer constant with the first i characters of the C
 * constant name removed (so that ENUMX(4,RCS_TASK_MODE_MDI) creates a constant
 * named TASK_MODE_MDI) */

#define ENUM(e) PyModule_AddIntConstant(m, const_cast<char*>(#e), e)
#define ENUMX(x,e) PyModule_AddIntConstant(m, x + const_cast<char*>(#e), e)

static struct PyModuleDef linuxcnc_moduledef = {
    PyModuleDef_HEAD_INIT, /* m_base */
    "linuxcnc",            /* m_name */
    "Interface to LinuxCNC", /* m_doc */
    -1,                    /* m_size */
    emc_methods,           /* m_methods */
    NULL,                  /* m_slots */
    NULL,                  /* m_travese */
    NULL,                  /* m_clear */
    NULL,                  /* m_free */
};

PyMODINIT_FUNC PyInit_linuxcnc(void);
PyMODINIT_FUNC PyInit_linuxcnc(void)
{

    verbose_nml_error_messages = 0;
    clear_rcs_print_flag(~0);

    PyType_Ready(&Stat_Type);
    PyType_Ready(&Command_Type);
    PyType_Ready(&Error_Type);
    PyType_Ready(&Ini_Type);
    error = PyErr_NewException((char*)"linuxcnc.error", PyExc_RuntimeError, NULL);

    m = PyModule_Create(&linuxcnc_moduledef);
    PyModule_AddObject(m, "stat", (PyObject*)&Stat_Type);
    PyModule_AddObject(m, "command", (PyObject*)&Command_Type);
    PyModule_AddObject(m, "error_channel", (PyObject*)&Error_Type);
    PyModule_AddObject(m, "ini", (PyObject*)&Ini_Type);
    PyModule_AddObject(m, "error", error);

    PyType_Ready(&PositionLoggerType);
    PyModule_AddObject(m, "positionlogger", (PyObject*)&PositionLoggerType);
    pthread_mutex_init(&mutex, NULL);

    PyModule_AddStringConstant(m, "PREFIX", EMC2_HOME);
    PyModule_AddStringConstant(m, "SHARE", EMC2_HOME "/share");
    PyModule_AddStringConstant(m, "nmlfile", EMC2_DEFAULT_NMLFILE);

    PyModule_AddIntConstant(m, "OPERATOR_ERROR", EMC_OPERATOR_ERROR_TYPE);
    PyModule_AddIntConstant(m, "OPERATOR_TEXT", EMC_OPERATOR_TEXT_TYPE);
    PyModule_AddIntConstant(m, "OPERATOR_DISPLAY", EMC_OPERATOR_DISPLAY_TYPE);
    PyModule_AddIntConstant(m, "NML_ERROR", NML_ERROR_TYPE);
    PyModule_AddIntConstant(m, "NML_TEXT", NML_TEXT_TYPE);
    PyModule_AddIntConstant(m, "NML_DISPLAY", NML_DISPLAY_TYPE);

    PyStructSequence_InitType(&ToolResultType, &tool_result_desc);
    PyModule_AddObject(m, "tool", (PyObject*)&ToolResultType);
    PyModule_AddObject(m, "version", PyUnicode_FromString(PACKAGE_VERSION));

    ENUMX(4, EMC_LINEAR);
    ENUMX(4, EMC_ANGULAR);

    PyModule_AddIntConstant(m, "INTERP_IDLE", (int)EMC_TASK_INTERP::IDLE);
    PyModule_AddIntConstant(m, "INTERP_READING", (int)EMC_TASK_INTERP::READING);
    PyModule_AddIntConstant(m, "INTERP_PAUSED", (int)EMC_TASK_INTERP::PAUSED);
    PyModule_AddIntConstant(m, "INTERP_WAITING", (int)EMC_TASK_INTERP::WAITING);

    PyModule_AddIntConstant(m, "MODE_MDI", (int)EMC_TASK_MODE::MDI);
    PyModule_AddIntConstant(m, "MODE_MANUAL", (int)EMC_TASK_MODE::MANUAL);
    PyModule_AddIntConstant(m, "MODE_AUTO", (int)EMC_TASK_MODE::AUTO);

    PyModule_AddIntConstant(m, "STATE_OFF", (int)EMC_TASK_STATE::OFF);
    PyModule_AddIntConstant(m, "STATE_ON", (int)EMC_TASK_STATE::ON);
    PyModule_AddIntConstant(m, "STATE_ESTOP", (int)EMC_TASK_STATE::ESTOP);
    PyModule_AddIntConstant(m, "STATE_ESTOP_RESET", (int)EMC_TASK_STATE::ESTOP_RESET);

    ENUMX(6, LOCAL_SPINDLE_FORWARD);
    ENUMX(6, LOCAL_SPINDLE_REVERSE);
    ENUMX(6, LOCAL_SPINDLE_OFF);
    ENUMX(6, LOCAL_SPINDLE_INCREASE);
    ENUMX(6, LOCAL_SPINDLE_DECREASE);
    ENUMX(6, LOCAL_SPINDLE_CONSTANT);

    ENUMX(6, LOCAL_MIST_ON);
    ENUMX(6, LOCAL_MIST_OFF);

    ENUMX(6, LOCAL_FLOOD_ON);
    ENUMX(6, LOCAL_FLOOD_OFF);

    ENUMX(6, LOCAL_BRAKE_ENGAGE);
    ENUMX(6, LOCAL_BRAKE_RELEASE);

    ENUMX(6, LOCAL_JOG_STOP);
    ENUMX(6, LOCAL_JOG_CONTINUOUS);
    ENUMX(6, LOCAL_JOG_INCREMENT);

    ENUMX(6, LOCAL_AUTO_RUN);
    ENUMX(6, LOCAL_AUTO_PAUSE);
    ENUMX(6, LOCAL_AUTO_RESUME);
    ENUMX(6, LOCAL_AUTO_STEP);
    ENUMX(6, LOCAL_AUTO_REVERSE);
    ENUMX(6, LOCAL_AUTO_FORWARD);

    PyModule_AddIntConstant(m, "TRAJ_MODE_FREE", (int)EMC_TRAJ_MODE::FREE);
    PyModule_AddIntConstant(m, "TRAJ_MODE_COORD", (int)EMC_TRAJ_MODE::COORD);
    PyModule_AddIntConstant(m, "TRAJ_MODE_TELEOP", (int)EMC_TRAJ_MODE::TELEOP);

    ENUMX(4, EMC_MOTION_TYPE_TRAVERSE);
    ENUMX(4, EMC_MOTION_TYPE_FEED);
    ENUMX(4, EMC_MOTION_TYPE_ARC);
    ENUMX(4, EMC_MOTION_TYPE_TOOLCHANGE);
    ENUMX(4, EMC_MOTION_TYPE_PROBING);
    ENUMX(4, EMC_MOTION_TYPE_INDEXROTARY);

    ENUMX(4, EMC_SPINDLE_SYNC_NONE);
    ENUMX(4, EMC_SPINDLE_SYNC_VELOCITY);
    ENUMX(4, EMC_SPINDLE_SYNC_POSITION);

    ENUM(KINEMATICS_IDENTITY);
    ENUM(KINEMATICS_FORWARD_ONLY);
    ENUM(KINEMATICS_INVERSE_ONLY);
    ENUM(KINEMATICS_BOTH);

    ENUM(KINSTYPE_IDENTITY);
    ENUM(KINSTYPE_PRIMARY);
    ENUM(KINSTYPE_MACHINE);

    ENUMX(4, EMC_DEBUG_CONFIG);
    ENUMX(4, EMC_DEBUG_VERSIONS);
    ENUMX(4, EMC_DEBUG_TASK_ISSUE);
    ENUMX(4, EMC_DEBUG_NML);
    ENUMX(4, EMC_DEBUG_MOTION_TIME);
    ENUMX(4, EMC_DEBUG_INTERP);
    ENUMX(4, EMC_DEBUG_RCS);
    ENUMX(4, EMC_DEBUG_INTERP_LIST);
    ENUMX(4, EMC_DEBUG_OWORD);
    ENUMX(4, EMC_DEBUG_REMAP);
    ENUMX(4, EMC_DEBUG_PYTHON);
    ENUMX(4, EMC_DEBUG_STATE_TAGS);

    PyModule_AddIntConstant(m, "EXEC_ERROR", (int)EMC_TASK_EXEC::ERROR);
    PyModule_AddIntConstant(m, "EXEC_DONE", (int)EMC_TASK_EXEC::DONE);
    PyModule_AddIntConstant(m, "EXEC_WAITING_FOR_MOTION", (int)EMC_TASK_EXEC::WAITING_FOR_MOTION);
    PyModule_AddIntConstant(m, "EXEC_WAITING_FOR_MOTION_QUEUE", (int)EMC_TASK_EXEC::WAITING_FOR_MOTION_QUEUE);
    PyModule_AddIntConstant(m, "EXEC_WAITING_FOR_IO", (int)EMC_TASK_EXEC::WAITING_FOR_IO);
    PyModule_AddIntConstant(m, "EXEC_WAITING_FOR_MOTION_AND_IO", (int)EMC_TASK_EXEC::WAITING_FOR_MOTION_AND_IO);
    PyModule_AddIntConstant(m, "EXEC_WAITING_FOR_DELAY", (int)EMC_TASK_EXEC::WAITING_FOR_DELAY);
    PyModule_AddIntConstant(m, "EXEC_WAITING_FOR_SYSTEM_CMD", (int)EMC_TASK_EXEC::WAITING_FOR_SYSTEM_CMD);
    PyModule_AddIntConstant(m, "EXEC_WAITING_FOR_SPINDLE_ORIENTED", (int)EMC_TASK_EXEC::WAITING_FOR_SPINDLE_ORIENTED);

    ENUMX(7, EMCMOT_MAX_JOINTS);
    ENUMX(7, EMCMOT_MAX_AXIS);


    PyModule_AddIntConstant(m, "RCS_DONE", (int)RCS_STATUS::DONE);
    PyModule_AddIntConstant(m, "RCS_EXEC", (int)RCS_STATUS::EXEC);
    PyModule_AddIntConstant(m, "RCS_ERROR", (int)RCS_STATUS::ERROR);
    return m;
}


// # vim:sw=4:sts=4:et:ts=8:
