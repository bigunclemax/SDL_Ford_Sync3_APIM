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

#include "SDL_hints.h"

#include <mqueue.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>
#include <stdint.h>

#define QNX_TOUCH_DEVICE_ID ((SDL_TouchID)1)
#define QNX_HMI_QUEUE       "/HMI_SERVICE"
#define QNX_HMI_PACKET_SIZE 40

static int      panel_width  = 800;
static int      panel_height = 480;

static mqd_t    hmi_touch_mq = (mqd_t)-1;
static pthread_t hmi_touch_thread;
static volatile int hmi_touch_run = 0;
static int      hmi_touch_active = 0;

/*
 * Touch packets are read by a helper thread, but SDL touch state is owned by
 * the main thread.  The reader therefore queues the decoded events and
 * QNX_TouchPump() feeds them to SDL.
 */
#define QNX_TOUCH_QUEUE_LEN 256

typedef struct {
    int finger;
    int x;
    int y;
    int action;                 /* 0 = press, 1 = move, 2 = release */
} qnx_touch_event_t;

static qnx_touch_event_t touch_queue[QNX_TOUCH_QUEUE_LEN];
static int               touch_queue_head = 0;
static int               touch_queue_tail = 0;
static pthread_mutex_t   touch_queue_lock = PTHREAD_MUTEX_INITIALIZER;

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
 *
 * @param   finger  contact id
 * @param   px      absolute x coordinate in panel pixels
 * @param   py      absolute y coordinate in panel pixels
 * @param   down    non-zero for a press, zero for a release
 * @param   motion  non-zero for a move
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

/**
 * Queues one decoded touch event for the main thread.
 */
static void qnxQueueTouch(int finger, int x, int y, int action)
{
    int next;

    pthread_mutex_lock(&touch_queue_lock);

    next = (touch_queue_tail + 1) % QNX_TOUCH_QUEUE_LEN;
    if (next == touch_queue_head) {
        /* The main thread is behind; drop the oldest event. */
        touch_queue_head = (touch_queue_head + 1) % QNX_TOUCH_QUEUE_LEN;
    }

    touch_queue[touch_queue_tail].finger = finger;
    touch_queue[touch_queue_tail].x = x;
    touch_queue[touch_queue_tail].y = y;
    touch_queue[touch_queue_tail].action = action;
    touch_queue_tail = next;

    pthread_mutex_unlock(&touch_queue_lock);
}

void QNX_TouchPump(void)
{
    qnx_touch_event_t item;

    for (;;) {
        pthread_mutex_lock(&touch_queue_lock);
        if (touch_queue_head == touch_queue_tail) {
            pthread_mutex_unlock(&touch_queue_lock);
            break;
        }
        item = touch_queue[touch_queue_head];
        touch_queue_head = (touch_queue_head + 1) % QNX_TOUCH_QUEUE_LEN;
        pthread_mutex_unlock(&touch_queue_lock);

        qnxSendTouch(item.finger, item.x, item.y,
                     item.action != 2, item.action == 1);
    }
}

/*
 * Reader for the SYNC HMI touch queue.
 *
 * Screen on this unit reports no input devices, so the touch panel is not
 * connected to Screen and SCREEN_EVENT_MTOUCH_* never arrives.  The touch
 * service (SS_TSI) publishes 40-byte packets to the /HMI_SERVICE POSIX
 * message queue instead, and the HMI reads them from there.
 *
 * /HMI_SERVICE is a work queue, not a broadcast channel: every message is
 * delivered to exactly one reader, so this competes with the HMI.  The reader
 * is enabled by default because it is the only touch source available; set
 * SDL_QNX_HMI_TOUCH=0 to disable it and leave the queue to the HMI.
 *
 * Packet layout (40 bytes, little endian), confirmed by cap_move_finger.log:
 *   0   u32  command type (0)
 *   4   u16  x
 *   6   u16  y
 *   8   u32  zero padding
 *   12  u32  status: 4 = press, 8 = move, 2 = release
 *   16  u32  extension 1
 *   20  u32  extension 2
 *   24  u32  extension 3
 *   28  u32  zero
 *   32  u32  finger id
 *   36  u16  x (duplicate)
 *   38  u16  y (duplicate)
 */
