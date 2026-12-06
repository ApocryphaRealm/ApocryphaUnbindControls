// Unbind Vanilla Controls - own code, GPL-3.0-or-later. See PadCodes.h for why this exists.
#include "PCH.h"

#include "PadCodes.h"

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

		// Table key, PlayStation -> Xbox. The first fourteen are the game's two files row by row (gamepadorbis.txt /
		// gamepad.txt, AE 1.6.1170's Skyrim - Interface.bsa): Up 0x0010/0x0001, Down 0x0040/0x0002, Left 0x0080/0x0004,
		// Right 0x0020/0x0008, Start (Options) 0x0008/0x0010, Back (touch pad 0x00100000, stored as 0x0000 - assumed)
		// /0x0020, L3 0x0002/0x0040, R3 0x0004/0x0080, LB (L1) 0x0400/0x0100, RB (R1) 0x0800/0x0200, A (Cross)
		// 0x4000/0x1000, B (Circle) 0x2000/0x2000, X (Square) 0x8000/0x4000, Y (Triangle) 0x1000/0x8000. LT, RT, LS and RS
		// (0x09-0x0c) are the same in both files. The last three close the cycle so the relabel is a permutation: Share
		// 0x0001, L2 button 0x0100 and R2 button 0x0200 are never put on a pad by Skyrim; they take the three Xbox values
		// the first fourteen leave free, so an entry UVC does not touch comes back exactly as it was.
		constexpr std::array<std::pair<std::uint16_t, std::uint16_t>, 17> kTable{ {
			{ 0x0010, 0x0001 }, { 0x0040, 0x0002 }, { 0x0080, 0x0004 }, { 0x0020, 0x0008 }, { 0x0008, 0x0010 }, { 0x0000, 0x0020 },
			{ 0x0002, 0x0040 }, { 0x0004, 0x0080 }, { 0x0400, 0x0100 }, { 0x0800, 0x0200 }, { 0x4000, 0x1000 }, { 0x2000, 0x2000 },
			{ 0x8000, 0x4000 }, { 0x1000, 0x8000 },
			{ 0x0001, 0x0000 }, { 0x0100, 0x0400 }, { 0x0200, 0x0800 },
		} };

		// The modifier half: 0 means "no modifier" and must stay 0, so Back pairs with the Share slot here instead.
		constexpr std::array<std::pair<std::uint16_t, std::uint16_t>, 16> kModifierTable{ {
			{ 0x0010, 0x0001 }, { 0x0040, 0x0002 }, { 0x0080, 0x0004 }, { 0x0020, 0x0008 }, { 0x0008, 0x0010 }, { 0x0001, 0x0020 },
			{ 0x0002, 0x0040 }, { 0x0004, 0x0080 }, { 0x0400, 0x0100 }, { 0x0800, 0x0200 }, { 0x4000, 0x1000 }, { 0x2000, 0x2000 },
			{ 0x8000, 0x4000 }, { 0x1000, 0x8000 }, { 0x0100, 0x0400 }, { 0x0200, 0x0800 },
		} };

		// A button event's code, SCE_PAD_BUTTON -> Xbox (CommonLibSSE-NG BSPCOrbisGamepadDevice::Keys; the touch pad is Back).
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

		// Native PlayStation support exists from 1.6.1130; before it the table is always Xbox.
		bool HasNativePlayStation()
		{
			static const bool s_value = [] {
				if (!REL::Module::IsAE()) { return false; }
				return REL::Module::get().version().compare(SKSE::RUNTIME_SSE_1_6_1130) != std::strong_ordering::less;
			}();
			return s_value;
		}

		int GameType()
		{
			if (!HasNativePlayStation()) { return -1; }
			const auto* map = RE::ControlMap::GetSingleton();
			if (!map) { return -2; }
			return static_cast<int>(map->GetGamePadType());
		}

		template <class T, std::size_t N>
		T Forward(const std::array<std::pair<T, T>, N>& a_table, T a_code)
		{
			for (const auto& [ps, xbox] : a_table) { if (ps == a_code) { return xbox; } }
			return a_code;
		}

		template <class T, std::size_t N>
		T Backward(const std::array<std::pair<T, T>, N>& a_table, T a_code)
		{
			for (const auto& [ps, xbox] : a_table) { if (xbox == a_code) { return ps; } }
			return a_code;
		}

		std::uint16_t ModifierToXbox(std::uint16_t a_m) { return (a_m == 0 || a_m == kUnmapped) ? a_m : Forward(kModifierTable, a_m); }
		std::uint16_t ModifierToTable(std::uint16_t a_m) { return (a_m == 0 || a_m == kUnmapped) ? a_m : Backward(kModifierTable, a_m); }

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
						m.inputKey = TableToXbox(m.inputKey);
						m.modifier = ModifierToXbox(m.modifier);
					}
					else
					{
						m.inputKey = XboxToTable(m.inputKey);
						m.modifier = ModifierToTable(m.modifier);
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

	std::uint16_t TableToXbox(std::uint16_t a_key) { return a_key == kUnmapped ? a_key : Forward(kTable, a_key); }
	std::uint16_t XboxToTable(std::uint16_t a_key) { return a_key == kUnmapped ? a_key : Backward(kTable, a_key); }

	void NoteMode(const char* a_when)
	{
		const int type = GameType();
		const int mode = static_cast<int>(Live());
		const int key = mode * 16 + (type + 2);
		if (g_lastLogged.exchange(key) == key) { return; }
		std::string why;
		if (g_emulate.load()) { why = "DevBench emulation"; }
		else if (type == -1) { why = "this runtime has no native PlayStation pad support (before 1.6.1130)"; }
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
		if (!RE::ControlMap::GetSingleton())
		{
			a_why = "ControlMap singleton is null";
			return false;
		}
		// on: Xbox -> PlayStation, as the game does when a PlayStation pad takes over; off: back.
		const int n = Relabel(!a_on, true);
		g_emulate.store(a_on);
		logger::info("pad codes: DevBench emulation {} - {} gamepad entries relabelled to {} codes (pad presses resolve wrongly while it is on)",
					 a_on ? "ON" : "OFF", n, a_on ? "PlayStation" : "Xbox");
		NoteMode(a_on ? "emulation on" : "emulation off");
		a_why = std::format("{} entries relabelled", n);
		return true;
	}

	std::string StateJson()
	{
		return std::format(R"("padCodes":{{"mode":"{}","gamePadMapType":{},"nativePlayStationRuntime":{},"emulation":{},"scopes":{},"resorts":{},"lastEntries":{},"lastLogged":"{}"}})",
						   Live() == Mode::kPlayStation ? "playstation" : "xbox", GameType(), HasNativePlayStation() ? "true" : "false", g_emulate.load() ? "true" : "false",
						   g_scopes, g_resorts, g_lastEntries, g_lastMode);
	}
}
