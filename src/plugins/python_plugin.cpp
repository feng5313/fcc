// ============================================================================
// fcc Python Plugin — Embeds CPython and exposes fcc API to Python scripts
//
// Features:
// 1. Embeds CPython 3.12 interpreter
// 2. Creates 'fcc' Python module wrapping all FccHostApi callbacks
// 3. Auto-loads scripts from <exe_dir>/scripts/*.py
// 4. Supports event callbacks: on_update(time), on_image_loaded(source, w, h)
// 5. Category: FCC_CAT_PYTHON
//
// Build: Links against CPython (python312.lib), runtime needs python312.dll
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#define PY_SSIZE_T_CLEAN
#include "fcc_plugin_api.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <Python.h>
#include <frameobject.h>

#include <string>
#include <vector>
#include <filesystem>
#include <cstring>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <algorithm>
#include <fstream>
#include <thread>
#include <mutex>
#include <atomic>
#include <deque>
#include <tuple>
#include <condition_variable>

namespace fs = std::filesystem;

// fs::path ↔ UTF-8 string conversion helpers (Windows MSVC: .string() returns ACP)
#ifdef _WIN32
static fs::path utf8ToPath(const std::string& utf8) {
    if (utf8.empty()) return fs::path();
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return fs::path();
    std::wstring ws(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, ws.data(), wlen);
    return fs::path(ws);
}
static std::string pathToUtf8(const fs::path& p) {
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (len <= 0) return p.string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
    return s;
}
#else
static fs::path utf8ToPath(const std::string& utf8) { return fs::path(utf8); }
static std::string pathToUtf8(const fs::path& p) { return p.string(); }
#endif

// ============================================================================
// Global state
// ============================================================================
static const FccHostApi* g_host = nullptr;
static bool g_pythonReady = false;
static PyThreadState* g_mainThreadState = nullptr;
static std::string g_pythonHome;  // bundled python runtime directory

// Registered Python callbacks (multiple scripts can register)
static std::vector<PyObject*> g_cbUpdates;
static std::vector<PyObject*> g_cbImageLoaded;
static std::vector<PyObject*> g_cbInputs;

// Script threads (each script runs in its own thread)
static std::vector<std::thread> g_scriptThreads;
static std::mutex g_callbackMutex;

// Forward declarations
static PyObject* createFccModule();
static void loadAutoScripts();
static void checkImageChanged(double curTime);

// Get user-writable site-packages directory: %LOCALAPPDATA%\fcc-python\site-packages
// This avoids permission issues when fcc.exe is installed in protected locations.
static std::string getUserSitePackages() {
#ifdef _WIN32
    char buf[MAX_PATH];
    DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::string dir = std::string(buf) + "\\fcc-python\\site-packages";
        // Ensure directory exists
        fs::create_directories(dir);
        return dir;
    }
#endif
    return "";
}

static std::wstring getUserSitePackagesW() {
    std::string s = getUserSitePackages();
    return std::wstring(s.begin(), s.end());
}

// ============================================================================
// Python error handler — print traceback to fcc log
// ============================================================================
static void handlePyError(const char* context) {
    if (!PyErr_Occurred()) return;
    PyObject *type, *value, *traceback;
    PyErr_Fetch(&type, &value, &traceback);
    PyErr_NormalizeException(&type, &value, &traceback);

    std::string msg = "[Python] Error in ";
    msg += context ? context : "(unknown)";
    msg += ": ";

    if (value) {
        PyObject* str = PyObject_Str(value);
        if (str) {
            const char* s = PyUnicode_AsUTF8(str);
            if (s) msg += s;
            Py_DECREF(str);
        }
    }

    // Get traceback info
    if (traceback) {
        PyObject* tb_mod = PyImport_ImportModule("traceback");
        if (tb_mod) {
            PyObject* tb_str = PyObject_CallMethod(tb_mod, "format_exc", NULL);
            if (tb_str) {
                const char* s = PyUnicode_AsUTF8(tb_str);
                if (s && *s) {
                    msg += "\n";
                    msg += s;
                }
                Py_DECREF(tb_str);
            }
            Py_DECREF(tb_mod);
        }
    }

    if (g_host && g_host->log) {
        g_host->log("%s", msg.c_str());
    }

    Py_XDECREF(type);
    Py_XDECREF(value);
    Py_XDECREF(traceback);
}

// ============================================================================
// Helper: convert const char* to PyObject string (NULL-safe)
// ============================================================================
static inline PyObject* strOrNull(const char* s) {
    if (!s) Py_RETURN_NONE;
    return PyUnicode_FromString(s);
}

// ============================================================================
// Python 'fcc' module method implementations
// ============================================================================

// ---- Config access ----
static PyObject* py_config_get(PyObject* self, PyObject* args, PyObject* kwargs) {
    static const char* type_names[] = {"string", "float", "int", "bool", nullptr};
    const char* key = nullptr;
    const char* typ = "string";
    static char* kwlist[] = {(char*)"key", (char*)"type", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "s|s", kwlist, &key, &typ))
        return nullptr;
    if (strcmp(typ, "float") == 0)
        return PyFloat_FromDouble(g_host->config_get_float(key));
    if (strcmp(typ, "int") == 0)
        return PyLong_FromLong(g_host->config_get_int(key));
    if (strcmp(typ, "bool") == 0)
        return PyBool_FromLong(g_host->config_get_bool(key));
    // default: string
    { const char* v = g_host->config_get_string(key);
      return strOrNull(v); }
}

static PyObject* py_config_set(PyObject* self, PyObject* args, PyObject* kwargs) {
    const char* key = nullptr;
    PyObject* val = nullptr;
    static char* kwlist[] = {(char*)"key", (char*)"value", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "sO", kwlist, &key, &val))
        return nullptr;
    if (PyBool_Check(val)) {
        g_host->config_set_bool(key, val == Py_True);
    } else if (PyLong_Check(val)) {
        g_host->config_set_int(key, (int)PyLong_AsLong(val));
    } else if (PyFloat_Check(val)) {
        g_host->config_set_float(key, (float)PyFloat_AsDouble(val));
    } else {
        const char* s = PyUnicode_AsUTF8(val);
        g_host->log("[Python] config_set: string set not supported via this API, use int/float/bool");
    }
    Py_RETURN_NONE;
}

// ---- Viewer state ----
static PyObject* py_viewer_get_scale(PyObject*, PyObject*) {
    return PyFloat_FromDouble(g_host->viewer_get_scale());
}
static PyObject* py_viewer_set_scale(PyObject*, PyObject* args) {
    float s;  PyArg_ParseTuple(args, "f", &s);
    g_host->viewer_set_scale(s);  Py_RETURN_NONE;
}
static PyObject* py_viewer_set_scale_direct(PyObject*, PyObject* args) {
    float s;  PyArg_ParseTuple(args, "f", &s);
    g_host->viewer_set_scale_direct(s);  Py_RETURN_NONE;
}
static PyObject* py_viewer_get_offset(PyObject*, PyObject*) {
    return Py_BuildValue("(ff)", g_host->viewer_get_offset_x(), g_host->viewer_get_offset_y());
}
static PyObject* py_viewer_set_offset(PyObject*, PyObject* args) {
    float x, y;  PyArg_ParseTuple(args, "ff", &x, &y);
    g_host->viewer_set_offset(x, y);  Py_RETURN_NONE;
}
static PyObject* py_viewer_get_rotation(PyObject*, PyObject*) {
    return PyLong_FromLong(g_host->viewer_get_rotation());
}
static PyObject* py_viewer_set_rotation(PyObject*, PyObject* args) {
    int r;  PyArg_ParseTuple(args, "i", &r);
    g_host->viewer_set_rotation(r);  Py_RETURN_NONE;
}
static PyObject* py_viewer_get_screen_size(PyObject*, PyObject*) {
    int w, h;  g_host->viewer_get_screen_size(&w, &h);
    return Py_BuildValue("(ii)", w, h);
}
static PyObject* py_viewer_get_image_size(PyObject*, PyObject*) {
    int w, h;  g_host->viewer_get_image_size(&w, &h);
    return Py_BuildValue("(ii)", w, h);
}
static PyObject* py_viewer_get_current_source(PyObject*, PyObject*) {
    return strOrNull(g_host->viewer_get_current_source());
}
static PyObject* py_viewer_navigate(PyObject*, PyObject* args) {
    int d;  PyArg_ParseTuple(args, "i", &d);
    g_host->viewer_navigate(d);  Py_RETURN_NONE;
}

