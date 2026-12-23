/* Release launcher for the worker and MCP sidecars (chudware-worker, chudware-mcp).
 *
 * It embeds the bundled CPython (packaging/stage_python_runtime.py) and runs
 * services.compiled_entry with the arguments it was given, so the process keeps the name
 * and path that hostd, the GUI, the installers and the sandbox attestation look for.
 *
 *   Linux:   <payload>/usr/bin/chudware-worker, runtime in <payload>/usr/lib/chudware-python
 *   Windows: <app>\sidecars\chudware-worker.exe, runtime in <app>\sidecars\python
 *
 * The interpreter is isolated: no PYTHON* variable, user site directory, current directory
 * or script directory reaches sys.path, and nothing writes bytecode into the installation
 * (its files are listed in the signed payload manifest). services/packaged.py reads the
 * installation folder from -X chudware_payload. The generated prompt and role tables are
 * the built-in module chudware_protected_assets, so they are never a file on disk.
 */
#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <marshal.h>

#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "chudware_protected_assets.h" /* kProtectedAssetsCode, kProtectedAssetsSize */

#ifdef _WIN32
#include <windows.h>
#define SEP L'\\'
#else
#include <unistd.h>
#define SEP L'/'
#endif

static int protected_assets_exec(PyObject *module) {
    PyObject *code = PyMarshal_ReadObjectFromString((const char *)kProtectedAssetsCode,
                                                    (Py_ssize_t)kProtectedAssetsSize);
    if (code == NULL) return -1;
    PyObject *globals = PyModule_GetDict(module); /* borrowed */
    if (PyDict_SetItemString(globals, "__builtins__", PyEval_GetBuiltins()) < 0) {
        Py_DECREF(code);
        return -1;
    }
    PyObject *result = PyEval_EvalCode(code, globals, globals);
    Py_DECREF(code);
    if (result == NULL) return -1;
    Py_DECREF(result);
    return 0;
}

static PyModuleDef_Slot protected_assets_slots[] = {
    {Py_mod_exec, (void *)protected_assets_exec},
    {0, NULL},
};

static struct PyModuleDef protected_assets_module = {
    PyModuleDef_HEAD_INIT, "chudware_protected_assets", NULL, 0, NULL,
    protected_assets_slots, NULL, NULL, NULL,
};

static PyObject *PyInit_chudware_protected_assets(void) {
    return PyModuleDef_Init(&protected_assets_module);
}

static void fail(const wchar_t *what) {
    fwprintf(stderr, L"chudware sidecar: %ls\n", what);
    exit(70);
}

/* Absolute path of this executable, malloc'd. */
static wchar_t *own_path(void) {
#ifdef _WIN32
    DWORD capacity = 32768;
    wchar_t *buffer = malloc(capacity * sizeof(wchar_t));
    if (buffer == NULL) fail(L"out of memory");
    DWORD length = GetModuleFileNameW(NULL, buffer, capacity);
    if (length == 0 || length >= capacity) fail(L"cannot resolve its own path");
    return buffer;
#else
    char target[4096];
    ssize_t length = readlink("/proc/self/exe", target, sizeof target - 1);
    if (length <= 0) fail(L"cannot resolve its own path");
    target[length] = '\0';
    wchar_t *wide = Py_DecodeLocale(target, NULL);
    if (wide == NULL) fail(L"cannot decode its own path");
    return wide;
#endif
}

/* Copy of *path* without its last component (no trailing separator). */
static wchar_t *parent_of(const wchar_t *path) {
    const wchar_t *cut = wcsrchr(path, SEP);
    if (cut == NULL || cut == path) fail(L"its own path has no parent folder");
    size_t length = (size_t)(cut - path);
    wchar_t *parent = malloc((length + 1) * sizeof(wchar_t));
    if (parent == NULL) fail(L"out of memory");
    wmemcpy(parent, path, length);
    parent[length] = L'\0';
    return parent;
}

static wchar_t *join(const wchar_t *left, const wchar_t *right) {
    size_t size = wcslen(left) + wcslen(right) + 1;
    wchar_t *joined = malloc(size * sizeof(wchar_t));
    if (joined == NULL) fail(L"out of memory");
    wcscpy(joined, left);
    wcscat(joined, right);
    return joined;
}

static void check(PyStatus status, PyConfig *config) {
    if (PyStatus_Exception(status)) {
        PyConfig_Clear(config);
        Py_ExitStatusException(status);
    }
}

#ifdef _WIN32
int wmain(int argc, wchar_t **argv)
#else
int main(int argc, char **argv)
#endif
{
    if (PyImport_AppendInittab("chudware_protected_assets", PyInit_chudware_protected_assets) != 0)
        fail(L"cannot register the protected asset tables");

    /* UTF-8 whatever the system's language is. An isolated interpreter reads neither the
     * locale nor PYTHONUTF8, so on Linux it could only pass ASCII to the programs it starts,
     * and on Windows it read and wrote text files in the ANSI code page. */
    PyPreConfig before;
    PyPreConfig_InitIsolatedConfig(&before);
    before.utf8_mode = 1;
    PyStatus status = Py_PreInitialize(&before);
    if (PyStatus_Exception(status)) Py_ExitStatusException(status);

    wchar_t *executable = own_path();
    wchar_t *folder = parent_of(executable);
#ifdef _WIN32
    wchar_t *home = join(folder, L"\\python");
    /* The sidecars live in <app>\sidecars; the installation is the app's folder. */
    const wchar_t *name = wcsrchr(folder, SEP);
    wchar_t *payload = (name != NULL && _wcsicmp(name + 1, L"sidecars") == 0) ? parent_of(folder)
                                                                             : folder;
#else
    wchar_t *home = join(folder, L"/../lib/chudware-python");
    wchar_t *payload = folder;
#endif
    wchar_t *payload_option = join(L"chudware_payload=", payload);

    PyConfig config;
    PyConfig_InitIsolatedConfig(&config);
    /* Isolated defaults that a service process needs the other way round. */
    config.install_signal_handlers = 1;
    config.configure_c_stdio = 1;
    config.write_bytecode = 0;
    config.pathconfig_warnings = 0;
    check(PyConfig_SetString(&config, &config.home, home), &config);
    check(PyConfig_SetString(&config, &config.program_name, executable), &config);
    check(PyConfig_SetString(&config, &config.executable, executable), &config);
    check(PyConfig_SetString(&config, &config.run_module, L"services.compiled_entry"), &config);
    check(PyWideStringList_Append(&config.xoptions, payload_option), &config);
#ifdef _WIN32
    check(PyConfig_SetArgv(&config, argc, argv), &config);
#else
    check(PyConfig_SetBytesArgv(&config, argc, argv), &config);
#endif
    check(Py_InitializeFromConfig(&config), &config);
    PyConfig_Clear(&config);
    return Py_RunMain();
}
