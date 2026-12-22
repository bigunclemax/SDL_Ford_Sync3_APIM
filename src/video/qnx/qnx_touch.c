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
#include "sdl_qnx.h"
#include "qnx_touch.h"

#include "../../events/SDL_touch_c.h"
#include "../../events/SDL_keyboard_c.h"

#define QNX_TOUCH_DEVICE_ID ((SDL_TouchID)1)

static int panel_width  = 800;
static int panel_height = 480;

/**
 * Returns the SDL window that currently has input focus.  The QNX port only
 * creates a single full-screen window, so this is effectively "the" window.
 */
static SDL_Window *qnxTouchWindow(void)
{
    SDL_Window *window = SDL_GetMouseFocus();

    if (!window) {
        window = SDL_GetKeyboardFocus();
    }

    return window;
}

/**
 * Gets the position of an SDL window in Screen coordinates.
 */
static void qnxWindowPosition(SDL_Window *window, int *x, int *y)
{
    window_impl_t *impl;
    int            pos[2] = { 0, 0 };

    *x = 0;
    *y = 0;

    if (!window || !window->driverdata) {
        return;
    }

    impl = (window_impl_t *)window->driverdata;
    if (screen_get_window_property_iv(impl->window, SCREEN_PROPERTY_POSITION,
                                      pos) == 0) {
        *x = pos[0];
        *y = pos[1];
    }
}

/**
 * Sends one touch contact to SDL.  The HMI queue reports absolute panel
 * coordinates in pixels; SDL expects coordinates normalized to 0..1.
 */
static void qnxSendTouch(int finger, int px, int py, int down, int motion)
{
    SDL_Window *window = qnxTouchWindow();
    int         ox, oy;
    int         w = panel_width;
    int         h = panel_height;
    float       x, y;

    qnxWindowPosition(window, &ox, &oy);

    if (window) {
        if (window->w > 0) {
            w = window->w;
        }
        if (window->h > 0) {
            h = window->h;
        }
    }

    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }

    x = (float)(px - ox) / (float)w;
    y = (float)(py - oy) / (float)h;

    if (x < 0.0f) {
        x = 0.0f;
    } else if (x > 1.0f) {
        x = 1.0f;
    }
    if (y < 0.0f) {
        y = 0.0f;
    } else if (y > 1.0f) {
        y = 1.0f;
    }

    if (motion) {
        /* A move may arrive before the press if we started listening in the
         * middle of a gesture (especially with the HMI queue). */
        if (SDL_SendTouchMotion(QNX_TOUCH_DEVICE_ID, (SDL_FingerID)finger,
                                window, x, y, 1.0f) < 0) {
            SDL_SendTouch(QNX_TOUCH_DEVICE_ID, (SDL_FingerID)finger, window,
                          SDL_TRUE, x, y, 1.0f);
        }
    } else {
        SDL_SendTouch(QNX_TOUCH_DEVICE_ID, (SDL_FingerID)finger, window,
                      down ? SDL_TRUE : SDL_FALSE, x, y, down ? 1.0f : 0.0f);
    }
}

void QNX_TouchHandleEvent(int finger, int x, int y, int action)
{
    qnxSendTouch(finger, x, y, action != 2, action == 1);
}

void QNX_TouchQuit(void)
{
}

void QNX_TouchInit(int panel_w, int panel_h)
{
    panel_width = (panel_w > 0) ? panel_w : 800;
    panel_height = (panel_h > 0) ? panel_h : 480;

    if (SDL_AddTouch(QNX_TOUCH_DEVICE_ID, SDL_TOUCH_DEVICE_DIRECT,
                     "QNX touchscreen") < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                    "S3_TOUCH: touchscreen registration failed");
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT,
                    "S3_TOUCH: touchscreen registered");
    }
}
