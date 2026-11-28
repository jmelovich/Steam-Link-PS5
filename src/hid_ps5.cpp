/*
 * Steam-Link-PS5 - ScePad HID provider for ihslib. See hid_ps5.hpp.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Modelled on ihslib's SDL provider (src/hid/sdl, LGPL-3.0): same wire report, same
 * write commands, same feature-report answers, but polled from scePadReadState by
 * ihslib's 8 ms HID tick instead of pushed by SDL events. The ScePad ABI (sample
 * layout, button bits, vibration and light-bar parameters) is the one ProsperoLight
 * verified on hardware.
 */

#include "hid_ps5.hpp"
#include "app_log.hpp"
#include "app_storage.hpp"

extern "C"
{
#include "hid/device.h"
#include "hid/provider.h"
#include "ihslib/enumeration.h"
#include "ihslib/session.h"
}

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <unistd.h>

extern "C"
{
    std::int32_t sceUserServiceInitialize(const void *params);
    std::int32_t sceUserServiceGetLoginUserIdList(std::int32_t list[4]);
    std::int32_t scePadInit();
    std::int32_t scePadOpen(std::int32_t user, std::int32_t type, std::int32_t index, const void *params);
    std::int32_t scePadClose(std::int32_t handle);
    std::int32_t scePadReadState(std::int32_t handle, void *sample);
    std::int32_t scePadSetVibration(std::int32_t handle, const void *param);
    std::int32_t scePadSetVibrationMode(std::int32_t handle, std::int32_t mode);
    std::int32_t scePadSetLightBar(std::int32_t handle, const void *param);
    std::int32_t scePadResetLightBar(std::int32_t handle);
    std::int32_t scePadSetMotionSensorState(std::int32_t handle, bool enabled);
}

