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
    };
    struct Report {
        uint64_t wake, complete, decoded, queued, poll, end;
        uint32_t device_wait, external_wait, ring_wait[2];
        uint8_t side, mask, reason, called, data[28];
    };
    struct Row { uint64_t qpc, game_ms; uint32_t report; uint16_t state; uint8_t side, head; };
    struct Raw { uint64_t qpc; uint32_t count, side; };
    static_assert(sizeof(Header) == 864 && sizeof(Report) == 96 && sizeof(Row) == 24 && sizeof(Raw) == 16);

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
    inline uint32_t used = 0;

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
    inline void configure() {
        wchar_t mode[32]{};
        const auto n = GetEnvironmentVariableW(L"SPICE_FSRT_OUTPUT", path, 32768);
        if (!n || n >= 32768 || !GetEnvironmentVariableW(L"SPICE_FSRT_MODE", mode, 32)) return;
        const wchar_t *names[] = {L"selective-off", L"all-off", L"selective-on", L"all-on"};
        for (unsigned i = 0; i < 4; ++i) {
            if (!wcscmp(names[i], mode)) header.mode = i + 1;
        }
        if (!header.mode) return;
        header.magic = 0x32445346; // FSD2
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

    inline void sample(HANDLE thread, Cpu &cpu) {
        FILETIME a, b, kernel, user;
        if (!GetThreadTimes(thread, &a, &b, &kernel, &user)) {
            errors |= cpu_error;
            return;
        }
        std::memcpy(&cpu.kernel, &kernel, sizeof(kernel));
        std::memcpy(&cpu.user, &user, sizeof(user));
    }

    inline uint32_t joystick(HWND window) {
        RAWINPUTDEVICE registrations[64];
        UINT count = 64;
        const auto n = GetRegisteredRawInputDevices(registrations, &count, sizeof(RAWINPUTDEVICE));
        if (n == UINT(-1) || n > 64) return 2;
        for (unsigned i = 0; i < n; ++i) {
            auto &r = registrations[i];
            if (r.usUsagePage == 1 && r.usUsage == 4)
                return r.hwndTarget == window && (r.dwFlags & RIDEV_INPUTSINK) ? 1 : 2;
        }
        return 0;
    }

    template<class Reader>
    inline void opened(Reader &reader) {
        if (!storage) return;
        if (++header.workers != 1) errors |= unplug;
        for (unsigned side = 0; side < 2; ++side) {
            auto &board = reader.boards[side];
            if (!board.device) continue;
            auto &name = board.device->name;
            std::memcpy(header.device[side], name.data(), std::min<size_t>(255, name.size()));
            header.bytes[side] = static_cast<uint32_t>(board.report.size());
            if (board.report.size() != 27) errors |= wrong_length;
            for (unsigned i = 0; i < 4; ++i) {
                auto &l = board.gate.lanes[i];
                header.lane[side][i] = {l.group, l.index, l.down_seconds, l.up_seconds};
            }
        }
    }
    template<class Reader>
    inline void settled(Reader *reader) {
        if (!storage || !reader || header.ready || !reader->boards[0].active || !reader->boards[1].active) return;
        header.registered = joystick(reader->window);
        if (header.registered != unsigned(keep_raw())) errors |= registration_error;
        header.reader_id = GetThreadId(reader->worker.native_handle());
        sample(reader->worker.native_handle(), header.reader_start);
        sample(GetCurrentThread(), header.window_start);
        header.ready = now();
    }
    template<class Reader>
    inline void end_window(Reader *reader) {
        if (!storage || !reader || !header.ready) return;
        header.end = now();
        sample(reader->worker.native_handle(), header.reader_end);
        sample(GetCurrentThread(), header.window_end);
        if (joystick(reader->window) != header.registered) errors |= registration_error;
    }

    inline void duplicate(unsigned side, DWORD count) {
        if (!storage) return;
        if (header.raw_count >= capacity) { errors |= overflow; return; }
        const auto qpc = now();
        storage->raw[header.raw_count++] = {qpc, count, side};
        // Separate already-queued handoff messages from steady-state traffic.
        if (header.ready && qpc >= header.ready + header.frequency) ++header.duplicates[side];
    }

    inline void begin_report(unsigned side, uint64_t wake, uint64_t complete) {
        if (!storage) return;
        if (used >= capacity) { errors |= overflow; return; }
        current = &storage->reports[used++];
        current->side = static_cast<uint8_t>(side);
        current->wake = wake;
        current->complete = complete;
        ++header.reports[side];
    }
    inline void decoded(uint8_t reason, uint8_t mask, const BYTE *data, DWORD bytes) {
        if (!current) return;
        current->decoded = now();
        current->mask = mask;
        current->reason = reason;
        std::memcpy(current->data, data, std::min<DWORD>(bytes, 28));
    }
    inline void changed(unsigned side, uint8_t head, uint16_t state, uint64_t time) {
        if (!storage) return;
        if (header.rows[side] >= row_capacity) { errors |= overflow; return; }
        auto &row = storage->rows[side][header.rows[side]++];
        row = {now(), time, current ? used : 0u, state, static_cast<uint8_t>(side), head};
    }

    inline bool write(HANDLE file, const void *data, DWORD length) {
        DWORD bytes;
        return !length || (WriteFile(file, data, length, &bytes, nullptr) && bytes == length);
    }
    // Called after joining the worker and stopping dispatch, before unregistering devices.
    inline void finish() {
        if (!header.mode) return;
        if (!header.ready || header.end <= header.ready || header.workers != 1 ||
            !header.reader_id || header.reader_id == header.window_id) errors |= not_ready;
        if (keep_raw() && (!header.duplicates[0] || !header.duplicates[1])) errors |= no_raw;
        if (!keep_raw() && (header.duplicates[0] || header.duplicates[1])) errors |= extra_raw;
        header.errors = errors.load();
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
