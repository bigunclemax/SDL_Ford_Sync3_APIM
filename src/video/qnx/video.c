/*
  Simple DirectMedia Layer
  Copyright (C) 2017 BlackBerry Limited

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
#include "../../SDL_internal.h"
#include "../SDL_sysvideo.h"
#include "sdl_qnx.h"
#include "qnx_touch.h"
#include "../../events/SDL_mouse_c.h"
#include "../../events/SDL_keyboard_c.h"

#include "SDL_hints.h"
#include "SDL_syswm.h"

#include "../SDL_egl_c.h"

extern int s3hid_init(void);
extern void s3hid_deinit(void);

#ifdef SDL_JOYSTICK_QNX
extern int qnx_gip_init(void);
extern void qnx_gip_quit(void);
#endif

static screen_context_t context;
static screen_event_t   event;

/**
 * Queries the size of the primary Screen display.  The QNX video driver used
 * to expose no display modes at all, leaving SDL's desktop mode as 0x0.  Xash3D
 * treats a zero desktop mode as "unknown" and keeps its built-in 640x480
 * renderer default, even though the Screen window itself is created at the
 * panel size.
 * @param[out]  w  display width in pixels
 * @param[out]  h  display height in pixels
 */
static void getPrimaryDisplaySize(int *w, int *h)
{
    int             ndisplays = 0;
    screen_display_t *displays;
    int             size[2] = { 0, 0 };

    *w = 0;
    *h = 0;

    if (screen_get_context_property_iv(context, SCREEN_PROPERTY_DISPLAY_COUNT,
                                       &ndisplays) < 0 || ndisplays <= 0) {
        return;
    }

    displays = SDL_malloc(ndisplays * sizeof(*displays));
    if (!displays) {
        return;
    }

    if (screen_get_context_property_pv(context, SCREEN_PROPERTY_DISPLAYS,
                                       (void **)displays) == 0 &&
        displays[0] &&
        screen_get_display_property_iv(displays[0], SCREEN_PROPERTY_SIZE,
                                       size) == 0) {
        *w = size[0];
        *h = size[1];
    }

    SDL_free(displays);
}

/**
 * Enumerates the available display modes.  QNX Screen exposes a single,
 * fixed-size panel on this hardware, so the desktop mode is also the only
 * supported mode.
 */
static void getDisplayModes(_THIS, SDL_VideoDisplay *display)
{
    SDL_AddDisplayMode(display, &display->desktop_mode);
}

/**
 * Initializes the QNX video plugin.
 * Creates the Screen context and event handles used for all window operations
 * by the plugin.
 * @param   _THIS
 * @return  0 if successful, -1 on error
 */
static int videoInit(_THIS)
{
    SDL_VideoDisplay display;
    SDL_DisplayMode mode;
    int             w, h;

    if (screen_create_context(&context, SCREEN_WINDOW_MANAGER_CONTEXT) < 0) {
        return -1;
    }

    if (screen_create_event(&event) < 0) {
        return -1;
    }

    getPrimaryDisplaySize(&w, &h);

    /* Last-resort fallback for panels we cannot query. */
    if (w < 1 || h < 1) {
        w = 800;
        h = 480;
    }

    SDL_Log("QNX display 0: %dx%d", w, h);

    SDL_zero(mode);
    mode.w = w;
    mode.h = h;
    mode.format = SDL_PIXELFORMAT_RGB888;
    mode.refresh_rate = 60;

    SDL_zero(display);
    display.desktop_mode = mode;
    display.current_mode = mode;

    if (SDL_AddVideoDisplay(&display, SDL_FALSE) < 0) {
        return -1;
    }

    _this->num_displays = 1;

    if (s3hid_init() < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_INPUT,
                     "QNX: HID input unavailable, continuing without it");
    }

#ifdef SDL_JOYSTICK_QNX
    if (qnx_gip_init() != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_INPUT,
                     "QNX: Xbox GIP input unavailable, continuing without it");
    }
#endif

    QNX_TouchInit(w, h);

    return 0;
}

static void videoQuit(_THIS)
{
    QNX_TouchQuit();
#ifdef SDL_JOYSTICK_QNX
    qnx_gip_quit();
#endif
    s3hid_deinit();
}

/**
 * Creates a new native Screen window and associates it with the given SDL
 * window.
 * @param   _THIS
 * @param   window  SDL window to initialize
 * @return  0 if successful, -1 on error
 */
