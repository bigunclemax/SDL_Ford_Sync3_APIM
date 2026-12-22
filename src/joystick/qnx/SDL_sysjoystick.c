/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2025 Sam Lantinga <slouken@libsdl.org>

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

#ifdef SDL_JOYSTICK_QNX

#include "SDL_joystick.h"
#include "../SDL_sysjoystick.h"
#include "../SDL_joystick_c.h"

#include "SDL_events.h"
#include "../../events/SDL_mouse_c.h"
#include "../../events/SDL_keyboard_c.h"
#include "../../events/scancodes_linux.h"

#include "../../video/qnx/qnx_touch.h"
#include "s3input.h"

#define QNX_S3INPUT_MAX_AXES 6

static const uint32_t QNX_gamepad_axis_codes[QNX_S3INPUT_MAX_AXES] = {
    S3INPUT_ABS_X, S3INPUT_ABS_Y, S3INPUT_ABS_Z,
    S3INPUT_ABS_RX, S3INPUT_ABS_RY, S3INPUT_ABS_RZ
};

/* Device description used to build the SDL joylist entry. */
typedef struct {
    Uint16 nButtons;
    Uint16 naxis;
    Uint8 has_hat;
    Uint32 vendor_id;
    Uint32 product_id;
    Uint32 version;
} QNX_JoystickAttrib;

/*
 * Joysticks opened by the application, newest first.  Routed by the opaque
 * s3input device handle attached to every input event.
 */
typedef struct QNX_JoystickDevice
{
    SDL_Joystick *joystick;
    s3input_device_t *input_device;
    Uint8 state_seeded;
    struct QNX_JoystickDevice *next;
} QNX_JoystickDevice;

static QNX_JoystickDevice *QNX_open_devices SDL_GUARDED_BY(SDL_joystick_lock) = NULL;

static s3input_context_t *QNX_input_context = NULL;

static int RegisterOpenDevice(SDL_Joystick *joystick,
                              s3input_device_t *input_device)
{
    QNX_JoystickDevice *dev = (QNX_JoystickDevice *)SDL_malloc(sizeof(*dev));

    if (!dev) {
        return SDL_OutOfMemory();
    }
    dev->joystick = joystick;
    dev->input_device = input_device;
    dev->state_seeded = 0;
    dev->next = QNX_open_devices;
    QNX_open_devices = dev;
    return 0;
}

static void UnregisterOpenDevice(SDL_Joystick *joystick)
{
    QNX_JoystickDevice **link = &QNX_open_devices;

    while (*link) {
        if ((*link)->joystick == joystick) {
            QNX_JoystickDevice *dev = *link;
            *link = dev->next;
            SDL_free(dev);
            return;
        }
        link = &(*link)->next;
    }
}

static void ForgetOpenDevice(s3input_device_t *input_device)
{
    QNX_JoystickDevice **link = &QNX_open_devices;

    while (*link) {
        if ((*link)->input_device == input_device) {
            QNX_JoystickDevice *dev = *link;
            *link = dev->next;
            SDL_free(dev);
            continue;
        }
        link = &(*link)->next;
    }
}

static SDL_Joystick *GetOpenDevice(s3input_device_t *input_device)
{
    QNX_JoystickDevice *dev;

    for (dev = QNX_open_devices; dev; dev = dev->next) {
        if (dev->input_device == input_device) {
            return dev->joystick;
        }
    }
    return NULL;
}

static QNX_JoystickDevice *GetOpenDeviceForJoystick(SDL_Joystick *joystick)
{
    QNX_JoystickDevice *dev;

    for (dev = QNX_open_devices; dev; dev = dev->next) {
        if (dev->joystick == joystick) {
            return dev;
        }
    }
    return NULL;
}

