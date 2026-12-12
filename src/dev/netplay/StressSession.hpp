#pragma once
// The stress-test session component: its restart/desync state and harness calls.
#include "dev/netplay/NetplayRuntime.hpp"

struct StressTestComponent : NetplayComponent {
    virtual ~StressTestComponent();

    GekkoSession* session = nullptr;

    bool failed = false;      // the session gave up: pack refused or unrestorable every frame
    uint32_t desyncs = 0;
    int restart_streak = 0;   // consecutive fresh-session restarts
    static constexpr int kRestartLimit = 8;

    void start_session(uint8_t num_players, uint8_t prediction_window) override;
    void end_session() override;
    void move(sDevil4Main* main) override;
    void after_move(sDevil4Main* main) override;
    void draw_ui() override;
    void on_stage_start() override;

    GekkoSession* get_session() override { return session; }
};
