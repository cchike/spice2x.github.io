#pragma once

#include <array>
#include <cstdint>

#include "cfg/button.h"
#include "games/ddr/io.h"
#include "rawinput/device.h"

namespace fsr_gate {

struct Lane {
    double down_seconds = 0;
    double up_seconds = 0;
    unsigned group = 0;
    unsigned index = 0;
};

struct Gate {
    std::array<Lane, 4> lanes{};
    uint8_t mask = 0;

    // One physical joystick per player. Resolve group offsets only on selection.
    bool bind(const rawinput::Device &device, unsigned player) {
        *this = Gate{};
        const unsigned starts[]{games::ddr::Buttons::P1_PANEL_UP, games::ddr::Buttons::P2_PANEL_UP};
        auto &buttons = games::ddr::get_buttons();
        for (unsigned side = 0; side < 2; ++side) {
            for (unsigned lane = 0; lane < lanes.size(); ++lane) {
                auto &primary = buttons.at(starts[side] + lane);
                Button *mapped = nullptr;
                auto inspect = [&](Button &button) {
                    if (button.getVKey() == INVALID_VKEY || device.name != button.getDeviceIdentifier()) {
                        return true;
                    }
                    if (side != player || mapped || button.getAnalogType() != BAT_NONE) {
                        return false;
                    }
                    mapped = &button;
                    return true;
                };
                if (!inspect(primary)) return false;
                for (auto &alt : primary.getAlternatives()) {
                    if (!inspect(alt)) return false;
                }
                if (side != player) continue;
                if (!mapped) return false;

                auto &out = lanes[lane];
                out.down_seconds = mapped->getDebounceDown();
                out.up_seconds = mapped->getDebounceUp();
                has_debounce |= out.down_seconds > 0 || out.up_seconds > 0;
                unsigned index = mapped->getVKey();
                const auto &groups = device.hidInfo->button_states;
                while (out.group < groups.size() && index >= groups[out.group].size()) {
                    index -= static_cast<unsigned>(groups[out.group++].size());
                }
                if (out.group == groups.size()) return false;
                out.index = index;
            }
        }
        return true;
    }

    // Immediately after the real decoder, with the device mutex held. Only the
    // binding evaluator used by mdxf_poll decides the published panel state.
    uint8_t after_decode(const rawinput::Device &device, double now_seconds) {
        const auto &hid = *device.hidInfo;
        uint8_t next_mask = 0;
        for (unsigned i = 0; i < lanes.size(); ++i) {
            const auto &lane = lanes[i];
            if (hid.button_states[lane.group][lane.index]) next_mask |= 1u << i;
        }
        uint8_t reason = first ? 1 : (next_mask != mask ? 2 : 0);
        mask = next_mask;
        first = false;
        if (has_debounce && (reason || pending)) {
            uint8_t still_pending = 0;
            for (unsigned i = 0; i < lanes.size(); ++i) {
                const auto &lane = lanes[i];
                const bool pressed = (mask & (1u << i)) != 0;
                const double interval = pressed ? lane.down_seconds : lane.up_seconds;
                const auto &times = pressed ? hid.button_down : hid.button_up;
                // Match cfg/api.cpp's subtraction and strict inequality, even
                // at a representable boundary. Check each pending lane separately.
                if (interval > 0 && now_seconds - times[lane.group][lane.index] < interval) {
                    still_pending |= 1u << i;
                }
            }
            if (!reason && (pending & ~still_pending)) reason = 3;
            pending = still_pending;
        }
        return reason;
    }

private:
    bool first = true;
    bool has_debounce = false;
    uint8_t pending = 0;
};

} // namespace fsr_gate