static int createWindow(_THIS, SDL_Window *window)
{
    window_impl_t   *impl;
    int             size[2];
    int             numbufs;
    int             format;
    int             usage;
    int             zorder = 999;
    const char      *zorder_hint = SDL_GetHint("SDL_QNX_WINDOW_ZORDER");

    impl = SDL_calloc(1, sizeof(*impl));
    if (!impl) {
        return -1;
    }

    // Create a native window.
    if (screen_create_window(&impl->window, context) < 0) {
        goto fail;
    }

    // Set zorder.  Some units stack the HMI above the default 999; the hint
    // allows raising the game/test window without rebuilding.
    if (zorder_hint && *zorder_hint) {
        zorder = SDL_atoi(zorder_hint);
    }
    if (screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_ZORDER,
                                      &zorder) < 0) {
        goto fail;
    }

    // Set the native window's size to match the SDL window.
    size[0] = window->w;
    size[1] = window->h;

    if (screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_SIZE,
                                      size) < 0) {
        goto fail;
    }

    if (screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_SOURCE_SIZE,
                                      size) < 0) {
        goto fail;
    }

    // Create window buffer(s).
    if (window->flags & SDL_WINDOW_OPENGL) {
        if (glGetConfig(&impl->conf, &format) < 0) {
            goto fail;
        }
        numbufs = 2;

        usage = SCREEN_USAGE_OPENGL_ES2;
        if (screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_USAGE,
                                          &usage) < 0) {
            return -1;
        }
    } else {
        format = SCREEN_FORMAT_RGBX8888;
        numbufs = 1;
    }

    // Set pixel format.
    if (screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_FORMAT,
                                      &format) < 0) {
        goto fail;
    }

    // Create buffer(s).
    if (screen_create_window_buffers(impl->window, numbufs) < 0) {
        goto fail;
    }

    window->driverdata = impl;

    /* One window, it always has focus */
    SDL_SetMouseFocus(window);
    SDL_SetKeyboardFocus(window);

    return 0;

fail:
    if (impl->window) {
        screen_destroy_window(impl->window);
    }

    SDL_free(impl);
    return -1;
}

/**
 * Gets a pointer to the Screen buffer associated with the given window. Note
 * that the buffer is actually created in createWindow().
 * @param       _THIS
 * @param       window  SDL window to get the buffer for
 * @param[out]  pixles  Holds a pointer to the window's buffer
 * @param[out]  format  Holds the pixel format for the buffer
 * @param[out]  pitch   Holds the number of bytes per line
 * @return  0 if successful, -1 on error
 */
static int createWindowFramebuffer(_THIS, SDL_Window * window, Uint32 * format,
                        void ** pixels, int *pitch)
{
    window_impl_t   *impl = (window_impl_t *)window->driverdata;
    screen_buffer_t buffer;

    // Get a pointer to the buffer's memory.
    if (screen_get_window_property_pv(impl->window, SCREEN_PROPERTY_RENDER_BUFFERS, /*SCREEN_PROPERTY_BUFFERS*/
                                      (void **)&buffer) < 0) {
        return -1;
    }

    if (screen_get_buffer_property_pv(buffer, SCREEN_PROPERTY_POINTER,
                                      pixels) < 0) {
        return -1;
    }

    // Set format and pitch.
    if (screen_get_buffer_property_iv(buffer, SCREEN_PROPERTY_STRIDE,
                                      pitch) < 0) {
        return -1;
    }

    *format = SDL_PIXELFORMAT_RGB888;
    return 0;
}

/**
 * Informs the window manager that the window needs to be updated.
 * @param   _THIS
 * @param   window      The window to update
 * @param   rects       An array of reectangular areas to update
 * @param   numrects    Rect array length
 * @return  0 if successful, -1 on error
 */
static int updateWindowFramebuffer(_THIS, SDL_Window *window, const SDL_Rect *rects,
                        int numrects)
{
    window_impl_t   *impl = (window_impl_t *)window->driverdata;
    screen_buffer_t buffer;

    if (screen_get_window_property_pv(impl->window, SCREEN_PROPERTY_RENDER_BUFFERS, /*SCREEN_PROPERTY_BUFFERS*/
                                      (void **)&buffer) < 0) {
        return -1;
    }

    screen_post_window(impl->window, buffer, numrects, (int *)rects, 0);
    screen_flush_context(context, 0);
    return 0;
}

/**
 * Runs the main event loop.
 * @param   _THIS
 */