namespace slp::hid
{
namespace
{
// ---- ScePad ABI (ProsperoLight, hardware-verified) ----------------------------
struct PadTouch
{
    std::uint16_t x, y;
    std::uint8_t id, reserved[3];
};
struct PadSample
{
    std::uint32_t buttons;
    std::uint8_t left_x, left_y, right_x, right_y, left_trigger, right_trigger;
    std::uint16_t padding;
    float orientation[4], acceleration[3], angular_velocity[3];
    std::uint8_t touch_count, touch_reserved[3];
    std::uint32_t touch_reserved2;
    PadTouch touches[2];
    std::int32_t connected;
    std::uint64_t timestamp_us;
    std::uint8_t extension[16], connected_count, remaining[15];
};
static_assert(sizeof(PadSample) == 120);

constexpr std::uint32_t PAD_L3 = 0x2, PAD_R3 = 0x4, PAD_OPTIONS = 0x8, PAD_UP = 0x10, PAD_RIGHT = 0x20,
                        PAD_DOWN = 0x40, PAD_LEFT = 0x80, PAD_L1 = 0x400, PAD_R1 = 0x800,
                        PAD_TRIANGLE = 0x1000, PAD_CIRCLE = 0x2000, PAD_CROSS = 0x4000,
                        PAD_SQUARE = 0x8000, PAD_TOUCH = 0x100000, PAD_INTERCEPTED = 0x80000000u;

// ---- Steam's gamepad report (ihslib sdl_hid_report.h) -------------------------
struct __attribute__((packed)) Report
{
    std::int16_t axes[6];
    std::uint32_t flags;
    std::uint32_t buttons; // the host decodes 26 bits (SDL numbering, up to MISC6)
    std::uint8_t padding1[7];
    std::uint8_t version;
    std::int16_t gyro[3];
    std::int16_t accel[3];
    std::int16_t touch[2];     // finger 0: x, y (flags 0x010)
    std::int16_t touch2[2];    // finger 1: x, y (flags 0x100)
};
static_assert(sizeof(Report) == 48);

// SDL_GameControllerButton / Axis numbering, which the wire format uses.
enum : unsigned
{
    BTN_A = 0, BTN_B = 1, BTN_X = 2, BTN_Y = 3, BTN_BACK = 4, BTN_GUIDE = 5, BTN_START = 6,
    BTN_LS = 7, BTN_RS = 8, BTN_LB = 9, BTN_RB = 10, BTN_DUP = 11, BTN_DDOWN = 12, BTN_DLEFT = 13,
    BTN_DRIGHT = 14, BTN_TOUCHPAD = 20,
    AX_LX = 0, AX_LY = 1, AX_RX = 2, AX_RY = 3, AX_LT = 4, AX_RT = 5,
};

constexpr std::uint16_t VENDOR_SONY = 0x054c;
constexpr std::uint16_t PRODUCT_DUALSENSE = 0x0ce6;
constexpr std::uint16_t DUALSENSE_VERSION = 0x0100;
constexpr int MAX_PADS = 4;

// A stable, locally-administered serial per slot (02:53:4C:50:53:0N = "S","L","P","S"
// + slot). Steam keys per-controller config on the serial, so giving each pad a
// distinct one keeps their bindings apart; never a real DualSense's serial.
void ds_serial(char out[13], int slot)
{
    std::snprintf(out, 13, "02534C50530%X", slot & 0x0f);
}

// One signed-in user's pad.
struct Slot
{
    std::int32_t user = -1;
    std::int32_t handle = -1;
    bool connected = false;
    char path[24] = {};
    std::uint32_t raw_buttons = 0;
    // Bumped whenever the slot's pad goes away or (re)connects, and part of the device path
    // (ps5://slot.generation): the host sees every reconnection as a new device and drops
    // the old one, and a device opened on an earlier generation closes instead of reading
    // whatever pad holds the slot now.
    std::uint32_t generation = 0;
};

// The host picks the input-report length it will parse (DeviceStartInputReports.length);
// it can be larger than our 48-byte gamepad report. We keep the report in a buffer sized
// to whatever the host asked for: our Report at offset 0, the rest zero-padded, so the
// report we send is exactly the length the host expects and it stops discarding them.
constexpr std::size_t kMaxReport = 128;
struct Device
{
    IHS_HIDDevice base;
    int slot;
    alignas(Report) std::uint8_t cur[kMaxReport];
    alignas(Report) std::uint8_t prev[kMaxReport];
    std::size_t report_len; // bytes the host wants per report (>= sizeof(Report))
    std::uint32_t generation; // the slot's generation when the host opened this device
    bool sensors;
    std::uint64_t full_report_us; // when the host was last sent the pad's whole state
    std::uint32_t read_failures; // consecutive failed scePadReadState calls
    std::uint64_t rumble_until_us; // stop the motors at this time (0 = not rumbling)
    std::uint16_t opcodes_seen;    // host write opcodes 0x00..0x0f logged once each
    // Options + touchpad-click chord: a tap sends Steam's Guide (Steam) button; a 1.5 s
    // hold leaves the stream (main.cpp stream_chord reads the raw g_primary_buttons).
    bool chord_down;                  // both held right now
    bool chord_latched;               // chord released; hide both until fully let go
    std::uint64_t chord_start_us;
    std::uint64_t guide_until_us;     // emit Guide while now < this
    std::uint64_t options_pending_us; // lone Options seen, held back to see if a chord follows
    bool options_forwarding;          // lone Options confirmed as a real press
    // Options + R3 chord: Create (Back) while both are held; hide both until fully let go.
    bool create_down;
    bool create_latched;
    bool intercepted; // the system owns the pad right now
    std::uint64_t status_us; // last per-pad status line
    unsigned reports;        // reports queued since then
    bool started;            // the host has asked for input reports (DeviceStartInputReports)
};
inline Report &cur_report(Device *d) { return *reinterpret_cast<Report *>(d->cur); }
inline const Report &prev_report(Device *d) { return *reinterpret_cast<const Report *>(d->prev); }

struct Provider
{
    IHS_HIDProvider base;
};

std::mutex g_mutex;
Slot g_slots[MAX_PADS];
bool g_ready = false;
std::uint64_t g_last_scan_us = 0;
std::uint32_t g_primary_buttons = 0;
bool g_changed = false; // the set of connected pads changed since the host last enumerated

std::uint64_t now_us()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000u + static_cast<std::uint64_t>(ts.tv_nsec) / 1000u;
}

// Open a pad for every signed-in user, drop pads of users who signed out.
void scan_locked()
{
    std::int32_t users[4] = {-1, -1, -1, -1};
    if (sceUserServiceGetLoginUserIdList(users) < 0)
        return;
    bool freed[MAX_PADS] = {};
    bool opened[MAX_PADS] = {};
    for (int i = 0; i < MAX_PADS; ++i)
    {
        Slot &slot = g_slots[i];
        if (slot.handle < 0)
            continue;
        bool present = false;
        for (std::int32_t user : users)
            present |= slot.user == user;
        if (!present)
        {
            scePadClose(slot.handle);
            const std::uint32_t generation = slot.generation + 1;
            slot = Slot{};
            slot.generation = generation;
            freed[i] = true;
            g_changed = true;
            slp::log("hid: pad %d closed (user signed out)", i);
        }
    }
    for (std::int32_t user : users)
    {
        if (user == -1)
            continue;
        bool assigned = false;
        for (const Slot &slot : g_slots)
            assigned |= slot.user == user;
        if (assigned)
            continue;
        for (int i = 0; i < MAX_PADS; ++i)
        {
            Slot &slot = g_slots[i];
            // A slot freed in this pass waits for the next scan, after the host has
            // re-enumerated and closed the device that still points at it.
            if (slot.handle >= 0 || freed[i])
                continue;
            const std::int32_t handle = scePadOpen(user, 0, 0, nullptr);
            if (handle < 0)
            {
                slp::log("hid: scePadOpen(user %d) failed 0x%x", user, static_cast<unsigned>(handle));
                break;
            }
            slot.user = user;
            slot.handle = handle;
            ++slot.generation;
            std::snprintf(slot.path, sizeof slot.path, "ps5://%d.%u", i, slot.generation);
            opened[i] = true;
            scePadSetVibrationMode(handle, 2); // legacy motor emulation for scePadSetVibration
            slp::log("hid: pad %d opened for user %d (handle %d)", i, user, handle);
            break;
        }
    }
    for (int i = 0; i < MAX_PADS; ++i)
    {
        Slot &slot = g_slots[i];
        if (slot.handle < 0)
            continue;
        PadSample sample{};
        const bool connected = scePadReadState(slot.handle, &sample) >= 0 && sample.connected != 0;
        if (connected != slot.connected)
        {
            slot.connected = connected;
            g_changed = true;
            // Reconnected: start from a fresh handle for the controller the user has now.
            if (connected && !opened[i])
            {
                scePadClose(slot.handle);
                slot.handle = scePadOpen(slot.user, 0, 0, nullptr);
                if (slot.handle >= 0)
                    scePadSetVibrationMode(slot.handle, 2);
                else
                    slp::log("hid: scePadOpen(user %d) failed 0x%x", slot.user, static_cast<unsigned>(slot.handle));
            }
            if (!opened[i])
            {
                ++slot.generation;
                std::snprintf(slot.path, sizeof slot.path, "ps5://%d.%u", i, slot.generation);
            }
            slp::log("hid: pad %d %s (%s)", i, connected ? "connected" : "disconnected", slot.path);
            if (slot.handle < 0)
            {
                const std::uint32_t generation = slot.generation;
                slot = Slot{};
                slot.generation = generation;
            }
        }
    }
}

std::int16_t stick(std::uint8_t value)
{
    const int scaled = (static_cast<int>(value) - 128) * 257;
    return static_cast<std::int16_t>(scaled < -32768 ? -32768 : (scaled > 32767 ? 32767 : scaled));
}

std::int16_t trigger(std::uint8_t value)
{
    return static_cast<std::int16_t>(static_cast<int>(value) * 32767 / 255);
}

std::int16_t remap(float value, float low, float high)
{
    float t = (value - low) / (high - low);
    t = t < 0.f ? 0.f : (t > 1.f ? 1.f : t);
    return static_cast<std::int16_t>(-32768.f + t * 65535.f);
}

// Fill a wire report from a pad sample. Returns true when it differs from `before`.
bool fill_report(Report &report, const Report &before, const PadSample &sample, bool sensors, bool guide,
                 bool create)
{
    report.axes[AX_LX] = stick(sample.left_x);
    report.axes[AX_LY] = stick(sample.left_y);
    report.axes[AX_RX] = stick(sample.right_x);
    report.axes[AX_RY] = stick(sample.right_y);
    report.axes[AX_LT] = trigger(sample.left_trigger);
    report.axes[AX_RT] = trigger(sample.right_trigger);
    const std::uint32_t b = sample.buttons;
    std::uint32_t buttons = 0;
    auto set = [&](bool on, unsigned bit) {
        if (on)
            buttons |= 1u << bit;
    };
    set(b & PAD_CROSS, BTN_A);
    set(b & PAD_CIRCLE, BTN_B);
    set(b & PAD_SQUARE, BTN_X);
    set(b & PAD_TRIANGLE, BTN_Y);
    set(b & PAD_TOUCH, BTN_TOUCHPAD);
    set(create, BTN_BACK); // the DualSense Create button (the console keeps the real one)
    set(b & PAD_OPTIONS, BTN_START);
    set(b & PAD_L3, BTN_LS);
    set(b & PAD_R3, BTN_RS);
    set(b & PAD_L1, BTN_LB);
    set(b & PAD_R1, BTN_RB);
    set(b & PAD_UP, BTN_DUP);
    set(b & PAD_DOWN, BTN_DDOWN);
    set(b & PAD_LEFT, BTN_DLEFT);
    set(b & PAD_RIGHT, BTN_DRIGHT);
    set(guide, BTN_GUIDE); // the PS button belongs to the console; the chord stands in for Steam's
    report.buttons = buttons;
    // Touchpad fingers as Valve's client sends them: the whole pad spans the s16 range,
    // y pointing up; a lifted finger clears its flag and keeps its last position. The
    // host derives both the whole-touchpad source and the left/right halves from this.
    std::int16_t *const fingers[2] = {report.touch, report.touch2};
    constexpr std::uint32_t finger_flags[2] = {0x010, 0x100};
    for (int i = 0; i < 2; ++i)
    {
        if (i < sample.touch_count)
        {
            const float fx = std::fmin(std::fmax(sample.touches[i].x / 1919.f, 0.f), 1.f);
            const float fy = std::fmin(std::fmax(sample.touches[i].y / 1079.f, 0.f), 1.f);
            fingers[i][0] = static_cast<std::int16_t>(fx * 65535.f - 32768.f);
            fingers[i][1] = static_cast<std::int16_t>((1.f - fy) * 65535.f - 32768.f);
            report.flags |= finger_flags[i];
        }
        else
            report.flags &= ~finger_flags[i];
    }
    if (sensors)
    {
        // ScePad: acceleration in g, angular velocity in rad/s. The wire wants m/s^2
        // over +-19.6 and rad/s over +-34.9 (ihslib sdl_hid_report.c).
        for (int i = 0; i < 3; ++i)
        {
            report.accel[i] = remap(sample.acceleration[i] * 9.80665f, -19.6133f, 19.6133f);
            report.gyro[i] = remap(sample.angular_velocity[i], -34.90659f, 34.90659f);
        }
        // The host decodes the gyro (0x402) and accelerometer (0x004) only when flagged.
        // Flagged reports must also carry a fresh report timestamp (device_poll, 0x30):
        // with the flags but no timestamp the host took every report as a stale duplicate
        // and ignored all input from the pad.
        report.flags |= 0x0406;
    }
    else
        report.flags &= ~0x0406u;
    return std::memcmp(&report, &before, sizeof(Report)) != 0;
}

// ---- device class -----------------------------------------------------------

IHS_HIDDevice *device_alloc(const IHS_HIDDeviceClass *cls)
{
    auto *device = static_cast<Device *>(calloc(1, sizeof(Device)));
    device->base.cls = cls;
    return &device->base;
}

void device_free(IHS_HIDDevice *device)
{
    free(device);
}

void device_opened(IHS_HIDDevice *device)
{
    auto *self = reinterpret_cast<Device *>(device);
    std::memset(self->cur, 0, kMaxReport);
    std::memset(self->prev, 0, kMaxReport);
    self->report_len = sizeof(Report);
    self->rumble_until_us = 0;
    self->opcodes_seen = 0;
    self->chord_down = false;
    self->chord_latched = false;
    self->chord_start_us = 0;
    self->guide_until_us = 0;
    self->options_pending_us = 0;
    self->options_forwarding = false;
    self->create_down = false;
    self->create_latched = false;
    self->started = false;
    self->read_failures = 0;
    self->full_report_us = 0;
}

void device_close(IHS_HIDDevice *device)
{
    auto *self = reinterpret_cast<Device *>(device);
    slp::log("hid: pad %d device closed", self->slot);
    std::lock_guard lock{g_mutex};
    if (self->slot >= 0 && self->slot < MAX_PADS && g_slots[self->slot].handle >= 0)
    {
        const std::uint8_t off[2] = {0, 0};
        scePadSetVibration(g_slots[self->slot].handle, off);
        scePadResetLightBar(g_slots[self->slot].handle);
        if (self->sensors)
            scePadSetMotionSensorState(g_slots[self->slot].handle, false);
    }
}

// Host -> pad commands (ihslib sdl_hid_write.c layout).
int device_write(IHS_HIDDevice *device, const std::uint8_t *data, std::size_t length)
{
    auto *self = reinterpret_cast<Device *>(device);
    if (length < 1)
        return -1;
    std::lock_guard lock{g_mutex};
    if (self->slot < 0 || self->slot >= MAX_PADS || g_slots[self->slot].handle < 0)
        return -1;
    const std::int32_t handle = g_slots[self->slot].handle;
    // Log the first write of each opcode per pad, so a log shows what the host ever sends.
    if (data[0] < 16 && !(self->opcodes_seen & (1u << data[0])))
    {
        self->opcodes_seen |= static_cast<std::uint16_t>(1u << data[0]);
        char hex[3 * 8 + 1] = {};
        for (std::size_t i = 0; i < length && i < 8; ++i)
            std::snprintf(hex + 3 * i, 4, " %02x", data[i]);
        slp::log("hid: pad %d first write opcode 0x%02x, %zu bytes:%s", self->slot, data[0], length, hex);
    }
    // Steam's streaming host sends controller output as this fixed command set (opcodes
    // 0x01..0x0b, verified against steamclient.so); it does NOT send the native DualSense
    // 0x02 output report to a streamed pad, even a PS5-typed one, so there is no native
    // path to parse here.
    switch (data[0])
    {
    case 0x01: // rumble: u16 low, u16 high, u32 duration ms
    {
        if (length < 9)
            return -1;
        std::uint16_t low, high;
        std::uint32_t duration_ms;
        std::memcpy(&low, data + 1, 2);
        std::memcpy(&high, data + 3, 2);
        std::memcpy(&duration_ms, data + 5, 4);
        const std::uint8_t motors[2] = {static_cast<std::uint8_t>(low >> 8), static_cast<std::uint8_t>(high >> 8)};
        scePadSetVibration(handle, motors);
        // ScePad has no timeout: stop the motors ourselves when the host's duration ends,
        // so a dropped stream or a lost "stop" never leaves the pad buzzing.
        self->rumble_until_us = (motors[0] || motors[1]) ? now_us() + duration_ms * 1000ull : 0;
        return 0;
    }
    case 0x05: // canonical LED r,g,b
    {
        if (length < 4)
            return -1;
        const std::uint8_t color[4] = {data[1], data[2], data[3], 0};
        scePadSetLightBar(handle, color);
        return 0;
    }
    case 0x06: // trigger rumble: the DualSense has no trigger motors in this model
        return 0;
    case 0x08: // sensors enabled
        if (length < 2)
            return -1;
        self->sensors = data[1] != 0;
        scePadSetMotionSensorState(handle, self->sensors);
        slp::log("hid: pad %d sensors %s", self->slot, self->sensors ? "on" : "off");
        return 0;
    case 0x09: // requested report version
        if (length < 2)
            return -1;
        cur_report(self).version = data[1];
        return 0;
    case 0x0a: // PlayStation "enhanced mode" on/off (sent with the sensor setting)
        if (length >= 2)
            slp::log("hid: pad %d enhanced mode %u", self->slot, data[1]);
        return 0;
    case 0x0b: // player index
        return 0;
    default:
        return 0; // accept unknown output reports rather than erroring
    }
}

int device_read(IHS_HIDDevice *, IHS_Buffer *dest, std::size_t length, std::uint32_t)
{
    // Steam polls the device with hid_read for liveness; real input arrives via the
    // pushed input reports (device_poll -> AddDelta). Returning -1 makes Steam log
    // "Controller device closed after hid_read failure" and drop the pad, so the
    // controller does nothing. Return a zeroed read of the requested size, as the
    // reference SDL provider does.
    std::uint8_t *pointer = IHS_BufferPointerForAppend(dest, length);
    std::memset(pointer, 0, length);
    return static_cast<int>(length);
}

int device_send_feature_report(IHS_HIDDevice *, const std::uint8_t *, std::size_t)
{
    return -1;
}

// Steam asks what the controller is (ihslib sdl_hid_feature_report.c).
int device_get_feature_report(IHS_HIDDevice *device, const std::uint8_t *report_number,
                              std::size_t report_number_length, IHS_Buffer *dest, std::size_t)
{
    auto *self = reinterpret_cast<Device *>(device);
    if (report_number_length < 1)
        return -1;
    switch (report_number[0])
    {
    case 0x07: // serial
    {
        char serial[13];
        ds_serial(serial, self->slot);
        IHS_BufferWriteMem(dest, 0, report_number, 1);
        IHS_BufferWriteMem(dest, 1, reinterpret_cast<const std::uint8_t *>(serial), sizeof serial);
        return 0;
    }
    case 0x02: // power level (SDL_JOYSTICK_POWER_UNKNOWN = -1 as a byte)
    {
        IHS_BufferWriteMem(dest, 0, report_number, 1);
        const std::uint8_t level = 0xff;
        IHS_BufferWriteMem(dest, 1, &level, 1);
        return 0;
    }
    case 0x04: // caps
    {
        // Layout as the host parses it (steamclient.so): a non-zero caps dword at offset
        // 15 replaces the device-info caps entirely.
        struct __attribute__((packed)) Caps
        {
            bool valid;
            bool xinput;
            std::int32_t controller_type;
            std::uint8_t player_index;
            std::uint8_t reserved1[3];
            bool hid;
            std::int32_t reserved2;
            std::uint32_t caps;
            std::uint8_t reserved3;
        } caps{};
        static_assert(sizeof(Caps) == 20);
        caps.valid = true;
        caps.xinput = false;
        caps.controller_type = 45; // k_ControllerTypePS5Controller: PlayStation glyphs on the host
        caps.player_index = static_cast<std::uint8_t>(self->slot);
        // ihslib's device-info caps (sticks, buttons, triggers, rumble, LED) plus gyro and
        // accelerometer (0x00040800), the bits Valve's client adds when SDL reports a gyro,
        // and the touchpad (0x02001000), which it adds for a PS4 or PS5 pad.
        caps.caps = 0x008343ffu | 0x00040800u | 0x02001000u;
        // Not a HIDAPI-backed device. ihslib's SDL provider only reports hid=true when
        // SDL opened the pad through hidapi; claiming it made the host treat us as a raw
        // native DualSense and request 73-byte reports it then could not parse from our
        // 48-byte canonical gamepad report. With hid=false the host stays on the 48-byte
        // path while keeping the DualSense identity (VID/PID + controller type).
        caps.hid = false;
        IHS_BufferWriteMem(dest, 0, report_number, 1);
        IHS_BufferWriteMem(dest, 1, reinterpret_cast<const std::uint8_t *>(&caps), sizeof caps);
        return 0;
    }
    default:
        return -1;
    }
}

int device_string(IHS_HIDDevice *, IHS_Buffer *out, const char *text)
{
    IHS_BufferWriteMem(out, 0, reinterpret_cast<const std::uint8_t *>(text), std::strlen(text) + 1);
    return 0;
}
int device_vendor_string(IHS_HIDDevice *device, IHS_Buffer *out)
{
    return device_string(device, out, "Sony");
}
int device_product_string(IHS_HIDDevice *device, IHS_Buffer *out)
{
    return device_string(device, out, "DualSense Wireless Controller");
}
int device_serial_string(IHS_HIDDevice *device, IHS_Buffer *out)
{
    auto *self = reinterpret_cast<Device *>(device);
    char serial[13];
    ds_serial(serial, self->slot);
    return device_string(device, out, serial);
}

int device_start_input_reports(IHS_HIDDevice *device, std::size_t length)
{
    auto *self = reinterpret_cast<Device *>(device);
    // Honour the host's report length: send exactly that many bytes (our 48-byte report
    // zero-padded). Sending 48 when the host asked for 73 made Steam discard every report.
    self->report_len = length < sizeof(Report) ? sizeof(Report) : (length > kMaxReport ? kMaxReport : length);
    slp::log("hid: host wants input reports of %zu bytes from pad %d; sending %zu", length, self->slot,
             self->report_len);
    self->started = true;
    self->full_report_us = now_us();
    IHS_HIDDeviceReportAddFull(device, self->cur, self->report_len);
    std::memcpy(self->prev, self->cur, kMaxReport);
    return 0;
}

int device_request_full_report(IHS_HIDDevice *device)
{
    auto *self = reinterpret_cast<Device *>(device);
    IHS_HIDDeviceReportAddFull(device, self->cur, self->report_len);
    std::memcpy(self->prev, self->cur, kMaxReport);
    return 0;
}

int device_request_disconnect(IHS_HIDDevice *, int, const std::uint8_t *, std::size_t)
{
    return 0;
}

// Every 8 ms from ihslib's HID tick (device lock held): read the pad, queue a delta
// when anything moved. >0 = data, 0 = nothing, <0 = the pad is gone.
int device_poll(IHS_HIDDevice *device)
{
    auto *self = reinterpret_cast<Device *>(device);
    PadSample sample{};
    std::int32_t handle;
    {
        std::lock_guard lock{g_mutex};
        if (self->slot < 0 || self->slot >= MAX_PADS || g_slots[self->slot].generation != self->generation)
            return -1;
        handle = g_slots[self->slot].handle;
        const std::uint64_t now = now_us();
        if (self->rumble_until_us && now >= self->rumble_until_us && handle >= 0)
        {
            const std::uint8_t off[2] = {0, 0};
            scePadSetVibration(handle, off);
            self->rumble_until_us = 0;
        }
    }
    const int read_rc = handle < 0 ? -1 : scePadReadState(handle, &sample);
    if (read_rc < 0)
    {
        // Returning <0 makes the host close the pad for good (until the next restart), so
        // ride out a transient read error: ~0.5 s of consecutive failures before giving up.
        if (++self->read_failures == 1)
            slp::log("hid: pad %d read failed 0x%x", self->slot, static_cast<unsigned>(read_rc));
        return self->read_failures > 60 ? -1 : 0;
    }
    if (self->read_failures)
    {
        slp::log("hid: pad %d read recovered after %u failures", self->slot, self->read_failures);
        self->read_failures = 0;
    }
    if (!sample.connected)
        return 0;
    if (self->slot == 0)
        g_primary_buttons = sample.buttons;
    // While the system intercepts the pad (PS menu, a system notification for that user),
    // hold the last state. Logged on change: it looks exactly like a dead pad on the host.
    const bool intercepted = (sample.buttons & PAD_INTERCEPTED) != 0;
    if (intercepted != self->intercepted)
    {
        self->intercepted = intercepted;
        slp::log("hid: pad %d %s by the system", self->slot, intercepted ? "taken" : "released");
    }
    if (intercepted)
        return 0;
    bool resync = false;
    // ---- Options + touchpad-click chord ---------------------------------------------
    // Tap: send Steam's Guide button (opens the Steam / Big Picture menu). Hold 1.5 s:
    // leave the stream (stream_chord in main.cpp reads g_primary_buttons, the raw bits
    // stored above, so hiding the buttons here does not affect it). While chording, and
    // until both are let go, Options and the touchpad click are hidden from Steam. A lone
    // Options press is held back ~60 ms so a chord never leaks a stray Start; a quick solo
    // Options tap shorter than that is replayed so it is not lost.
    // Options + R3 works the same way for the Create button, which the console intercepts:
    // Create is held for as long as both are, and both stay hidden until fully let go.
    {
        const std::uint64_t t = now_us();
        const bool raw_opt = (sample.buttons & PAD_OPTIONS) != 0;
        const bool raw_touch = (sample.buttons & PAD_TOUCH) != 0;
        const bool raw_r3 = (sample.buttons & PAD_R3) != 0;
        constexpr std::uint64_t k_hold_back_us = 60000, k_tap_max_us = 1000000, k_guide_pulse_us = 120000;
        bool create = false;
        if (self->create_down || self->create_latched)
        {
            if (self->create_down && raw_opt && raw_r3)
                create = true;
            else if (self->create_down)
            {
                self->create_down = false;
                self->create_latched = true;
            }
            if (self->create_latched && !raw_opt && !raw_r3)
                self->create_latched = false;
            sample.buttons &= ~(PAD_OPTIONS | PAD_R3);
            self->options_pending_us = 0;
            self->options_forwarding = false;
        }
        else if (raw_opt && raw_r3 && !self->chord_down && !self->chord_latched)
        {
            self->create_down = true;
            create = true;
            sample.buttons &= ~(PAD_OPTIONS | PAD_R3);
            self->options_pending_us = 0;
            self->options_forwarding = false;
        }
        else if (self->chord_down)
        {
            if (!(raw_opt && raw_touch))
            {
                self->chord_down = false;
                self->chord_latched = true;
                if (t - self->chord_start_us < k_tap_max_us)
                    self->guide_until_us = t + k_guide_pulse_us;
            }
            sample.buttons &= ~(PAD_OPTIONS | PAD_TOUCH);
        }
        else if (self->chord_latched)
        {
            if (!raw_opt && !raw_touch)
                self->chord_latched = false;
            sample.buttons &= ~(PAD_OPTIONS | PAD_TOUCH);
            self->options_pending_us = 0;
            self->options_forwarding = false;
        }
        else if (raw_opt && raw_touch)
        {
            self->chord_down = true;
            self->chord_start_us = t;
            self->options_pending_us = 0;
            self->options_forwarding = false;
            sample.buttons &= ~(PAD_OPTIONS | PAD_TOUCH);
        }
        else if (raw_opt)
        {
            if (!self->options_forwarding)
            {
                if (self->options_pending_us == 0)
                    self->options_pending_us = t;
                if (t - self->options_pending_us >= k_hold_back_us)
                    self->options_forwarding = true; // a real Options press: forward from now on
                else
                    sample.buttons &= ~PAD_OPTIONS; // still deciding whether a chord follows
            }
        }
        else
        {
            // Options released. A solo tap shorter than the hold-back never reached Steam:
            // replay it for this one report (the next report releases it) so it is not lost.
            if (self->options_pending_us != 0 && !self->options_forwarding)
                sample.buttons |= PAD_OPTIONS;
            self->options_pending_us = 0;
            self->options_forwarding = false;
        }
        const bool guide = t < self->guide_until_us;
        const bool changed = fill_report(cur_report(self), prev_report(self), sample, self->sensors, guide, create);
        // Input goes over a reliable channel that gives up on a packet after ~200 ms. A delta
        // lost that way leaves the host's copy of the pad stale (a stuck stick or button, or
        // input ignored) until it asks for a full report, which may take a while. So, once a
        // second, send the whole state whether or not anything moved.
        resync = self->started && t - self->full_report_us >= 1000000u;
        if (!changed && !resync)
            return 0;
        // The host's 73-byte (V3) report carries a report timestamp in microseconds at 0x30,
        // which must change from report to report, and the IMU sample time in 100 ns units
        // at 0x34, which Steam uses for gyro timing.
        if (self->report_len >= 0x38)
        {
            const auto report_stamp = static_cast<std::uint32_t>(t);
            std::memcpy(self->cur + 0x30, &report_stamp, sizeof report_stamp);
        }
        if (self->sensors && self->report_len >= 0x38)
        {
            const auto stamp = static_cast<std::uint32_t>(sample.timestamp_us * 10u);
            std::memcpy(self->cur + 0x34, &stamp, sizeof stamp);
        }
    }
    // Like any HID device, send no input until the host has started input reports. A pad
    // connected mid-stream is opened by the host twice in quick succession and polled before
    // DeviceStartInputReports arrives; reports sent before that (from either instance) made
    // the host ignore that pad's input for good, depending on timing (reproduced on hardware:
    // 1 of 2 forced reconnects froze before this, 4 of 4 worked after). Keep tracking the
    // state; the full report at start carries it.
    if (!self->started)
    {
        std::memcpy(self->prev, self->cur, kMaxReport);
        return 0;
    }
    // Delta over the full host-requested length; padding bytes never change.
    if (resync)
    {
        self->full_report_us = now_us();
        IHS_HIDDeviceReportAddFull(device, self->cur, self->report_len);
    }
    else
        IHS_HIDDeviceReportAddDelta(device, self->prev, self->cur, self->report_len);
    ++self->reports;
    // One line per pad every 30 s while it sends: a pad that stops sending (or sends a stuck
    // state) is visible in the log instead of only on the host.
    if (const std::uint64_t t = now_us(); t - self->status_us > 30000000u)
    {
        slp::log("hid: pad %d sent %u reports in %.1f s, buttons 0x%x", self->slot, self->reports,
                 self->status_us ? (t - self->status_us) / 1e6 : 0.0, cur_report(self).buttons);
        self->status_us = t;
        self->reports = 0;
    }
    std::memcpy(self->prev, self->cur, kMaxReport);
    return 1;
}

const IHS_HIDDeviceClass device_class = {
    .alloc = device_alloc,
    .free = device_free,
    .opened = device_opened,
    .close = device_close,
    .write = device_write,
    .read = device_read,
    .sendFeatureReport = device_send_feature_report,
    .getFeatureReport = device_get_feature_report,
    .getVendorString = device_vendor_string,
    .getProductString = device_product_string,
    .getSerialNumberString = device_serial_string,
    .startInputReports = device_start_input_reports,
    .requestFullReport = device_request_full_report,
    .requestDisconnect = device_request_disconnect,
    .poll = device_poll,
};

// ---- provider class ----------------------------------------------------------

IHS_HIDProvider *provider_alloc(const IHS_HIDProviderClass *cls)
{
    auto *self = static_cast<Provider *>(calloc(1, sizeof(Provider)));
    self->base.cls = cls;
    return &self->base;
}

void provider_free(IHS_HIDProvider *provider)
{
    free(provider);
}

bool provider_supports_device(IHS_HIDProvider *, const char *path)
{
    return std::strncmp(path, "ps5://", 6) == 0;
}

IHS_HIDDevice *provider_open_device(IHS_HIDProvider *, const char *path)
{
    int slot = -1;
    unsigned generation = 0;
    if (std::sscanf(path + 6, "%d.%u", &slot, &generation) != 2)
        return nullptr;
    std::lock_guard lock{g_mutex};
    if (slot < 0 || slot >= MAX_PADS || g_slots[slot].handle < 0 || g_slots[slot].generation != generation)
        return nullptr;
    auto *device = reinterpret_cast<Device *>(IHS_HIDDeviceCreate(&device_class));
    device->slot = slot;
    device->generation = generation;
    slp::log("hid: host opened pad %d", slot);
    return &device->base;
}

bool provider_has_change(IHS_HIDProvider *)
{
    std::lock_guard lock{g_mutex};
    const bool changed = g_changed;
    g_changed = false;
    return changed;
}

// Enumeration: an array of slot indices for the connected pads.
IHS_Enumeration *provider_enumerate(IHS_HIDProvider *)
{
    std::lock_guard lock{g_mutex};
    auto *items = static_cast<int *>(calloc(MAX_PADS, sizeof(int)));
    std::size_t count = 0;
    for (int i = 0; i < MAX_PADS; ++i)
        if (g_slots[i].handle >= 0 && g_slots[i].connected)
            items[count++] = i;
    return IHS_EnumerationArrayCreate(items, sizeof(int), count, free);
}

void provider_device_info(IHS_HIDProvider *, IHS_Enumeration *enumeration, IHS_HIDDeviceInfo *info)
{
    const int *item = static_cast<const int *>(enumeration->cls->get(enumeration));
    std::lock_guard lock{g_mutex};
    const Slot &slot = g_slots[item ? *item : 0];
    const int index = item ? *item : 0;
    static char serials[MAX_PADS][16];
    ds_serial(serials[index & 3], index & 3);
    info->path = slot.path;
    info->product_string = "DualSense Wireless Controller";
    info->serial_number = serials[index & 3];
    // Advertise the DualSense VID/PID so Steam registers the streamed controller as a PS5
    // DualSense (verified on the host: PS5ControllerInput=1, GameControllerVID=0x054C,
    // PID=0x0CE6) and shows PlayStation glyphs in Big Picture and game bindings. The input
    // itself still travels as Steam's canonical gamepad report (the host's remote-HID bridge
    // decodes that and never invokes SDL's native DualSense driver - it does no 64-byte
    // hid_read and never reads the 0x09/0x20 feature reports - so the report format below is
    // unchanged and input keeps working). is_generic_gamepad must stay true in ihslib:
    // setting it false made the host skip opening the device entirely.
    info->vendor_id = VENDOR_SONY;
    info->product_id = PRODUCT_DUALSENSE;
    info->product_version = DUALSENSE_VERSION;
}

const IHS_HIDProviderClass provider_class = {
    .alloc = provider_alloc,
    .free = provider_free,
    .supportsDevice = provider_supports_device,
    .openDevice = provider_open_device,
    .hasChange = provider_has_change,
    .enumerateDevices = provider_enumerate,
    .deviceInfo = provider_device_info,
};

IHS_HIDProvider *g_provider = nullptr;
} // namespace

