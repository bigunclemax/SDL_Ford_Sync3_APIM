#ifndef SDL_qnx_s3hid_h_
#define SDL_qnx_s3hid_h_

/*
 * Client side of the QNX HID server interface used by the QNX video driver.
 *
 * Only the pieces the SDL port uses are kept here: the client API and the
 * input payloads.  Device control (devctl), touchscreens and consumer-control
 * collections are not used and are not declared.
 *
 * The payload structures and the input-module contract live in s3hid_input.h
 * so that the SDL joystick driver can include them without pulling in the
 * HID server headers.
 */

#include <sys/hidut.h>
#include <sys/hiddi.h>
#include <sys/dispatch.h>

#include "s3hid_input.h"

/*******************************************************************************
*
* Client API
*
*******************************************************************************/

/* Initializes the client. Must be called before the other functions. */
void devi_hid_init(void);

/* Connects to the USB HID server and starts receiving events. */
int devi_hid_server_connect(const char *serv_path_name);

/* Disconnects the client from the USB HID server. */
void devi_hid_server_disconnect(void);

/* Registers an input module. nDev is HIDD_CONNECT_WILDCARD or a device
 * number. Returns a handle for devi_unregister_hid_client(), or NULL. */
void *devi_hid_register_client(input_module_t *module, int nDev);

/* Detaches an input module. Reports stay attached until the device goes
 * away. */
void devi_unregister_hid_client(void *h);

#endif /* SDL_qnx_s3hid_h_ */
