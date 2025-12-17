#ifndef SDL_qnx_s3hid_input_h_
#define SDL_qnx_s3hid_input_h_

/*
 * Input payloads and the input-module contract shared by the QNX HID backend
 * (src/video/qnx/s3hid_*.c) and the SDL input handlers that consume them
 * (src/joystick/qnx/SDL_sysjoystick.c and src/video/qnx/s3hid_devi.c).
 *
 * This header deliberately pulls in nothing from the HID server client API,
 * so the joystick driver does not have to include <sys/hiddi.h>.
 */

#include <sys/types.h>

/* Limits shared by the HID backend and the SDL input handlers. */
#define JOYSTICK_BUTTON_MAX 64
#define JOYSTICK_AXIS_MAX   6
#define MOUSE_BUTTON_MAX    16

/*******************************************************************************
*
* Mouse Data Structures
*
*******************************************************************************/

typedef struct _mouse_raw_data {
	_uint16 btnStates;              /* one bit per button, bit 0 = left    */
	_int16 x;                       /* relative x movement                 */
	_int16 y;                       /* relative y movement                 */
	_int16 z;                       /* wheel movement                      */
} mouse_raw_data_t, *pMouse_raw_data_t;

/*******************************************************************************
*
* Joystick Data Structures
*
*******************************************************************************/

/* Device description, passed once when the joystick is announced. */
typedef struct _joystick_attrib {
	_uint16 nButtons;
	_uint16 naxis;
	_uint8  has_hat;

	_Uint32t devno;
	_Uint32t vendor_id;
	_Uint32t product_id;
	_Uint32t version;
} joystick_attrib_t, *pJoystick_attrib_t;

/* Full device state, sent on every input report.  Axes are already scaled
 * to the signed 16-bit range SDL uses, and are packed in SDL axis order. */
typedef struct _joystick_data {
	_uint64 button_state;
	_int16 x;
	_int16 y;
	_int16 z;
	_uint32 hat_switch;
	_int16 Rx;
	_int16 Ry;
	_int16 Rz;
	_Uint32t devno;
} joystick_raw_data_t, *pJoystick_raw_data_t;

/*******************************************************************************
*
* Input Modules
*
*******************************************************************************/

typedef struct _input_module input_module_t;

struct _input_module {
	/*
	 * Exactly one DEVI_CLASS_* value: the input() callback receives one
	 * payload type per module, so a module cannot serve several classes.
	 */
	int type;

#define DEVI_CLASS_MASK					0x000000ff
#define DEVI_CLASS_NONE					0x00000001
#define DEVI_CLASS_KBD					0x00000002
#define DEVI_CLASS_REL					0x00000004
#define DEVI_CLASS_ABS					0x00000008
#define DEVI_CLASS_JOYSTICK				0x00000010
#define DEVI_CLASS_GAMEPAD				0x00000020
#define DEVI_CLASS_CONTROL				0x00000040

	/* data is mouse_raw_data_t, joystick_raw_data_t or a keyboard buffer */
	int (*input)(input_module_t *, int, void *);
	/* data is joystick_attrib_t for both insertion and removal */
	int (*insertion)(input_module_t *, int, void *);
	int (*removal)(input_module_t *, int, void *);
};

#endif /* SDL_qnx_s3hid_input_h_ */
