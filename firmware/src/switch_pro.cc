#include <cstdio>
#include <cstring>

#include <tusb.h>

#include "globals.h"
#include "platform.h"
#include "remapper.h"
#include "rumble.h"
#include "switch_pro.h"

// Protocol reference: https://github.com/dekuNukem/Nintendo_Switch_Reverse_Engineering

#define REPORT_LEN 63  // not counting the report ID

// --- Tunables ---

// How far from center (2048) a fully deflected stick goes. Matches the
// calibration data we report below.
#define STICK_RANGE 0x600

// Steam Controller 2 IMU: gyro is +-2000 dps and accelerometer +-2 g over the
// int16 range. With the calibration data we report below, the Switch reads
// gyro as 936/13371 dps per unit and accelerometer as 1/4096 g per unit.
#define GYRO_SCALE_NUM 8719  // (2000/32768) / (936/13371) = 0.8719
#define GYRO_SCALE_DEN 10000
#define ACCEL_SCALE_DIV 4  // (2/32768) / (1/4096)

// If the Steam Controller stops sending motion data, fall back to "at rest".
#define IMU_STALE_US 100000

// --- State ---

static bool streaming = false;
static bool imu_enabled = false;
static uint8_t timer = 0;

// Latest mapped state in the Horipad-style layout:
// 14 buttons, 2 padding bits, 4-bit hat + 4 padding bits, LX, LY, RX, RY, 1 unused byte.
static uint8_t gamepad_state[8] = { 0x00, 0x00, 0x0F, 0x80, 0x80, 0x80, 0x80, 0x00 };

// Latest IMU sample, already in Switch axes and units: accel X/Y/Z, gyro X/Y/Z.
static int16_t imu_state[6];
static uint64_t imu_updated_at = 0;


#define REPLY_QUEUE_SIZE 8
static uint8_t reply_queue[REPLY_QUEUE_SIZE][1 + REPORT_LEN];
static uint8_t rq_head = 0;
static uint8_t rq_items = 0;

static uint8_t mac[6];
static bool mac_initialized = false;

// --- Helpers ---

static void init_mac() {
    if (mac_initialized) {
        return;
    }
    uint64_t id = get_unique_id();
    mac[0] = 0x7C;  // locally administered would be nicer, but the console doesn't care
    mac[1] = 0xBB;
    mac[2] = 0x8A;
    mac[3] = (id >> 16) & 0xFF;
    mac[4] = (id >> 8) & 0xFF;
    mac[5] = id & 0xFF;
    mac_initialized = true;
}

static uint8_t* reply_slot() {
    if (rq_items == REPLY_QUEUE_SIZE) {
        printf("switch_pro reply overflow\n");
        return nullptr;
    }
    uint8_t* slot = reply_queue[(rq_head + rq_items) % REPLY_QUEUE_SIZE];
    memset(slot, 0, 1 + REPORT_LEN);
    rq_items++;
    return slot;
}

static uint16_t stick_value(uint8_t v, bool invert) {
    int32_t d = (int32_t) v - 0x80;
    if (invert) {
        d = -d;
    }
    int32_t out = 0x800 + d * STICK_RANGE / 127;
    if (out < 0) {
        out = 0;
    }
    if (out > 0xFFF) {
        out = 0xFFF;
    }
    return out;
}

static void pack_stick(uint8_t* dst, uint16_t x, uint16_t y) {
    dst[0] = x & 0xFF;
    dst[1] = ((x >> 8) & 0x0F) | ((y & 0x0F) << 4);
    dst[2] = (y >> 4) & 0xFF;
}

