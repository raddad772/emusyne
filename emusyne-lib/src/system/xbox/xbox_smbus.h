#pragma once
#include <array>
#include "helpers/int.h"
#include "component/timing/split_clock.h"
#include "xbox_eeprom.h"
#include "xbox_smc.h"

namespace XBOX {
struct core;

struct SMBUS {
    static constexpr u8 smc_address = 0x10, encoder_address = 0x45, thermal_address = 0x4c, eeprom_address = 0x54;
    explicit SMBUS(core *parent) : bus(parent) {}
    i32 decoded_bar(u16 port, u8 width) const;
    bool read(u16 port, u8 width, u32 &value) const;
    bool write(u16 port, u8 width, u32 value);
    bool irq_pending() const;
    void update_interrupt();
    void complete(u64 now);

    static constexpr u64 bit_ticks = TIMING::split_clock::board_hz / 100'000;
    core *bus;
    struct { std::array<u32, 3> bars{1, 1, 1}; u16 command{}; } pci;
    struct {
        u8 status{}, control{}, address{}, command{}, bar2_control{};
        u16 data{};
        bool bar2_written{}, pending{};
        u64 due{}, transactions{}, completed_at{}, address_at{};
        struct { u8 address{}, command{}, type{}; u16 data{}, port{}; } request;
    } io;
    // The Conexant CX25871 video encoder: a 256-byte register file. Register 06h counts the fields it has sent,
    // 0 to 3. AvSendTVEncoderOption's "guess field" gives its bit 0, and Direct3D's reset adds one to its own
    // count of vblanks where the two have the same parity: a flip waiting for the vblank passed over never ends.
    static constexpr u8 encoder_field = 0x06;
    struct { std::array<u8, 256> registers{}; } encoder;
    SMC::core smc;
    // The ADM1032 temperature monitor (not on 1.6 boards): local (board) and remote (CPU diode) temperatures in
    // degrees Celsius, as the SMC reports them, and the registers an LM90-compatible monitor keeps, at their
    // power-on values. Writes to the configuration, rate and limits are kept. Die revision chosen, not read from one.
    struct thermal_monitor {
        u8 configuration{}, conversion_rate{0x08}, local_high{0x55}, local_low{}, remote_high{0x55}, remote_low{},
            remote_high_fraction{}, remote_low_fraction{}, offset{}, offset_fraction{}, remote_therm{0x55},
            local_therm{0x55}, therm_hysteresis{0x0a}, consecutive_alert{0x01};
        static constexpr u8 manufacturer = 0x41, die_revision = 0x42;
        bool transfer(bool read, u8 command, u8 &data);
    } thermal;
    eeprom_device eeprom;
};
}