// ---- Texture access ----
static PyObject* py_get_texture_pixels(PyObject*, PyObject*) {
    int w, h;
    const uint8_t* px = g_host->get_texture_pixels(&w, &h);
    if (!px || w <= 0 || h <= 0) Py_RETURN_NONE;
    return Py_BuildValue("(y#ii)", px, (Py_ssize_t)(w * h * 4), w, h);
}
static PyObject* py_get_original_pixels(PyObject*, PyObject*) {
    int w, h;
    const uint8_t* px = g_host->get_original_pixels(&w, &h);
    if (!px || w <= 0 || h <= 0) Py_RETURN_NONE;
    return Py_BuildValue("(y#ii)", px, (Py_ssize_t)(w * h * 4), w, h);
}
static PyObject* py_upload_texture(PyObject*, PyObject* args) {
    Py_buffer buf; int w, h;
    if (!PyArg_ParseTuple(args, "y*ii", &buf, &w, &h)) return nullptr;
    unsigned int id = g_host->upload_texture((const uint8_t*)buf.buf, w, h);
    PyBuffer_Release(&buf);
    return PyLong_FromUnsignedLong(id);
}
static PyObject* py_free_texture(PyObject*, PyObject* args) {
    unsigned int id;  PyArg_ParseTuple(args, "I", &id);
    g_host->free_texture(id);  Py_RETURN_NONE;
}

// ---- Display override ----
static PyObject* py_set_display_override(PyObject*, PyObject* args) {
    Py_buffer buf; int w, h;
    if (!PyArg_ParseTuple(args, "y*ii", &buf, &w, &h)) return nullptr;
    bool ok = g_host->set_display_override((const uint8_t*)buf.buf, w, h);
    PyBuffer_Release(&buf);
    return PyBool_FromLong(ok);
}
static PyObject* py_clear_display_override(PyObject*, PyObject*) {
    g_host->clear_display_override();  Py_RETURN_NONE;
}
static PyObject* py_is_display_overridden(PyObject*, PyObject*) {
    return PyBool_FromLong(g_host->is_display_overridden());
}

// ---- Video control ----
static PyObject* py_video_play(PyObject*, PyObject* args) {
    const char* p;  PyArg_ParseTuple(args, "s", &p);
    g_host->video_play(p);  Py_RETURN_NONE;
}
static PyObject* py_video_pause(PyObject*, PyObject*) {
    g_host->video_pause();  Py_RETURN_NONE;
}
static PyObject* py_video_resume(PyObject*, PyObject*) {
    g_host->video_resume();  Py_RETURN_NONE;
}
static PyObject* py_video_seek(PyObject*, PyObject* args) {
    double s;  PyArg_ParseTuple(args, "d", &s);
    g_host->video_seek(s);  Py_RETURN_NONE;
}
static PyObject* py_video_position(PyObject*, PyObject*) {
    return PyFloat_FromDouble(g_host->video_position());
}
static PyObject* py_video_duration(PyObject*, PyObject*) {
    return PyFloat_FromDouble(g_host->video_duration());
}
static PyObject* py_video_set_volume(PyObject*, PyObject* args) {
    int v;  PyArg_ParseTuple(args, "i", &v);
    g_host->video_set_volume(v);  Py_RETURN_NONE;
}

// ---- Softbody ----
static PyObject* py_softbody_poke(PyObject*, PyObject* args) {
    float x, y, s;  PyArg_ParseTuple(args, "fff", &x, &y, &s);
    g_host->softbody_poke(x, y, s);  Py_RETURN_NONE;
}
static PyObject* py_softbody_reset(PyObject*, PyObject*) {
    g_host->softbody_reset();  Py_RETURN_NONE;
}
static PyObject* py_softbody_set_enabled(PyObject*, PyObject* args) {
    int e;  PyArg_ParseTuple(args, "p", &e);
    g_host->softbody_set_enabled(e);  Py_RETURN_NONE;
}

// ---- UI ----
static PyObject* py_show_toast(PyObject*, PyObject* args) {
    const char* t;  PyArg_ParseTuple(args, "s", &t);
    g_host->ui_show_toast(t);  Py_RETURN_NONE;
}

// ---- Logging ----
static PyObject* py_log(PyObject*, PyObject* args) {
    const char* fmt;  PyArg_ParseTuple(args, "s", &fmt);
    if (g_host->log) g_host->log("[Python] %s", fmt);
    Py_RETURN_NONE;
}

// ---- Window ----
static PyObject* py_window_set_always_on_top(PyObject*, PyObject* args) {
    int v;  PyArg_ParseTuple(args, "p", &v);
    g_host->window_set_always_on_top(v);  Py_RETURN_NONE;
}

// ---- Window opacity ----
static PyObject* py_window_set_opacity(PyObject*, PyObject* args) {
    float a;  PyArg_ParseTuple(args, "f", &a);
    g_host->window_set_opacity(a);  Py_RETURN_NONE;
}

// ---- Music/viewer extras ----
static PyObject* py_viewer_get_base_size(PyObject*, PyObject*) {
    float w, h;  g_host->viewer_get_base_size(&w, &h);
    return Py_BuildValue("(ff)", w, h);
}
static PyObject* py_viewer_set_base_size(PyObject*, PyObject* args) {
    float w, h;  PyArg_ParseTuple(args, "ff", &w, &h);
    g_host->viewer_set_base_size(w, h);  Py_RETURN_NONE;
}
static PyObject* py_viewer_get_music_fullscreen(PyObject*, PyObject*) {
    return PyBool_FromLong(g_host->viewer_get_music_fullscreen());
}
static PyObject* py_viewer_set_music_fullscreen(PyObject*, PyObject* args) {
    int v;  PyArg_ParseTuple(args, "p", &v);
    g_host->viewer_set_music_fullscreen(v);  Py_RETURN_NONE;
}
static PyObject* py_viewer_get_is_music(PyObject*, PyObject*) {
    return PyBool_FromLong(g_host->viewer_get_is_music());
}

// ---- FBO access ----
static PyObject* py_get_render_fbo(PyObject*, PyObject*) {
    return PyLong_FromUnsignedLong(g_host->get_render_fbo());
}
static PyObject* py_get_fbo_size(PyObject*, PyObject*) {
    int w, h;  g_host->get_fbo_size(&w, &h);
    return Py_BuildValue("(ii)", w, h);
}

// ---- Video advanced ----
static PyObject* py_video_set_speed(PyObject*, PyObject* args) {
    double s;  PyArg_ParseTuple(args, "d", &s);
    g_host->video_set_speed(s);  Py_RETURN_NONE;
}
static PyObject* py_video_get_speed(PyObject*, PyObject*) {
    return PyFloat_FromDouble(g_host->video_get_speed());
}
static PyObject* py_video_set_loop(PyObject*, PyObject* args) {
    int v;  PyArg_ParseTuple(args, "p", &v);
    g_host->video_set_loop(v);  Py_RETURN_NONE;
}
static PyObject* py_video_get_loop(PyObject*, PyObject*) {
    return PyBool_FromLong(g_host->video_get_loop());
}
static PyObject* py_video_set_paused(PyObject*, PyObject* args) {
    int v;  PyArg_ParseTuple(args, "p", &v);
    g_host->video_set_paused(v);  Py_RETURN_NONE;
}
static PyObject* py_video_is_paused(PyObject*, PyObject*) {
    return PyBool_FromLong(g_host->video_is_paused());
}
static PyObject* py_video_frame_step(PyObject*, PyObject* args) {
    int fwd;  PyArg_ParseTuple(args, "p", &fwd);
    g_host->video_frame_step(fwd);  Py_RETURN_NONE;
}
static PyObject* py_video_get_frame_size(PyObject*, PyObject*) {
    int w, h;  g_host->video_get_frame_size(&w, &h);
    return Py_BuildValue("(ii)", w, h);
}
static PyObject* py_video_tracks_json(PyObject*, PyObject*) {
    return strOrNull(g_host->video_tracks_json());
}

