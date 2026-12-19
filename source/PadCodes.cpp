// Unbind Vanilla Controls - own code, GPL-3.0-or-later. See PadCodes.h for why this exists.
#include "PCH.h"

#include "PadCodes.h"
#include "PadCodesCore.h"

#include "Unbinder.h"
#include "utils/Logger.h"

#include "REX/W32/KERNEL32.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <format>
#include <utility>

namespace padcodes
{
	namespace
	{
		constexpr std::uint16_t kUnmapped = 0xFF;  // ControlMap::kInvalid

		// A button event's code, SCE_PAD_BUTTON -> Xbox (the fourteen codes the game's PlayStation device sends, Address
		// Library AE 236847; the touch pad is Back).
		constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 14> kEvents{ {
			{ 0x0010, 0x0001 }, { 0x0040, 0x0002 }, { 0x0080, 0x0004 }, { 0x0020, 0x0008 }, { 0x0008, 0x0010 }, { 0x00100000, 0x0020 },
			{ 0x0002, 0x0040 }, { 0x0004, 0x0080 }, { 0x0400, 0x0100 }, { 0x0800, 0x0200 }, { 0x4000, 0x1000 }, { 0x2000, 0x2000 },
			{ 0x8000, 0x4000 }, { 0x1000, 0x8000 },
		} };

		std::atomic<bool> g_emulate{ false };
		std::atomic<int> g_lastLogged{ -1 };
		std::atomic<std::uint32_t> g_owner{ 0 };  // the thread whose scope relabelled the table, 0 = none
		int g_depth = 0;              // the owner's nesting; only the owner touches it
		int g_scopes = 0;             // scopes that relabelled the table this session
		int g_resorts = 0;            // of those, the ones that re-sorted an array on the way back
		int g_lastEntries = 0;        // gamepad entries relabelled by the latest scope
		std::string g_lastMode = "not read yet";

		bool OnGameThread()
		{
			const auto* main = RE::Main::GetSingleton();
			return main && main->threadID != 0 && main->threadID == REX::W32::GetCurrentThreadId();
		}

		// The game's gamePadMapType, on every runtime. 1.5.97 has it too: its pad handler (SE 67457) makes the PlayStation
		// device when no XInput pad answers, and that device switches the table. UVC 1.6.0 read it from 1.6.1130 on only.
		int GameType()
		{
			const auto* map = RE::ControlMap::GetSingleton();
			if (!map) { return -2; }
			return static_cast<int>(map->GetGamePadType());
		}

		// The game cannot match the touch pad in a combination (PadCodesCore.h); said once for each kind.
		void NoteImpossible(const core::Pair& a_xbox, const char* a_event)
		{
			static std::atomic<bool> s_saidHeld{ false };
			static std::atomic<bool> s_saidButton{ false };
			const bool held = a_xbox.modifier == core::kXboxBack;
			if ((held ? s_saidHeld : s_saidButton).exchange(true)) { return; }
			logger::warn("pad codes: \"{}\" uses the touch pad {} - with a PlayStation pad the game cannot match the touch pad in a combination, so that bind will not work; bind the touch pad on its own",
						 a_event ? a_event : "?", held ? "as the held button of a combination" : "together with a held button");
		}

		using Mappings = RE::BSTArray<RE::ControlMap::UserEventMapping>;

		bool Sorted(const Mappings& a_m)
		{
			return std::is_sorted(a_m.begin(), a_m.end(), [](const RE::ControlMap::UserEventMapping& a_l, const RE::ControlMap::UserEventMapping& a_r) {
				return a_l.inputKey != a_r.inputKey ? a_l.inputKey < a_r.inputKey : a_l.modifier < a_r.modifier;
			});
		}

