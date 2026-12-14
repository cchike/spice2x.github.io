#pragma once

#include <cstdint>
#include <string>

namespace fsr_gate { struct Gate; }
namespace rawinput { struct Device; }

namespace fsr_session {
    bool configure_from_environment();
    bool configure(const std::string &mode, const std::string &path);
    bool enabled();
    bool direct();
    bool selective();
    int64_t now();
    bool begin(const std::string &device, uint32_t bytes, const fsr_gate::Gate &gate);
    void initial_edges(const rawinput::Device &device, const fsr_gate::Gate &gate);
    uint32_t report(int64_t entered, int64_t available, const uint8_t *data,
            uint32_t bytes, uint32_t batch_index, uint32_t batch_count, uint8_t reason, uint8_t mask,
            double input_seconds, double gate_seconds);
    void after_report();
    void poll_source(bool external);
    void changed_row(int node, unsigned source, uint16_t previous, uint16_t current, uint64_t tick);
    void failure(const char *message);
    void finish();
}
