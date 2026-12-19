#pragma once

// Only on the diagnostic branch. The window and worker each append to their
// own stream. Changed rows use MDXF's existing per-player lock. No live I/O.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

namespace fsr_dual {
    // Keep physical report streams separate from per-player bindings and rows
    constexpr uint32_t capacity = 1200000, row_capacity = 32768;
    struct Binding { uint32_t group, index; double down, up; };
    struct Cpu { uint64_t kernel, user; };
    struct Header {
        uint32_t magic, version, size, mode, errors, reports[2], rows[2], raw_count;
        uint32_t duplicates[2], registered, workers, window_id, reader_id;
        uint64_t frequency, ready, end;
        Cpu reader_start, window_start, reader_end, window_end;
        Binding lane[2][4];
        char device[2][256];
        uint32_t bytes[2];
        // Map stream slots to 1P (1), 2P (2) or both (3)
        uint32_t players[2], usage[2];
        uint64_t data_wait_returns, queued_messages, wm_input, wm_devicechange, wm_timer;
        uint64_t raw_mouse, raw_keyboard, raw_hid;
    };
    struct Report {
        uint64_t entry, complete, decoded, queued, poll, end;
        uint32_t device_wait, external_wait, ring_wait[2];
        uint8_t side, mask, reason, called, data[36];
    };
    struct Row { uint64_t qpc, game_ms; uint32_t report; uint16_t state; uint8_t side, head; };
    struct Raw { uint64_t qpc; uint32_t count, side; };
    static_assert(sizeof(Header) == 944 && sizeof(Report) == 104 && sizeof(Row) == 24 && sizeof(Raw) == 16);

    struct Storage {
        std::unique_ptr<Report[]> reports;
        std::unique_ptr<Row[]> rows[2];
        std::unique_ptr<Raw[]> raw;
    };
    enum Error : uint32_t {
        memory = 1, unplug = 2, overflow = 4, cpu_error = 8, registration_error = 16,
        not_ready = 32, wrong_length = 64, no_raw = 128, extra_raw = 256
    };
    inline Header header{};
    inline std::atomic<uint32_t> errors{0};
    inline std::unique_ptr<Storage> storage;
    inline thread_local Report *current = nullptr;
    inline wchar_t path[32768]{};
    // Keep worker-only counters off the window thread's cache line
    alignas(64) inline uint64_t data_returns = 0;
    inline uint32_t used = 0;

    // Timestamp report stages with one host clock
    inline uint64_t now() {
        LARGE_INTEGER stamp;
        QueryPerformanceCounter(&stamp);
        return stamp.QuadPart;
    }
    inline uint32_t elapsed(uint64_t start) {
        return static_cast<uint32_t>(std::min<uint64_t>(now() - start, UINT32_MAX));
    }
    inline bool all() { return header.mode == 2 || header.mode == 4; }
    inline bool keep_raw() { return header.mode >= 3; }
    // Read the mode from the launcher process environment
    inline void configure() {
        wchar_t mode[32]{};
        const auto n = GetEnvironmentVariableW(L"SPICE_FSRT_OUTPUT", path, 32768);
        if (!n || n >= 32768 || !GetEnvironmentVariableW(L"SPICE_FSRT_MODE", mode, 32)) return;
        const wchar_t *names[] = {L"selective-off", L"all-off", L"selective-on", L"all-on"};
        for (unsigned i = 0; i < 4; ++i) {
            if (!wcscmp(names[i], mode)) header.mode = i + 1;
        }
        if (!header.mode) return;
        header.magic = 0x33445346; // FSD3
        header.version = 1;
        header.size = sizeof(Header);
        header.registered = 2;
        header.window_id = GetCurrentThreadId();
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        header.frequency = frequency.QuadPart;
        // Commit the buffers before the first read rather than faulting pages during gameplay.
        storage.reset(new(std::nothrow) Storage);
        if (storage) {
            storage->reports.reset(new(std::nothrow) Report[capacity]());
            for (auto &rows : storage->rows) rows.reset(new(std::nothrow) Row[row_capacity]());
            storage->raw.reset(new(std::nothrow) Raw[capacity]());
        }
        if (!storage || !storage->reports || !storage->rows[0] || !storage->rows[1] ||
                !storage->raw) {
            storage.reset();
            errors |= memory;
        }
    }

