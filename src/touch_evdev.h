/* touch_evdev.h - the DISC's cst816t touch panel read from evdev; the fake
 * CST9217 I2C reports served to touch_port_ft3168 are built from this. */
#ifndef PT_TOUCH_EVDEV_H
#define PT_TOUCH_EVDEV_H
#include <stdbool.h>

bool pt_touch_evdev_init(void);          /* find and open /dev/input/event* named cst816t */
void pt_touch_evdev_poll(void);          /* drain pending events; call once a frame */
bool pt_touch_evdev_state(int *x, int *y);  /* true while a finger is down; x,y in panel px 0..359 */
void pt_touch_evdev_close(void);
#endif
