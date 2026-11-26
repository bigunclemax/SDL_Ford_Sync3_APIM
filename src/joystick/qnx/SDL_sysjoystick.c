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

#include "../../video/qnx/s3hid_input.h"

#include "gip.h"

/*
 * Joysticks opened by the application, newest first.  Routed by the HID
 * device number attached to every input event, so several gamepads can be
 * used at once.  Guarded by SDL_joystick_lock.
 */
typedef struct QNX_JoystickDevice
{
	SDL_Joystick *joystick;
	Uint32 devno;
	struct QNX_JoystickDevice *next;
} QNX_JoystickDevice;

static QNX_JoystickDevice *QNX_open_devices SDL_GUARDED_BY(SDL_joystick_lock) = NULL;

static int RegisterOpenDevice(SDL_Joystick *joystick, Uint32 devno)
{
	QNX_JoystickDevice *dev = (QNX_JoystickDevice *)SDL_malloc(sizeof(*dev));

	if (!dev) {
		return SDL_OutOfMemory();
	}

	dev->joystick = joystick;
	dev->devno = devno;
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

static void ForgetOpenDevice(Uint32 devno)
{
	QNX_JoystickDevice **link = &QNX_open_devices;

	while (*link) {
		if ((*link)->devno == devno) {
			QNX_JoystickDevice *dev = *link;

			*link = dev->next;
			SDL_free(dev);
			continue;
		}
		link = &(*link)->next;
	}
}

/*
 * Find the joystick an input event belongs to.  The HID backend puts the
 * device number into every joystick event, so routing is exact; device 0 is
 * a valid HID device number and must not be treated as "any".
 */
static SDL_Joystick *GetOpenDevice(Uint32 devno)
{
	QNX_JoystickDevice *dev;

	for (dev = QNX_open_devices; dev; dev = dev->next) {
		if (dev->devno == devno) {
			return dev->joystick;
		}
	}

	return NULL;
}

/* A linked list of available joysticks */
typedef struct SDL_joylist_item
{
	SDL_JoystickID device_instance;
	SDL_bool announced;
#if 0
	char *path; /* "/dev/input/event2" or whatever */
	char *name; /* "SideWinder 3D Pro" or whatever */
#endif
	SDL_JoystickGUID guid;
	Uint32 devnum;
#if 0
	int steam_virtual_gamepad_slot;
	struct joystick_hwdata *hwdata;
#endif
	struct SDL_joylist_item *next;
#if 0
	/* Steam Controller support */
	SDL_bool m_bSteamController;

	SDL_bool checked_mapping;
	SDL_GamepadMapping *mapping;
#endif
	joystick_attrib_t jattr;
} SDL_joylist_item;

static SDL_joylist_item *SDL_joylist SDL_GUARDED_BY(SDL_joystick_lock) = NULL;
static SDL_joylist_item *SDL_joylist_tail SDL_GUARDED_BY(SDL_joystick_lock) = NULL;
static int numjoysticks SDL_GUARDED_BY(SDL_joystick_lock) = 0;

static void MaybeAddDevice(const joystick_attrib_t *jattr)
{
	SDL_JoystickGUID guid;
	SDL_joylist_item *item;

	if (!jattr) {
		return;
	}

	SDL_LockJoysticks();

	/* Check to make sure it's not already in list. */
	for (item = SDL_joylist; item; item = item->next) {
		if (jattr->devno == item->devnum) {
			goto done; /* already have this one */
		}
	}

	SDL_LogDebug(SDL_LOG_CATEGORY_INPUT,
	    "S3_JOY: Joystick: %d, bustype = %d, vendor = 0x%.4x, product = 0x%.4x, version = %d",
	    jattr->devno, SDL_HARDWARE_BUS_USB, jattr->vendor_id,
	    jattr->product_id, jattr->version);

	guid = SDL_CreateJoystickGUID(SDL_HARDWARE_BUS_USB,
				      jattr->vendor_id, jattr->product_id,
				      jattr->version, NULL,
				      "", //FIXME: jattr->product_string,
				      0, 0);

	item = (SDL_joylist_item *)SDL_calloc(1, sizeof(SDL_joylist_item));
	if (!item) {
		goto done;
	}

	item->devnum = jattr->devno;
	item->guid = guid;

	item->device_instance = SDL_GetNextJoystickInstanceID();
	if (!SDL_joylist_tail) {
		SDL_joylist = SDL_joylist_tail = item;
	} else {
		SDL_joylist_tail->next = item;
		SDL_joylist_tail = item;
	}

	{
		item->jattr = *jattr;
	}

	/* Need to increment the joystick count before we post the event */
	++numjoysticks;

	/* Before the joystick subsystem is initialized there is nobody to
	 * send the event to; QNX_JoystickInit() announces the devices that
	 * were inserted before that point. */
	if (SDL_JoysticksInitialized()) {
		item->announced = SDL_TRUE;
		SDL_PrivateJoystickAdded(item->device_instance);
	}

done:
	SDL_UnlockJoysticks();
}

static void RemoveJoylistItem(SDL_joylist_item *item, SDL_joylist_item *prev)
{
	SDL_AssertJoysticksLocked();
#if 0
	if (item->hwdata) {
		item->hwdata->item = NULL;
	}
#endif
	if (prev) {
		prev->next = item->next;
	} else {
		SDL_assert(SDL_joylist == item);
		SDL_joylist = item->next;
	}

	if (item == SDL_joylist_tail) {
		SDL_joylist_tail = prev;
	}

	/* Need to decrement the joystick count before we post the event */
	--numjoysticks;

	/* A device that was never announced has no event to retract. */
	if (item->announced) {
		SDL_PrivateJoystickRemoved(item->device_instance);
	}
	SDL_free(item);
}

static void MaybeRemoveDevice(const joystick_attrib_t *jattr)
{
	SDL_joylist_item *item;
	SDL_joylist_item *prev = NULL;

	if (!jattr) {
		return;
	}

	SDL_LockJoysticks();

	for (item = SDL_joylist; item; item = item->next) {
		/* found it, remove it. */
		if (jattr->devno == item->devnum) {
			RemoveJoylistItem(item, prev);
			ForgetOpenDevice(jattr->devno);
			break;
		}
		prev = item;
	}

	SDL_UnlockJoysticks();
}

static int QNX_JoystickInit(void)
{
	SDL_joylist_item *item;

	SDL_AssertJoysticksLocked();

	/*
	 * The HID backend is started by videoInit(), which runs before the
	 * joystick subsystem, so devices plugged in at boot are already in
	 * the list.  Announce them now; devices inserted later are announced
	 * by MaybeAddDevice().
	 */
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

	if ((device_index < 0) || (device_index >= numjoysticks)) {
		return NULL;
	}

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

	/* Returning NULL here makes SDL_JoystickName() return NULL, and the
	 * QNX libc crashes on SDL_Log("%s", NULL) in testjoystick.c.  Build a
	 * generic name from the HID VID/PID instead. */
	if (!item) {
		return "QNX HID joystick";
	}
	if (QNX_GIP_IS_DEVNO(item->jattr.devno)) {
		return "Xbox GIP Controller";
	}
	SDL_snprintf(name, sizeof(name), "QNX HID %04x:%04x",
	             (unsigned)item->jattr.vendor_id,
	             (unsigned)item->jattr.product_id);
	return name;
}

static const char *QNX_JoystickGetDevicePath(int device_index)
{
	// return GetJoystickByDevIndex(device_index)->path;
	return NULL;
}

static int QNX_JoystickGetDeviceSteamVirtualGamepadSlot(int device_index)
{
	return -1;
}

static int QNX_JoystickGetDevicePlayerIndex(int device_index)
{
	return -1;
}

static void QNX_JoystickSetDevicePlayerIndex(int device_index, int player_index)
{
}

static SDL_JoystickGUID QNX_JoystickGetDeviceGUID(int device_index)
{
	return GetJoystickByDevIndex(device_index)->guid;
}

/* Function to perform the mapping from device index to the instance id for this index */
static SDL_JoystickID QNX_JoystickGetDeviceInstanceID(int device_index)
{
	return GetJoystickByDevIndex(device_index)->device_instance;
}

static void ConfigJoystick(SDL_Joystick *joystick,
			   const joystick_attrib_t *jattr)
{
	joystick->naxes = jattr->naxis;
	joystick->nbuttons = jattr->nButtons;

	if (jattr->has_hat)
		joystick->nhats = 1;
}

static int QNX_JoystickOpen(SDL_Joystick *joystick, int device_index)
{
	SDL_joylist_item *item;

	SDL_AssertJoysticksLocked();

	item = GetJoystickByDevIndex(device_index);
	if (!item)
		return SDL_SetError("No such device");

	joystick->instance_id = item->device_instance;

	/* Get the number of buttons and axes on the joystick */
	ConfigJoystick(joystick, &item->jattr);

	if (RegisterOpenDevice(joystick, item->devnum) < 0) {
		return -1;
	}

	return 0;
}

static int QNX_JoystickRumble(SDL_Joystick *joystick, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble)
{
	return SDL_Unsupported();
}

static int QNX_JoystickRumbleTriggers(SDL_Joystick *joystick, Uint16 left_rumble, Uint16 right_rumble)
{
	return SDL_Unsupported();
}

static Uint32 QNX_JoystickGetCapabilities(SDL_Joystick *joystick)
{
    return 0;
}

static int QNX_JoystickSetLED(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue)
{
	return SDL_Unsupported();
}

static int QNX_JoystickSendEffect(SDL_Joystick *joystick, const void *data, int size)
{
	return SDL_Unsupported();
}

static int QNX_JoystickSetSensorsEnabled(SDL_Joystick *joystick, SDL_bool enabled)
{
	return SDL_Unsupported();
}

static void QNX_JoystickUpdate(SDL_Joystick *joystick)
{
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

static SDL_bool QNX_JoystickGetGamepadMapping(int device_index, SDL_GamepadMapping *out)
{
	return SDL_FALSE;
}

int s3hid_handleJoystickInsert(input_module_t *module, int data_size, void *data)
{
	const joystick_attrib_t *jattr = (const joystick_attrib_t *)data;

	if (data_size != sizeof(*jattr)) {
		return -1;
	}

	MaybeAddDevice(jattr);

	return 0;
}

int s3hid_handleJoystickRemove(input_module_t *module, int data_size, void * data)
{
	const joystick_attrib_t *jattr = (const joystick_attrib_t *)data;

	if (data_size != sizeof(*jattr)) {
		return -1;
	}

	MaybeRemoveDevice(jattr);

	return 0;
}

static void updateAxis(SDL_Joystick *joystick, int axis, int value)
{
	/* The backend scaled the value to the SDL range already, using the
	 * logical range from the report descriptor.  Do not rescale it here.
	 *
	 * Do not touch joystick->axes[axis].value either:
	 * SDL_PrivateJoystickAxis() compares the new value against it
	 * (duplicate event check) and uses it as the reference for the
	 * initial value jitter check.  Pre-storing the new value made both
	 * checks see value == info->value and drop every motion event, so
	 * only the buttons worked. */
	SDL_PrivateJoystickAxis(joystick, axis, (Sint16)value);
}

/*
 * Xbox GIP support.  gip.c is a libusbdi class driver; these functions map
 * its reports onto the same SDL events the HID backend uses.  The guide
 * button is updated separately because the controller reports it in its
 * own 0x07 packet, which does not carry the other buttons.
 */
void QNX_GIP_AddDevice(uint32_t devno, uint16_t vendor, uint16_t product)
{
	joystick_attrib_t attr;

	SDL_zero(attr);
	attr.devno = devno;
	attr.vendor_id = vendor;
	attr.product_id = product;
	attr.version = 0;	/* match the gamecontrollerdb GUIDs */
	attr.naxis = 6;
	attr.nButtons = 15;

	MaybeAddDevice(&attr);
}

void QNX_GIP_RemoveDevice(uint32_t devno)
{
	joystick_attrib_t attr;

	SDL_zero(attr);
	attr.devno = devno;

	MaybeRemoveDevice(&attr);
}

static int gip_trigger_value(int value)
{
	if (value < 0) {
		value = 0;
	} else if (value > 1023) {
		value = 1023;
	}
	return (int)(((Uint32)value * 65535u) / 1023u) - 32768;
}

void QNX_GIP_Update(uint32_t devno, uint16_t buttons, uint16_t left_trigger,
		    uint16_t right_trigger, int16_t left_x, int16_t left_y,
		    int16_t right_x, int16_t right_y)
{
	SDL_Joystick *joystick;
	int i;

	SDL_LockJoysticks();

	joystick = GetOpenDevice(devno);
	if (joystick) {
		for (i = 0; i < 15; ++i) {
			if (i == 10) {
				continue;	/* guide, see QNX_GIP_Guide() */
			}
			SDL_PrivateJoystickButton(joystick, (Uint8)i,
				(buttons & (1u << i)) ? SDL_PRESSED
						      : SDL_RELEASED);
		}

		updateAxis(joystick, 0, left_x);
		updateAxis(joystick, 1, left_y);
		updateAxis(joystick, 2, gip_trigger_value(left_trigger));
		updateAxis(joystick, 3, right_x);
		updateAxis(joystick, 4, right_y);
		updateAxis(joystick, 5, gip_trigger_value(right_trigger));
	}

	SDL_UnlockJoysticks();
}

void QNX_GIP_Guide(uint32_t devno, int pressed)
{
	SDL_Joystick *joystick;

	SDL_LockJoysticks();

	joystick = GetOpenDevice(devno);
	if (joystick) {
		SDL_PrivateJoystickButton(joystick, 10,
			pressed ? SDL_PRESSED : SDL_RELEASED);
	}

	SDL_UnlockJoysticks();
}

static int updateHat(SDL_Joystick *joystick, int hat, uint32_t value)
{
	const Uint8 position_map[9] = {
		SDL_HAT_UP, SDL_HAT_RIGHTUP, SDL_HAT_RIGHT,
		SDL_HAT_RIGHTDOWN, SDL_HAT_DOWN, SDL_HAT_LEFTDOWN,
		SDL_HAT_LEFT, SDL_HAT_LEFTUP, SDL_HAT_CENTERED };

	/* 8 is centered; some pads use 0xF for the null state. */
	if (value > 8)
		value = 8;

	value = position_map[value];
#if 0
	/* Make sure we're not getting garbage or duplicate events */
	if (hat >= joystick->nhats) {
		return 0;
	}

	if (value == joystick->hats[hat]) {
		return 0;
	}

	/* Update internal joystick state */
	joystick->hats[hat] = value;
#endif
	SDL_PrivateJoystickHat(joystick, hat, value);

	return 1;
}

int s3hid_handleJoystickEvent(input_module_t *module, int data_size, void *data)
{
	pJoystick_raw_data_t j_data = (pJoystick_raw_data_t)data;
	SDL_Joystick *joystick;
	uint64_t buttons;
	int i;

	if (data_size != sizeof(*j_data))
		return -1;

	SDL_LockJoysticks();

	joystick = GetOpenDevice(j_data->devno);
	if (joystick == NULL) {
		SDL_UnlockJoysticks();
		return -1;
	}

	buttons = j_data->button_state;

	/*
	 * The event carries the full button state, and
	 * SDL_PrivateJoystickButton() filters duplicates itself, so no
	 * per-device shadow state is needed.
	 */
	for (i = 0; i < joystick->nbuttons && i < JOYSTICK_BUTTON_MAX; ++i) {
		SDL_PrivateJoystickButton(joystick, (Uint8)i,
					  ((buttons >> i) & 1) ? SDL_PRESSED
							       : SDL_RELEASED);
	}

	/* Update axis data */
	updateAxis(joystick, 0, j_data->x);
	updateAxis(joystick, 1, j_data->y);
	updateAxis(joystick, 2, j_data->z);
	updateAxis(joystick, 3, j_data->Rx);
	updateAxis(joystick, 4, j_data->Ry);
	updateAxis(joystick, 5, j_data->Rz);

	/* Hat */
	updateHat(joystick, 0, j_data->hat_switch);

	SDL_UnlockJoysticks();

	return 0;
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