		// Every context's gamepad array, relabelled in place (toXbox: PlayStation -> Xbox). Positions are kept; when going back
		// to PlayStation codes an array UVC changed is re-sorted (key, then modifier), as the engine's binary search needs.
		int Relabel(bool a_toXbox, bool a_resortAfter)
		{
			auto* map = RE::ControlMap::GetSingleton();
			if (!map) { return 0; }
			RE::ControlMap::InputContext** contexts = &map->controlMap[0];
			const int count = unbinder::ContextCount();
			constexpr int kGamepad = 2;
			int entries = 0;
			for (int c = 0; c < count; ++c)
			{
				auto* ctx = contexts[c];
				if (!ctx) { continue; }
				auto& arr = ctx->deviceMappings[kGamepad];
				for (auto& m : arr)
				{
					if (a_toXbox)
					{
						const auto p = core::ToXbox({ m.inputKey, m.modifier });
						m.inputKey = p.key;
						m.modifier = p.modifier;
					}
					else
					{
						const core::Pair x{ m.inputKey, m.modifier };
						if (x.key != kUnmapped && core::ImpossibleOnPlayStation(x)) { NoteImpossible(x, m.eventID.c_str()); }
						const auto p = core::ToPlayStation(x);
						m.inputKey = p.key;
						m.modifier = p.modifier;
					}
					++entries;
				}
				if (a_resortAfter && arr.size() > 1 && !Sorted(arr))
				{
					std::stable_sort(arr.begin(), arr.end(), [](const RE::ControlMap::UserEventMapping& a_l, const RE::ControlMap::UserEventMapping& a_r) {
						return a_l.inputKey != a_r.inputKey ? a_l.inputKey < a_r.inputKey : a_l.modifier < a_r.modifier;
					});
					++g_resorts;
				}
			}
			return entries;
		}
	}

	Mode Live()
	{
		if (g_emulate.load()) { return Mode::kPlayStation; }
		return GameType() == static_cast<int>(RE::PC_GAMEPAD_TYPE::kOrbis) ? Mode::kPlayStation : Mode::kXbox;
	}

	std::uint32_t EventToXbox(std::uint32_t a_code)
	{
		if (Live() != Mode::kPlayStation) { return a_code; }
		if (a_code >= 0x09 && a_code <= 0x0c) { return a_code; }  // LT, RT, LS, RS: the same in both files
		for (const auto& [ps, xbox] : kEvents) { if (ps == a_code) { return xbox; } }
		return kUnmapped;  // Share, the L2/R2 buttons, the PS button: Skyrim puts nothing on them
	}

	void NoteMode(const char* a_when)
	{
		const int type = GameType();
		const int mode = static_cast<int>(Live());
		const int key = mode * 16 + (type + 2);
		if (g_lastLogged.exchange(key) == key) { return; }
		std::string why;
		if (g_emulate.load()) { why = "DevBench emulation"; }
		else if (type == -2) { why = "the control map is not there yet"; }
		else { why = std::format("ControlMap gamePadMapType {}", type); }
		g_lastMode = std::format("{} ({}, {})", mode == 1 ? "PlayStation" : "Xbox", why, a_when ? a_when : "");
		logger::info("pad codes: the live gamepad table is in {} codes - {} ({}){}", mode == 1 ? "PlayStation" : "Xbox", why, a_when ? a_when : "",
					 mode == 1 ? "; UVC's Xbox-coded keys are converted on every read and write" : "");
	}