/* A linked list of available joysticks */
typedef struct SDL_joylist_item
{
    SDL_JoystickID device_instance;
    SDL_bool announced;
    SDL_JoystickGUID guid;
    s3input_device_t *s3input_device;
    s3input_capabilities_t caps;
    s3input_absinfo_t absinfo[QNX_S3INPUT_MAX_AXES];
    Uint8 axis_present[QNX_S3INPUT_MAX_AXES];
    Uint16 naxes;
    Uint16 nbuttons;
    Uint8 has_hat;
    int8_t hat_x;
    int8_t hat_y;
    char s3input_name[64];
    struct SDL_joylist_item *next;
    QNX_JoystickAttrib jattr;
} SDL_joylist_item;

static SDL_joylist_item *SDL_joylist SDL_GUARDED_BY(SDL_joystick_lock) = NULL;
static SDL_joylist_item *SDL_joylist_tail SDL_GUARDED_BY(SDL_joystick_lock) = NULL;
static int numjoysticks SDL_GUARDED_BY(SDL_joystick_lock) = 0;

/* Semantic gamepad button code -> SDL joystick button index. */
static int QNX_SDLButtonForCode(uint32_t code)
{
    switch (code) {
    case S3INPUT_BTN_SOUTH: return 0;
    case S3INPUT_BTN_EAST:  return 1;
    case S3INPUT_BTN_NORTH: return 2; /* Xbox X */
    case S3INPUT_BTN_WEST:  return 3; /* Xbox Y */
    case S3INPUT_BTN_TL:    return 4;
    case S3INPUT_BTN_TR:    return 5;
    case S3INPUT_BTN_THUMBL:return 6;
    case S3INPUT_BTN_THUMBR:return 7;
    case S3INPUT_BTN_START: return 8;
    case S3INPUT_BTN_SELECT:return 9;
    case S3INPUT_BTN_MODE:  return 10;
    case S3INPUT_BTN_DPAD_UP:    return 11;
    case S3INPUT_BTN_DPAD_DOWN:  return 12;
    case S3INPUT_BTN_DPAD_LEFT:  return 13;
    case S3INPUT_BTN_DPAD_RIGHT: return 14;
    case S3INPUT_BTN_C:     return 15;
    case S3INPUT_BTN_Z:     return 16;
    case S3INPUT_BTN_TL2:   return 17;
    case S3INPUT_BTN_TR2:   return 18;
    default: return -1;
    }
}

static SDL_joylist_item *GetJoylistItemForInputDevice(s3input_device_t *device);
static Sint16 NormalizeAxis(const s3input_absinfo_t *info, int32_t value);

static int QNX_DeviceType(s3input_device_t *device)
{
    s3input_device_info_t info;

    if (!QNX_input_context || !device)
        return S3INPUT_DEVICE_UNKNOWN;
    if (s3input_get_device_info(QNX_input_context, device, &info) < 0)
        return S3INPUT_DEVICE_UNKNOWN;
    return info.device_type;
}