// Fills the first 12 bytes shared by 0x30 and 0x21 reports.
static void fill_input_state(uint8_t* r) {
    const uint8_t b0 = gamepad_state[0];
    const uint8_t b1 = gamepad_state[1];
    const uint8_t hat = gamepad_state[2] & 0x0F;

    r[0] = timer++;
    r[1] = 0x91;  // battery full + charging, Pro Controller, USB powered

    // right: Y X B A SR SL R ZR
    uint8_t right = 0;
    if (b0 & 0x01) right |= 0x01;  // Y
    if (b0 & 0x08) right |= 0x02;  // X
    if (b0 & 0x02) right |= 0x04;  // B
    if (b0 & 0x04) right |= 0x08;  // A
    if (b0 & 0x20) right |= 0x40;  // R
    if (b0 & 0x80) right |= 0x80;  // ZR

    // shared: Minus Plus RStick LStick Home Capture
    uint8_t shared = 0;
    if (b1 & 0x01) shared |= 0x01;  // Minus
    if (b1 & 0x02) shared |= 0x02;  // Plus
    if (b1 & 0x08) shared |= 0x04;  // RS
    if (b1 & 0x04) shared |= 0x08;  // LS
    if (b1 & 0x10) shared |= 0x10;  // Home
    if (b1 & 0x20) shared |= 0x20;  // Capture

    // left: Down Up Right Left SR SL L ZL
    uint8_t left = 0;
    if (hat == 3 || hat == 4 || hat == 5) left |= 0x01;  // Down
    if (hat == 7 || hat == 0 || hat == 1) left |= 0x02;  // Up
    if (hat == 1 || hat == 2 || hat == 3) left |= 0x04;  // Right
    if (hat == 5 || hat == 6 || hat == 7) left |= 0x08;  // Left
    if (b0 & 0x10) left |= 0x40;                           // L
    if (b0 & 0x40) left |= 0x80;                           // ZL

    r[2] = right;
    r[3] = shared;
    r[4] = left;

    // HID Y goes down, Switch Y goes up.
    pack_stick(r + 5, stick_value(gamepad_state[3], false), stick_value(gamepad_state[4], true));
    pack_stick(r + 8, stick_value(gamepad_state[5], false), stick_value(gamepad_state[6], true));

    r[11] = 0x00;  // vibrator input report
}

static void fill_imu(uint8_t* r) {
    int16_t values[6] = { 0, 0, 4096, 0, 0, 0 };  // at rest: 1 g on Z
    if ((imu_updated_at != 0) && (get_time() - imu_updated_at < IMU_STALE_US)) {
        memcpy(values, imu_state, sizeof(values));
    }
    // A real controller sends three samples 5 ms apart, we repeat the latest one.
    for (int sample = 0; sample < 3; sample++) {
        for (int i = 0; i < 6; i++) {
            r[sample * 12 + i * 2] = values[i] & 0xFF;
            r[sample * 12 + i * 2 + 1] = (values[i] >> 8) & 0xFF;
        }
    }
}

static void send_full_report(const uint8_t* report_with_id) {
    tud_hid_n_report(0, report_with_id[0], report_with_id + 1, REPORT_LEN);
}

// --- Rumble ---

// HD rumble amplitude code (0-100) -> motor strength (0-65535). Inverse of the
// usual Joy-Con amplitude encoding.
static const uint16_t amplitude_table[101] = {
    0, 482, 964, 1446, 1928, 2409, 2891, 3373, 3855, 4337,
    4819, 5301, 5782, 6264, 6746, 7228, 7710, 8051, 8408, 8780,
    9169, 9575, 9999, 10441, 10904, 11386, 11890, 12417, 12967, 13541,
    14140, 14766, 15066, 15395, 15733, 16077, 16429, 16789, 17156, 17532,
    17916, 18308, 18709, 19119, 19538, 19965, 20403, 20849, 21306, 21772,
    22249, 22736, 23234, 23743, 24263, 24794, 25337, 25892, 26459, 27038,
    27630, 28235, 28854, 29485, 30131, 30791, 31465, 32154, 32858, 33578,
    34313, 35064, 35832, 36617, 37418, 38238, 39075, 39931, 40805, 41699,
    42612, 43545, 44498, 45473, 46468, 47486, 48526, 49588, 50674, 51784,
    52918, 54076, 55261, 56471, 57707, 58971, 60262, 61582, 62930, 64308,
    65535,
};

static uint16_t amplitude(int code) {
    if (code <= 0) {
        return 0;
    }
    if (code > 100) {
        code = 100;
    }
    return amplitude_table[code];
}