// ---- Physics advanced ----
static PyObject* py_physics_get_mesh_divisions(PyObject*, PyObject*) {
    return PyLong_FromLong(g_host->physics_get_mesh_divisions());
}
static PyObject* py_physics_get_particle_count(PyObject*, PyObject*) {
    return PyLong_FromLong(g_host->physics_get_particle_count());
}
static PyObject* py_physics_get_positions(PyObject*, PyObject*) {
    int n = g_host->physics_get_particle_count();
    const float* pos = g_host->physics_get_positions();
    if (!pos || n <= 0) Py_RETURN_NONE;
    return Py_BuildValue("(y#i)", pos, (Py_ssize_t)(n * 2 * sizeof(float)), n);
}
static PyObject* py_physics_get_velocities(PyObject*, PyObject*) {
    int n = g_host->physics_get_particle_count();
    const float* vel = g_host->physics_get_velocities();
    if (!vel || n <= 0) Py_RETURN_NONE;
    return Py_BuildValue("(y#i)", vel, (Py_ssize_t)(n * 2 * sizeof(float)), n);
}
static PyObject* py_physics_apply_force(PyObject*, PyObject* args) {
    int idx; float fx, fy;
    PyArg_ParseTuple(args, "iff", &idx, &fx, &fy);
    g_host->physics_apply_force(idx, fx, fy);  Py_RETURN_NONE;
}
static PyObject* py_physics_apply_impulse(PyObject*, PyObject* args) {
    int idx; float ix, iy;
    PyArg_ParseTuple(args, "iff", &idx, &ix, &iy);
    g_host->physics_apply_impulse(idx, ix, iy);  Py_RETURN_NONE;
}
static PyObject* py_physics_set_wind(PyObject*, PyObject* args) {
    int enabled; float force, direction, duration;
    PyArg_ParseTuple(args, "pfff", &enabled, &force, &direction, &duration);
    g_host->physics_set_wind(enabled, force, direction, duration);  Py_RETURN_NONE;
}
static PyObject* py_physics_max_displacement(PyObject*, PyObject*) {
    return PyFloat_FromDouble(g_host->physics_max_displacement());
}

// ---- File dialogs ----
static PyObject* py_file_save_dialog(PyObject*, PyObject* args) {
    const char* filter, *def;
    if (!PyArg_ParseTuple(args, "ss", &filter, &def)) return nullptr;
    return strOrNull(g_host->file_save_dialog(filter, def));
}
static PyObject* py_file_open_dialog(PyObject*, PyObject* args) {
    const char* filter;  PyArg_ParseTuple(args, "s", &filter);
    return strOrNull(g_host->file_open_dialog(filter));
}

// ---- Clipboard image ----
static PyObject* py_clipboard_copy_image(PyObject*, PyObject* args) {
    Py_buffer buf; int w, h;
    if (!PyArg_ParseTuple(args, "y*ii", &buf, &w, &h)) return nullptr;
    bool ok = g_host->clipboard_copy_image((const uint8_t*)buf.buf, w, h);
    PyBuffer_Release(&buf);
    return PyBool_FromLong(ok);
}

// ---- Embedded resources ----
static PyObject* py_get_embedded_resource(PyObject*, PyObject* args) {
    const char* name;  PyArg_ParseTuple(args, "s", &name);
    int size = 0;
    const uint8_t* data = g_host->get_embedded_resource(name, &size);
    if (!data || size <= 0) Py_RETURN_NONE;
    return Py_BuildValue("(y#)", data, (Py_ssize_t)size);
}
static PyObject* py_window_invalidate(PyObject*, PyObject*) {
    g_host->window_invalidate();  Py_RETURN_NONE;
}

// ---- File operations ----
static PyObject* py_get_current_file_path(PyObject*, PyObject*) {
    return strOrNull(g_host->get_current_file_path());
}
static PyObject* py_navigate_file(PyObject*, PyObject* args) {
    int d;  PyArg_ParseTuple(args, "i", &d);
    g_host->navigate_file(d);  Py_RETURN_NONE;
}
static PyObject* py_navigate_to(PyObject*, PyObject* args) {
    int idx;  PyArg_ParseTuple(args, "i", &idx);
    g_host->navigate_to(idx);  Py_RETURN_NONE;
}
static PyObject* py_get_file_count(PyObject*, PyObject*) {
    return PyLong_FromLong(g_host->get_file_count());
}
static PyObject* py_get_current_file_index(PyObject*, PyObject*) {
    return PyLong_FromLong(g_host->get_current_file_index());
}

// ---- System info ----
static PyObject* py_get_fcc_version(PyObject*, PyObject*) {
    return strOrNull(g_host->get_fcc_version());
}
static PyObject* py_get_exe_dir(PyObject*, PyObject*) {
    return strOrNull(g_host->get_exe_dir());
}
static PyObject* py_get_config_dir(PyObject*, PyObject*) {
    return strOrNull(g_host->get_config_dir());
}

// ---- Command line ----
static PyObject* py_has_arg(PyObject*, PyObject* args) {
    const char* n;  PyArg_ParseTuple(args, "s", &n);
    return PyBool_FromLong(g_host->has_arg(n));
}
static PyObject* py_get_arg_value(PyObject*, PyObject* args) {
    const char* n;  PyArg_ParseTuple(args, "s", &n);
    return strOrNull(g_host->get_arg_value(n));
}

// ---- Physics ----
static PyObject* py_physics_set_enabled(PyObject*, PyObject* args) {
    int e;  PyArg_ParseTuple(args, "p", &e);
    g_host->physics_set_enabled(e);  Py_RETURN_NONE;
}
static PyObject* py_physics_is_enabled(PyObject*, PyObject*) {
    return PyBool_FromLong(g_host->physics_is_enabled());
}
static PyObject* py_physics_get_params(PyObject*, PyObject*) {
    float g, m, d, s, k;
    g_host->physics_get_params(&g, &m, &d, &s, &k);
    return Py_BuildValue("(fffff)", g, m, d, s, k);
}
static PyObject* py_physics_set_params(PyObject*, PyObject* args) {
    float g, m, d, s, k;
    PyArg_ParseTuple(args, "fffff", &g, &m, &d, &s, &k);
    g_host->physics_set_params(g, m, d, s, k);  Py_RETURN_NONE;
}
static PyObject* py_physics_poke(PyObject*, PyObject* args) {
    float u, v, str;  PyArg_ParseTuple(args, "fff", &u, &v, &str);
    g_host->physics_poke(u, v, str);  Py_RETURN_NONE;
}
static PyObject* py_physics_reset(PyObject*, PyObject*) {
    g_host->physics_reset();  Py_RETURN_NONE;
}

// ---- Event registration ----
static PyObject* py_on_update(PyObject*, PyObject* args) {
    PyObject* cb;
    if (!PyArg_ParseTuple(args, "O", &cb)) return nullptr;
    if (!PyCallable_Check(cb)) {
        PyErr_SetString(PyExc_TypeError, "callback must be callable");
        return nullptr;
    }
    Py_INCREF(cb);
    {
        std::lock_guard<std::mutex> lk(g_callbackMutex);
        g_cbUpdates.push_back(cb);
    }
    Py_RETURN_NONE;
}
static PyObject* py_on_image_loaded(PyObject*, PyObject* args) {
    PyObject* cb;
    if (!PyArg_ParseTuple(args, "O", &cb)) return nullptr;
    if (!PyCallable_Check(cb)) {
        PyErr_SetString(PyExc_TypeError, "callback must be callable");
        return nullptr;
    }
    Py_INCREF(cb);
    {
        std::lock_guard<std::mutex> lk(g_callbackMutex);
        g_cbImageLoaded.push_back(cb);
    }
    Py_RETURN_NONE;
}
static PyObject* py_on_input(PyObject*, PyObject* args) {
    PyObject* cb;
    if (!PyArg_ParseTuple(args, "O", &cb)) return nullptr;
    if (!PyCallable_Check(cb)) {
        PyErr_SetString(PyExc_TypeError, "callback must be callable");
        return nullptr;
    }
    Py_INCREF(cb);
    {
        std::lock_guard<std::mutex> lk(g_callbackMutex);
        g_cbInputs.push_back(cb);
    }
    Py_RETURN_NONE;
}

// ---- Clipboard ----
static PyObject* py_clipboard_copy_text(PyObject*, PyObject* args) {
    const char* t;  PyArg_ParseTuple(args, "s", &t);
    g_host->clipboard_copy_text(t);  Py_RETURN_NONE;
}
static PyObject* py_clipboard_get_text(PyObject*, PyObject*) {
    return strOrNull(g_host->clipboard_get_text());
}

