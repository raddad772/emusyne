#include "xbox_smc.h"

namespace XBOX::SMC {
void core::advance(u64 now) {
    if (boot == boot_state::waiting_ram && ram_report_submitted && ram_report_passed) {
        boot = boot_state::challenge;
        challenge_due = now + challenge_ticks;
    }
    if (boot != boot_state::challenge) return;
    if (now >= challenge_due) {
        boot = boot_state::timed_out;
        return;
    }
    if (!response_submitted) return;
    // P01 PIC 0BF6..0C32. Each addition wraps to a byte. The second mix uses challenge[2], not [3].
    const u8 first_mix = (challenge[0] << 2) ^ (challenge[1] + 0x39) ^ (challenge[2] >> 2) ^ (challenge[3] + 0x63);
    const u8 second_mix = (challenge[0] + 0x0b) ^ (challenge[1] >> 2) ^ (challenge[2] + 0x1b);
    std::array<u8, 2> expected{0x33, 0xed};
    for (u32 round = 0; round < 4; ++round) {
        expected[0] += expected[1] ^ first_mix;
        expected[1] += expected[0] ^ second_mix;
    }
    boot = response == expected ? boot_state::passed : boot_state::failed;
}

bool core::transfer(bool read, u8 command, u8 &data) {
    if (read) {
        switch (command) {
            case 0x04: data = av_pins & 7; return true;
            case 0x09: data = cpu_celsius; return true;
            case 0x0a: data = board_celsius; return true;
            case 0x10: data = fan_mode == 1 ? fan_speed : automatic_fan_speed; return true;
            case 0x0f: data = error_register; return true;
            case 0x03: data = tray_state; return true;
            // Retail P01 00BF..00C2 transmits then clears the reason latch.
            // Clearing this device latch is separate from PM20/PIC ack.
            case 0x11: data = interrupt_reasons; interrupt_reasons = 0; return true;
            case 0x1b: data = scratch; return true;
            case 0x1c: case 0x1d: case 0x1e: case 0x1f:
                data = challenge[command - 0x1c];
                return true;
            case 0x01: {
                constexpr u8 version[]{'P', '0', '1'};
                data = version[version_index];
                version_index = (version_index + 1) % 3;
                return true;
            }
            // P01 reads use different command numbers than report writes.
            case 0x14:
                if (!failures_written) return false;
                data = ram_failures;
                return true;
            case 0x15:
                if (!population_written) return false;
                data = ram_population;
                return true;
            default: return false;
        }
    }
    switch (command) {
        case 0x0b: audio_clamp_requested = data & 1; return true;
        case 0x05: fan_mode = data; return true;
        case 0x06: fan_speed = data; return true;
        case 0x07: led_mode = data; return true;
        case 0x08: led_sequence = data; return true;
        case 0x0c:
            if (data > 1) return false;
            tray_request = data ? tray_operation::close : tray_operation::open;
            return true;
        case 0x02:
            if (data != power_reset && data != power_cycle && data != power_off) return false;
            power_request = data;
            return true;
        case 0x0d:
            interrupt_reasons = 0;
            if ((data & os_eject_reset_release) && eject_reset_held) {
                eject_reset_held = false;
                power_request = power_reset;
            }
            return true;
        case 0x0e: error_register = data; return true;
        case 0x19:
            reset_on_eject = data;
            if (reset_on_eject) eject_reset_held = false;
            return true;
        case 0x1a: interrupt_enable = data; return true;
        case 0x1b: scratch = data; return true;
        case 0x20:
            response[0] = data;
            return true;
        case 0x21:
            response[1] = data;
            response_submitted = true;
            return true;
        case 0x01:
            if (data) return false;
            version_index = 0;
            return true;
        case 0x12:
            // P01 accepts population FF or 00, or 0F with failures F0.
            if (!population_written) return false;
            ram_failures = data;
            failures_written = ram_report_submitted = true;
            ram_report_passed = ram_population == 0xff || ram_population == 0 ||
                (ram_population == 0x0f && ram_failures == 0xf0);
            return true;
        case 0x13:
            ram_population = data;
            population_written = true;
            return true;
        default: return false;
    }
}
}
