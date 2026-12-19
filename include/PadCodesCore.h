#pragma once

// Unbind Vanilla Controls 1.7.0 - the Xbox <-> PlayStation relabel as plain functions, with no game types, so
// tools/pad_codes_check.cpp can run them outside the game. What they mean for the mod: PadCodes.h.
//
// Where the numbers come from (read from the game's own code and data, 2026-12-19; SE 1.5.97 and 1.7.104 code, tables also
// byte-identical in 1.6.1170):
//  - the pairs: the table SetGamePadType uses (Address Library SE 285270 / AE 236686), 32-bit values;
//  - the codes a PlayStation pad sends: the list its Poll walks (AE 236847);
//  - the layout: SetGamePadType (SE 67237 / AE 68537) and the press lookup (SE 67242 / AE 68542) both treat a mapping's
//    16-bit inputKey and the 16-bit modifier behind it as ONE 32-bit code. Every button but one fits the low half. The
//    touch pad (the game's Back) is 0x00100000, so in a PlayStation table it is inputKey 0x0000 WITH modifier 0x0010, and
//    a press matches only that pair. UVC 1.6.0 wrote inputKey 0x0000 with modifier 0, which no press can match.

#include <array>
#include <cstdint>
#include <utility>

namespace padcodes::core
{
	// One half (key or modifier), PlayStation -> Xbox. Thirteen of the game's pairs; the touch pad is handled as a pair
	// below. The last three are codes Skyrim never puts on a pad (Share 0x0001, the L2 and R2 buttons 0x0100 and 0x0200):
	// they take the three Xbox values the others leave free, so the relabel is a permutation and an entry UVC does not
	// touch comes back exactly as it was. 0x0000 (no modifier), 0x09-0x0c (LT, RT, LS, RS) and 0xFF (no key) stay.
	inline constexpr std::array<std::pair<std::uint16_t, std::uint16_t>, 16> kHalf{ {
		{ 0x0010, 0x0001 }, { 0x0040, 0x0002 }, { 0x0080, 0x0004 }, { 0x0020, 0x0008 }, { 0x0008, 0x0010 }, { 0x0002, 0x0040 },
		{ 0x0004, 0x0080 }, { 0x0400, 0x0100 }, { 0x0800, 0x0200 }, { 0x4000, 0x1000 }, { 0x2000, 0x2000 }, { 0x8000, 0x4000 },
		{ 0x1000, 0x8000 }, { 0x0001, 0x0020 }, { 0x0100, 0x0400 }, { 0x0200, 0x0800 },
	} };

	inline constexpr std::uint16_t kXboxBack = 0x0020;
	inline constexpr std::uint32_t kTouchPadCode = 0x00100000;  // SCE_PAD_BUTTON_TOUCH_PAD

	struct Pair
	{
		std::uint16_t key;
		std::uint16_t modifier;
		constexpr bool operator==(const Pair&) const = default;
	};

	constexpr Pair Split(std::uint32_t a_code) { return { static_cast<std::uint16_t>(a_code & 0xFFFF), static_cast<std::uint16_t>(a_code >> 16) }; }

	inline constexpr Pair kTouchPad = Split(kTouchPadCode);  // { 0x0000, 0x0010 }

	constexpr std::uint16_t HalfToXbox(std::uint16_t a_code)
	{
		for (const auto& [ps, xbox] : kHalf) { if (ps == a_code) { return xbox; } }
		return a_code;
	}

	constexpr std::uint16_t HalfToPlayStation(std::uint16_t a_code)
	{
		for (const auto& [ps, xbox] : kHalf) { if (xbox == a_code) { return ps; } }
		return a_code;
	}

	// The touch pad pair becomes plain Back. Plain Share would have become plain Back by the halves, so it takes the value
	// the touch pad pair leaves free: the two swap places and the whole stays one-to-one.
	constexpr Pair ToXbox(Pair a_p)
	{
		constexpr Pair kShare{ 0x0001, 0 };
		if (a_p == kTouchPad) { a_p = kShare; }
		else if (a_p == kShare) { a_p = kTouchPad; }
		return { HalfToXbox(a_p.key), HalfToXbox(a_p.modifier) };
	}

	constexpr Pair ToPlayStation(Pair a_p)
	{
		constexpr Pair kShare{ 0x0001, 0 };
		const Pair p{ HalfToPlayStation(a_p.key), HalfToPlayStation(a_p.modifier) };
		if (p == kTouchPad) { return kShare; }
		if (p == kShare) { return kTouchPad; }
		return p;
	}

	// The game's combination pass compares a mapping's 16-bit halves with whole 32-bit button codes, so in a PlayStation
	// table the touch pad can be neither the button of a combination nor the one held. (Xbox codes in.)
	constexpr bool ImpossibleOnPlayStation(Pair a_xbox)
	{
		return a_xbox.modifier == kXboxBack || (a_xbox.key == kXboxBack && a_xbox.modifier != 0);
	}

	static_assert(ToXbox({ 0x0000, 0x0010 }) == Pair{ 0x0020, 0 });
	static_assert(ToPlayStation({ 0x0020, 0 }) == Pair{ 0x0000, 0x0010 });
}
