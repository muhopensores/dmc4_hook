#pragma once
// The record file a machine plays back or writes: raw sessions, stress sessions, online sessions.
#include <cstddef>
#include <utility>
#include <vector>
#include "dev/netplay/NetplayInput.hpp"

class Demo {
public:
    enum class Mode { Off, RawRecord, RawPlay, StressRecord, StressPlay, OnlineRecord, OnlinePlay };

    static Mode requested();
    static bool is_raw(Mode mode);

    bool raw() const;
    bool stress_play() const;
    bool online_play() const;

    void start(Mode mode);
    void finish();
    void record(const NetplayInputInfo& input);
    void raw_input();

    // Stress playback consumes the input only after a forward tick.
    const NetplayInputInfo& peek();
    void advance(size_t ticks);

    // Online playback: the caller submits this entry each presented frame (a stalled frame's
    // re-submit is dropped by the input buffer) and advances by forward ticks after the pump.
    // nullptr once the file is exhausted; the caller submits the live pad from then on.
    const NetplayInputInfo* online_input();

    std::pair<size_t, size_t> progress() const;

private:
    Mode m_mode = Mode::Off;
    int m_control = 0;
    size_t m_cursor = 0;
    bool m_reported_eof = false;
    std::vector<NetplayInputInfo> m_inputs;

    bool recording() const;
    void load(const char* filename);
    void save(const char* path) const;
};

extern Demo g_demo;
