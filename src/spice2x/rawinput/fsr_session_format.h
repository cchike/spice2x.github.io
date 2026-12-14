#pragma once

#include <cstddef>
#include <cstdint>

namespace fsr_session {
constexpr uint32_t magic = 0x54525346; // FSRT
constexpr uint32_t version = 1;
constexpr uint32_t max_reports = 600000, max_rows = 32768, max_cpu = 2048;
constexpr std::size_t max_payload = 40;

enum Status : uint32_t { preparing, recording, complete, invalid };
enum Error : uint32_t { acquisition = 1, report_overflow = 2, row_overflow = 4, cpu_error = 8 };

struct Binding {
    uint32_t vkey, inverted;
    double down_seconds, up_seconds;
};

struct Header {
    uint32_t signature, format, header_bytes, mode, state;
    uint32_t reports, rows, samples, selected_p1_rows, errors;
    uint32_t report_bytes, row_bytes, sample_bytes, report_capacity, row_capacity, sample_capacity;
    uint32_t payload_bytes, thread_id, process_id, buffer_fill_mode;
    int64_t frequency, start, end;
    uint32_t calls, skipped, other_external_calls, thread_priority;
    Binding bindings[4];
    char device[512], error_text[192], build[64];
    double first_up_seconds[4], first_down_seconds[4];
};

struct Report {
    int64_t entered, available, policy_done, finished;
    uint32_t batch_index, batch_count;
    uint8_t reason, mask, called, reserved;
    uint8_t payload[max_payload];
    double input_seconds, gate_seconds;
};

struct Row {
    int64_t written;
    uint64_t game_tick;
    uint32_t report; // 1-based selected board ordinal; 0 for other sources
    uint16_t old_mask, new_mask;
    uint32_t node, source; // existing MDXFPollSource enum
};

struct CpuSample {
    int64_t at;
    uint64_t kernel_100ns, user_100ns;
    uint32_t reports, calls, skipped, other_external_calls;
};

struct Trace {
    Header header;
    Report reports[max_reports];
    Row rows[max_rows];
    CpuSample cpu[max_cpu];
};
static_assert(sizeof(Binding) == 24 && sizeof(Header) == 1048);
static_assert(sizeof(Report) == 104 && sizeof(Row) == 32 && sizeof(CpuSample) == 40);
}
