#include "Quicksilver.hpp"
#include "glm/gtx/compatibility.hpp"
#include "sdk/Devil4.hpp"
#include "sdk/uFilter.hpp"
#include "sdk/sArea.hpp"
#include "sdk/sUnit.hpp"
#include "sdk/uStageSet.hpp"
#include "Console.hpp"
#include "../Mutators.hpp"
#include <cmath>

bool Quicksilver::mod_enabled_nero = false;
bool Quicksilver::mod_enabled_dante = false;
utility::Timer* Quicksilver::m_timer{};

// Found out that the game does not load anything
// not related to current stage, after writing
// all this nonsence
#if 0
void spawnOrSomething(MtObject* toSpawn) {
	constexpr uintptr_t uSomeGlob = 0x00E552CC;
	constexpr uintptr_t spawnShit = 0x008DC540;
	
	__asm {
		mov eax, uSomeGlob
		mov eax, [eax]
		push 0xA
		mov esi, toSpawn
		call spawnShit
	}
}

rEffectList* LoadEffectAsmCall() {

	uintptr_t sDevil4ResourcePtr = 0x00E552D0;
	uintptr_t MtDtiPtr= 0x00EADE88;
	const char* path = "effect\\efl\\scr\\es402_81v0";
	uintptr_t LoadEffectResourceFptr = 0x008DF530;

	rEffectList* asmRet = nullptr;

	__asm {
		mov eax, [sDevil4ResourcePtr]
		mov eax, [eax]
		push 01
		mov ebx, [path]
		push ebx
		mov ebx, [MtDtiPtr]
		push ebx
		call LoadEffectResourceFptr
		mov [asmRet], eax
	}
	return asmRet;
}

uEfctCam* getEffctCam(MtObject* mto) {

	uEfctCam* returnValue = nullptr;
	uintptr_t funcPtr = 0x00539270;

	__asm {
		mov esi, [mto]
		call funcPtr
		mov [returnValue], eax
	}

	return returnValue;
}


struct someArg {
	glm::vec3 one { 0.0f, 0.0f, 0.0f };
	glm::vec4 two { 1.0f, 0.0f, 0.0f, 0.0f };
};


void someWeirdAssFunction(someArg arg, uEfctCam* uCam, MtObject* alloced) {
	
	uintptr_t funcPtr = 0x0096A0A0;
	__asm {
		push 0
		lea ecx, arg
		push arg
		push -1
		push -1
		push alloced
		push uCam
		mov eax, 4
		or ecx, -1
		call funcPtr
	}
}

void screenBlinkEffect() {
	if (LoadEffectAsmCall()) {

		uintptr_t staticMtHeapAllocPtr = 0x00E1434C;
		MtHeapAllocator* mth = *(MtHeapAllocator**)staticMtHeapAllocPtr;

		MtObject* allocated = mth->allocate(0x210, 0x10);
		if (allocated) {
			uEfctCam* cam = getEffctCam(allocated);
			if (cam) {
				cam->someField = 1;
				someArg arg{};
				someWeirdAssFunction(arg, cam, allocated);
				spawnOrSomething((MtObject*)cam);
			}
		}
	}
}
#endif

namespace {
constexpr int kFilterLine = 0x1D;
constexpr int kSlowLine = 1;

Mutator* qs_mutator{};
Mutator::FrameAction qs_request{};
bool between_rooms{};

aRoom* current_room() {
    const auto* area = devil4_sdk::get_sArea();
    return area ? area->aRoomPtr : nullptr;
}

// Game-owned units can disappear before our timer expires. Only read an address found on its original line.
struct UnitRef {
    cUnit* address{};
    void* vtable{};
    bool linked{};
    bool moved{};

    void spawn(void* object, int line) {
        address = static_cast<cUnit*>(object);
        vtable = address->vtable_ptr;
        devil4_sdk::sUnit_spawn(object, line);
    }

    cUnit* find(sUnit* units, int line) {
        if (!address) return nullptr;
        int n = 0;
        for (auto* u = units->mMoveLine[line].mTop; u && n < 8192; u = u->mp_next_unit, ++n) {
            if (u != address) continue;
            const auto state = u->flags.bits.mBeFlag;
            if (u->vtable_ptr != vtable || state >= BEFLAG_PRE_DELETE || (moved && state != BEFLAG_MOVE)) {
                address = nullptr;
                return nullptr;
            }
            linked = true;
            moved = state == BEFLAG_MOVE;
            return u;
        }
        if (linked) address = nullptr;
        return nullptr;
    }
};

struct Effect {
    sUnit* units{};
    aRoom* room{};
    UnitRef tv{}, color{}, slow{};
    bool waited_for_spawn{};

    bool current() const {
        return units && units == devil4_sdk::get_sUnit() && room && room == current_room();
    }

    enum class State { Pending, Active, Lost };