// One motor's 4 bytes: a high frequency band and a low frequency band, each
// with its own amplitude. We only have one motor per side, so take the
// stronger of the two.
static uint16_t decode_motor(const uint8_t* b) {
    int hf_code = (b[1] & 0xFE) >> 1;
    int lf_code = 0;
    if (b[3] >= 0x40) {
        lf_code = (b[3] - 0x40) * 2 + ((b[2] & 0x80) ? 1 : 0);
    }
    uint16_t hf = amplitude(hf_code);
    uint16_t lf = amplitude(lf_code);
    return (hf > lf) ? hf : lf;
}

static void handle_rumble(const uint8_t* data) {
    // data[0..3]: left motor, data[4..7]: right motor
    rumble_set(decode_motor(data), decode_motor(data + 4));
}

// --- SPI flash emulation ---

static const uint8_t spi_imu_factory_calibration[] = {
    // 0x6020: accel origin X/Y/Z, accel sensitivity X/Y/Z, gyro origin X/Y/Z, gyro sensitivity X/Y/Z
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x40, 0x00, 0x40, 0x00, 0x40,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x3B, 0x34, 0x3B, 0x34, 0x3B, 0x34,
};

static const uint8_t spi_stick_factory_calibration[] = {
    // 0x603D: left stick: max above center, center, min below center
    0x00, 0x06, 0x60, 0x00, 0x08, 0x80, 0x00, 0x06, 0x60,
    // 0x6046: right stick: center, min below center, max above center
    0x00, 0x08, 0x80, 0x00, 0x06, 0x60, 0x00, 0x06, 0x60,
};

static const uint8_t spi_colors[] = {
    // 0x6050: body, buttons, left grip, right grip
    0x32, 0x32, 0x32,
    0xFF, 0xFF, 0xFF,
    0x32, 0x32, 0x32,
    0x32, 0x32, 0x32,
};

static const uint8_t spi_sensor_and_stick_params[] = {
    // 0x6080: six-axis horizontal offsets
    0x50, 0xFD, 0x00, 0x00, 0xC6, 0x0F,
    // 0x6086: left stick parameters
    0x0F, 0x30, 0x61, 0x96, 0x30, 0xF3, 0xD4, 0x14, 0x54, 0x41, 0x15, 0x54, 0xC7, 0x79, 0x9C, 0x33, 0x36, 0x63,
    // 0x6098: right stick parameters
    0x0F, 0x30, 0x61, 0x96, 0x30, 0xF3, 0xD4, 0x14, 0x54, 0x41, 0x15, 0x54, 0xC7, 0x79, 0x9C, 0x33, 0x36, 0x63,
};

struct spi_region_t {
    uint32_t address;
    const uint8_t* data;
    uint32_t len;
};

static const spi_region_t spi_regions[] = {
    { 0x6020, spi_imu_factory_calibration, sizeof(spi_imu_factory_calibration) },
    { 0x603D, spi_stick_factory_calibration, sizeof(spi_stick_factory_calibration) },
    { 0x6050, spi_colors, sizeof(spi_colors) },
    { 0x6080, spi_sensor_and_stick_params, sizeof(spi_sensor_and_stick_params) },
};

// Everything else, including the serial number and user calibration
// (0x8010+), reads as erased flash, meaning "not present".
static uint8_t spi_read_byte(uint32_t address) {
    for (auto const& region : spi_regions) {
        if ((address >= region.address) && (address < region.address + region.len)) {
            return region.data[address - region.address];
        }
    }
    return 0xFF;
}

// --- Subcommands ---

#define SUBCMD_DATA_MAX (REPORT_LEN - 14)

static void reply_subcommand(uint8_t ack, uint8_t subcmd, const uint8_t* data, uint8_t len) {
    uint8_t* r = reply_slot();
    if (r == nullptr) {
        return;
    }
    r[0] = 0x21;
    fill_input_state(r + 1);
    r[1 + 12] = ack;
    r[1 + 13] = subcmd;
    if (len > SUBCMD_DATA_MAX) {
        len = SUBCMD_DATA_MAX;
    }
    if (data != nullptr) {
        memcpy(r + 1 + 14, data, len);
    }
}

