#pragma once

#include <array>
#include <cmath>
#include <cstdint>

#include "cfg/button.h"
#include "games/ddr/io.h"
#include "rawinput/device.h"

namespace fsr_gate {

struct Lane {
    unsigned vkey = 0;
    bool inverted = false;
    double down_seconds = 0;
    double up_seconds = 0;
    unsigned group = 0;
    unsigned index = 0;
};

struct Gate {
    std::array<Lane, 4> lanes{};
    uint8_t mask = 0;
    const char *error = nullptr;

    // Called on selection/reconnection, after the DDR button configuration is live.
    bool bind(const rawinput::Device &device, unsigned player = 0) {
        *this = Gate{};
        if (player > 1 || device.type != rawinput::HID || !device.hidInfo) {
            error = "invalid FSR player or HID device";
            return false;
        }
        const unsigned starts[]{games::ddr::Buttons::P1_PANEL_UP, games::ddr::Buttons::P2_PANEL_UP};
        auto &buttons = games::ddr::get_buttons();
        for (unsigned side = 0; side < 2; ++side) {
            for (unsigned lane = 0; lane < lanes.size(); ++lane) {
                auto &primary = buttons.at(starts[side] + lane);
                unsigned matches = 0;
                auto inspect = [&](Button &b) {
                    if (b.override_enabled) {
                        error = "disable the DDR panel binding override for this capture";
                        return false;
                    }
                    if (b.getVKey() == INVALID_VKEY) return true;
                    if (device.name != b.getDeviceIdentifier()) {
                        if (b.getDebounceUp() > 0 || b.getDebounceDown() > 0) {
                            error = "non-captured panel binding has timed debounce; its expiry cannot be attributed to this board";
                            return false;
                        }
                        return true;
                    }
                    if (side != player || b.getAnalogType() != BAT_NONE || matches != 0) {
                        error = "capture needs one digital FSR binding per lane on one player";
                        return false;
                    }
                    auto &out = lanes[lane];
                    out.vkey = b.getVKey();
                    out.inverted = b.getInvert();
                    out.down_seconds = b.getDebounceDown();
                    out.up_seconds = b.getDebounceUp();
                    if (!std::isfinite(out.down_seconds) || !std::isfinite(out.up_seconds)) {
                        error = "non-finite panel debounce setting";
                        return false;
                    }
                    has_debounce |= out.down_seconds > 0 || out.up_seconds > 0;
                    unsigned index = out.vkey;
                    const auto &groups = device.hidInfo->button_states;
                    for (unsigned group = 0; group < groups.size(); ++group) {
                        if (index < groups[group].size()) {
                            out.group = group;
                            out.index = index;
                            ++matches;
                            return true;
                        }
                        index -= static_cast<unsigned>(groups[group].size());
                    }
                    error = "configured panel HID button index is outside the descriptor";
                    return false;
                };
                if (!inspect(primary)) return false;
                for (auto &alt : primary.getAlternatives()) {
                    if (!inspect(alt)) return false;
                }
                if (side == player && matches != 1) {
                    error = "four DDR panel lanes are not bound to this FSR device";
                    return false;
                }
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
