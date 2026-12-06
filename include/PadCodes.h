#pragma once

// Unbind Vanilla Controls 1.6.0 - the PlayStation control map (Nexus report 181191369, 2026-12-05: binds scrambled with
// "DualShock 4 Full Support").
//
// Since 1.6.1130 the game supports a PlayStation pad natively: when one is in use it switches the control map's gamepad
// table from Xbox codes to PlayStation codes (ControlMap::gamePadMapType kDirectX 0 -> kOrbis 1, through
// ControlMap::SetGamePadType, Address Library SE 67237 / AE 68537), and the pad's button events carry PlayStation codes too.
// UVC keeps every gamepad key in Xbox codes (its INI, controlmap.txt's own spelling). This file is the one place the two
// families meet:
//
//  - Scope: while one is alive and the live table is in PlayStation codes, every gamepad array of the
//    live map is relabelled to Xbox codes; when the outermost one ends it is relabelled back (and re-sorted if UVC moved
//    something). The relabel is a permutation of the 16-bit codes, so an entry UVC did not touch comes back bit-identical.
//  - EventToXbox: a button event's code from the gamepad, as an Xbox code.
//
// The pairs come from the game's own files: Interface\Controls\PC\gamepad.txt (XINPUT values) and gamepadorbis.txt
// (SCE_PAD_BUTTON values), the same button names on both. Back is the touch pad, 0x00100000, which does not fit the
// table's 16-bit key: the table side assumes the game stores it as 0x0000 (unverified - see the CHANGELOG).
// On 1.5.97 and AE before 1.6.1130 the table is always Xbox and nothing here does anything.

#include <cstdint>
#include <string>

namespace padcodes
{
	enum class Mode : int { kXbox = 0, kPlayStation = 1 };

	// The family the live gamepad table is in now: the game's gamePadMapType, or the DevBench emulation when it is on.
	Mode Live();

	// A gamepad ButtonEvent code as an Xbox code (identity while the table is Xbox).
	std::uint32_t EventToXbox(std::uint32_t a_code);

	// The 16-bit table relabel, both ways (identity for codes Skyrim never puts on a pad).
	std::uint16_t TableToXbox(std::uint16_t a_key);
	std::uint16_t XboxToTable(std::uint16_t a_key);

	// See above. One thread owns the relabelled table at a time (nesting on that thread is free); another thread waits up to
	// 100 ms and then goes on unconverted, with a warning.
	class Scope
	{
	public:
		Scope();
		~Scope();
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		bool _converted{ false };
	};

	// At kDataLoaded and at each apply: logs the mode once per change ("pad codes: ...").
	void NoteMode(const char* a_when);

	// DevBench op=padcodes: emulate=1 relabels the live table to PlayStation codes and makes Live() say PlayStation
	// (a test with no PlayStation pad); emulate=0 relabels it back. Refused while the game's own table is PlayStation.
	bool SetEmulation(bool a_on, std::string& a_why);
	std::string StateJson();  // "padCodes":{...} member
}