void init()
{
    const std::int32_t user_service = sceUserServiceInitialize(nullptr);
    const std::int32_t pad = scePadInit();
    slp::log("hid: user service 0x%x, scePadInit 0x%x", static_cast<unsigned>(user_service),
             static_cast<unsigned>(pad));
    std::lock_guard lock{g_mutex};
    g_ready = true;
    scan_locked();
    g_changed = false;
    g_last_scan_us = now_us();
}

void session_tick(IHS_Session *session)
{
    bool changed = false;
    {
        std::lock_guard lock{g_mutex};
        const std::uint64_t now = now_us();
        if (!g_ready || now - g_last_scan_us <= 1000000u)
            return;
        g_last_scan_us = now;
        scan_locked();
        changed = g_changed;
        g_changed = false;
    }
    // Outside g_mutex: telling the host enumerates the pads again (provider_enumerate and
    // provider_device_info take g_mutex), so doing it under the lock aborted the title the
    // moment a pad connected mid-stream.
    if (changed && session)
    {
        slp::log("hid: pads changed, telling the host");
        IHS_SessionHIDNotifyDeviceChange(session);
    }
}

IHS_HIDProvider *provider()
{
    if (!g_provider)
        g_provider = IHS_SessionHIDProviderCreate(&provider_class);
    return g_provider;
}