    State check_units() {
        const auto* noise = tv.find(units, kFilterLine);
        const auto* grade = color.find(units, kFilterLine);
        const auto* time = slow.find(units, kSlowLine);
        if (noise && grade && time) return State::Active;
        if (!tv.address || !color.address || !slow.address) return State::Lost;
        // A newly registered unit may not be visible until the next game update.
        if (devil4_sdk::is_paused()) return State::Pending;
        if (waited_for_spawn) return State::Lost;
        waited_for_spawn = true;
        return State::Pending;
    }
} effect;

void finish_effect(bool release_units) {
    const bool release = release_units && effect.current();
    if (auto* timer = Quicksilver::get_timer()) timer->stop();
    qs_request.countdown = nullptr;
    auto old = effect;
    effect = {};
    if (!release) return;

    if (auto* slow = old.slow.find(old.units, kSlowLine)) {
        reinterpret_cast<uStageSetTimeSlow*>(slow)->m_time_left = 0.0f;
    }
    if (auto* tv = old.tv.find(old.units, kFilterLine)) uactor_sdk::despawn(tv);
    if (auto* cc = old.color.find(old.units, kFilterLine)) uactor_sdk::despawn(cc);
}

void* construct(uintptr_t ctor) {
    void* result = nullptr;
    __asm {
        pushad
        call ctor
        mov result, eax
        popad
    }
    return result;
}

bool spawn_effect() {
    auto* tv = static_cast<uTvNoiseFilter*>(construct(0x00922290));
    if (!tv) return false;
    tv->mPriority ^= 2048;
    tv->m_noise_power = 0.06f;
    tv->m_shock_noise_freq = 0.02f;
    tv->m_v_sync_noise_amplitude = 0.005f;
    effect.tv.spawn(tv, kFilterLine);

    auto* cc = static_cast<uColorCorrectFilter*>(construct(0x0093D9A0));
    if (!cc) return false;
    cc->mPriority ^= 2048;
    cc->mCorrector[0].type = CcType::TYPE_CHROMA;
    cc->mCorrector[0].mFactor = MtVector3{1.0f, 0.1f, 0.1f};
    cc->mCorrector[0].mEnable = true;
    effect.color.spawn(cc, kFilterLine);

    auto* slow = static_cast<uStageSetTimeSlow*>(construct(0x00887440));
    if (!slow) return false;
    slow->m_duration = 1100.0f;
    effect.slow.spawn(slow, kSlowLine);
    return true;
}
} // namespace

std::optional<std::string> Quicksilver::on_initialize() {
    static utility::Timer timer(15.0f, [] { finish_effect(true); });
    m_timer = &timer;
    qs_mutator = &MutatorRegistry::define("Quicksilver").alias("qs");
    qs_mutator->m_frame_action = &qs_request;

    console->system().RegisterCommand("quicksilver", "Trigger Quicksilver", [] {
        start_quicksilver(15.0f);
    });
    utility::create_keyboard_hotkey(Quicksilver::m_hotkeys, {VK_OEM_PLUS}, __("QuickSilver"), "quicksilver_key");
    return Mod::on_initialize();
}

void Quicksilver::on_frame(fmilliseconds& dt) {
    if (!m_timer || between_rooms) return;
    if (qs_request.requested.exchange(false) && qs_mutator->m_enabled && !devil4_sdk::is_not_in_gameplay()) {
        start_quicksilver(15.0f);
        if (m_timer->m_active) qs_request.countdown = m_timer;
    }
    if (!m_timer->m_active) return;
    if (!effect.current()) {
        finish_effect(false);
        return;
    }
    const auto state = effect.check_units();
    if (state == Effect::State::Lost) finish_effect(true);
    if (state == Effect::State::Active) m_timer->tick(dt);
}

void Quicksilver::on_stage_end() {
    between_rooms = true;
    qs_request.requested.store(false);
    finish_effect(true);
}

void Quicksilver::on_stage_start() {
    // Never use the previous room's addresses to clean up units in a new room.
    qs_request.requested.store(false);
    finish_effect(false);
    between_rooms = false;
}

void Quicksilver::on_gui_frame(int display) {
	if (display == DISPLAY_NERO_A) {
		ImGui::Checkbox(_("Quicksilver"), &mod_enabled_nero);
		ImGui::SameLine();
		help_marker(_("Enable the hotkey for Quicksilver. By default this is = / +"));
	}
	if (display == DISPLAY_DANTE_A) {
		ImGui::Checkbox(_("Quicksilver"), &mod_enabled_dante);
		ImGui::SameLine();
		help_marker(_("Enable the hotkey for Quicksilver. By default this is = / +"));
	}
}
void Quicksilver::on_update_input(utility::Input& input) {
	if (uPlayer_old* player = devil4_sdk::get_local_player()) {
		if (Quicksilver::m_hotkeys[0]->check(input)) {
			if (mod_enabled_nero) {
				if (player->controllerID == 1) {
					start_quicksilver(15.0f);
				}
			}
			if (mod_enabled_dante) {
				if (player->controllerID == 0) {
					start_quicksilver(15.0f);
				}
			}
		}
	}
}

void Quicksilver::start_quicksilver(float duration) {
    if (!m_timer || between_rooms || !std::isfinite(duration) || duration <= 0.0f) return;
    auto* units = devil4_sdk::get_sUnit();
    auto* room = current_room();
    if (!units || !room || !devil4_sdk::get_local_player()) return;
    if (m_timer->m_active && !effect.current()) finish_effect(false);
    if (m_timer->m_active) {
        // A three-second Witch Time must not shorten an existing Quicksilver.
        if (duration < m_timer->m_duration - m_timer->m_time.count()) return;
        m_timer->m_duration = duration;
        m_timer->start();
        return;
    }

    effect.units = units;
    effect.room = room;
    m_timer->m_duration = duration;
    m_timer->start();
    if (!spawn_effect()) finish_effect(true);
}

void Quicksilver::on_config_load(const utility::Config& cfg) {
    mod_enabled_nero = cfg.get<bool>("quicksilver_enabled_nero").value_or(false);
	mod_enabled_dante = cfg.get<bool>("quicksilver_enabled_dante").value_or(false);
}

void Quicksilver::on_config_save(utility::Config& cfg) {
    cfg.set<bool>("quicksilver_enabled_nero", mod_enabled_nero);
	cfg.set<bool>("quicksilver_enabled_dante", mod_enabled_dante);
}
