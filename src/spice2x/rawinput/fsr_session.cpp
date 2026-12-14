#include "fsr_session.h"
#include "fsr_session_format.h"
#include "fsr_gate.h"
#include "acio/mdxf/mdxf.h"
#include "util/logging.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shellapi.h>

namespace fsr_session {
namespace {
uint32_t mode_id = 0;
std::wstring output_path;
Trace *view = nullptr;
std::atomic<bool> live{false};
std::mutex row_mutex;
thread_local uint32_t current_report = 0;
int64_t next_cpu = 0;
bool opened = false;
const char *modes[] = {"", "raw-all", "direct-all", "direct-selective", "raw-selective"};

void set_error(uint32_t flag, const char *message) {
    // Caller holds row_mutex or is initializing the trace.
    if (!view->header.errors) {
        strncpy_s(view->header.error_text, sizeof(view->header.error_text), message, _TRUNCATE);
    }
    view->header.errors |= flag;
    view->header.state = invalid;
    live.store(false);
}

bool create_trace() {
    if (opened) return view != nullptr;
    opened = true;
    HANDLE file = CreateFileW(output_path.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        log_warning("fsr-session", "Could not create trace file ({})", GetLastError());
        return false;
    }
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof(Trace), nullptr);
    if (mapping) {
        view = static_cast<Trace *>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Trace)));
        CloseHandle(mapping);
    }
    CloseHandle(file);
    if (!view) {
        log_warning("fsr-session", "Could not map trace file");
        return false;
    }
    auto &h = view->header;
    h.signature = magic;
    h.format = version;
    h.header_bytes = sizeof(Header);
    h.mode = mode_id;
    h.report_bytes = sizeof(Report);
    h.row_bytes = sizeof(Row);
    h.sample_bytes = sizeof(CpuSample);
    h.report_capacity = max_reports;
    h.row_capacity = max_rows;
    h.sample_capacity = max_cpu;
    h.thread_id = GetCurrentThreadId();
    h.process_id = GetCurrentProcessId();
    h.thread_priority = static_cast<uint32_t>(GetThreadPriority(GetCurrentThread()));
    h.buffer_fill_mode = static_cast<uint32_t>(acio::MDXF_BUFFER_FILL_MODE);
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    h.frequency = frequency.QuadPart;
    strcpy_s(h.build, "9ec142bb/fsrt1 " __DATE__ " " __TIME__);
    return true;
}

uint64_t filetime_ticks(FILETIME value) {
    return (static_cast<uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}

bool cpu_sample(int64_t at) {
    auto &h = view->header;
    FILETIME creation, exit_time, kernel, user;
    if (h.samples == max_cpu ||
            !GetThreadTimes(GetCurrentThread(), &creation, &exit_time, &kernel, &user)) {
        return false;
    }
    auto &s = view->cpu[h.samples++];
    s = {at, filetime_ticks(kernel), filetime_ticks(user),
            h.reports, h.calls, h.skipped, h.other_external_calls};
    next_cpu = at + h.frequency;
    return true;
}
}

static bool select_mode(const std::string &mode, const std::wstring &path) {
    if (path.empty()) return false;
    for (uint32_t i = 1; i <= 4; ++i) {
        if (mode == modes[i]) {
            mode_id = i;
            output_path = path;
            log_info("fsr-session", "Same-thread cabinet capture: {}", mode);
            return true;
        }
    }
    return false;
}

bool configure_from_environment() {
    const char *mode = std::getenv("SPICE_FSRT_MODE");
    const wchar_t *path = _wgetenv(L"SPICE_FSRT_OUTPUT");
    if (!mode && !path) return true; // Ordinary double-click startup.
    return mode && path && select_mode(mode, path);
}

bool configure(const std::string &mode, const std::string &path) {
    if (path.empty()) return false;
    // Manual command-line captures retain the original Unicode path.
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    std::wstring filename;
    for (int i = 1; i + 1 < argc; ++i) {
        if (!_wcsicmp(argv[i], L"-fsrout")) filename = argv[i + 1];
    }
    LocalFree(argv);
    return select_mode(mode, filename);
}

bool enabled() { return mode_id != 0; }
bool direct() { return mode_id == 2 || mode_id == 3; }
bool selective() { return mode_id == 3 || mode_id == 4; }

int64_t now() {
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    return qpc.QuadPart;
}

