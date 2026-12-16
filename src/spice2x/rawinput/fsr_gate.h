#pragma once

#include <array>
#include <cstdint>

#include "cfg/button.h"
#include "games/ddr/io.h"
#include "rawinput/device.h"

namespace fsr_gate {

// Cache a panel's HID location and debounce times
struct Lane {
    double down_seconds = 0;
    double up_seconds = 0;
    unsigned group = 0;
    unsigned index = 0;
};

// Track four digital panels for one side
struct Gate {
    std::array<Lane, 4> lanes{};
    uint8_t mask = 0;

    // Resolve four digital bindings for this side
    bool bind(const rawinput::Device &device, unsigned player) {
        // Clear the previous candidate's cached bindings
        *this = Gate{};
        const unsigned starts[]{games::ddr::Buttons::P1_PANEL_UP, games::ddr::Buttons::P2_PANEL_UP};
        auto &buttons = games::ddr::get_buttons();

        // Reject a joystick shared by both sides
        for (unsigned side = 0; side < 2; ++side) {
            for (unsigned lane = 0; lane < lanes.size(); ++lane) {
                auto &primary = buttons.at(starts[side] + lane);
                Button *mapped = nullptr;

                // Check primary and alternate bindings
                auto inspect = [&](Button &button) {
                    // Ignore unbound inputs and other devices
                    if (button.getVKey() == INVALID_VKEY || device.name != button.getDeviceIdentifier()) {
                        return true;
                    }

                    // Reject the other side, duplicates and analog bindings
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

                // Require all four panels on the selected side
                if (side != player) continue;
                if (!mapped) return false;

                // Cache both debounce intervals in seconds
                auto &out = lanes[lane];
                out.down_seconds = mapped->getDebounceDown();
                out.up_seconds = mapped->getDebounceUp();
                has_debounce |= out.down_seconds > 0 || out.up_seconds > 0;

                // Convert the flat button number to group and index
                unsigned index = mapped->getVKey();
                const auto &groups = device.hidInfo->button_states;
                while (out.group < groups.size() && index >= groups[out.group].size()) {
                    index -= static_cast<unsigned>(groups[out.group++].size());
                }

                // Reject buttons outside the HID descriptor
                if (out.group == groups.size()) return false;
                out.index = index;
            }
        }
        return true;
    }

    // Check the decoded buttons while the device is locked
    // 0 = skip MDXF, 1 = first report, 2 = change, 3 = debounce expiry
    uint8_t after_decode(const rawinput::Device &device, double now_seconds) {
        const auto &hid = *device.hidInfo;

        // Pack Up, Down, Left and Right into bits 0-3
        uint8_t next_mask = 0;
        for (unsigned i = 0; i < lanes.size(); ++i) {
            const auto &lane = lanes[i];
            if (hid.button_states[lane.group][lane.index]) next_mask |= 1u << i;
        }

        // Poll on startup or a raw panel change
        uint8_t reason = first ? 1 : (next_mask != mask ? 2 : 0);
        mask = next_mask;
        first = false;

        // Recheck deadlines only on change, startup or while pending
        if (has_debounce && (reason || pending)) {
            uint8_t still_pending = 0;
            for (unsigned i = 0; i < lanes.size(); ++i) {
                const auto &lane = lanes[i];
                const bool pressed = (mask & (1u << i)) != 0;

                // Check Debounce Down for ON and Debounce Up for OFF
                // button_down records releases and button_up records presses
                const double interval = pressed ? lane.down_seconds : lane.up_seconds;
                const auto &times = pressed ? hid.button_down : hid.button_up;
                // Keep the same strict cutoff as getState()
                if (interval > 0 && now_seconds - times[lane.group][lane.index] < interval) {
                    still_pending |= 1u << i;
                }
            }

            // Poll once if a deadline clears without a raw change
            if (!reason && (pending & ~still_pending)) reason = 3;
            pending = still_pending;
        }
        return reason;
    }

private:
    bool first = true;
    bool has_debounce = false;

    // Track one pending deadline per panel bit
    uint8_t pending = 0;
};

} // namespace fsr_gate