static void handle_subcommand(uint8_t subcmd, const uint8_t* args, uint16_t args_len) {
    switch (subcmd) {
        case 0x01: {  // Bluetooth manual pairing
            const uint8_t data[] = { 0x03 };
            reply_subcommand(0x81, subcmd, data, sizeof(data));
            break;
        }
        case 0x02: {  // request device info
            init_mac();
            const uint8_t data[] = {
                0x03, 0x48,  // firmware version
                0x03,        // Pro Controller
                0x02,
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                0x01,
                0x01,  // use colors from SPI
            };
            reply_subcommand(0x82, subcmd, data, sizeof(data));
            break;
        }
        case 0x04: {  // trigger buttons elapsed time
            reply_subcommand(0x83, subcmd, nullptr, 14);
            break;
        }
        case 0x10: {  // SPI flash read
            if (args_len < 5) {
                reply_subcommand(0x90, subcmd, nullptr, 0);
                break;
            }
            uint32_t address = args[0] | (args[1] << 8) | (args[2] << 16) | ((uint32_t) args[3] << 24);
            uint8_t len = args[4];
            if (len > SUBCMD_DATA_MAX - 5) {
                len = SUBCMD_DATA_MAX - 5;
            }
            uint8_t data[SUBCMD_DATA_MAX];
            memcpy(data, args, 4);
            data[4] = len;
            for (uint8_t i = 0; i < len; i++) {
                data[5 + i] = spi_read_byte(address + i);
            }
            reply_subcommand(0x90, subcmd, data, 5 + len);
            break;
        }
        case 0x21: {  // set NFC/IR MCU configuration
            uint8_t data[34] = { 0x01, 0x00, 0xFF, 0x00, 0x08, 0x00, 0x1B, 0x01 };
            data[33] = 0xC8;
            reply_subcommand(0xA0, subcmd, data, sizeof(data));
            break;
        }
        case 0x40:  // enable IMU
            imu_enabled = (args_len >= 1) && (args[0] != 0);
            reply_subcommand(0x80, subcmd, nullptr, 0);
            break;
        case 0x48:  // enable vibration
            if ((args_len >= 1) && (args[0] == 0)) {
                rumble_set(0, 0);
            }
            reply_subcommand(0x80, subcmd, nullptr, 0);
            break;
        default:
            // 0x03 input mode, 0x08 shipment mode, 0x22 MCU state, 0x30 player
            // lights, 0x38 home light, 0x41 IMU sensitivity, and the rest
            reply_subcommand(0x80, subcmd, nullptr, 0);
            break;
    }
}

static void reply_usb_command(uint8_t cmd, const uint8_t* data, uint8_t len) {
    uint8_t* r = reply_slot();
    if (r == nullptr) {
        return;
    }
    r[0] = 0x81;
    r[1] = cmd;
    if (data != nullptr) {
        memcpy(r + 2, data, len);
    }
}

// --- Hooks ---

void switch_pro_handle_set_report(uint8_t report_id, const uint8_t* buffer, uint16_t reqlen) {
    switch (report_id) {
        case 0x80:  // USB commands
            if (reqlen < 1) {
                break;
            }
            switch (buffer[0]) {
                case 0x01: {  // status
                    init_mac();
                    const uint8_t data[] = { 0x00, 0x03, mac[5], mac[4], mac[3], mac[2], mac[1], mac[0] };
                    reply_usb_command(0x01, data, sizeof(data));
                    break;
                }
                case 0x02:  // handshake
                case 0x03:  // baud rate
                    reply_usb_command(buffer[0], nullptr, 0);
                    break;
                case 0x04:  // stop USB timeout, start sending input reports
                    streaming = true;
                    break;
                case 0x05:  // allow USB timeout, stop sending input reports
                    streaming = false;
                    rumble_set(0, 0);
                    break;
                default:
                    break;
            }
            break;
        case 0x01:  // rumble + subcommand
            if (reqlen >= 10) {
                handle_rumble(buffer + 1);
                handle_subcommand(buffer[9], buffer + 10, reqlen - 10);
                streaming = true;
            }
            break;
        case 0x10:  // rumble only
            if (reqlen >= 9) {
                handle_rumble(buffer + 1);
            }
            break;
        default:
            break;
    }
}

