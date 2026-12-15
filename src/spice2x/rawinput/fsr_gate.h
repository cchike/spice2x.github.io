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
    std::array<Lane, 8> lanes{};
    uint8_t mask = 0;

    // Return the player bits served by this handle. A partial side must stay
    // on RawInput because DirectHID takes ownership of the entire device.
    unsigned bind(const rawinput::Device &device) {
        *this = Gate{};
        unsigned players = 0;
        const unsigned starts[]{games::ddr::Buttons::P1_PANEL_UP, games::ddr::Buttons::P2_PANEL_UP};
        auto &buttons = games::ddr::get_buttons();
        for (unsigned side = 0; side < 2; ++side) {
            const unsigned before = lane_count;
            for (unsigned lane = 0; lane < 4; ++lane) {
                auto &primary = buttons.at(starts[side] + lane);
                Button *mapped = nullptr;
                auto inspect = [&](Button &button) {
                    if (button.getVKey() == INVALID_VKEY || device.name != button.getDeviceIdentifier()) {
                        return true;
                    }
                    if (mapped || button.getAnalogType() != BAT_NONE) {
                        return false;
                    }
                    mapped = &button;
                    return true;
                };
                if (!inspect(primary)) return 0;
                for (auto &alt : primary.getAlternatives()) {
                    if (!inspect(alt)) return 0;
                }
                if (!mapped) continue;

                auto &out = lanes[lane_count++];
                out.down_seconds = mapped->getDebounceDown();
                out.up_seconds = mapped->getDebounceUp();
                has_debounce |= out.down_seconds > 0 || out.up_seconds > 0;
                unsigned index = mapped->getVKey();
                const auto &groups = device.hidInfo->button_states;
                while (out.group < groups.size() && index >= groups[out.group].size()) {
                    index -= static_cast<unsigned>(groups[out.group++].size());
                }
                if (out.group == groups.size()) return 0;
                out.index = index;
            }
            if (lane_count == before) continue;
            if (lane_count - before != 4) return 0;
            players |= 1u << side;
        }
        return players;
    }

    // Immediately after the real decoder, with the device mutex held. Only the
    // binding evaluator used by mdxf_poll decides the published panel state.
    uint8_t after_decode(const rawinput::Device &device, double now_seconds) {
        const auto &hid = *device.hidInfo;
        uint8_t next_mask = 0;
        for (unsigned i = 0; i < lane_count; ++i) {
            const auto &lane = lanes[i];
            if (hid.button_states[lane.group][lane.index]) next_mask |= 1u << i;
        }
        uint8_t reason = first ? 1 : (next_mask != mask ? 2 : 0);
        mask = next_mask;
        first = false;
        if (has_debounce && (reason || pending)) {
            uint8_t still_pending = 0;
            for (unsigned i = 0; i < lane_count; ++i) {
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
    unsigned lane_count = 0;
    bool first = true;
    bool has_debounce = false;
    uint8_t pending = 0;
};

} // namespace fsr_gate
