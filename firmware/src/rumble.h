#ifndef _RUMBLE_H_
#define _RUMBLE_H_

#include <stdint.h>

// Forwards rumble requested by the host to connected devices that we know how
// to make rumble (currently the Steam Controller 2).

void rumble_device_connected(uint16_t interface, uint16_t vid, uint16_t pid);
void rumble_device_disconnected(uint8_t dev_addr);

// True if this interface belongs to a Steam Controller 2 (wired, wireless
// dongle or Bluetooth).
bool rumble_is_steam_controller(uint16_t interface);

// Call when an interface delivers a controller state report. Rumble goes to
// the interfaces that do, which on the dongle are the ones with a controller
// actually connected.
void rumble_saw_state_report(uint16_t interface);

// Motor strengths, 0-65535. low = left/strong motor, high = right/weak motor.
void rumble_set(uint16_t low, uint16_t high);

void rumble_task();

#endif