    // Measure CPU only at the settled session boundaries
    inline void sample(HANDLE thread, Cpu &cpu) {
        FILETIME a, b, kernel, user;
        if (!GetThreadTimes(thread, &a, &b, &kernel, &user)) {
            errors |= cpu_error;
            return;
        }
        std::memcpy(&cpu.kernel, &kernel, sizeof(kernel));
        std::memcpy(&cpu.user, &user, sizeof(user));
    }

    // Check only the usage belonging to the captured controllers
    inline uint32_t registration(HWND window) {
        RAWINPUTDEVICE registrations[64];
        UINT count = 64;
        const auto n = GetRegisteredRawInputDevices(registrations, &count, sizeof(RAWINPUTDEVICE));
        if (n == UINT(-1) || n > 64) return 2;
        for (unsigned i = 0; i < n; ++i) {
            auto &r = registrations[i];
            if (r.usUsagePage == 1 && r.usUsage == header.usage[0])
                return r.hwndTarget == window && (r.dwFlags & RIDEV_INPUTSINK) ? 1 : 2;
        }
        return 0;
    }

    // Count dequeued messages separately from valid RawInput headers
    inline void message(UINT msg) {
        if (!header.ready || header.end) return;
        ++header.queued_messages;
        switch (msg) {
            case WM_INPUT: ++header.wm_input; break;
            case WM_DEVICECHANGE: ++header.wm_devicechange; break;
            case WM_TIMER: ++header.wm_timer; break;
        }
    }
    inline void input(DWORD type) {
        if (!header.ready || header.end) return;
        switch (type) {
            case RIM_TYPEMOUSE: ++header.raw_mouse; break;
            case RIM_TYPEKEYBOARD: ++header.raw_keyboard; break;
            case RIM_TYPEHID: ++header.raw_hid; break;
        }
    }

    // Capture the topology before the first read
    template<class Reader>
    inline void opened(Reader &reader, unsigned claimed) {
        if (!storage) return;
        if (++header.workers != 1) { errors |= unplug; return; }
        if (claimed != 3) { errors |= not_ready; return; }
        const bool shared = !reader.boards[1].device;
        for (unsigned side = 0; side < 2; ++side) {
            auto &board = reader.boards[side];
            if (!board.device) continue;
            auto &name = board.device->name;
            std::memcpy(header.device[side], name.data(), std::min<size_t>(255, name.size()));
            header.bytes[side] = static_cast<uint32_t>(board.report.size());
            header.players[side] = shared ? 3u : (1u << side);
            header.usage[side] = board.device->hidInfo->caps.Usage;

            // Accept the shared FSRIOv3, two DDR-EXP joysticks or two STAC gamepads
            const bool gamepad = header.usage[side] == 5;
            if (header.usage[side] != header.usage[0] || (shared && gamepad) ||
                    board.report.size() != (shared ? 35u : gamepad ? 2u : 27u)) errors |= wrong_length;

            // Split the shared gate into each player's four lanes
            for (unsigned i = 0; i < (shared ? 8u : 4u); ++i) {
                const auto &l = board.gate.lanes[i];
                header.lane[side + i / 4][i % 4] = {l.group, l.index, l.down_seconds, l.up_seconds};
            }
        }
    }
    // Start the common CPU and message interval once all handles are claimed
    template<class Reader>
    inline void settled(Reader *reader) {
        if (!storage || !reader || header.ready || !header.players[0]) return;
        if (!reader->boards[0].active || (header.players[1] && !reader->boards[1].active)) return;
        header.registered = registration(reader->window);
        if (header.registered != unsigned(keep_raw())) errors |= registration_error;
        header.reader_id = GetThreadId(reader->worker.native_handle());
        sample(reader->worker.native_handle(), header.reader_start);
        sample(GetCurrentThread(), header.window_start);
        header.ready = now();
    }
    // Check coverage before the window and worker handles close
    template<class Reader>
    inline void end_window(Reader *reader) {
        if (!storage || !reader || !header.ready) return;
        header.end = now();
        sample(reader->worker.native_handle(), header.reader_end);
        sample(GetCurrentThread(), header.window_end);
        if (registration(reader->window) != header.registered) errors |= registration_error;
    }