// ---- Utility: nearest-neighbor upscale ----
static PyObject* py_upscale_nearest(PyObject*, PyObject* args) {
    Py_buffer buf; int w, h, nw, nh;
    if (!PyArg_ParseTuple(args, "y*iiii", &buf, &w, &h, &nw, &nh)) return nullptr;
    if (w <= 0 || h <= 0 || nw <= 0 || nh <= 0 || buf.len < (size_t)(w * h * 4)) {
        PyBuffer_Release(&buf);
        PyErr_SetString(PyExc_ValueError, "invalid dimensions");
        return nullptr;
    }
    const uint8_t* src = (const uint8_t*)buf.buf;
    uint8_t* dst = (uint8_t*)PyMem_Malloc((size_t)nw * nh * 4);
    if (!dst) { PyBuffer_Release(&buf); return PyErr_NoMemory(); }
    for (int y = 0; y < nh; y++) {
        int sy = (y * h) / nh;
        for (int x = 0; x < nw; x++) {
            int sx = (x * w) / nw;
            const uint8_t* s = src + (sy * w + sx) * 4;
            uint8_t* d = dst + (y * nw + x) * 4;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
        }
    }
    PyBuffer_Release(&buf);
    PyObject* result = PyBytes_FromStringAndSize((const char*)dst, (Py_ssize_t)nw * nh * 4);
    PyMem_Free(dst);
    return result;
}

// ---- Utility: bilinear upscale ----
static PyObject* py_upscale_bilinear(PyObject*, PyObject* args) {
    Py_buffer buf; int w, h, nw, nh;
    if (!PyArg_ParseTuple(args, "y*iiii", &buf, &w, &h, &nw, &nh)) return nullptr;
    if (w <= 0 || h <= 0 || nw <= 0 || nh <= 0 || buf.len < (size_t)(w * h * 4)) {
        PyBuffer_Release(&buf);
        PyErr_SetString(PyExc_ValueError, "invalid dimensions");
        return nullptr;
    }
    const uint8_t* src = (const uint8_t*)buf.buf;
    uint8_t* dst = (uint8_t*)PyMem_Malloc((size_t)nw * nh * 4);
    if (!dst) { PyBuffer_Release(&buf); return PyErr_NoMemory(); }
    for (int y = 0; y < nh; y++) {
        float fy = (float)y * (h - 1) / (nh - 1 > 0 ? nh - 1 : 1);
        int y0 = (int)fy, y1 = y0 + 1 < h ? y0 + 1 : y0;
        float wy = fy - y0;
        for (int x = 0; x < nw; x++) {
            float fx = (float)x * (w - 1) / (nw - 1 > 0 ? nw - 1 : 1);
            int x0 = (int)fx, x1 = x0 + 1 < w ? x0 + 1 : x0;
            float wx = fx - x0;
            for (int c = 0; c < 4; c++) {
                float v = src[(y0 * w + x0) * 4 + c] * (1 - wx) * (1 - wy) +
                          src[(y0 * w + x1) * 4 + c] * wx * (1 - wy) +
                          src[(y1 * w + x0) * 4 + c] * (1 - wx) * wy +
                          src[(y1 * w + x1) * 4 + c] * wx * wy;
                dst[(y * nw + x) * 4 + c] = (uint8_t)(v + 0.5f);
            }
        }
    }
    PyBuffer_Release(&buf);
    PyObject* result = PyBytes_FromStringAndSize((const char*)dst, (Py_ssize_t)nw * nh * 4);
    PyMem_Free(dst);
    return result;
}

// Internal: return raw address of host's console_write function for ctypes bridge.
static PyObject* py_get_console_write_addr(PyObject*, PyObject*) {
    if (g_host && g_host->console_write) {
        return PyLong_FromVoidPtr((void*)g_host->console_write);
    }
    Py_RETURN_NONE;
}