	// One thread at a time owns the relabelled table: the main thread almost always, the save loader's thread for the apply
	// after a load from the main menu (kPostLoadGame). Another thread waits for it briefly; it never waits for long, because
	// the owner may be waiting for UVC's own lock held by the waiter.
	Scope::Scope()
	{
		if (Live() != Mode::kPlayStation) { return; }
		const std::uint32_t me = REX::W32::GetCurrentThreadId();
		if (g_owner.load() == me)
		{
			++g_depth;
			_converted = true;
			return;
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
		std::uint32_t expected = 0;
		while (!g_owner.compare_exchange_weak(expected, me))
		{
			expected = 0;
			if (std::chrono::steady_clock::now() > deadline)
			{
				logger::warn("pad codes: another thread held the control map for 100 ms; this read or write is NOT converted to PlayStation codes");
				return;
			}
			std::this_thread::yield();
		}
		NoteMode(OnGameThread() ? "main thread" : "another thread");
		g_depth = 1;
		g_lastEntries = Relabel(true, false);
		++g_scopes;
		logger::trace("pad codes: {} gamepad entries relabelled to Xbox codes", g_lastEntries);
		_converted = true;
	}

	Scope::~Scope()
	{
		if (!_converted) { return; }
		if (--g_depth == 0)
		{
			const int n = Relabel(false, true);
			logger::trace("pad codes: {} gamepad entries relabelled back to PlayStation codes", n);
			g_owner.store(0);
		}
	}

	bool SetEmulation(bool a_on, std::string& a_why)
	{
		if (g_owner.load() != 0)
		{
			a_why = "a conversion is in progress";
			return false;
		}
		if (a_on == g_emulate.load())
		{
			a_why = a_on ? "already on" : "already off";
			return true;
		}
		if (a_on && GameType() == static_cast<int>(RE::PC_GAMEPAD_TYPE::kOrbis))
		{
			a_why = "the game's own table is already in PlayStation codes";
			return false;
		}
		auto* map = RE::ControlMap::GetSingleton();
		if (!map)
		{
			a_why = "ControlMap singleton is null";
			return false;
		}
		// The game's own switch (SE 67237 / AE 68537), the call its PlayStation device makes when it starts - so the table the
		// test sees is the game's, not this mod's idea of it. It converts plain keys only: a combination keeps its codes until
		// the next apply, so follow either direction with op=apply.
		using SetType = void(RE::ControlMap*, RE::PC_GAMEPAD_TYPE);  // by id: the SE build line's library does not declare it
		static REL::Relocation<SetType> setGamePadType{ RELOCATION_ID(67237, 68537) };
		setGamePadType(map, a_on ? RE::PC_GAMEPAD_TYPE::kOrbis : RE::PC_GAMEPAD_TYPE::kDirectX);
		g_emulate.store(a_on);
		logger::info("pad codes: DevBench emulation {} - the game's own SetGamePadType put the table in {} codes (a real pad's presses resolve wrongly while it is on)",
					 a_on ? "ON" : "OFF", a_on ? "PlayStation" : "Xbox");
		NoteMode(a_on ? "emulation on" : "emulation off");
		a_why = "the game's SetGamePadType ran";
		return true;
	}

	std::string ResolvePress(std::uint32_t a_code)
	{
		auto* map = RE::ControlMap::GetSingleton();
		if (!map) { return {}; }
		auto* event = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kGamepad, "", a_code, 1.0f, 0.0f);
		if (!event) { return {}; }
		// The game's press -> user event lookup over a list of input events (here one, sent to nobody). Same arguments on SE
		// and AE: the control map and the first event; it writes the event's userEvent.
		using Resolve = void(RE::ControlMap*, RE::InputEvent*);
		static REL::Relocation<Resolve> resolve{ RELOCATION_ID(67242, 68542) };
		resolve(map, event);
		std::string found = event->userEvent.c_str() ? event->userEvent.c_str() : "";
		event->userEvent = RE::BSFixedString{};
		RE::free(event);
		logger::info("pad codes: the game's lookup gives gamepad code 0x{:x} the control \"{}\"", a_code, found);
		return found;
	}

	std::string StateJson()
	{
		return std::format(R"("padCodes":{{"mode":"{}","gamePadMapType":{},"emulation":{},"scopes":{},"resorts":{},"lastEntries":{},"lastLogged":"{}"}})",
						   Live() == Mode::kPlayStation ? "playstation" : "xbox", GameType(), g_emulate.load() ? "true" : "false",
						   g_scopes, g_resorts, g_lastEntries, g_lastMode);
	}
}