    // Retain batch counts without decoding the owned controller twice
    inline void duplicate(unsigned side, DWORD count) {
        if (!storage) return;
        if (header.raw_count >= capacity) { errors |= overflow; return; }
        const auto qpc = now();
        storage->raw[header.raw_count++] = {qpc, count, side};
        // Separate already-queued handoff messages from steady-state traffic.
        if (header.ready && qpc >= header.ready + header.frequency) ++header.duplicates[side];
    }

    // Index one physical read even when both players change
    inline void begin_report(unsigned side, uint64_t entry, uint64_t complete) {
        if (!storage) return;
        if (used >= capacity) { errors |= overflow; return; }
        current = &storage->reports[used++];
        current->side = static_cast<uint8_t>(side);
        current->entry = entry;
        current->complete = complete;
        ++header.reports[side];
    }
    // Copy the report before the worker reuses its buffer
    inline void decoded(uint8_t reason, uint8_t mask, const BYTE *data, DWORD bytes) {
        if (!current) return;
        current->decoded = now();
        current->mask = mask;
        current->reason = reason;
        std::memcpy(current->data, data, std::min<DWORD>(bytes, sizeof(current->data)));
    }
    // Link both player rows to one reader report when applicable
    inline void changed(unsigned side, uint8_t head, uint16_t state, uint64_t time) {
        if (!storage) return;
        if (header.rows[side] >= row_capacity) { errors |= overflow; return; }
        auto &row = storage->rows[side][header.rows[side]++];
        row = {now(), time, current ? used : 0u, state, static_cast<uint8_t>(side), head};
    }

    // Require a complete stream write
    inline bool write(HANDLE file, const void *data, DWORD length) {
        DWORD bytes;
        return !length || (WriteFile(file, data, length, &bytes, nullptr) && bytes == length);
    }
    // Called after joining the worker and stopping dispatch, before unregistering devices.
    inline void finish() {
        if (!header.mode) return;
        if (!header.ready || header.end <= header.ready || header.workers != 1 ||
            !header.reader_id || header.reader_id == header.window_id) errors |= not_ready;
        // Count signaled data returns, excluding shutdown and wait failures
        header.data_wait_returns = data_returns;
        if (data_returns != used) errors |= not_ready;
        if (keep_raw() && (!header.duplicates[0] || (header.players[1] && !header.duplicates[1]))) errors |= no_raw;
        if (!keep_raw() && (header.duplicates[0] || header.duplicates[1])) errors |= extra_raw;
        header.errors = errors.load();

        // Write the fixed header followed by populated records only
        const HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            bool ok = write(file, &header, sizeof(header));
            if (storage && ok) {
                ok = write(file, storage->reports.get(), used * DWORD(sizeof(Report)))
                    && write(file, storage->rows[0].get(), header.rows[0] * DWORD(sizeof(Row)))
                    && write(file, storage->rows[1].get(), header.rows[1] * DWORD(sizeof(Row)))
                    && write(file, storage->raw.get(), header.raw_count * DWORD(sizeof(Raw)));
            }
            CloseHandle(file);
            if (!ok) log_warning("rawinput", "Incomplete FSR capture write");
        } else {
            log_warning("rawinput", "Cannot create FSR capture file ({})", GetLastError());
        }
        storage.reset();
    }
} // namespace fsr_dual
