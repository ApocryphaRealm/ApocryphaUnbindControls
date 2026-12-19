#pragma once

// Unbind Vanilla Controls 1.6.0 - the PlayStation control map (Nexus report 181191369, 2026-12-05: binds scrambled with
// "DualShock 4 Full Support").
//
// The game supports a PlayStation pad natively (1.5.97 too, when no XInput pad is connected): when one is in use it switches the control map's gamepad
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
// (SCE_PAD_BUTTON values), the same button names on both, and from the table the game itself converts with. Back is the
// touch pad, 0x00100000: too big for the 16-bit key, it spills into the modifier behind it (PadCodesCore.h has the proof
// and the relabel itself).

#include <cstdint>
#include <string>

namespace padcodes
{
	enum class Mode : int { kXbox = 0, kPlayStation = 1 };

	// The family the live gamepad table is in now: the game's gamePadMapType, or the DevBench emulation when it is on.
	Mode Live();

	// A gamepad ButtonEvent code as an Xbox code (identity while the table is Xbox).
	std::uint32_t EventToXbox(std::uint32_t a_code);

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

	// DevBench op=padcodes: emulate=1 has the game's own SetGamePadType put the live table in PlayStation codes and makes
	// Live() say PlayStation (a test with no PlayStation pad); emulate=0 puts it back. Refused while a real PlayStation pad
	// has it there.
	bool SetEmulation(bool a_on, std::string& a_why);

	// DevBench op=padcodes press=<code>: the control the game's own lookup gives a gamepad button with this raw code (the
	// touch pad is 0x100000) in the contexts active now; "" when none. Nothing is pressed. Main thread.
	std::string ResolvePress(std::uint32_t a_code);
	std::string StateJson();  // "padCodes":{...} member
}