bool switch_pro_send_report(uint8_t report_id, const uint8_t* buffer, uint16_t len) {
    if ((report_id == 0) && (len >= sizeof(gamepad_state))) {
        memcpy(gamepad_state, buffer, sizeof(gamepad_state));
    }
    return true;
}

// Steam Controller 2 state reports (0x42 wired/dongle, 0x45 Bluetooth) have the
// IMU at these offsets after the report ID: accel X/Y/Z, gyro X/Y/Z, int16 LE.
#define SC2_STATE_REPORT_ID 0x42
#define SC2_STATE_REPORT_ID_BLE 0x45
#define SC2_IMU_OFFSET 33
#define SC2_STATE_MIN_LEN (SC2_IMU_OFFSET + 12)

static int16_t clamp16(int32_t v) {
    if (v > 32767) {
        return 32767;
    }
    if (v < -32768) {
        return -32768;
    }
    return v;
}

static void handle_steam_controller_report(const uint8_t* report, int len, uint16_t interface, uint8_t external_report_id) {
    uint8_t report_id;
    if (external_report_id != 0) {
        report_id = external_report_id;
    } else {
        report_id = report[0];
        report++;
        len--;
    }
    if (((report_id != SC2_STATE_REPORT_ID) && (report_id != SC2_STATE_REPORT_ID_BLE)) ||
        (len < SC2_STATE_MIN_LEN)) {
        return;
    }

    rumble_saw_state_report(interface);

    const uint8_t* imu = report + SC2_IMU_OFFSET;
    int16_t raw[6];
    for (int i = 0; i < 6; i++) {
        raw[i] = (int16_t) (imu[i * 2] | (imu[i * 2 + 1] << 8));
    }
    const int16_t ax = raw[0], ay = raw[1], az = raw[2];
    const int16_t gx = raw[3], gy = raw[4], gz = raw[5];

    // Axes: Switch X = SC2 Y, Switch Y = -SC2 X, Switch Z = SC2 Z (worked
    // out from how SDL maps both controllers to its common convention).
    imu_state[0] = clamp16(ay / ACCEL_SCALE_DIV);
    imu_state[1] = clamp16(-ax / ACCEL_SCALE_DIV);
    imu_state[2] = clamp16(az / ACCEL_SCALE_DIV);
    imu_state[3] = clamp16((int32_t) gy * GYRO_SCALE_NUM / GYRO_SCALE_DEN);
    imu_state[4] = clamp16((int32_t) -gx * GYRO_SCALE_NUM / GYRO_SCALE_DEN);
    imu_state[5] = clamp16((int32_t) gz * GYRO_SCALE_NUM / GYRO_SCALE_DEN);
    imu_updated_at = get_time();
}

void switch_pro_handle_received_report(const uint8_t* report, int len, uint16_t interface, uint8_t external_report_id) {
    do_handle_received_report(report, len, interface, external_report_id);

    if ((len > 0) && rumble_is_steam_controller(interface)) {
        handle_steam_controller_report(report, len, interface, external_report_id);
    }
}

static bool send_report_noop(uint8_t interface, const uint8_t* report_with_id, uint8_t len) {
    return false;
}

void switch_pro_main_loop_task() {
    // The regular send path only runs when the endpoint is free. Our hook
    // doesn't use the endpoint, so drain the queue of mapped reports here too.
    while (send_report(send_report_noop)) {
    }

    if (!tud_mounted() || suspended) {
        // We're bus powered, so not being mounted means a bus reset, after
        // which the host doesn't necessarily redo the handshake. Keep the
        // protocol state, just stop rumbling.
        rq_items = 0;
        rumble_set(0, 0);
    }

    rumble_task();

    if (!tud_mounted() || suspended || !tud_hid_n_ready(0)) {
        return;
    }

    if (rq_items > 0) {
        send_full_report(reply_queue[rq_head]);
        rq_head = (rq_head + 1) % REPLY_QUEUE_SIZE;
        rq_items--;
        return;
    }

    if (streaming) {
        uint8_t r[1 + REPORT_LEN] = { 0 };
        r[0] = 0x30;
        fill_input_state(r + 1);
        if (imu_enabled) {
            fill_imu(r + 1 + 12);
        }
        send_full_report(r);
    }
}