// ============================================================================
// Module method table
// ============================================================================
static PyMethodDef fcc_methods[] = {
    // Config
    {"config_get",    (PyCFunction)py_config_get,    METH_VARARGS | METH_KEYWORDS, "Get config value: config_get(key, type='string')"},
    {"config_set",    (PyCFunction)py_config_set,    METH_VARARGS | METH_KEYWORDS, "Set config value: config_set(key, value)"},
    // Viewer
    {"viewer_get_scale",         py_viewer_get_scale,         METH_NOARGS,  "Get current display scale"},
    {"viewer_set_scale",         py_viewer_set_scale,         METH_VARARGS,  "Set display scale"},
    {"viewer_set_scale_direct",  py_viewer_set_scale_direct,  METH_VARARGS,  "Set scale without animation"},
    {"viewer_get_offset",        py_viewer_get_offset,        METH_NOARGS,  "Get offset (x, y)"},
    {"viewer_set_offset",        py_viewer_set_offset,        METH_VARARGS,  "Set offset (x, y)"},
    {"viewer_get_rotation",      py_viewer_get_rotation,      METH_NOARGS,  "Get rotation (0/90/180/270)"},
    {"viewer_set_rotation",      py_viewer_set_rotation,      METH_VARARGS,  "Set rotation"},
    {"viewer_get_screen_size",   py_viewer_get_screen_size,   METH_NOARGS,  "Get screen size (w, h)"},
    {"viewer_get_image_size",    py_viewer_get_image_size,    METH_NOARGS,  "Get current image size (w, h)"},
    {"viewer_get_current_source",py_viewer_get_current_source,METH_NOARGS,  "Get current image file path"},
    {"viewer_navigate",          py_viewer_navigate,          METH_VARARGS,  "Navigate: +1=next, -1=prev"},
    // Texture
    {"get_texture_pixels",       py_get_texture_pixels,       METH_NOARGS,  "Get RGBA pixels of current texture: (bytes, w, h)"},
    {"get_original_pixels",      py_get_original_pixels,      METH_NOARGS,  "Get RGBA pixels of original decoded image: (bytes, w, h)"},
    {"upload_texture",           py_upload_texture,           METH_VARARGS,  "Upload RGBA pixels as texture, returns id"},
    {"free_texture",             py_free_texture,             METH_VARARGS,  "Free a texture by id"},
    // Display override
    {"set_display_override",     py_set_display_override,     METH_VARARGS,  "Override display with RGBA pixels: (bytes, w, h)"},
    {"clear_display_override",   py_clear_display_override,   METH_NOARGS,  "Clear display override"},
    {"is_display_overridden",    py_is_display_overridden,    METH_NOARGS,  "Check if display is overridden"},
    // Video
    {"video_play",               py_video_play,               METH_VARARGS,  "Play video from path"},
    {"video_pause",              py_video_pause,              METH_NOARGS,  "Pause video"},
    {"video_resume",             py_video_resume,             METH_NOARGS,  "Resume video"},
    {"video_seek",               py_video_seek,               METH_VARARGS,  "Seek to position (seconds)"},
    {"video_position",           py_video_position,           METH_NOARGS,  "Get current video position"},
    {"video_duration",           py_video_duration,           METH_NOARGS,  "Get video duration"},
    {"video_set_volume",         py_video_set_volume,         METH_VARARGS,  "Set volume (0-100)"},
    // Softbody
    {"softbody_poke",            py_softbody_poke,            METH_VARARGS,  "Poke softbody at (x, y, strength)"},
    {"softbody_reset",           py_softbody_reset,           METH_NOARGS,  "Reset softbody physics"},
    {"softbody_set_enabled",     py_softbody_set_enabled,     METH_VARARGS,  "Enable/disable softbody"},
    // Physics
    {"physics_set_enabled",      py_physics_set_enabled,      METH_VARARGS,  "Enable/disable physics"},
    {"physics_is_enabled",       py_physics_is_enabled,       METH_NOARGS,  "Check if physics enabled"},
    {"physics_get_params",       py_physics_get_params,       METH_NOARGS,  "Get physics params tuple"},
    {"physics_set_params",       py_physics_set_params,       METH_VARARGS,  "Set physics params"},
    {"physics_poke",             py_physics_poke,             METH_VARARGS,  "Poke physics at UV (u, v, strength)"},
    {"physics_reset",            py_physics_reset,            METH_NOARGS,  "Reset physics"},
    // UI
    {"show_toast",               py_show_toast,               METH_VARARGS,  "Show a toast message"},
    // Logging
    {"log",                      py_log,                      METH_VARARGS,  "Log a message"},
    // Window
    {"window_set_always_on_top", py_window_set_always_on_top, METH_VARARGS,  "Set always-on-top"},
    {"window_set_opacity",       py_window_set_opacity,       METH_VARARGS,  "Set window opacity (0.0-1.0)"},
    {"window_invalidate",        py_window_invalidate,        METH_NOARGS,  "Force redraw"},
    // Music/viewer extras
    {"viewer_get_base_size",     py_viewer_get_base_size,     METH_NOARGS,  "Get base display size"},
    {"viewer_set_base_size",     py_viewer_set_base_size,     METH_VARARGS,  "Set base display size"},
    {"viewer_get_music_fullscreen", py_viewer_get_music_fullscreen, METH_NOARGS, "Check music fullscreen"},
    {"viewer_set_music_fullscreen", py_viewer_set_music_fullscreen, METH_VARARGS, "Set music fullscreen"},
    {"viewer_get_is_music",      py_viewer_get_is_music,      METH_NOARGS,  "Check if current mode is music"},
    // FBO
    {"get_render_fbo",           py_get_render_fbo,           METH_NOARGS,  "Get current render FBO handle"},
    {"get_fbo_size",             py_get_fbo_size,             METH_NOARGS,  "Get FBO dimensions (w, h)"},
    // Video advanced
    {"video_set_speed",          py_video_set_speed,          METH_VARARGS,  "Set playback speed"},
    {"video_get_speed",          py_video_get_speed,          METH_NOARGS,  "Get playback speed"},
    {"video_set_loop",           py_video_set_loop,           METH_VARARGS,  "Set loop mode"},
    {"video_get_loop",           py_video_get_loop,           METH_NOARGS,  "Get loop mode"},
    {"video_set_paused",         py_video_set_paused,         METH_VARARGS,  "Set pause state"},
    {"video_is_paused",          py_video_is_paused,          METH_NOARGS,  "Check if paused"},
    {"video_frame_step",         py_video_frame_step,         METH_VARARGS,  "Step frame (forward=True/False)"},
    {"video_get_frame_size",     py_video_get_frame_size,     METH_NOARGS,  "Get video frame size (w, h)"},
    {"video_tracks_json",        py_video_tracks_json,        METH_NOARGS,  "Get all tracks as JSON string"},
    // Physics advanced
    {"physics_get_mesh_divisions", py_physics_get_mesh_divisions, METH_NOARGS, "Get mesh divisions"},
    {"physics_get_particle_count", py_physics_get_particle_count, METH_NOARGS, "Get particle count"},
    {"physics_get_positions",    py_physics_get_positions,    METH_NOARGS,  "Get particle positions (bytes, count)"},
    {"physics_get_velocities",   py_physics_get_velocities,   METH_NOARGS,  "Get particle velocities (bytes, count)"},
    {"physics_apply_force",      py_physics_apply_force,      METH_VARARGS,  "Apply force to particle (idx, fx, fy)"},
    {"physics_apply_impulse",    py_physics_apply_impulse,    METH_VARARGS,  "Apply impulse to particle (idx, ix, iy)"},
    {"physics_set_wind",         py_physics_set_wind,         METH_VARARGS,  "Set wind (enabled, force, direction, duration)"},
    {"physics_max_displacement", py_physics_max_displacement, METH_NOARGS,  "Get max displacement"},
    // File dialogs
    {"file_save_dialog",         py_file_save_dialog,         METH_VARARGS,  "Save file dialog (filter, defaultName) -> path"},
    {"file_open_dialog",         py_file_open_dialog,         METH_VARARGS,  "Open file dialog (filter) -> path"},
    // Clipboard
    {"clipboard_copy_image",     py_clipboard_copy_image,     METH_VARARGS,  "Copy RGBA image to clipboard (bytes, w, h)"},
    {"clipboard_copy_text",      py_clipboard_copy_text,      METH_VARARGS,  "Copy text to clipboard"},
    {"clipboard_get_text",       py_clipboard_get_text,       METH_NOARGS,  "Get clipboard text"},
    // Embedded resources
    {"get_embedded_resource",    py_get_embedded_resource,    METH_VARARGS,  "Get embedded resource bytes by name"},
    // Files
    {"get_current_file_path",    py_get_current_file_path,    METH_NOARGS,  "Get current file path"},
    {"navigate_file",            py_navigate_file,            METH_VARARGS,  "Navigate files: +1/-1"},
    {"navigate_to",              py_navigate_to,              METH_VARARGS,  "Navigate to absolute file index"},
    {"get_file_count",           py_get_file_count,           METH_NOARGS,  "Get total file count"},
    {"get_current_file_index",   py_get_current_file_index,   METH_NOARGS,  "Get current file index"},
    // System
    {"get_fcc_version",          py_get_fcc_version,          METH_NOARGS,  "Get fcc version string"},
    {"get_exe_dir",              py_get_exe_dir,              METH_NOARGS,  "Get exe directory"},
    {"get_config_dir",           py_get_config_dir,           METH_NOARGS,  "Get config directory"},
    // Command line
    {"has_arg",                  py_has_arg,                  METH_VARARGS,  "Check if command line arg exists"},
    {"get_arg_value",            py_get_arg_value,            METH_VARARGS,  "Get command line arg value"},
    // Events
    {"on_update",                py_on_update,                METH_VARARGS,  "Register update callback: callback(time)"},
    {"on_image_loaded",          py_on_image_loaded,          METH_VARARGS,  "Register image loaded callback"},
    {"on_input",                 py_on_input,                 METH_VARARGS,  "Register input callback"},
    // Utilities
    {"upscale_nearest",          py_upscale_nearest,          METH_VARARGS,  "Nearest-neighbor upscale: (rgba_bytes, w, h, new_w, new_h) -> bytes"},
    {"upscale_bilinear",         py_upscale_bilinear,         METH_VARARGS,  "Bilinear upscale: (rgba_bytes, w, h, new_w, new_h) -> bytes"},
    // Internal
    {"_get_console_write_addr",  py_get_console_write_addr,   METH_NOARGS,   "Internal: get console_write function address"},
    {NULL, NULL, 0, NULL}
};

static struct PyModuleDef fcc_module_def = {
    PyModuleDef_HEAD_INIT,
    "fcc",                                  // module name
    "fcc image viewer Python API module",   // doc
    -1,                                     // module size
    fcc_methods,
    NULL, NULL, NULL, NULL
};

static PyObject* createFccModule() {
    return PyModule_Create(&fcc_module_def);
}

// ============================================================================
// Auto-load scripts from scripts/ directory
// ============================================================================
// ============================================================================
// Thread-per-script: each script runs in its own thread
// ============================================================================
struct ScriptInfo {
    std::string path;
    std::string name;
    std::thread thread;
};

static std::vector<ScriptInfo> g_scripts;
static std::atomic<bool> g_shuttingDown{false};

// Async event processing thread (avoids blocking main thread with Python GIL)
static std::thread g_eventThread;
static std::atomic<bool> g_eventThreadRunning{false};

// Pending image events queue (source, w, h)
static std::deque<std::tuple<std::string, int, int>> g_pendingImageEvents;
static std::mutex g_imageEventMutex;
static std::condition_variable g_imageEventCV;

// Background thread: processes image events without blocking main render thread
static void eventThreadFunc() {
    while (g_eventThreadRunning.load()) {
        std::tuple<std::string, int, int> evt;
        {
            std::unique_lock<std::mutex> lk(g_imageEventMutex);
            g_imageEventCV.wait_for(lk, std::chrono::milliseconds(50),
                [] { return !g_pendingImageEvents.empty() || !g_eventThreadRunning.load(); });
            if (!g_eventThreadRunning.load()) break;
            if (g_pendingImageEvents.empty()) continue;
            evt = std::move(g_pendingImageEvents.front());
            g_pendingImageEvents.pop_front();
        }

        auto& [source, w, h] = evt;

        // Snapshot callbacks
        std::vector<PyObject*> cbs;
        {
            std::lock_guard<std::mutex> lk(g_callbackMutex);
            cbs = g_cbImageLoaded;
        }
        if (cbs.empty()) continue;

        PyGILState_STATE gil = PyGILState_Ensure();
        for (auto* cb : cbs) {
            PyObject* result = PyObject_CallFunction(cb, "(sii)", source.c_str(), w, h);
            if (!result) handlePyError("on_image_loaded callback");
            Py_XDECREF(result);
        }
        PyGILState_Release(gil);
    }
}

// Entry point for each script thread
static void scriptThreadFunc(std::string path, std::string name) {
    // Set thread name for debugging (Windows)
#ifdef _WIN32
    wchar_t wname[64];
    MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, wname, 64);
    SetThreadDescription(GetCurrentThread(), wname);