static void MaybeAddDevice(s3input_device_t *input_device,
                           const s3input_device_info_t *info,
                           const s3input_capabilities_t *caps)
{
    SDL_JoystickGUID guid;
    SDL_joylist_item *item;
    QNX_JoystickAttrib attr;
    int i;

    if (info->device_type != S3INPUT_DEVICE_GAMEPAD)
        return;

    SDL_LockJoysticks();
    for (item = SDL_joylist; item; item = item->next) {
        if (input_device && item->s3input_device == input_device) {
            SDL_UnlockJoysticks();
            return;
        }
    }

    SDL_zero(attr);
    attr.vendor_id = info->vendor_id;
    attr.product_id = info->product_id;
    attr.version = info->version;
    attr.has_hat = (s3input_cap_has_abs(caps, S3INPUT_ABS_HAT0X) ||
                    s3input_cap_has_abs(caps, S3INPUT_ABS_HAT0Y)) ? 1 : 0;

    for (i = 0; i < QNX_S3INPUT_MAX_AXES; ++i) {
        if (s3input_cap_has_abs(caps, QNX_gamepad_axis_codes[i])) {
            if (i + 1 > attr.naxis)
                attr.naxis = (Uint16)(i + 1);
        }
    }
    for (i = 0; i <= S3INPUT_KEY_MAX; ++i) {
        int b;
        if (!s3input_cap_has_key(caps, (uint32_t)i))
            continue;
        b = QNX_SDLButtonForCode((uint32_t)i);
        if (b >= 0 && b + 1 > attr.nButtons)
            attr.nButtons = (Uint16)(b + 1);
    }

    guid = SDL_CreateJoystickGUID(SDL_HARDWARE_BUS_USB,
                                  attr.vendor_id, attr.product_id,
                                  attr.version, NULL, "", 0, 0);

    item = (SDL_joylist_item *)SDL_calloc(1, sizeof(*item));
    if (!item) {
        SDL_UnlockJoysticks();
        return;
    }
    item->guid = guid;
    item->device_instance = SDL_GetNextJoystickInstanceID();
    if (!SDL_joylist_tail) {
        SDL_joylist = SDL_joylist_tail = item;
    } else {
        SDL_joylist_tail->next = item;
        SDL_joylist_tail = item;
    }
    item->jattr = attr;
    item->s3input_device = input_device;
    item->caps = *caps;
    item->naxes = attr.naxis;
    item->nbuttons = attr.nButtons;
    item->has_hat = attr.has_hat;
    for (i = 0; i < QNX_S3INPUT_MAX_AXES; ++i) {
        if (s3input_cap_has_abs(caps, QNX_gamepad_axis_codes[i])) {
            s3input_absinfo_t ai;
            if (s3input_get_abs_info(QNX_input_context, input_device,
                                     QNX_gamepad_axis_codes[i], &ai) == 0) {
                item->absinfo[i] = ai;
            } else {
                item->absinfo[i].minimum = -32768;
                item->absinfo[i].maximum = 32767;
            }
            item->axis_present[i] = 1;
        }
    }
    if (info->name[0]) {
        SDL_strlcpy(item->s3input_name, info->name,
                    sizeof(item->s3input_name));
    }
    ++numjoysticks;
    if (SDL_JoysticksInitialized()) {
        item->announced = SDL_TRUE;
        SDL_PrivateJoystickAdded(item->device_instance);
    }
    SDL_UnlockJoysticks();
}

static void RemoveJoylistItem(SDL_joylist_item *item, SDL_joylist_item *prev)
{
    SDL_AssertJoysticksLocked();

    if (prev) {
        prev->next = item->next;
    } else {
        SDL_assert(SDL_joylist == item);
        SDL_joylist = item->next;
    }
    if (item == SDL_joylist_tail) {
        SDL_joylist_tail = prev;
    }
    --numjoysticks;
    if (item->announced) {
        SDL_PrivateJoystickRemoved(item->device_instance);
    }
    SDL_free(item);
}

static void MaybeRemoveInputDevice(s3input_device_t *input_device)
{
    SDL_joylist_item *item;
    SDL_joylist_item *prev = NULL;
    int found = 0;

    if (!input_device)
        return;
    SDL_LockJoysticks();
    for (item = SDL_joylist; item; item = item->next) {
        if (item->s3input_device == input_device) {
            RemoveJoylistItem(item, prev);
            found = 1;
            break;
        }
        prev = item;
    }
    if (found)
        ForgetOpenDevice(input_device);
    SDL_UnlockJoysticks();
}

static int QNX_JoystickInit(void)
{
    SDL_joylist_item *item;

    SDL_AssertJoysticksLocked();
    for (item = SDL_joylist; item; item = item->next) {
        if (!item->announced) {
            item->announced = SDL_TRUE;
            SDL_PrivateJoystickAdded(item->device_instance);
        }
    }
    return 1;
}

static int QNX_JoystickGetCount(void)
{
    SDL_AssertJoysticksLocked();
    return numjoysticks;
}

static void QNX_JoystickDetect(void)
{
}

static SDL_joylist_item *GetJoystickByDevIndex(int device_index)
{
    SDL_joylist_item *item;

    SDL_AssertJoysticksLocked();
    if ((device_index < 0) || (device_index >= numjoysticks))
        return NULL;
    item = SDL_joylist;
    while (device_index > 0) {
        SDL_assert(item != NULL);
        device_index--;
        item = item->next;
    }
    return item;
}

