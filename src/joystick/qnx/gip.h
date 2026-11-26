/*
 * Xbox One / Series X|S controller support for the QNX joystick backend.
 *
 * These pads are not HID devices over USB: they use Microsoft's GIP
 * (Gaming Input Protocol) on a vendor-specific interface (class 0xff,
 * subclass 0x47, protocol 0xd0).  gip.c is a small libusbdi class driver
 * that claims that interface and feeds the SDL joystick backend.
 */

#ifndef SDL_qnx_gip_h_
#define SDL_qnx_gip_h_

#include <stdint.h>

/*
 * SDL device numbers for GIP controllers are synthetic: the QNX HID server
 * uses its own small numbers, so tag ours with a private range.  The low
 * 16 bits carry the USB path and device number, which are unique per
 * attached device and allow several pads at once.
 */
#define QNX_GIP_DEVNO_BASE 0x47490000u /* "GI" */
#define QNX_GIP_DEVNO(path, devno) \
    (QNX_GIP_DEVNO_BASE | (((uint32_t)(path) & 0xffu) << 8) | ((uint32_t)(devno) & 0xffu))
#define QNX_GIP_IS_DEVNO(devno) \
    (((uint32_t)(devno) & 0xffff0000u) == QNX_GIP_DEVNO_BASE)

/* Starts/stops the GIP USB driver.  Safe to call repeatedly. */
int qnx_gip_init(void);
void qnx_gip_quit(void);

/*
 * Implemented by SDL_sysjoystick.c.  qnx_gip_init() runs from the video
 * driver, which is before SDL_JoystickInit(), so AddDevice() may be called
 * before the joystick subsystem exists; MaybeAddDevice() handles that and
 * QNX_JoystickInit() announces the device afterwards.
 */
void QNX_GIP_AddDevice(uint32_t devno, uint16_t vendor, uint16_t product);
void QNX_GIP_RemoveDevice(uint32_t devno);
void QNX_GIP_Update(uint32_t devno, uint16_t buttons,
                    uint16_t left_trigger, uint16_t right_trigger,
                    int16_t left_x, int16_t left_y,
                    int16_t right_x, int16_t right_y);
void QNX_GIP_Guide(uint32_t devno, int pressed);

#endif /* SDL_qnx_gip_h_ */