static uint16_t qnxLe16(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t qnxLe32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void *qnxHmiTouchThread(void *arg)
{
    unsigned char buf[4096];
    unsigned int  prio;

    (void)arg;

    while (hmi_touch_run) {
        struct timespec ts;
        ssize_t         len;

        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000 * 1000; /* 100 ms */
        if (ts.tv_nsec >= 1000000000) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000;
        }

        len = mq_timedreceive(hmi_touch_mq, (char *)buf, sizeof(buf), &prio, &ts);
        if (len < 0) {
            if (errno == ETIMEDOUT || errno == EINTR) {
                continue;
            }
            SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: mq_timedreceive failed (errno %d)", errno);
            break;
        }

        if (len < QNX_HMI_PACKET_SIZE) {
            continue;
        }

        {
            uint32_t status = qnxLe32(buf + 12);
            int      finger = (int)qnxLe32(buf + 32);
            int      x = qnxLe16(buf + 4);
            int      y = qnxLe16(buf + 6);

            SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: status=%u finger=%d x=%d y=%d",
                    status, finger, x, y);

            if (status == 4) {
                qnxQueueTouch(finger, x, y, 0);
            } else if (status == 8) {
                qnxQueueTouch(finger, x, y, 1);
            } else if (status == 2) {
                qnxQueueTouch(finger, x, y, 2);
            }
        }
    }

    return NULL;
}

static void qnxHmiTouchStart(void)
{
    const char *hint = SDL_GetHint("SDL_QNX_HMI_TOUCH");
    const char *prio = SDL_GetHint("SDL_QNX_HMI_TOUCH_PRIO");
    pthread_attr_t attr;
    int         attr_ok = 0;

    /* The queue is the only touch source on this hardware, so it is on unless
     * the user explicitly disables it. */
    if (hint && (hint[0] == '0' || SDL_strcasecmp(hint, "false") == 0)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: disabled by SDL_QNX_HMI_TOUCH=%s", hint);
        return;
    }

    hmi_touch_mq = mq_open(QNX_HMI_QUEUE, O_RDONLY);
    if (hmi_touch_mq == (mqd_t)-1) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                    "S3_TOUCH: cannot open %s (errno %d)",
                    QNX_HMI_QUEUE, errno);
        return;
    }

    if (pthread_attr_init(&attr) == 0) {
        attr_ok = 1;
    }

    pthread_mutex_lock(&touch_queue_lock);
    touch_queue_head = touch_queue_tail = 0;
    pthread_mutex_unlock(&touch_queue_lock);

    /* A reader with a higher priority wins the race for each message when
     * several processes are blocked on the same queue. */
    if (attr_ok && prio && *prio) {
        struct sched_param sp;
        int value = SDL_atoi(prio);

        if (value > 0) {
            SDL_zero(sp);
            sp.sched_priority = value;
            pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
            pthread_attr_setschedparam(&attr, &sp);
            pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
        }
    }

    hmi_touch_run = 1;
    if (pthread_create(&hmi_touch_thread, attr_ok ? &attr : NULL,
                       qnxHmiTouchThread, NULL) != 0) {
        /* An explicit priority may be refused (EPERM); a plain thread is
         * still better than no touch input at all. */
        if (attr_ok && prio && *prio) {
            SDL_LogWarn(SDL_LOG_CATEGORY_INPUT,
                        "S3_TOUCH: cannot apply priority %s, retrying with default",
                        prio);
            if (pthread_create(&hmi_touch_thread, NULL,
                               qnxHmiTouchThread, NULL) == 0) {
                if (attr_ok) {
                    pthread_attr_destroy(&attr);
                }
                hmi_touch_active = 1;
                SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: reading %s (this competes with the HMI process!)",
                        QNX_HMI_QUEUE);
                return;
            }
        }

        hmi_touch_run = 0;
        if (attr_ok) {
            pthread_attr_destroy(&attr);
        }
        mq_close(hmi_touch_mq);
        hmi_touch_mq = (mqd_t)-1;
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: cannot create thread");
        return;
    }

    if (attr_ok) {
        pthread_attr_destroy(&attr);
    }

    hmi_touch_active = 1;
    SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: reading %s (this competes with the HMI process!)",
            QNX_HMI_QUEUE);
}

void QNX_TouchQuit(void)
{
    if (!hmi_touch_active) {
        return;
    }

    hmi_touch_run = 0;
    pthread_join(hmi_touch_thread, NULL);
    mq_close(hmi_touch_mq);
    hmi_touch_mq = (mqd_t)-1;
    hmi_touch_active = 0;

    pthread_mutex_lock(&touch_queue_lock);
    touch_queue_head = touch_queue_tail = 0;
    pthread_mutex_unlock(&touch_queue_lock);
}

void QNX_TouchInit(int panel_w, int panel_h)
{
    panel_width = (panel_w > 0) ? panel_w : 800;
    panel_height = (panel_h > 0) ? panel_h : 480;

    if (SDL_AddTouch(QNX_TOUCH_DEVICE_ID, SDL_TOUCH_DEVICE_DIRECT,
                     "QNX touchscreen") < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: touchscreen registration failed");
    } else {
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "S3_TOUCH: touchscreen registered");
    }

    /* This is the only touch source on SYNC3; it competes with the HMI for
     * queue messages.  SDL_QNX_HMI_TOUCH=0 disables it. */
    qnxHmiTouchStart();
}