static const char *QNX_JoystickGetDeviceName(int device_index)
{
    static char name[64];
    SDL_joylist_item *item = GetJoystickByDevIndex(device_index);

    if (!item)
        return "QNX HID joystick";
    if (item->s3input_name[0])
        return item->s3input_name;
    SDL_snprintf(name, sizeof(name), "QNX HID %04x:%04x",
                 (unsigned)item->jattr.vendor_id,
                 (unsigned)item->jattr.product_id);
    return name;
}

static const char *QNX_JoystickGetDevicePath(int device_index)
{
    (void)device_index;
    return NULL;
}

static int QNX_JoystickGetDeviceSteamVirtualGamepadSlot(int device_index)
{
    (void)device_index;
    return -1;
}

static int QNX_JoystickGetDevicePlayerIndex(int device_index)
{
    (void)device_index;
    return -1;
}

static void QNX_JoystickSetDevicePlayerIndex(int device_index, int player_index)
{
    (void)device_index;
    (void)player_index;
}

static SDL_JoystickGUID QNX_JoystickGetDeviceGUID(int device_index)
{
    return GetJoystickByDevIndex(device_index)->guid;
}

static SDL_JoystickID QNX_JoystickGetDeviceInstanceID(int device_index)
{
    return GetJoystickByDevIndex(device_index)->device_instance;
}

static int QNX_JoystickOpen(SDL_Joystick *joystick, int device_index)
{
    SDL_joylist_item *item;

    SDL_AssertJoysticksLocked();
    item = GetJoystickByDevIndex(device_index);
    if (!item)
        return SDL_SetError("No such device");
    joystick->instance_id = item->device_instance;
    joystick->naxes = item->naxes;
    joystick->nbuttons = item->nbuttons;
    if (item->has_hat)
        joystick->nhats = 1;
    if (RegisterOpenDevice(joystick, item->s3input_device) < 0)
        return -1;
    return 0;
}

static int QNX_JoystickRumble(SDL_Joystick *joystick,
                              Uint16 low_frequency_rumble,
                              Uint16 high_frequency_rumble)
{
    QNX_JoystickDevice *dev;

    SDL_AssertJoysticksLocked();
    dev = GetOpenDeviceForJoystick(joystick);
    if (!dev || !dev->input_device)
        return SDL_Unsupported();
    if (s3input_set_rumble(QNX_input_context, dev->input_device,
                           low_frequency_rumble,
                           high_frequency_rumble, 0) < 0)
        return SDL_Unsupported();
    return 0;
}

static int QNX_JoystickRumbleTriggers(SDL_Joystick *joystick,
                                      Uint16 left_rumble,
                                      Uint16 right_rumble)
{
    (void)joystick;
    (void)left_rumble;
    (void)right_rumble;
    return SDL_Unsupported();
}

static Uint32 QNX_JoystickGetCapabilities(SDL_Joystick *joystick)
{
    QNX_JoystickDevice *dev;
    Uint32 caps = 0;

    SDL_AssertJoysticksLocked();
    dev = GetOpenDeviceForJoystick(joystick);
    if (dev && dev->input_device) {
        s3input_capabilities_t scaps;
        if (s3input_get_capabilities(QNX_input_context,
                                     dev->input_device, &scaps) == 0) {
            if (scaps.ffbits & S3INPUT_FF_RUMBLE)
                caps |= SDL_JOYCAP_RUMBLE;
        }
    }
    return caps;
}

static int QNX_JoystickSetLED(SDL_Joystick *joystick,
                              Uint8 red, Uint8 green, Uint8 blue)
{
    (void)joystick;
    (void)red;
    (void)green;
    (void)blue;
    return SDL_Unsupported();
}

static int QNX_JoystickSendEffect(SDL_Joystick *joystick,
                                  const void *data, int size)
{
    (void)joystick;
    (void)data;
    (void)size;
    return SDL_Unsupported();
}

