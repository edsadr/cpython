/* N|Solid hooks: see Include/internal/pycore_nsolid.h. */

#include "Python.h"
#include "pycore_initconfig.h"    // _Py_get_xoption(), _Py_GetEnv()
#include "pycore_runtime.h"        // _Py_ID()
#include "pycore_nsolid.h"

#include <wchar.h>                // wcschr(), wcscmp()


/* The variables that enable the agent, as they do N|Solid's for Node.js. */
static const char * const enabling_variables[] = {
    "NSOLID_COMMAND",
    "NSOLID_GRPC",
    "NSOLID_SAAS",
    "NSOLID_OTLP",
    "NSOLID_STATSD",
};

static int enabled = 0;
static PyTime_t marks[_PyNSolid_MARK_COUNT];
static int has_exit_code = 0;
static int exit_code = 0;
// Points to the agent's struct; set and cleared atomically.
static const _PyNSolid_Callbacks *callbacks = NULL;

int _PyNSolid_gil_stats_enabled = 0;


void
_PyNSolid_SetMark(_PyNSolid_Mark mark)
{
    assert(0 <= mark && mark < _PyNSolid_MARK_COUNT);
    PyTime_t now;
    if (PyTime_MonotonicRaw(&now) < 0 || now == 0) {
        return;
    }
    PyTime_t unset = 0;
    (void)_Py_atomic_compare_exchange_int64(&marks[mark], &unset, now);
}


static void
start_agent(void)
{
    PyObject *start = PyImport_ImportModuleAttrString("_nsolid", "_start");
    if (start != NULL) {
        PyObject *res = PyObject_CallNoArgs(start);
        Py_DECREF(start);
        if (res != NULL) {
            Py_DECREF(res);
            return;
        }
    }
    else if (PyErr_ExceptionMatches(PyExc_ModuleNotFoundError)) {
        PyObject *exc = PyErr_GetRaisedException();
        PyObject *name = PyObject_GetAttr(exc, &_Py_ID(name));
        int missing = (name != NULL && PyUnicode_Check(name)
                       && PyUnicode_EqualToUTF8(name, "_nsolid"));
        Py_XDECREF(name);
        if (missing) {
            Py_DECREF(exc);
            PySys_WriteStderr(
                "N|Solid: -X nsolid or an NSOLID_* environment variable "
                "enables the agent, but this Python has no _nsolid module\n");
            return;
        }
        PyErr_Clear();
        PyErr_SetRaisedException(exc);
    }
    // The application runs without the agent.
    PyErr_FormatUnraisable("Exception ignored while starting N|Solid's agent");
}


PyStatus
_PyNSolid_Init(const PyConfig *config)
{
    int on = 0;
    const wchar_t *option = _Py_get_xoption(&config->xoptions, L"nsolid");
    if (option != NULL) {
        const wchar_t *sep = wcschr(option, L'=');
        if (sep == NULL || wcscmp(sep + 1, L"1") == 0) {
            on = 1;
        }
        else if (wcscmp(sep + 1, L"0") != 0) {
            return _PyStatus_ERR("-X nsolid=n option: n must be 0 or 1");
        }
    }
    else {
        for (size_t i = 0; i < Py_ARRAY_LENGTH(enabling_variables); i++) {
            if (_Py_GetEnv(config->use_environment, enabling_variables[i])) {
                on = 1;
                break;
            }
        }
    }
    _Py_atomic_store_int_relaxed(&enabled, on);
    if (on) {
        start_agent();
    }
    return _PyStatus_OK();
}


void
_PyNSolid_SetExitCode(int code)
{
    _Py_atomic_store_int_relaxed(&exit_code, code);
    _Py_atomic_store_int_release(&has_exit_code, 1);
}


void
_PyNSolid_OnFinalize(void)
{
    const _PyNSolid_Callbacks *cb = _Py_atomic_exchange_ptr(&callbacks, NULL);
    if (cb == NULL || cb->finalize == NULL) {
        return;
    }
    int has = _Py_atomic_load_int_acquire(&has_exit_code);
    cb->finalize(has, has ? _Py_atomic_load_int_relaxed(&exit_code) : 0);
    if (PyErr_Occurred()) {
        PyErr_FormatUnraisable("Exception ignored in N|Solid's agent "
                               "at finalization");
    }
}


void
_PyNSolid_OnFatalError(int fd, const char *msg)
{
    // Async-signal-safe: one atomic load, then the agent's own callback.
    const _PyNSolid_Callbacks *cb = _Py_atomic_load_ptr_acquire(&callbacks);
    if (cb == NULL || cb->fatal_error == NULL) {
        return;
    }
    cb->fatal_error(fd, msg);
}


int
_PyNSolid_IsEnabled(void)
{
    return _Py_atomic_load_int_relaxed(&enabled);
}


void
_PyNSolid_GetMarks(PyTime_t out[_PyNSolid_MARK_COUNT])
{
    for (int i = 0; i < _PyNSolid_MARK_COUNT; i++) {
        out[i] = _Py_atomic_load_int64_relaxed(&marks[i]);
    }
}


void
_PyNSolid_SetCallbacks(const _PyNSolid_Callbacks *cb)
{
    _Py_atomic_store_ptr_release(&callbacks, (void *)cb);
}


void
_PyNSolid_SetGilStatsEnabled(int on)
{
    _Py_atomic_store_int_relaxed(&_PyNSolid_gil_stats_enabled, on ? 1 : 0);
}
