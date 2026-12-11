#include "xbox_bus.h"

namespace XBOX {
bool SMBUS::irq_pending() const {
    // Host completion and every terminal error share HCYC_EN. Busy is not
    // an interrupt source. The MCPX routes this level separately from SCI.
    return (io.control & 0x10) && (io.status & 0x37);
}

void SMBUS::update_interrupt() {
    bus->lpc.set_device_irq(irq_source::smbus, irq_pending());
}

i32 SMBUS::decoded_bar(u16 port, u8 width) const {
    if (!(pci.command & 1) || !width) return -1;
    for (u32 n = 0; n < 3; ++n) {
        const u32 base = pci.bars[n] & ~1u, size = n == 2 ? 32 : 16;
        if (port >= base && static_cast<u64>(port) + width <= static_cast<u64>(base) + size) return n;
    }
    return -1;
}

bool SMBUS::read(u16 port, u8 width, u32 &value) const {
    const i32 region = decoded_bar(port, width);
    if (region < 1) return false;
    const u32 offset = port - (pci.bars[region] & ~1u);
    if (region == 2) {
        if (offset || width != 1 || !io.bar2_written) return false;
        value = io.bar2_control;
        return true;
    }
    if (width != 1 && width != 2) return false;
    switch (offset) {
        case 0: value = io.status; return true;
        case 1: if (width != 1) return false; value = 0; return true;
        case 2: value = io.control; return true;
        case 3: if (width != 1) return false; value = 0; return true;
        case 4: value = io.address; return true;
        case 5: if (width != 1) return false; value = 0; return true;
        case 6: value = width == 1 ? io.data & 255 : io.data; return true;
        case 7: if (width != 1) return false; value = io.data >> 8; return true;
        case 8: if (width != 1) return false; value = io.command; return true;
        default: return false;
    }
}

bool SMBUS::write(u16 port, u8 width, u32 value) {
    const i32 region = decoded_bar(port, width);
    if (region < 1) return false;
    const u32 offset = port - (pci.bars[region] & ~1u);
    if (region == 2) {
        // Observed firmware write and real 1.3 readback; clock meaning unknown.
        if (offset || width != 1 || value != 0x70) return false;
        io.bar2_control = value;
        io.bar2_written = true;
        return true;
    }
    if (width != 1 && width != 2) return false;
    switch (offset) {
        case 0: io.status &= ~(value & 0x37); update_interrupt(); return true;
        case 1: return width == 1 && value == 0;
        case 2: {
            // START and ABORT are commands; cycle type and interrupt enable retain their value.
            if (value & ~0x3fu || (value & 7) > 3) return false;
            if (value & 0x20) {
                if (io.pending) {
                    io.pending = false;
                    io.status = (io.status & ~8u) | 1;
                }
                io.control = value & 0x17;
                update_interrupt();
                return true;
            }
            if ((value & 8) && !io.pending && (io.address >> 1) >= 0x78) return false;
            io.control = value & 0x17;
            update_interrupt();
            if (!(value & 8) || io.pending) return true;
            io.request = {io.address, io.command, static_cast<u8>(value & 7), io.data, port};
            io.pending = true;
            io.status |= 8;
            // Address/command/data bytes plus ACK bits; START/STOP allowance.
            const u32 type = value & 7;
            const u32 bytes = type == 0 ? 1 : type == 1 ? 2 : (io.address & 1)                      ? type + 2 : type + 1;
            const u64 start = bus->now();
            io.address_at = start + 10 * bit_ticks; // START + address/ACK
            io.due = start + (bytes * 9 + 2) * bit_ticks;
            bus->schedule_deadline(io.due);
            bus->cpu.refresh_scheduler_deadline();
            return true;
        }
        case 3: return width == 1 && value == 0;
        case 4: if (value > 255) return false; io.address = value; return true;
        case 5: return width == 1 && value == 0;
        case 6: io.data = width == 1 ? (io.data & 0xff00) | (value & 255) : value; return true;
        case 7: if (width != 1) return false; io.data = (io.data & 255) | ((value & 255) << 8); return true;
        case 8: if (width != 1) return false; io.command = value; return true;
        default: return false;
    }
}

bool SMBUS::thermal_monitor::transfer(bool read, u8 command, u8 &data) {
    if (read) {
        switch (command) {
            case 0x00: data = SMC::core::board_celsius; return true;
            case 0x01: data = SMC::core::cpu_celsius; return true;
            case 0x02: data = 0; return true; // status: no limit crossed, the diode connected
            case 0x03: data = configuration; return true;
            case 0x04: data = conversion_rate; return true;
            case 0x05: data = local_high; return true;
            case 0x06: data = local_low; return true;
            case 0x07: data = remote_high; return true;
            case 0x08: data = remote_low; return true;
            case 0x10: data = 0; return true; // the remote temperature's fraction
            case 0x11: data = offset; return true;
            case 0x12: data = offset_fraction; return true;
            case 0x13: data = remote_high_fraction; return true;
            case 0x14: data = remote_low_fraction; return true;
            case 0x19: data = remote_therm; return true;
            case 0x20: data = local_therm; return true;
            case 0x21: data = therm_hysteresis; return true;
            case 0x22: data = consecutive_alert; return true;
            case 0xfe: data = manufacturer; return true;
            case 0xff: data = die_revision; return true;
            default: return false;
        }
    }
    switch (command) {
        case 0x09: configuration = data; return true;
        case 0x0a: conversion_rate = data; return true;
        case 0x0b: local_high = data; return true;
        case 0x0c: local_low = data; return true;
        case 0x0d: remote_high = data; return true;
        case 0x0e: remote_low = data; return true;
        case 0x0f: return true; // one-shot conversion
        case 0x11: offset = data; return true;
        case 0x12: offset_fraction = data; return true;
        case 0x13: remote_high_fraction = data; return true;
        case 0x14: remote_low_fraction = data; return true;
        case 0x19: remote_therm = data; return true;
        case 0x20: local_therm = data; return true;
        case 0x21: therm_hysteresis = data; return true;
        case 0x22: consecutive_alert = data; return true;
        default: return false;
    }
}

void SMBUS::complete(u64 now) {
    if (!io.pending || now < io.due) return;
    const auto &request = io.request;
    const u8 slave = request.address >> 1;
    if (slave == smc_address && request.type == 2) {
        u8 data = request.data;
        smc.tray_state = smc.tray_open ? SMC::core::tray_opened :
            bus->ata.optical.present() ? SMC::core::tray_loaded : SMC::core::tray_empty;
        if (smc.transfer(request.address & 1, request.command, data)) {
            if (request.address & 1) io.data = (io.data & 0xff00) | data;
            io.pending = false;
            io.status = (io.status & ~8u) | 0x10;
            io.completed_at = now;
            ++io.transactions;
            update_interrupt();
            if (smc.tray_request != SMC::core::tray_operation::none) {
                bus->move_tray(smc.tray_request == SMC::core::tray_operation::open);
                smc.tray_request = SMC::core::tray_operation::none;
            }
            return;
        }
    }
    if (slave == encoder_address && request.type == 2) {
        if (request.address & 1) {
            u8 value = encoder.registers[request.command];
            if (request.command == encoder_field) value = (value & ~3u) | (bus->gpu.vblank_count() & 3);
            io.data = (io.data & 0xff00) | value;
        }
        else {
            encoder.registers[request.command] = request.data;
            bus->encoder_written(request.command);
        }
        io.pending = false;
        io.status = (io.status & ~8u) | 0x10;
        io.completed_at = now;
        ++io.transactions;
        update_interrupt();
        return;
    }
    if (slave == eeprom_address) {
        u16 data = request.data;
        const auto result = eeprom.transfer(request.address & 1, request.type, request.command, data, io.address_at, io.due);
        bus->publish_eeprom();
        if (result != eeprom_device::result::unavailable) {
            if ((request.address & 1) && result == eeprom_device::result::ack) io.data = data;
            io.pending = false;
            io.status = (io.status & ~8u) | (result == eeprom_device::result::ack ? 0x10 : 4);
            io.completed_at = now;
            ++io.transactions;
            update_interrupt();
            return;
        }
    }
    if (slave == thermal_address && request.type == 2) {
        u8 data = static_cast<u8>(request.data);
        if (thermal.transfer(request.address & 1, request.command, data)) {
            if (request.address & 1) io.data = (io.data & 0xff00) | data;
            io.pending = false;
            io.status = (io.status & ~8u) | 0x10;
            io.completed_at = now;
            ++io.transactions;
            update_interrupt();
            return;
        }
    }
    // These components exist on this board.
    if (slave == smc_address || slave == thermal_address || slave == eeprom_address) {
        bus->fail(access_kind::device_transfer, request.port, 8 | request.type, 1);
        return;
    }
    io.pending = false;
    io.status = (io.status & ~8u) | 4; // absent slave: no ACK
    io.completed_at = now;
    ++io.transactions;
    update_interrupt();
}
}