static int QNX_JoystickSetSensorsEnabled(SDL_Joystick *joystick,
                                         SDL_bool enabled)
{
    (void)joystick;
    (void)enabled;
    return SDL_Unsupported();
}

static void QNX_JoystickUpdate(SDL_Joystick *joystick)
{
    QNX_JoystickDevice *dev;
    SDL_joylist_item *item;
    int i;

    SDL_AssertJoysticksLocked();
    dev = GetOpenDeviceForJoystick(joystick);
    if (!dev || !dev->input_device || dev->state_seeded)
        return;
    dev->state_seeded = 1;

    /* SDL calls Update() at the end of SDL_JoystickOpen(), after the axis
     * arrays have been allocated.  A device that was already connected may
     * have delivered its initial report before this joystick was opened, so
     * seed SDL's initial axis/hat state from s3input. */
    item = GetJoylistItemForInputDevice(dev->input_device);
    for (i = 0; i < QNX_S3INPUT_MAX_AXES && i < joystick->naxes; ++i) {
        int32_t value;
        if (!item || !item->axis_present[i])
            continue;
        if (s3input_get_abs_state(QNX_input_context, dev->input_device,
                                  QNX_gamepad_axis_codes[i], &value) == 0) {
            SDL_PrivateJoystickAxis(joystick, (Uint8)i,
                                    NormalizeAxis(&item->absinfo[i], value));
        }
    }
    if (item && item->has_hat) {
        int32_t hx = 0, hy = 0;
        if (s3input_get_abs_state(QNX_input_context, dev->input_device,
                                  S3INPUT_ABS_HAT0X, &hx) == 0 &&
            s3input_get_abs_state(QNX_input_context, dev->input_device,
                                  S3INPUT_ABS_HAT0Y, &hy) == 0) {
            Uint8 hat = SDL_HAT_CENTERED;
            if (hy < 0) hat |= SDL_HAT_UP;
            else if (hy > 0) hat |= SDL_HAT_DOWN;
            if (hx < 0) hat |= SDL_HAT_LEFT;
            else if (hx > 0) hat |= SDL_HAT_RIGHT;
            if (hat != SDL_HAT_CENTERED)
                SDL_PrivateJoystickHat(joystick, 0, hat);
        }
    }
}

static void QNX_JoystickClose(SDL_Joystick *joystick)
{
    UnregisterOpenDevice(joystick);
}

static void QNX_JoystickQuit(void)
{
    SDL_joylist_item *item, *next_item;
    QNX_JoystickDevice *dev, *next_dev;

    SDL_AssertJoysticksLocked();
    for (item = SDL_joylist; item; item = next_item) {
        next_item = item->next;
        SDL_free(item);
    }
    SDL_joylist = SDL_joylist_tail = NULL;
    numjoysticks = 0;
    for (dev = QNX_open_devices; dev; dev = next_dev) {
        next_dev = dev->next;
        SDL_free(dev);
    }
    QNX_open_devices = NULL;
}

static SDL_bool QNX_JoystickGetGamepadMapping(int device_index,
                                              SDL_GamepadMapping *out)
{
    (void)device_index;
    (void)out;
    return SDL_FALSE;
}

static SDL_joylist_item *GetJoylistItemForInputDevice(s3input_device_t *device)
{
    SDL_joylist_item *item;

    SDL_AssertJoysticksLocked();
    for (item = SDL_joylist; item; item = item->next) {
        if (item->s3input_device == device)
            return item;
    }
    return NULL;
}

static Sint16 NormalizeAxis(const s3input_absinfo_t *info, int32_t value)
{
    int64_t span;

    if (!info)
        return (Sint16)value;
    span = (int64_t)info->maximum - (int64_t)info->minimum;
    if (span <= 0)
        return (Sint16)value;
    if (info->minimum == -32768 && info->maximum == 32767)
        return (Sint16)value;
    {
        int64_t offset = (int64_t)value - (int64_t)info->minimum;
        if (offset < 0)
            offset = 0;
        else if (offset > span)
            offset = span;
        return (Sint16)((offset * 65535) / span - 32768);
    }
}

