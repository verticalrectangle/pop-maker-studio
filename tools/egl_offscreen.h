#pragma once
// egl_offscreen.h — an OpenGL 3.3 core context without a window, on the first
// real GPU (software only when there is none).
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include "gl_compat.h"
#include <cstdio>

inline bool egl_offscreen() {
    const auto devices = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    const auto device_string = (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    const auto platform = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!devices || !device_string || !platform) return false;
    EGLDeviceEXT dev[16];
    EGLint n = 0;
    if (!devices(16, dev, &n)) return false;
    for (int want_gpu = 1; want_gpu >= 0; --want_gpu)
        for (EGLint i = 0; i < n; ++i) {
            if ((device_string(dev[i], EGL_DRM_DEVICE_FILE_EXT) != nullptr) != (want_gpu == 1)) continue;
            const EGLDisplay d = platform(EGL_PLATFORM_DEVICE_EXT, dev[i], nullptr);
            if (d == EGL_NO_DISPLAY || !eglInitialize(d, nullptr, nullptr)) continue;
            eglBindAPI(EGL_OPENGL_API);
            const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
            const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3,
                                       EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
            EGLConfig cfg;
            EGLint count = 0;
            if (!eglChooseConfig(d, cfg_attr, &cfg, 1, &count) || count < 1) continue;
            const EGLContext ctx = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ctx_attr);
            if (ctx != EGL_NO_CONTEXT && eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) return true;
        }
    return false;
}
