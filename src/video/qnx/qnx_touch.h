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

#ifndef SDL_qnx_touch_h_
#define SDL_qnx_touch_h_

/*
 * Touch panel input for the SYNC3 QNX port.
 *
 * The HMI queue reader lives in libs3input and posts touch events.
 * This file only normalizes those panel coordinates and feeds them to
 * SDL on the main thread.
 */

/* Registers the SDL touch device.  panel_w and panel_h are the fallback panel
 * size, used until the window size is known.  Touch is optional, so failure is
 * logged and does not fail video init. */
extern void QNX_TouchInit(int panel_w, int panel_h);

/* Unregisters the SDL touch device. */
extern void QNX_TouchQuit(void);

/* Delivers one decoded touch event to SDL.  Must be called on the main thread.
 * action is 0 = press, 1 = move, 2 = release. */
extern void QNX_TouchHandleEvent(int finger, int x, int y, int action);

#endif /* SDL_qnx_touch_h_ */