/* Touch MT -> QNX_TouchHandleEvent transition tracking. */
#define QNX_TOUCH_SLOTS 10
#define QNX_TOUCH_PENDING_DOWN 0x01
#define QNX_TOUCH_PENDING_MOVE 0x02
#define QNX_TOUCH_PENDING_UP   0x04

typedef struct {
    Uint8 pending;
    Uint8 active;
    int32_t x;
    int32_t y;
} QNX_TouchSlot;

static QNX_TouchSlot QNX_touch_slots[QNX_TOUCH_SLOTS];
static int QNX_touch_slot = 0;
static int QNX_touch_btn = 0;

static void QNX_TouchFlush(void)
{
    int i;

    for (i = 0; i < QNX_TOUCH_SLOTS; ++i) {
        QNX_TouchSlot *s = &QNX_touch_slots[i];
        if (!s->pending)
            continue;
        if (s->pending & QNX_TOUCH_PENDING_UP) {
            QNX_TouchHandleEvent(i, (int)s->x, (int)s->y, 2);
        } else if (s->pending & QNX_TOUCH_PENDING_DOWN) {
            QNX_TouchHandleEvent(i, (int)s->x, (int)s->y, 0);
        } else if (s->pending & QNX_TOUCH_PENDING_MOVE) {
            QNX_TouchHandleEvent(i, (int)s->x, (int)s->y, 1);
        }
        s->pending = 0;
    }
}

static int QNX_MouseButtonForCode(uint32_t code)
{
    switch (code) {
    case S3INPUT_BTN_LEFT:   return SDL_BUTTON_LEFT;
    case S3INPUT_BTN_RIGHT:  return SDL_BUTTON_RIGHT;
    case S3INPUT_BTN_MIDDLE: return SDL_BUTTON_MIDDLE;
    case S3INPUT_BTN_SIDE:   return SDL_BUTTON_X1;
    case S3INPUT_BTN_EXTRA:  return SDL_BUTTON_X2;
    default: return 0;
    }
}