#endif

    if (g_host) g_host->log("[Python] Thread started: %s", name.c_str());

    // Acquire GIL for this thread
    PyGILState_STATE gil = PyGILState_Ensure();
    // (PyGILState_Ensure creates a new thread state if this thread
    //  has never held the GIL before — exactly what we want for each script.)

    // Check if shutting down before we even start
    if (g_shuttingDown.load()) {
        PyGILState_Release(gil);
        if (g_host) g_host->log("[Python] Thread cancelled (shutdown): %s", name.c_str());
        return;
    }

    // Open script file using wide API for Unicode path support (Windows MSVC CRT fopen is ACP-only)
    FILE* f = nullptr;
#ifdef _WIN32
    {
        fs::path fp = utf8ToPath(path);
        f = _wfopen(fp.wstring().c_str(), L"r");
    }
#else
    f = fopen(path.c_str(), "r");
#endif
    if (!f) {
        if (g_host) g_host->log("[Python] Cannot open script: %s", path.c_str());
        PyGILState_Release(gil);
        return;
    }

    int r = PyRun_SimpleFileEx(f, path.c_str(), 1);
    if (r != 0) {
        handlePyError(name.c_str());
    }

    // Release GIL — script's registered callbacks remain valid
    // (PyObject references are kept alive by g_cb* vectors)
    PyGILState_Release(gil);

    if (g_host) g_host->log("[Python] Thread finished: %s", name.c_str());
}

