#include "dev/netplay/NetplayDemo.hpp"

#include <algorithm>
#include <cstdio>
#include "dev/netplay/NetplayRuntime.hpp"
#include "utility/CommandLineArgs.hpp"
#include "utility/ScreenLog.hpp"
#include "zpp_bits.h"

namespace {
constexpr const char* kDemoFile = "inputs.demo";
}

Demo g_demo{};

Demo::Mode Demo::requested()
{
    const bool record = utility::check_argument("-demorec");
    if (utility::check_argument("-netplay")) {
        if (record) {
            return Mode::OnlineRecord;
        }
        return utility::check_argument("-demoplay") ? Mode::OnlinePlay : Mode::Off;
    }
    if (utility::check_argument("-stressdemo")) {
        return Mode::StressPlay;
    }
    if (utility::check_argument("-demoplay")) {
        return Mode::RawPlay;
    }
    if (record) {
        return utility::check_argument("-stress") ? Mode::StressRecord : Mode::RawRecord;
    }
    return Mode::Off;
}

bool Demo::is_raw(Mode mode)
{
    return mode == Mode::RawRecord || mode == Mode::RawPlay;
}

bool Demo::raw() const { return is_raw(m_mode); }
bool Demo::stress_play() const { return m_mode == Mode::StressPlay; }
bool Demo::online_play() const { return m_mode == Mode::OnlinePlay; }

void Demo::start(Mode mode)
{
    finish();
    m_mode = mode;
    m_cursor = 0;
    m_reported_eof = false;
    m_inputs.clear();

    if (raw()) {
        m_control = std::clamp(utility::get_argument("-democontroller"), 0, MAX_PLAYERS - 1);
    }
    if (mode == Mode::RawPlay || mode == Mode::StressPlay || mode == Mode::OnlinePlay) {
        char buffer[MAX_PATH] = {0};
        if (utility::get_argument("-demofile", buffer)) {
            load(buffer);
        }
        else {
            load(kDemoFile);
        }
    }
}

void Demo::finish()
{
    if (recording() && !m_inputs.empty()) {
        // Loopback peers share a working directory.
        if (m_mode == Mode::OnlineRecord) {
            save(fmt::format("inputs_online_{}.demo", GetCurrentProcessId()).c_str());
        } else {
            save(kDemoFile);
        }
    }
    m_mode = Mode::Off;
}

void Demo::record(const NetplayInputInfo& input)
{
    if (m_mode == Mode::OnlineRecord || m_mode == Mode::StressRecord) {
        m_inputs.push_back(input);
    }
}

void Demo::raw_input()
{
    if (m_mode == Mode::RawRecord) {
        fill_live_input_control(m_inputs.emplace_back(), m_control);
        return;
    }
    if (m_mode != Mode::RawPlay) {
        return;
    }
    if (m_cursor >= m_inputs.size()) {
        // Playback over: the live controller takes the pad back on this frame too,
        // or the last record would stick in it until the next pad update.
        NetplayInputInfo live{};
        fill_live_input_control(live, m_control);
        apply_recorded_input_control(live, m_control);
        finish();
        return;
    }
    apply_recorded_input_control(m_inputs[m_cursor++], m_control);
}

const NetplayInputInfo& Demo::peek()
{
    if (m_cursor < m_inputs.size()) {
        return m_inputs[m_cursor];
    }
    if (!m_reported_eof) {
        m_reported_eof = true;
        utility::screen("demo playback finished, feeding neutral inputs", 0xFF9ACDFF);
    }
    static constexpr NetplayInputInfo neutral{};
    return neutral;
}

void Demo::advance(size_t ticks)
{
    m_cursor += std::min(ticks, m_inputs.size() - m_cursor);
}

const NetplayInputInfo* Demo::online_input()
{
    if (m_cursor >= m_inputs.size()) {
        if (!m_reported_eof) {
            m_reported_eof = true;
            utility::screen("demo playback finished, live pad takes over", 0xFF9ACDFF);
        }
        finish();
        return nullptr;
    }
    return &m_inputs[m_cursor];
}

std::pair<size_t, size_t> Demo::progress() const { return {m_cursor, m_inputs.size()}; }

bool Demo::recording() const
{
    return m_mode == Mode::RawRecord || m_mode == Mode::StressRecord || m_mode == Mode::OnlineRecord;
}

void Demo::load(const char* filename)
{
    FILE* f = std::fopen(filename, "rb");
    if (!f) {
        fatal_msgbox(fmt::format("Demo: could not open {}", filename).c_str());
    }

    const long size = std::fseek(f, 0, SEEK_END) == 0 ? std::ftell(f) : -1;
    if (size <= 0 || std::fseek(f, 0, SEEK_SET) != 0) {
        fatal_msgbox(fmt::format("Demo: could not read {}", filename).c_str());
    }
    std::vector<std::byte> buffer(static_cast<size_t>(size));
    const size_t read = std::fread(buffer.data(), 1, buffer.size(), f);
    std::fclose(f);
    zpp::bits::in in{buffer};
    if (read != buffer.size() || zpp::bits::failure(in(m_inputs))) {
        fatal_msgbox(fmt::format("Demo: could not decode {}", filename).c_str());
    }
    utility::screen(fmt::format("demo playback: {} frames loaded", m_inputs.size()));
}

void Demo::save(const char* path) const
{
    std::vector<std::byte> buffer;
    zpp::bits::out out{buffer};
    if (zpp::bits::failure(out(m_inputs))) {
        fatal_msgbox(fmt::format("Demo: could not encode {}", path).c_str());
    }

    FILE* f = std::fopen(path, "wb");
    if (!f) {
        fatal_msgbox(fmt::format("Demo: could not open {}", path).c_str());
    }
    const size_t written = std::fwrite(buffer.data(), 1, buffer.size(), f);
    if (std::fclose(f) != 0 || written != buffer.size()) {
        fatal_msgbox(fmt::format("Demo: could not write {}", path).c_str());
    }
    utility::screen(fmt::format("demo recording saved to {}: {} frames", path, m_inputs.size()));
}
