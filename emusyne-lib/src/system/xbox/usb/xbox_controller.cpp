#include "xbox_controller.h"
#include "system/xbox/xbox_bus.h"
#include <cstdio>

namespace XBOX::USB {
controller::controller(u32 instance, bool light_gun) {
    if (light_gun) {
        hid.init(HID_LIGHTGUN, false, false, true, false);
        hid.id = instance;
        pad.kind = gamepad::variant::light_gun;
        pad.gun = &hid.lightgun;
        hub.owner = this;
        hub.attach(1, &pad);
        slot_ports = {expansion_slot{this, 0}, expansion_slot{this, 1}};
        return;
    }
    hid.init(HID_CONTROLLER, false, false, true, true);
    std::snprintf(hid.controller.name, sizeof hid.controller.name, "Xbox Controller");
    hid.id = instance;
    auto *controls = &hid.controller;
    pio_new_button(controls, "up", DBCID_co_up);
    pio_new_button(controls, "down", DBCID_co_down);
    pio_new_button(controls, "left", DBCID_co_left);
    pio_new_button(controls, "right", DBCID_co_right);
    pio_new_button(controls, "start", DBCID_co_start);
    pio_new_button(controls, "back", DBCID_co_select);
    pio_new_button(controls, "left_stick", DBCID_co_stick_left);
    pio_new_button(controls, "right_stick", DBCID_co_stick_right);
    pio_new_button(controls, "a", DBCID_co_face_south);
    pio_new_button(controls, "b", DBCID_co_face_east);
    pio_new_button(controls, "x", DBCID_co_face_west);
    pio_new_button(controls, "y", DBCID_co_face_north);
    pio_new_button(controls, "black", DBCID_co_fire6);
    pio_new_button(controls, "white", DBCID_co_fire5);
    for (const char *name : {"left_stick_x", "left_stick_y", "right_stick_x", "right_stick_y", "left_trigger", "right_trigger"}) {
        auto &axis = controls->analog_axes.emplace_back();
        std::snprintf(axis.name, sizeof axis.name, "%s", name);
        axis.id = static_cast<u32>(controls->analog_axes.size() - 1);
        axis.max = 65535;
        axis.neutral = axis.id < 4 ? 32768 : 0;
        axis.value = axis.physical_value = axis.virtual_value = axis.neutral;
    }
    pio_bind_buttons(*controls, pad.buttons, {"up", "down", "left", "right", "start", "back", "left_stick", "right_stick",
                                     "a", "b", "x", "y", "black", "white"});
    for (auto &axis : controls->analog_axes) pad.axes.push_back(&axis);
    pad.host = controls;
    hub.owner = this;
    hub.attach(1, &pad);
    slot_ports = {expansion_slot{this, 0}, expansion_slot{this, 1}};
}

void controller::slot_hub::start_of_frame() {
    if (owner) owner->refresh_slots();
    hub::start_of_frame();
}

void controller::refresh_slots() {
    for (u8 n = 0; n < 2; ++n) {
        ::USB::device *present = slots[n] && slots[n]->mounted() ? static_cast<::USB::device *>(slots[n])
                                 : voices[n] && voices[n]->voice.enabled ? voices[n] : nullptr;
        if (hub.ports[n + 1].attached == present) continue;
        // A device leaving its slot is a removal the game sees (a microphone game says its microphone is gone).
        if (hub.ports[n + 1].attached)
            std::fprintf(stderr, "[xbox-usb] controller %u slot %c: its device is out (the game sees it removed)\n",
                         console_port ? console_port : 1u, n ? 'B' : 'A');
        hub.attach(static_cast<u8>(n + 2), present);
    }
}

void controller::name_slots() {
    for (u8 n = 0; n < 2; ++n) {
        if (voices[n])
            std::snprintf(voices[n]->voice.voice.label, sizeof voices[n]->voice.voice.label, "%s %u%c",
                          voices[n]->kind == communicator::variant::karaoke ? "Xbox Karaoke Microphone" : "Xbox Communicator",
                          console_port ? console_port : 1u, n ? 'B' : 'A');
        if (!slots[n]) continue;
        auto &storage = slots[n]->storage.removable_storage;
        std::snprintf(storage.slot_id, sizeof storage.slot_id, "%u%c", console_port ? console_port : 1u, n ? 'B' : 'A');
    }
}

namespace {
constexpr endpoint_operations usb_operations{};
bool attach(void *object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(object);
    if (endpoint.operations == &steel_battalion_operations) {
        auto *steel = static_cast<steel_battalion *>(endpoint.object);
        if (!port || !port->board || !steel) return false;
        auto &hub = port->board->internal_hub;
        if (hub.ports[port->hub_port - 1].attached) return false;
        hub.attach(port->hub_port, steel);
        steel->hid.connected = steel->hid.enabled = true;
        port->steel = steel;
        return true;
    }
    auto *plugged = static_cast<controller *>(endpoint.object);
    if (!port || !port->board || !plugged || endpoint.operations != &usb_operations) return false;
    auto &hub = port->board->internal_hub;
    if (hub.ports[port->hub_port - 1].attached) return false;
    hub.attach(port->hub_port, &plugged->hub);
    plugged->hid.connected = plugged->hid.enabled = true;
    plugged->console_port = static_cast<u8>(port - port->board->controller_ports.data() + 1);
    plugged->name_slots();
    port->plugged = plugged;
    return true;
}

void detach(void *object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(object);
    if (endpoint.operations == &steel_battalion_operations) {
        auto *steel = static_cast<steel_battalion *>(endpoint.object);
        if (!port || !port->board || port->steel != steel) return;
        auto &hub = port->board->internal_hub;
        if (hub.ports[port->hub_port - 1].attached == steel) hub.attach(port->hub_port, nullptr);
        steel->hid.connected = steel->hid.enabled = false;
        port->steel = nullptr;
        return;
    }
    auto *plugged = static_cast<controller *>(endpoint.object);
    if (!port || !port->board || !plugged) return;
    auto &hub = port->board->internal_hub;
    if (hub.ports[port->hub_port - 1].attached != &plugged->hub) return;
    hub.attach(port->hub_port, nullptr);
    plugged->hid.connected = plugged->hid.enabled = false;
    plugged->console_port = 0;
    port->plugged = nullptr;
}

bool attach_unit(void *object, const attachment_endpoint_binding &endpoint) {
    auto *slot = static_cast<expansion_slot *>(object);
    if (endpoint.operations == &communicator_operations) {
        auto *voice = static_cast<communicator *>(endpoint.object);
        if (!slot || !slot->owner || !voice || slot->owner->slots[slot->index] || slot->owner->voices[slot->index])
            return false;
        slot->owner->voices[slot->index] = voice;
        voice->voice.connected = voice->voice.enabled = true;
        slot->owner->name_slots();
        slot->owner->refresh_slots();
        return true;
    }
    auto *unit = static_cast<memory_unit *>(endpoint.object);
    if (!slot || !slot->owner || !unit || endpoint.operations != &memory_unit_operations || slot->owner->slots[slot->index] ||
        slot->owner->voices[slot->index]) return false;
    slot->owner->slots[slot->index] = unit;
    unit->storage.connected = unit->storage.enabled = true;
    slot->owner->name_slots();
    slot->owner->refresh_slots();
    return true;
}

void detach_unit(void *object, const attachment_endpoint_binding &endpoint) {
    auto *slot = static_cast<expansion_slot *>(object);
    if (endpoint.operations == &communicator_operations) {
        auto *voice = static_cast<communicator *>(endpoint.object);
        if (!slot || !slot->owner || slot->owner->voices[slot->index] != voice) return;
        slot->owner->voices[slot->index] = nullptr;
        voice->voice.connected = voice->voice.enabled = false;
        slot->owner->refresh_slots();
        return;
    }
    auto *unit = static_cast<memory_unit *>(endpoint.object);
    if (!slot || !slot->owner || slot->owner->slots[slot->index] != unit) return;
    slot->owner->slots[slot->index] = nullptr;
    unit->storage.connected = unit->storage.enabled = false;
    slot->owner->refresh_slots();
}
}

attachment_port_binding bind_controller_port(void *console, catalog_id port_id) {
    static constexpr attachment_port_operations operations{.attach = attach, .detach = detach};
    auto *board = static_cast<XBOX::core *>(console);
    for (u32 n = 0; n < board->controller_ports.size(); ++n)
        if (port_id.value == core::controller_port_ids[n]) return {.object = &board->controller_ports[n], .operations = &operations};
    return {};
}

namespace DEVICE {
void *create_controller(void *, device_instance_id instance_id) {
    return new controller(static_cast<u32>(instance_id));
}

void *create_light_gun(void *, device_instance_id instance_id) {
    return new controller(static_cast<u32>(instance_id), true);
}

void release_controller(void *, void *device) {
    delete static_cast<controller *>(device);
}

void power_on_controller(void *device) {
    auto &pad_device = *static_cast<controller *>(device);
    pad_device.hid.enabled = pad_device.hid.connected;
}

void power_off_controller(void *device) {
    auto &pad_device = *static_cast<controller *>(device);
    pad_device.hub.bus_reset();
    pad_device.hid.enabled = false;
}

attachment_endpoint_binding bind_controller_endpoint(void *device) {
    return {.object = device, .operations = &usb_operations};
}

attachment_port_binding bind_controller_slot(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{.attach = attach_unit, .detach = detach_unit};
    auto &pad_device = *static_cast<controller *>(device);
    expansion_slot *slot = port_id == catalog_id{"slot.1"} ? &pad_device.slot_ports[0] : port_id == catalog_id{"slot.2"} ? &pad_device.slot_ports[1] : nullptr;
    return {.object = slot, .operations = slot ? &operations : nullptr};
}

void *bind_controller_hid(void *device) {
    return &static_cast<controller *>(device)->hid;
}
}
}
