#pragma once
#include "helpers/int.h"
#include <array>

namespace XBOX::SMC {
// Retail 1.0 P01 command behavior.
struct core {
    // Three physical AVIP mode-select inputs.
    u8 av_pins{7}; // disconnected
    u8 interrupt_reasons{}, scratch{};
    // Interrupt reasons, command 11h, latched until read; the board raises them to the host as
    // EXTSMI#.
    static constexpr u8 reason_tray_closed = 0x02, reason_tray_opening = 0x04, reason_eject_button = 0x20;
    // Tray state: 10h open, 40h closed on an empty drive, 60h closed on a disc.
    static constexpr u8 tray_opened = 0x10, tray_empty = 0x40, tray_loaded = 0x60;
    u8 tray_state{tray_empty};
    // The tray is mechanical, so a reset leaves it where it was.
    bool tray_open{};
    // Command 0Ch, the host's tray operation: 0 eject, 1 load.
    enum class tray_operation : u8 { none, open, close };
    tray_operation tray_request{};
    // Command 02h, the console's power, a value and not a bitfield: 01h resets the system; 40h power
    // cycles it, which also clears the scratch register; 80h powers it off. The kernel writes it and
    // waits in cli; hlt.
    static constexpr u8 power_reset = 0x01, power_cycle = 0x40, power_off = 0x80;
    u8 power_request{};
    bool audio_clamp_requested{true};
    // Reset on eject, command 19h: 0 enables it, 1 disables it. The retail kernel enables it as it
    // starts a title and disables it for the dashboard. While it is enabled, a tray that opens holds
    // a system reset until the OS releases it with flag 08h of command 0Dh, which latches the reset
    // as command 02h's 01h does; disabling it drops the hold. With a title running, the kernel
    // answers the tray's opening with the audio clamp, then 0Dh 08h, then cli; hlt until that reset.
    u8 reset_on_eject{};
    bool eject_reset_held{};
    static constexpr u8 os_eject_reset_release = 0x08;
    void tray_moved(bool open) { if (open && !reset_on_eject) eject_reset_held = true; }
    // Interrupt enable mask, command 0x1a.
    u8 interrupt_enable{};
    // Fan mode, command 05h: 0 automatic, 1 the speed written to 06h (0 to 50). Command 10h reads the speed in force.
    u8 fan_mode{}, fan_speed{}, led_mode{}, led_sequence{}, error_register{};
    // Commands 09h and 0Ah read the CPU's and the board's temperatures in degrees Celsius, and 10h the fan's speed
    // when the fan runs automatic. Chosen, not measured on a console: an idle console's plausible values.
    static constexpr u8 cpu_celsius = 45, board_celsius = 35, automatic_fan_speed = 20;
    u8 version_index{};
    u8 ram_failures{}, ram_population{};
    bool failures_written{}, population_written{}, ram_report_submitted{}, ram_report_passed{};
    std::array<u8, 4> challenge{0x52, 0x72, 0xea, 0x46};
    std::array<u8, 2> response{};
    bool response_submitted{};
    enum class boot_state : u8 { waiting_ram, challenge, passed, failed, timed_out };
    boot_state boot{boot_state::waiting_ram};
    u64 challenge_due{};
    // Nominal 250 ms (ns).
    static constexpr u64 challenge_ticks = 250'000'000;
    void advance(u64 now);
    bool transfer(bool read, u8 command, u8 &data);
};
}