// ============================================================================
// Auto-load scripts from scripts/ directory (each in its own thread)
// ============================================================================
static void loadAutoScripts() {
    if (!g_host) return;
    const char* exeDir = g_host->get_exe_dir();
    if (!exeDir) return;

    // Collect script paths
    std::vector<std::pair<std::string, std::string>> scriptsToLoad;  // (path, name)

    // Priority 1: scripts.txt in exe directory
    {
        fs::path exeDirPath = utf8ToPath(exeDir);
        fs::path scriptsListPath = exeDirPath / "scripts.txt";
        bool usedList = false;
        if (fs::exists(scriptsListPath)) {
            g_host->log("[Python] Reading script list: %s", pathToUtf8(scriptsListPath).c_str());
            std::ifstream fin(scriptsListPath);
            std::string line;
            while (std::getline(fin, line)) {
                size_t s = line.find_first_not_of(" \t\r\n");
                if (s == std::string::npos) continue;
                size_t e = line.find_last_not_of(" \t\r\n");
                line = line.substr(s, e - s + 1);
                if (line.empty() || line[0] == '#') continue;

                fs::path scriptPath = utf8ToPath(line);
                if (!scriptPath.is_absolute())
                    scriptPath = exeDirPath / line;

                if (fs::exists(scriptPath)) {
                    scriptsToLoad.push_back({pathToUtf8(scriptPath), pathToUtf8(scriptPath.filename())});
                    usedList = true;
                } else {
                    g_host->log("[Python]   not found: %s", pathToUtf8(scriptPath).c_str());
                }
            }
        }

        // Priority 3: scripts/ subdirectory
        if (!usedList) {
            fs::path scriptsDir = exeDirPath / "scripts";
            if (fs::exists(scriptsDir)) {
                for (auto& entry : fs::directory_iterator(scriptsDir)) {
                    if (entry.path().extension() == ".py") {
                        scriptsToLoad.push_back({
                            pathToUtf8(entry.path()),
                            pathToUtf8(entry.path().filename())
                        });
                    }
                }
            }
        }
    }

    std::sort(scriptsToLoad.begin(), scriptsToLoad.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    // Launch each script in its own thread
    for (auto& [path, name] : scriptsToLoad) {
        g_host->log("[Python] Launching script thread: %s", name.c_str());
        g_scripts.push_back({path, name, std::thread(scriptThreadFunc, path, name)});
    }

    g_host->log("[Python] Launched %zu script thread(s)", g_scripts.size());
}

// (exec/eval functions removed — plugin is fully self-contained,
//  scripts are loaded from scripts/ directory, no external API needed)
// ============================================================================
// Plugin lifecycle
// ============================================================================
static const FccPluginApi* s_api = nullptr;
static FccPluginApi s_pluginApi;

// Determine bundled Python home directory.
// Returns empty string if the runtime is not found (plugin will skip init).
static std::string findPythonHome(const char* exeDir) {
    fs::path pyDir = utf8ToPath(exeDir) / "plugins" / "python";
    // Require BOTH python DLL and stdlib zip to consider the runtime present
    bool hasDll = fs::exists(pyDir / "python312.dll") || fs::exists(pyDir / "python311.dll");
    bool hasZip = fs::exists(pyDir / "python312.zip") || fs::exists(pyDir / "python311.zip");
    if (hasDll && hasZip) {
        return pathToUtf8(pyDir);
    }
    return "";  // Runtime not bundled — plugin disabled
}

static bool pluginInit(const FccHostApi* host) {
    g_host = host;
    if (!host) return false;

    // Guard against double initialization (host scans both exe dir and plugins/)
    if (g_pythonReady) {
        host->log("[Python] Already initialized — skipping duplicate init");
        return true;
    }

    // Command mode: if argv[1] is a python subcommand, skip full init
    // (handle_command will do minimal init and execute the command)
    if (host->has_arg && host->get_argv) {
        int argc = host->get_argc ? host->get_argc() : 0;
        if (argc >= 2) {
            const char* a1 = host->get_argv(1);
            if (a1 && (strcmp(a1, "python") == 0 || strcmp(a1, "python_bridge") == 0)) {
                host->log("[Python] Command mode detected — skipping script loading");
                return false;  // init=false, but handle_command still callable
            }
        }
    }

    const char* exeDir = host->get_exe_dir();
    if (!exeDir) return false;

    // Determine bundled Python home — this is the CRITICAL check.
    // If plugins/python/ doesn't exist or is incomplete, we return false
    // and the host simply skips this plugin. No crash, no dependency.
    g_pythonHome = findPythonHome(exeDir);
    if (g_pythonHome.empty()) {
        host->log("[Python] Runtime not found (plugins/python/ missing) — plugin disabled");
        return false;
    }

    host->log("[Python] Initializing CPython plugin (home: %s)", g_pythonHome.c_str());

    // Add python home to DLL search path using AddDllDirectory (per-process, additive)
    // This does NOT disrupt the existing search order like SetDllDirectory would.
    // The python312.dll was already loaded by the Windows loader when our DLL was
    // loaded (static link), so we mainly need this for python3.dll and any extension
    // modules that load native DLLs at runtime.
#ifdef _WIN32
    // Convert g_pythonHome (UTF-8) to wide string for AddDllDirectory
    std::wstring wPyHome = utf8ToPath(g_pythonHome).wstring();
    PCWSTR pcwPyHome = wPyHome.c_str();
    // AddDllDirectory returns a cookie that can be used to remove it later.
    // We intentionally never remove it — the directory persists for the process lifetime.
    // This is safe because it's additive (doesn't replace default search order).
    AddDllDirectory(pcwPyHome);
#endif

    // Use PyConfig for safe initialization (Python 3.8+).
    // Unlike Py_Initialize(), Py_InitializeFromConfig returns PyStatus
    // instead of calling abort()/exit() on failure.
    bool initOk = false;
    if (!Py_IsInitialized()) {
        // Register fcc module BEFORE Py_Initialize
        if (PyImport_AppendInittab("fcc", createFccModule) != 0) {
            host->log("[Python] Failed to register fcc module in inittab");
            return false;
        }

        PyConfig config;
        PyConfig_InitPythonConfig(&config);
        config.isolated = 1;              // ignore env vars, user site
        config.install_signal_handlers = 0;  // we're embedded
        config.parse_argv = 0;            // don't parse command line
        config.use_environment = 0;       // ignore PYTHON* env vars
        config.pathconfig_warnings = 0;   // silence path warnings

        // Set home and program name (convert UTF-8 to wide properly)
        std::wstring whome = utf8ToPath(g_pythonHome).wstring();
        std::wstring wexeDir = utf8ToPath(exeDir).wstring();
        std::wstring wprogram = wexeDir + L"\\fcc.exe";

        PyStatus status = PyStatus_Ok();
        status = PyConfig_SetString(&config, &config.home, whome.c_str());
        if (!PyStatus_Exception(status))
            status = PyConfig_SetString(&config, &config.program_name, wprogram.c_str());

        // Build module search paths explicitly
        if (!PyStatus_Exception(status)) {
            std::wstring wuserSite = getUserSitePackagesW();
            std::wstring paths[] = {
                whome + L"\\python312.zip",          // frozen stdlib
                whome + L"\\Lib",                     // extracted Lib
                whome + L"\\Lib\\site-packages",      // bundled extensions
                wuserSite,                            // user-writable site-packages (%LOCALAPPDATA%\fcc-python)
                wexeDir + L"\\scripts",               // scripts dir
            };
            for (auto& p : paths) {
                status = PyWideStringList_Append(&config.module_search_paths, p.c_str());
                if (PyStatus_Exception(status)) break;
            }
            // CRITICAL: Tell CPython to use our explicit paths, don't auto-compute
            config.module_search_paths_set = 1;
        }

        // Initialize — returns error status instead of abort()
        if (!PyStatus_Exception(status)) {
            status = Py_InitializeFromConfig(&config);
        }

        PyConfig_Clear(&config);

        if (PyStatus_Exception(status)) {
            std::string msg;
            if (status.func) msg += std::string(status.func) + ": ";
            if (status.err_msg) msg += status.err_msg;
            host->log("[Python] Init failed: %s (exit=%d)", msg.c_str(), status.exitcode);
            // Py_InitializeFromConfig may have partially initialized.
            // Don't call Py_Finalize here — just bail out.
            return false;
        }

        initOk = true;
    }

    if (!initOk && !Py_IsInitialized()) {
        host->log("[Python] Failed to initialize CPython!");
        return false;
    }

    host->log("[Python] CPython %s ready", Py_GetVersion());
    g_pythonReady = true;

    // Auto-load scripts (each in its own thread)
    loadAutoScripts();

    // Start async event processing thread (handles on_image_loaded without
    // blocking the main render thread)
    g_eventThreadRunning.store(true);
    g_eventThread = std::thread(eventThreadFunc);

    // Release GIL so script threads can work
    g_mainThreadState = PyEval_SaveThread();

    // Wait for script threads to finish (they just register callbacks — very fast)
    // This ensures callbacks are registered before first update() call
    for (auto& s : g_scripts) {
        if (s.thread.joinable()) s.thread.join();
    }
    g_scripts.clear();  // threads done, clear handles

    // Now trigger initial image detection immediately
    // (don't wait for next frame — test may have tight timeout)
    checkImageChanged(0.0);

    return true;
}

static void pluginShutdown() {
    if (g_host) g_host->log("[Python] Shutting down...");

    // Signal all script threads to stop
    g_shuttingDown.store(true);

    // Stop async event thread
    g_eventThreadRunning.store(false);
    g_imageEventCV.notify_all();
    if (g_eventThread.joinable()) {
        g_eventThread.join();
    }

    // Wait for all script threads to finish
    for (auto& s : g_scripts) {
        if (s.thread.joinable()) {
            s.thread.join();
        }
    }
    g_scripts.clear();

    if (g_pythonReady && Py_IsInitialized()) {
        // Must reacquire the GIL using the saved thread state
        // (not PyGILState_Ensure which may create a new thread state)
        if (g_mainThreadState) {
            PyEval_RestoreThread(g_mainThreadState);
            g_mainThreadState = nullptr;
        }

        // Clean up registered callbacks
        for (auto* cb : g_cbUpdates) Py_XDECREF(cb);
        for (auto* cb : g_cbImageLoaded) Py_XDECREF(cb);
        for (auto* cb : g_cbInputs) Py_XDECREF(cb);
        g_cbUpdates.clear();
        g_cbImageLoaded.clear();
        g_cbInputs.clear();

        // Now safe to finalize (GIL is held by current thread)
        Py_Finalize();
    }
    g_pythonReady = false;
    g_mainThreadState = nullptr;
}

// ============================================================================
// Per-frame update — call all registered update callbacks (throttled to ~10fps)
// ============================================================================
static double s_lastUpdateTime = 0;
static const double UPDATE_THROTTLE = 0.1;  // 100ms = 10fps max

static void pluginUpdate(double curTime) {
    if (!g_pythonReady) return;

    // Snapshot callbacks under lock
    std::vector<PyObject*> cbs;
    {
        std::lock_guard<std::mutex> lk(g_callbackMutex);
        cbs = g_cbUpdates;
    }

    if (cbs.empty()) return;

    // Throttle: don't call Python callbacks every frame — GIL acquire/release
    // is expensive. 10fps is sufficient for script-level polling.
    if (curTime - s_lastUpdateTime < UPDATE_THROTTLE) return;
    s_lastUpdateTime = curTime;

    PyGILState_STATE gil = PyGILState_Ensure();
    for (auto* cb : cbs) {
        PyObject* result = PyObject_CallFunction(cb, "(d)", curTime);
        if (!result) handlePyError("on_update callback");
        Py_XDECREF(result);
    }
    PyGILState_Release(gil);
}

// ============================================================================
// Image change detection — queue event for async processing
// ============================================================================
static std::string s_lastImageSource;

static void checkImageChanged(double curTime) {
    // Snapshot callbacks
    std::vector<PyObject*> cbs;
    {
        std::lock_guard<std::mutex> lk(g_callbackMutex);
        cbs = g_cbImageLoaded;
    }
    if (cbs.empty() || !g_host) return;

    const char* src = g_host->viewer_get_current_source();
    if (!src) return;
    std::string source(src);
    if (source == s_lastImageSource) return;
    s_lastImageSource = source;

    int w, h;
    g_host->viewer_get_image_size(&w, &h);

    // Queue the event for async processing — don't block main thread
    {
        std::lock_guard<std::mutex> lk(g_imageEventMutex);
        // Keep only the latest event (drop stale ones)
        g_pendingImageEvents.clear();
        g_pendingImageEvents.push_back({source, w, h});
    }
    g_imageEventCV.notify_one();
}

// ============================================================================
// Command-line subcommand handler: fcc python <subcmd> [args...]
// argv[1]="python" matches our plugin name "python_bridge" (contains "python")
// Supports: pip install/list/uninstall, -c <code>, -m <module>, version
// ============================================================================
static int pluginCommand(int argc, char** argv) {
    if (argc < 2) return -1;

    // Check if argv[1] matches our plugin name "python_bridge"
    // Accept "python" or "python_bridge" as subcommand prefix
    std::string subcmd = argv[1];
    if (subcmd != "python" && subcmd != "python_bridge")
        return -1;  // not our command

    // If Python is already initialized (normal GUI mode), we're in a weird state.
    // Command mode should run before GUI init.
    // Initialize Python minimally for command processing.
    if (!g_pythonReady) {
        fs::path exePath = utf8ToPath(argv[0]);
        std::string exeDir = pathToUtf8(exePath.parent_path());
        g_pythonHome = findPythonHome(exeDir.c_str());
        if (g_pythonHome.empty()) {
            fprintf(stderr, "[fcc python] Runtime not found.\n");
            fprintf(stderr, "[fcc python] plugins/python/ directory missing. Cannot run.\n");
            return 1;
        }

#ifdef _WIN32
        std::wstring wPyHome = utf8ToPath(g_pythonHome).wstring();
        AddDllDirectory(wPyHome.c_str());
#endif

        PyImport_AppendInittab("fcc", createFccModule);

        PyConfig config;
        PyConfig_InitPythonConfig(&config);
        config.isolated = 1;
        config.install_signal_handlers = 0;
        config.parse_argv = 0;
        config.use_environment = 0;
        config.pathconfig_warnings = 0;

        std::wstring whome = utf8ToPath(g_pythonHome).wstring();
        std::wstring wexeDir = utf8ToPath(exeDir).wstring();
        std::wstring wprogram = wexeDir + L"\\fcc.exe";

        PyStatus status = PyStatus_Ok();
        status = PyConfig_SetString(&config, &config.home, whome.c_str());
        if (!PyStatus_Exception(status))
            status = PyConfig_SetString(&config, &config.program_name, wprogram.c_str());

        if (!PyStatus_Exception(status)) {
            std::wstring wuserSite = getUserSitePackagesW();
            std::wstring paths[] = {
                whome + L"\\python312.zip",
                whome + L"\\Lib",
                whome + L"\\Lib\\site-packages",
                wuserSite,
                wexeDir + L"\\scripts",
            };
            for (auto& p : paths) {
                status = PyWideStringList_Append(&config.module_search_paths, p.c_str());
                if (PyStatus_Exception(status)) break;
            }
            config.module_search_paths_set = 1;
        }

        if (!PyStatus_Exception(status))
            status = Py_InitializeFromConfig(&config);
        PyConfig_Clear(&config);

        if (PyStatus_Exception(status)) {
            fprintf(stderr, "[fcc python] CPython init failed.\n");
            return 1;
        }

        g_pythonReady = true;
        fprintf(stderr, "[fcc python] CPython %s\n", Py_GetVersion());
    }
    // CRITICAL: fcc is -mwindows (static CRT /MT), Python plugin uses dynamic CRT (/MD).
    // Two CRTs = two independent fd tables. We fix BOTH:
    //   1. C-level: fix UCRT fd 1/2 (so Python print() and pip work natively)
    //   2. API-level: console_write with WriteFile (bypasses CRT, ultimate fallback)
    {
#ifdef _WIN32
        // 1. Fix the UCRT (dynamic CRT) fd table by opening CONOUT$ and dup2'ing.
        //    This makes Python's print() work because python312.dll uses this same UCRT.
        HANDLE hCon = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
        if (hCon && hCon != INVALID_HANDLE_VALUE) {
            int fd = _open_osfhandle((intptr_t)hCon, _O_TEXT);
            if (fd >= 0) {
                _dup2(fd, 1);
                _dup2(fd, 2);
                _close(fd);
            } else {
                CloseHandle(hCon);
            }
        }
#endif
        // 2. Rebuild sys.stdout/stderr from the now-fixed fd 1/2.
        //    Also set up console_write as an absolute fallback via ctypes.
        PyRun_SimpleString(
            "import sys, os, io, ctypes\n"
            "try:\n"
            "    sys.stdout = open(1, 'w', encoding='utf-8', errors='replace', buffering=1)\n"
            "    sys.stderr = open(2, 'w', encoding='utf-8', errors='replace', buffering=1)\n"
            "except Exception:\n"
            "    pass\n"
        );
    }

    // No subcommand after "python" → show help
    if (argc < 3) {
        printf("fcc python <command> [args...]\n\n");
        printf("Commands:\n");
        printf("  pip install <pkg>...    Install packages\n");
        printf("  pip uninstall <pkg>...  Remove packages\n");
        printf("  pip list                List installed packages\n");
        printf("  pip <any pip command>   Run any pip command\n");
        printf("  -c <code>               Execute Python code\n");
        printf("  -m <module> [args]      Run Python module\n");
        printf("  version                 Show Python version\n");
        return 0;
    }

    std::string cmd = argv[2];

    // Acquire GIL for all Python operations
    PyGILState_STATE gil = PyGILState_Ensure();

    if (cmd == "version") {
        printf("Python %s\n", Py_GetVersion());
        PyGILState_Release(gil);
        return 0;
    }

    if (cmd == "-c" && argc >= 4) {
        int r = PyRun_SimpleString(argv[3]);
        PyGILState_Release(gil);
        return r;
    }

    if (cmd == "-m" && argc >= 4) {
        std::string moduleName = argv[3];
        std::string code = "import runpy, sys\n";
        code += "sys.argv = ['" + moduleName + "'";
        for (int i = 4; i < argc; i++) {
            // Escape single quotes in args
            std::string arg = argv[i];
            for (size_t pos = arg.find('\''); pos != std::string::npos; pos = arg.find('\'', pos+1))
                arg.insert(pos, "\\'");
            code += ", '" + arg + "'";
        }
        code += "]\n";
        code += "runpy.run_module('" + moduleName + "', run_name='__main__', alter_sys=True)\n";
        int r = PyRun_SimpleString(code.c_str());
        PyGILState_Release(gil);
        return r;
    }

    if (cmd == "pip") {
        // Run pip as a module with proper argv
        // User packages go to %LOCALAPPDATA%\fcc-python\site-packages (user-writable)
        std::string userSite = getUserSitePackages();
        std::string subpip = (argc >= 4) ? argv[3] : "";

        // Pre-set environment and patch platformdirs to avoid registry access
        std::string prelude = "import os, sys\n";
        // Remove bundled site-packages from sys.path to avoid PermissionError
        // when fcc is installed in a protected directory (e.g. C:\Tools).
        // User packages live in %LOCALAPPDATA%\fcc-python\site-packages instead.
        prelude += "sys.path = [p for p in sys.path if 'site-packages' not in p or 'fcc-python' in p or 'python312.zip' in p]\n";
        // Add user-writable site-packages explicitly
        prelude += "_usite = r'" + userSite + "'\n";
        prelude += "if _usite not in sys.path:\n";
        prelude += "    sys.path.insert(0, _usite)\n";
        prelude += "os.environ.setdefault('PIP_USER', '0')\n";
        prelude += "os.environ.setdefault('PIP_NO_INPUT', '1')\n";
        prelude += "os.environ.setdefault('PIP_NO_COLOR', '1')\n";
        prelude += "os.environ.setdefault('PIP_PROGRESS_BAR', 'off')\n";
        prelude += "os.environ.setdefault('PIP_DISABLE_PIP_VERSION_CHECK', '1')\n";
        prelude += "os.environ.setdefault('APPDATA', os.path.join(os.path.expanduser('~'), 'AppData', 'Roaming'))\n";
        prelude += "os.environ.setdefault('LOCALAPPDATA', os.path.join(os.path.expanduser('~'), 'AppData', 'Local'))\n";
        prelude += "os.environ.setdefault('PROGRAMDATA', 'C:/ProgramData')\n";
        prelude += "os.environ.setdefault('PROGRAMFILES', 'C:/Program Files')\n";
        // Patch platformdirs to use env vars directly, skip registry
        prelude += "import types\n";
        prelude += "try:\n";
        prelude += "    import pip._vendor.platformdirs.windows as _pdw\n";
        prelude += "    _pdw.get_win_folder_from_registry = lambda name: {\n";
        prelude += "        'CSIDL_APPDATA': os.environ.get('APPDATA', ''),\n";
        prelude += "        'CSIDL_COMMON_APPDATA': os.environ.get('PROGRAMDATA', ''),\n";
        prelude += "        'CSIDL_LOCAL_APPDATA': os.environ.get('LOCALAPPDATA', ''),\n";
        prelude += "    }.get(name, '')\n";
        prelude += "except Exception:\n";
        prelude += "    pass\n";

        std::string code = prelude + "import sys, runpy\n";
        code += "sys.argv = ['pip'";
        for (int i = 3; i < argc; i++) {
            std::string arg = argv[i];
            for (size_t pos = arg.find('\''); pos != std::string::npos; pos = arg.find('\'', pos+1))
                arg.insert(pos, "\\'");
            code += ", '" + arg + "'";
        }
        // For install: auto-target user-writable site-packages
        if (subpip == "install") {
            code += ", '--target', r'" + userSite + "'";
            code += ", '--no-warn-script-location'";
        }
        code += "]\n";
        // Wrap in try/except to handle SystemExit from pip
        code += "try:\n";
        code += "    runpy.run_module('pip', run_name='__main__', alter_sys=True)\n";
        code += "except SystemExit as e:\n";
        code += "    if e.code and e.code != 0:\n";
        code += "        print(f'[pip] exited with code {e.code}', file=sys.stderr)\n";

        int r = PyRun_SimpleString(code.c_str());
        PyGILState_Release(gil);
        if (r != 0) fprintf(stderr, "[fcc python] pip returned error code %d\n", r);
        return r;
    }

    // Unknown subcommand
    fprintf(stderr, "[fcc python] Unknown command: %s\n", cmd.c_str());
    fprintf(stderr, "Available: pip, -c, -m, version\n");
    PyGILState_Release(gil);
    return 1;
}

// ============================================================================
// Plugin entry point
// ============================================================================
const FccPluginApi* fcc_plugin_get_api(void) {
    if (s_api) return s_api;

    s_pluginApi.version = FCC_PLUGIN_API_VERSION;
    s_pluginApi.category = FCC_CAT_PYTHON;
    s_pluginApi.name = "python_bridge";
    s_pluginApi.description = "CPython 3.12 embedded interpreter for fcc scripting";
    s_pluginApi.init = pluginInit;
    s_pluginApi.shutdown = pluginShutdown;
    s_pluginApi.update = [](double t) {
        pluginUpdate(t);
        checkImageChanged(t);
    };
    s_pluginApi.funcs = nullptr;
    s_pluginApi.handle_command = pluginCommand;
    memset(s_pluginApi.reserved, 0, sizeof(s_pluginApi.reserved));

    s_api = &s_pluginApi;
    return s_api;
}