static void QNX_HandleS3InputEvent(const s3input_event_t *event)
{
    SDL_joylist_item *item;
    SDL_Joystick *joystick;

    switch (event->type) {
    case S3INPUT_EVENT_DEVICE_ADDED:
    {
        s3input_device_info_t info;
        s3input_capabilities_t caps;

        if (s3input_get_device_info(QNX_input_context, event->device,
                                    &info) < 0)
            break;
        if (s3input_get_capabilities(QNX_input_context, event->device,
                                     &caps) < 0)
            break;
        if (info.device_type == S3INPUT_DEVICE_GAMEPAD)
            MaybeAddDevice(event->device, &info, &caps);
        break;
    }

    case S3INPUT_EVENT_DEVICE_REMOVED:
        MaybeRemoveInputDevice(event->device);
        break;

    case S3INPUT_EV_ABS:
    {
        SDL_LockJoysticks();
        item = GetJoylistItemForInputDevice(event->device);
        if (item) {
            int i;

            if (event->code == S3INPUT_ABS_HAT0X ||
                event->code == S3INPUT_ABS_HAT0Y) {
                if (event->code == S3INPUT_ABS_HAT0X)
                    item->hat_x = (int8_t)event->value;
                else
                    item->hat_y = (int8_t)event->value;
                joystick = GetOpenDevice(event->device);
                if (joystick && item->has_hat) {
                    Uint8 hat = SDL_HAT_CENTERED;
                    if (item->hat_y < 0) hat |= SDL_HAT_UP;
                    else if (item->hat_y > 0) hat |= SDL_HAT_DOWN;
                    if (item->hat_x < 0) hat |= SDL_HAT_LEFT;
                    else if (item->hat_x > 0) hat |= SDL_HAT_RIGHT;
                    SDL_PrivateJoystickHat(joystick, 0, hat);
                }
            } else {
                for (i = 0; i < QNX_S3INPUT_MAX_AXES; ++i) {
                    if (QNX_gamepad_axis_codes[i] != event->code ||
                        !item->axis_present[i])
                        continue;
                    joystick = GetOpenDevice(event->device);
                    if (joystick && i < joystick->naxes) {
                        Sint16 value = NormalizeAxis(&item->absinfo[i],
                                                     event->value);
                        SDL_PrivateJoystickAxis(joystick, i, value);
                    }
                    break;
                }
            }
        } else if (QNX_DeviceType(event->device) == S3INPUT_DEVICE_TOUCH) {
            if (event->code == S3INPUT_ABS_MT_SLOT) {
                int slot = event->value;
                if (slot >= 0 && slot < QNX_TOUCH_SLOTS)
                    QNX_touch_slot = slot;
            } else if (event->code == S3INPUT_ABS_MT_TRACKING_ID) {
                int slot = QNX_touch_slot;
                if (event->value >= 0) {
                    QNX_touch_slots[slot].active = 1;
                    QNX_touch_slots[slot].pending |= QNX_TOUCH_PENDING_DOWN;
                } else if (QNX_touch_slots[slot].active) {
                    QNX_touch_slots[slot].active = 0;
                    QNX_touch_slots[slot].pending = QNX_TOUCH_PENDING_UP;
                }
            } else if (event->code == S3INPUT_ABS_MT_POSITION_X) {
                QNX_touch_slots[QNX_touch_slot].x = event->value;
                if (QNX_touch_slots[QNX_touch_slot].active &&
                    !(QNX_touch_slots[QNX_touch_slot].pending &
                      QNX_TOUCH_PENDING_DOWN))
                    QNX_touch_slots[QNX_touch_slot].pending |= QNX_TOUCH_PENDING_MOVE;
            } else if (event->code == S3INPUT_ABS_MT_POSITION_Y) {
                QNX_touch_slots[QNX_touch_slot].y = event->value;
                if (QNX_touch_slots[QNX_touch_slot].active &&
                    !(QNX_touch_slots[QNX_touch_slot].pending &
                      QNX_TOUCH_PENDING_DOWN))
                    QNX_touch_slots[QNX_touch_slot].pending |= QNX_TOUCH_PENDING_MOVE;
            }
        }
        SDL_UnlockJoysticks();
        break;
    }

    case S3INPUT_EV_KEY:
    {
        SDL_LockJoysticks();
        item = GetJoylistItemForInputDevice(event->device);
        if (item) {
            int button = QNX_SDLButtonForCode(event->code);
            joystick = GetOpenDevice(event->device);
            if (joystick && button >= 0 && button < joystick->nbuttons) {
                SDL_PrivateJoystickButton(joystick, (Uint8)button,
                                          event->value ? SDL_PRESSED
                                                       : SDL_RELEASED);
            }
        } else {
            int dtype = QNX_DeviceType(event->device);
            if (dtype == S3INPUT_DEVICE_KEYBOARD) {
                SDL_Scancode scancode = SDL_SCANCODE_UNKNOWN;
                if (event->code < SDL_arraysize(linux_scancode_table))
                    scancode = linux_scancode_table[event->code];
                if (scancode != SDL_SCANCODE_UNKNOWN) {
                    SDL_SendKeyboardKey(event->value ? SDL_PRESSED
                                                     : SDL_RELEASED,
                                        scancode);
                }
            } else if (dtype == S3INPUT_DEVICE_MOUSE) {
                int button = QNX_MouseButtonForCode(event->code);
                if (button) {
                    SDL_SendMouseButton(NULL, 1,
                                        event->value ? SDL_PRESSED
                                                     : SDL_RELEASED,
                                        button);
                }
            } else if (dtype == S3INPUT_DEVICE_TOUCH &&
                       event->code == S3INPUT_BTN_TOUCH) {
                QNX_touch_btn = event->value ? 1 : 0;
            }
        }
        SDL_UnlockJoysticks();
        break;
    }

    case S3INPUT_EV_REL:
        if (QNX_DeviceType(event->device) == S3INPUT_DEVICE_MOUSE) {
            if (event->code == S3INPUT_REL_X) {
                if (event->value)
                    SDL_SendMouseMotion(NULL, 1, 1, event->value, 0);
            } else if (event->code == S3INPUT_REL_Y) {
                if (event->value)
                    SDL_SendMouseMotion(NULL, 1, 1, 0, event->value);
            } else if (event->code == S3INPUT_REL_WHEEL) {
                if (event->value)
                    SDL_SendMouseWheel(NULL, 1, 0, event->value,
                                       SDL_MOUSEWHEEL_NORMAL);
            }
        }
        break;

    case S3INPUT_EV_SYN:
        if (event->code == S3INPUT_SYN_REPORT &&
            QNX_DeviceType(event->device) == S3INPUT_DEVICE_TOUCH) {
            QNX_TouchFlush();
        } else if (event->code == S3INPUT_SYN_DROPPED) {
            int i;
            for (i = 0; i < QNX_TOUCH_SLOTS; ++i) {
                QNX_touch_slots[i].pending = 0;
                QNX_touch_slots[i].active = 0;
            }
        }
        break;

    default:
        break;
    }
}

