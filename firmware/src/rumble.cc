#include <set>

#include "platform.h"
#include "remapper.h"
#include "rumble.h"

#define VENDOR_ID_VALVE 0x28de
#define PRODUCT_ID_VALVE_STEAM_CONTROLLER 0x1302
#define PRODUCT_ID_VALVE_STEAM_CONTROLLER_BLUETOOTH 0x1303
#define PRODUCT_ID_VALVE_STEAM_CONTROLLER_PUCK 0x1304

// Steam Controller 2 haptic rumble output report (same as SDL's
// ID_OUT_REPORT_HAPTIC_RUMBLE / MsgHapticRumble). Payload after the report ID:
//   u8 type, u16 intensity, u16 left.speed, s8 left.gain, u16 right.speed, s8 right.gain
#define SC2_RUMBLE_REPORT_ID 0x80
#define SC2_RUMBLE_PAYLOAD_LEN 9

// The controller stops rumbling on its own about 50 ms after the last report,
// so while rumbling we keep resending.
#define RESEND_INTERVAL_US 40000
// Don't send changes more often than this, so we don't flood the out report queue.
#define MIN_INTERVAL_US 10000

static std::set<uint16_t> steam_controller_interfaces;
static std::set<uint16_t> active_interfaces;

static uint16_t requested_low = 0;
static uint16_t requested_high = 0;
static uint16_t sent_low = 0;
static uint16_t sent_high = 0;
static uint64_t last_sent = 0;
static bool force_send = false;

void rumble_device_connected(uint16_t interface, uint16_t vid, uint16_t pid) {
    if ((vid == VENDOR_ID_VALVE) &&
        ((pid == PRODUCT_ID_VALVE_STEAM_CONTROLLER) ||
            (pid == PRODUCT_ID_VALVE_STEAM_CONTROLLER_BLUETOOTH) ||
            (pid == PRODUCT_ID_VALVE_STEAM_CONTROLLER_PUCK))) {
        steam_controller_interfaces.insert(interface);
    }
}

static void erase_dev_addr(std::set<uint16_t>& interfaces, uint8_t dev_addr) {
    for (auto it = interfaces.begin(); it != interfaces.end();) {
        if ((*it >> 8) == dev_addr) {
            it = interfaces.erase(it);
        } else {
            ++it;
        }
    }
}

void rumble_device_disconnected(uint8_t dev_addr) {
    erase_dev_addr(steam_controller_interfaces, dev_addr);
    erase_dev_addr(active_interfaces, dev_addr);
}

bool rumble_is_steam_controller(uint16_t interface) {
    return steam_controller_interfaces.count(interface) > 0;
}

void rumble_saw_state_report(uint16_t interface) {
    if (rumble_is_steam_controller(interface) && active_interfaces.insert(interface).second) {
        // newly seen controller, bring it up to date
        force_send = true;
    }
}

void rumble_set(uint16_t low, uint16_t high) {
    requested_low = low;
    requested_high = high;
}

static void send_rumble(uint16_t low, uint16_t high) {
    uint8_t payload[SC2_RUMBLE_PAYLOAD_LEN] = {
        0,                                     // type
        0, 0,                                  // intensity
        (uint8_t) (low & 0xFF), (uint8_t) (low >> 8),    // left.speed
        0,                                     // left.gain
        (uint8_t) (high & 0xFF), (uint8_t) (high >> 8),  // right.speed
        0,                                     // right.gain
    };
    for (uint16_t interface : active_interfaces) {
        queue_out_report(interface, SC2_RUMBLE_REPORT_ID, payload, sizeof(payload));
    }
}

void rumble_task() {
    if (active_interfaces.empty()) {
        return;
    }

    uint64_t now = get_time();
    bool changed = (requested_low != sent_low) || (requested_high != sent_high);
    bool rumbling = (requested_low != 0) || (requested_high != 0);

    if (((changed || force_send) && (now - last_sent >= MIN_INTERVAL_US)) ||
        (rumbling && (now - last_sent >= RESEND_INTERVAL_US))) {
        send_rumble(requested_low, requested_high);
        sent_low = requested_low;
        sent_high = requested_high;
        last_sent = now;
        force_send = false;
    }
}

