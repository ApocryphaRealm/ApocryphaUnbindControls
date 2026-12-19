// Offline check of include/PadCodesCore.h: the game's own pairs, the round trip and one-to-one. Run pad_codes_check.bat.
#include "../include/PadCodesCore.h"

#include <cstdio>
#include <set>
#include <vector>

using namespace padcodes::core;

int main()
{
	int fail = 0;
	auto check = [&](bool a_ok, const char* a_what) { std::printf("%s  %s\n", a_ok ? "PASS" : "FAIL", a_what); if (!a_ok) { ++fail; } };

	// Address Library SE 285270 / AE 236686, as read from SkyrimSE.exe: Xbox code, PlayStation code.
	constexpr std::pair<std::uint32_t, std::uint32_t> kGame[]{ { 0x1, 0x10 }, { 0x2, 0x40 }, { 0x4, 0x80 }, { 0x8, 0x20 }, { 0x10, 0x8 }, { 0x20, 0x100000 },
		{ 0x40, 0x2 }, { 0x80, 0x4 }, { 0x100, 0x400 }, { 0x200, 0x800 }, { 0x1000, 0x4000 }, { 0x2000, 0x2000 }, { 0x4000, 0x8000 }, { 0x8000, 0x1000 } };
	bool game = true;
	for (const auto& [xbox, ps] : kGame) { game = game && ToXbox(Split(ps)) == Split(xbox) && ToPlayStation(Split(xbox)) == Split(ps); }
	check(game, "all 14 of the game's pairs convert both ways, the touch pad included");

	bool fixed = true;
	for (std::uint16_t k : { 0x00, 0x09, 0x0a, 0x0b, 0x0c, 0xFF }) { fixed = fixed && ToXbox({ k, 0 }) == Pair{ k, 0 } && ToPlayStation({ k, 0 }) == Pair{ k, 0 }; }
	check(fixed, "no key, LT, RT, LS, RS and 0 stay as they are");

	std::vector<std::uint16_t> mods{ 0, 0x09, 0x0a, 0x0b, 0x0c, 0xFF };
	for (int b = 0; b < 16; ++b) { mods.push_back(static_cast<std::uint16_t>(1u << b)); }
	bool round = true, oneToOne = true;
	std::set<std::uint32_t> seen;
	for (std::uint32_t k = 0; k < 0x10000; ++k)
	{
		for (const auto m : mods)
		{
			const Pair p{ static_cast<std::uint16_t>(k), m };
			const Pair x = ToXbox(p);
			round = round && ToPlayStation(x) == p && ToXbox(ToPlayStation(p)) == p;
			oneToOne = oneToOne && seen.insert(static_cast<std::uint32_t>(x.modifier) << 16 | x.key).second;
		}
	}
	check(round, "every key with every modifier round-trips");
	check(oneToOne, "no two pairs become the same pair");
	check(ImpossibleOnPlayStation({ 0x20, 0x200 }) && ImpossibleOnPlayStation({ 0x1000, 0x20 }) && !ImpossibleOnPlayStation({ 0x20, 0 }) && !ImpossibleOnPlayStation({ 0x1000, 0x200 }),
		"a combination on the touch pad is named impossible, the touch pad alone and other combinations are not");
	std::printf("%d failed\n", fail);
	return fail;
}