namespace
{
LocalButtons decode_buttons(std::uint32_t b)
{
    LocalButtons out{};
    out.options = (b & PAD_OPTIONS) != 0;
    out.touchpad = (b & PAD_TOUCH) != 0;
    out.l3 = (b & PAD_L3) != 0;
    out.r3 = (b & PAD_R3) != 0;
    out.up = (b & PAD_UP) != 0;
    out.down = (b & PAD_DOWN) != 0;
    out.left = (b & PAD_LEFT) != 0;
    out.right = (b & PAD_RIGHT) != 0;
    out.cross = (b & PAD_CROSS) != 0;
    out.circle = (b & PAD_CIRCLE) != 0;
    out.triangle = (b & PAD_TRIANGLE) != 0;
    out.square = (b & PAD_SQUARE) != 0;
    return out;
}
} // namespace

LocalButtons primary_buttons()
{
    return decode_buttons(g_primary_buttons);
}

LocalButtons poll_primary()
{
    std::int32_t handle;
    {
        std::lock_guard lock{g_mutex};
        if (!g_ready)
            return {};
        // Keep the pad list current while no session polls it.
        const std::uint64_t now = now_us();
        if (now - g_last_scan_us > 1000000u)
        {
            g_last_scan_us = now;
            scan_locked();
        }
        handle = g_slots[0].handle;
    }
    PadSample sample{};
    if (handle < 0 || scePadReadState(handle, &sample) < 0 || !sample.connected ||
        (sample.buttons & PAD_INTERCEPTED))
        return {};
    g_primary_buttons = sample.buttons;
    return decode_buttons(sample.buttons);
}
} // namespace slp::hid