bool begin(const std::string &device, uint32_t bytes, const fsr_gate::Gate &gate) {
    if (!enabled() || opened || !create_trace()) return false;
    auto &h = view->header;
    if (!bytes || bytes > max_payload || device.size() >= sizeof(h.device)) {
        set_error(acquisition, "HID report or device identity exceeds trace format");
        return false;
    }
    h.payload_bytes = bytes;
    strcpy_s(h.device, device.c_str());
    for (unsigned i = 0; i < gate.lanes.size(); ++i) {
        const auto &lane = gate.lanes[i];
        h.bindings[i] = {lane.vkey, lane.inverted, lane.down_seconds, lane.up_seconds};
    }
    h.start = now();
    if (!cpu_sample(h.start)) {
        set_error(cpu_error, "Could not sample input thread CPU time");
        return false;
    }
    h.state = recording;
    live.store(true);
    return true;
}

void initial_edges(const rawinput::Device &device, const fsr_gate::Gate &gate) {
    if (!live.load(std::memory_order_acquire)) return;
    for (unsigned i = 0; i < gate.lanes.size(); ++i) {
        const auto &lane = gate.lanes[i];
        view->header.first_up_seconds[i] = device.hidInfo->button_up[lane.group][lane.index];
        view->header.first_down_seconds[i] = device.hidInfo->button_down[lane.group][lane.index];
    }
}

uint32_t report(int64_t entered, int64_t available, const uint8_t *data,
        uint32_t bytes, uint32_t batch_index, uint32_t batch_count, uint8_t reason, uint8_t mask,
        double input_seconds, double gate_seconds) {
    if (!live.load(std::memory_order_acquire)) return 0;
    auto &h = view->header;
    if (h.reports == max_reports || bytes != h.payload_bytes) {
        std::lock_guard<std::mutex> lock(row_mutex);
        set_error(h.reports == max_reports ? report_overflow : acquisition,
                h.reports == max_reports ? "Report capacity exceeded" : "Report size changed");
        return 0;
    }
    auto &r = view->reports[h.reports];
    r.entered = entered;
    r.available = available;
    r.batch_index = batch_index;
    r.batch_count = batch_count;
    r.reason = reason;
    r.mask = mask;
    r.input_seconds = input_seconds;
    r.gate_seconds = gate_seconds;
    r.called = !selective() || reason != 0;
    std::memcpy(r.payload, data, bytes);
    current_report = ++h.reports;
    if (!r.called) ++h.skipped;
    r.policy_done = now();
    return current_report;
}

void after_report() {
    if (!current_report) return;
    const int64_t at = now();
    view->reports[current_report - 1].finished = at;
    current_report = 0;
    if (at >= next_cpu && !cpu_sample(at)) {
        std::lock_guard<std::mutex> lock(row_mutex);
        set_error(cpu_error, "Could not sample input thread CPU time");
    }
}

void poll_source(bool external) {
    // The only external callers in this build are on the input thread.
    if (!external || !live.load(std::memory_order_acquire)) return;
    if (current_report) ++view->header.calls;
    else ++view->header.other_external_calls;
}

void changed_row(int node, unsigned source, uint16_t previous, uint16_t current, uint64_t tick) {
    if (!live.load(std::memory_order_acquire)) return;
    const int64_t at = now(); // immediately after the actual changed ring write
    std::lock_guard<std::mutex> lock(row_mutex);
    if (!live.load(std::memory_order_relaxed)) return;
    auto &h = view->header;
    if (h.rows == max_rows) {
        set_error(row_overflow, "Changed-row capacity exceeded");
        return;
    }
    auto &row = view->rows[h.rows++];
    row = {at, tick, current_report, previous, current, static_cast<uint32_t>(node), source};
    if (current_report && (node == 17 || node == 25)) ++h.selected_p1_rows;
}

void failure(const char *message) {
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(row_mutex);
    if (create_trace()) set_error(acquisition, message);
}

void finish() {
    // Runs on the input thread after the window pump has stopped.
    if (!enabled()) return;
    std::lock_guard<std::mutex> lock(row_mutex);
    live.store(false);
    if (!create_trace()) return;
    auto &h = view->header;
    if (!h.start) set_error(acquisition, "No suitable P1 FSR board with four digital panel bindings");
    else if (!h.reports) set_error(acquisition, "No full input reports were recorded");
    else if (!h.selected_p1_rows) set_error(acquisition, "No P1 panel changes were recorded");
    h.end = now();
    if (h.start && !cpu_sample(h.end)) set_error(cpu_error, "Missing final input thread CPU time");
    h.state = h.errors ? invalid : complete;
    // The launcher waits for process termination. The file mapping retains dirty
    // pages on process exit, including useful report records after a failed run.
    UnmapViewOfFile(view);
    view = nullptr;
}
}