static void QNX_S3InputLog(void *userdata, s3input_log_level_t level,
                           const char *message)
{
    (void)userdata;
    switch (level) {
    case S3INPUT_LOG_ERROR:
        SDL_LogError(SDL_LOG_CATEGORY_INPUT, "S3INPUT: %s", message);
        break;
    case S3INPUT_LOG_WARN:
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "S3INPUT: %s", message);
        break;
    case S3INPUT_LOG_DEBUG:
        SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "S3INPUT: %s", message);
        break;
    case S3INPUT_LOG_INFO:
    default:
        SDL_LogInfo(SDL_LOG_CATEGORY_INPUT, "S3INPUT: %s", message);
        break;
    }
}

int QNX_InputInit(void)
{
    s3input_config_t config = S3INPUT_CONFIG_INIT;
    s3input_context_t *context = NULL;

    if (QNX_input_context)
        return 0;
    config.flags = S3INPUT_CONTEXT_ALL;
    config.log = QNX_S3InputLog;
    if (s3input_create_context(&context, &config) < 0)
        return SDL_SetError("Couldn't create s3input context");
    QNX_input_context = context;
    return 0;
}

void QNX_InputQuit(void)
{
    if (QNX_input_context) {
        s3input_destroy_context(QNX_input_context);
        QNX_input_context = NULL;
    }
}

void QNX_InputPump(void)
{
    s3input_event_t event;

    if (!QNX_input_context)
        return;
    while (s3input_get_event(QNX_input_context, &event, 0) == 1) {
        QNX_HandleS3InputEvent(&event);
    }
}

SDL_JoystickDriver SDL_QNX_JoystickDriver = {
    QNX_JoystickInit,
    QNX_JoystickGetCount,
    QNX_JoystickDetect,
    QNX_JoystickGetDeviceName,
    QNX_JoystickGetDevicePath,
    QNX_JoystickGetDeviceSteamVirtualGamepadSlot,
    QNX_JoystickGetDevicePlayerIndex,
    QNX_JoystickSetDevicePlayerIndex,
    QNX_JoystickGetDeviceGUID,
    QNX_JoystickGetDeviceInstanceID,
    QNX_JoystickOpen,
    QNX_JoystickRumble,
    QNX_JoystickRumbleTriggers,
    QNX_JoystickGetCapabilities,
    QNX_JoystickSetLED,
    QNX_JoystickSendEffect,
    QNX_JoystickSetSensorsEnabled,
    QNX_JoystickUpdate,
    QNX_JoystickClose,
    QNX_JoystickQuit,
    QNX_JoystickGetGamepadMapping
};

#endif // SDL_JOYSTICK_QNX