static void pumpEvents(_THIS)
{
    int             type;

    /* The HMI queue is read by a helper thread; deliver its events here so
     * all SDL touch state is updated on the main thread. */
    QNX_TouchPump();

    for (;;) {
        if (screen_get_event(context, event, 0) < 0) {
            break;
        }

        if (screen_get_event_property_iv(event, SCREEN_PROPERTY_TYPE, &type)
            < 0) {
            break;
        }

        if (type == SCREEN_EVENT_NONE) {
            break;
        }

        switch (type) {
        case SCREEN_EVENT_KEYBOARD:
            handleKeyboardEvent(event);
            break;

        default:
            break;
        }
    }
}

/**
 * Updates the size of the native window using the geometry of the SDL window.
 * @param   _THIS
 * @param   window  SDL window to update
 */
static void setWindowSize(_THIS, SDL_Window *window)
{
    window_impl_t   *impl = (window_impl_t *)window->driverdata;
    int             size[2];

    size[0] = window->w;
    size[1] = window->h;

    screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_SIZE, size);
    screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_SOURCE_SIZE,
                                  size);
}

/**
 * Makes the native window associated with the given SDL window visible.
 * @param   _THIS
 * @param   window  SDL window to update
 */
static void showWindow(_THIS, SDL_Window *window)
{
    window_impl_t   *impl = (window_impl_t *)window->driverdata;
    const int       visible = 1;

    screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_VISIBLE,
                                  &visible);
}

/**
 * Makes the native window associated with the given SDL window invisible.
 * @param   _THIS
 * @param   window  SDL window to update
 */
static void hideWindow(_THIS, SDL_Window *window)
{
    window_impl_t   *impl = (window_impl_t *)window->driverdata;
    const int       visible = 0;

    screen_set_window_property_iv(impl->window, SCREEN_PROPERTY_VISIBLE,
        &visible);
}

/**
 * Destroys the native window associated with the given SDL window.
 * @param   _THIS
 * @param   window  SDL window that is being destroyed
 */
static void destroyWindow(_THIS, SDL_Window *window)
{
    window_impl_t   *impl = (window_impl_t *)window->driverdata;

    if (impl) {
        screen_destroy_window(impl->window);
        window->driverdata = NULL;
    }
}

/**
 * Window manager function
 * @param  __THIS
 * @param  window  SDL window
 * @param  info    native screen window handler
 */
SDL_bool getWindowWMInfo(_THIS, SDL_Window * window, SDL_SysWMinfo * info)
{
    window_impl_t   *impl = (window_impl_t *)window->driverdata;

    if (info->version.major == SDL_MAJOR_VERSION) {
        info->subsystem = SDL_SYSWM_QNX;
        info->info.qnx.window = impl->window;
        return SDL_TRUE;
    } else {
        SDL_SetError("Application not compiled with SDL %d",
                     SDL_MAJOR_VERSION);
        return SDL_FALSE;
    }
}

/**
 * Frees the plugin object created by createDevice().
 * @param   device  Plugin object to free
 */
static void deleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device);
}

/**
 * Creates the QNX video plugin used by SDL.
 * @return  Initialized device if successful, NULL otherwise
 */
static SDL_VideoDevice *createDevice(void)
{
    SDL_VideoDevice *device;

    device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        return NULL;
    }

    device->driverdata = NULL;
    device->VideoInit = videoInit;
    device->VideoQuit = videoQuit;
    device->CreateSDLWindow = createWindow;
    device->GetDisplayModes = getDisplayModes;
    device->CreateWindowFramebuffer = createWindowFramebuffer;
    device->UpdateWindowFramebuffer = updateWindowFramebuffer;
    device->SetWindowSize = setWindowSize;
    device->ShowWindow = showWindow;
    device->HideWindow = hideWindow;
    device->PumpEvents = pumpEvents;
    device->DestroyWindow = destroyWindow;
    device->GetWindowWMInfo = getWindowWMInfo;

    device->GL_LoadLibrary = glLoadLibrary;
    device->GL_GetProcAddress = SDL_EGL_GetProcAddress;
    device->GL_CreateContext = glCreateContext;
    device->GL_SetSwapInterval = SDL_EGL_SetSwapInterval;
    device->GL_SwapWindow = glSwapWindow;
    device->GL_MakeCurrent = glMakeCurrent;
    device->GL_DeleteContext = SDL_EGL_DeleteContext;
    device->GL_UnloadLibrary = SDL_EGL_UnloadLibrary;

    device->free = deleteDevice;
    return device;
}

VideoBootStrap QNX_bootstrap = {
    "qnx", "QNX Screen",
    createDevice,
    NULL /* no ShowMessageBox implementation */
};
