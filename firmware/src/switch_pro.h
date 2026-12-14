#ifndef _SWITCH_PRO_H_
#define _SWITCH_PRO_H_

#include <stdint.h>

// Emulation of a wired Nintendo Switch Pro Controller. Mappings are built
// against the same simple gamepad descriptor as the Horipad mode and the
// resulting reports get translated into the Pro Controller protocol here.

void switch_pro_main_loop_task();
void switch_pro_handle_received_report(const uint8_t* report, int len, uint16_t interface, uint8_t external_report_id);
void switch_pro_handle_set_report(uint8_t report_id, const uint8_t* buffer, uint16_t reqlen);
bool switch_pro_send_report(uint8_t report_id, const uint8_t* buffer, uint16_t len);

#endif
