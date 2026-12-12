#pragma once
// Test-injection callbacks registered from settings (room / spawn / leave) and the frame hooks that carry them.
#include <cstdint>

namespace netplay_test_actions {

int& leave_at();
int& quit_at();
int& restart_at();
bool& leave_due();
bool& restart_due();
int& room_every();
int& spawn_every();
int& spawn_most();

void configure();
void test_room_tick(void* unused);
void test_spawn_tick(void* unused);
void test_leave_tick(void* unused);

} // namespace netplay_test_actions
