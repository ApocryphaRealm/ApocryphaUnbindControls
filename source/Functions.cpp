#include "PCH.h"

#include "Functions.h"

#include "GamepadPP.h"

#include "IniLineCore.h"
#include "InputManagerApi.h"
#include "JsonValueCore.h"

#include "Unbinder.h"
#include "utils/Logger.h"

#include "REX/W32/KERNEL32.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>

namespace functions
{
	namespace
	{
		std::mutex g_lock;
		std::vector<Function> g_functions;
		std::string g_dataPath;  // the game's Data folder; "" until Install()

		bool IEquals(std::string_view a_lhs, std::string_view a_rhs)
		{
			return a_lhs.size() == a_rhs.size() &&
			       std::equal(a_lhs.begin(), a_lhs.end(), a_rhs.begin(),
			                  [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
		}

		std::string Trim(std::string_view a_text)
		{
			const auto first = a_text.find_first_not_of(" \t\r\n");
			if (first == std::string_view::npos) { return {}; }
			const auto last = a_text.find_last_not_of(" \t\r\n");
			return std::string(a_text.substr(first, last - first + 1));
		}

		bool IsSectionHeader(std::string_view a_line)
		{
			return a_line.size() >= 2 && a_line.front() == '[' && a_line.back() == ']';
		}

		// AMF's reserved keys, asked of whichever framework DLL is loaded - the same runtime question Unbinder asks
		// before applying a [Bound] line, so a function row cannot take the key that opens the menu either.
		bool IsAmfReserved(std::uint16_t a_key)
		{
			using func_t = std::uint32_t (*)(std::int32_t*, std::uint32_t);
			for (const char* dll : { "ApocryphaMenuFramework.dll", "SKSEMenuFramework.dll" })
			{
				const auto module = REX::W32::GetModuleHandleA(dll);
				if (!module) { continue; }
				const auto func = static_cast<func_t>(REX::W32::GetProcAddress(module, "SMF_GetReservedKeyCodes"));
				if (!func) { continue; }
				std::int32_t codes[32]{};
				const std::uint32_t count = func(codes, static_cast<std::uint32_t>(std::size(codes)));
				for (std::uint32_t i = 0; i < count && i < std::size(codes); ++i)
				{
					if (codes[i] == static_cast<std::int32_t>(a_key)) { return true; }
				}
				return false;
			}
			return false;
		}

		// Writes key=value inside a_section of a_lines (IniLineCore.h: a key that already holds the value is left as the
		// file has it, a changed value is replaced in place - batch 13, 2026-10-23).
		bool WriteKey(std::vector<std::string>& a_lines, const std::string& a_section, const std::string& a_key, const std::string& a_value)
		{
			return inicore::WriteKey(a_lines, a_section, a_key, a_value);
		}

		// The binding the Controls page shows for a family. Keyboard and mouse share one column there, so the keyboard
		// binding wins and the mouse one is shown when the keyboard has none.
		Binding ShownFor(const Function& a_function, bool a_gamepad)
		{
			if (a_gamepad) { return a_function.bind[2]; }
			if (a_function.bind[0].key != kUnbound) { return a_function.bind[0]; }
			return a_function.bind[1];
		}

		// A target path carries backslashes, which are an escape in JSON - the DevBench tool's reader rejects the
		// state object if they go out raw.
		std::string JsonText(std::string_view a_text)
		{
			std::string out;
			out.reserve(a_text.size());
			for (const char c : a_text)
			{
				if (c == '\\' || c == '"') { out += '\\'; }
				out += c;
			}
			return out;
		}

		std::string KeyText(std::uint16_t a_key, int a_device)
		{
			if (a_key == kUnbound) { return {}; }
			const char* name = unbinder::ButtonName(a_key, a_device);
			if (name && name[0]) { return name; }
			return std::format("0x{:02x}", a_key);
		}
	}

	namespace
	{
		std::string ReadTargetValue(const Target& a_target, const std::string& a_section, const std::string& a_key);

		// An on/off setting of another mod (a listed row's gate, HorsePower's petting). The Controls page asks once per visible
		// row per frame, so the file is read at most every two seconds; a change in that mod's own menu shows soon after.
		bool SettingOn(const Target& a_target)
		{
			static std::mutex lock;
			static std::map<std::string, std::pair<bool, std::int64_t>> cache;
			const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
			const std::string id = a_target.section + ":" + a_target.key;
			std::scoped_lock l(lock);
			const auto it = cache.find(id);
			if (it != cache.end() && now - it->second.second < 2000) { return it->second.first; }
			const std::string value = ReadTargetValue(a_target, a_target.section, a_target.key);
			const bool on = value == "1" || IEquals(value, "true");
			if (it == cache.end() || it->second.first != on) { logger::debug("functions: {} in {} is \"{}\": {}", id, a_target.file, value, on ? "on" : "off"); }
			cache[id] = { on, now };
			return on;
		}
	}

	// Is the mod this row points at actually installed?
	//
	// Asked of the file system, once per call, because it is the only honest answer available: a row exists to set
	// another mod's key, and with that mod absent the row would be a control that does nothing and a settings file
	// written for software that is not there. The owner asked exactly this before release - whether the mod is safe
	// to install without Wheeler, Stances NG or One Click Power Attack (2026-09-16).
	bool TargetPresent(const Function& a_function)
	{
		// A Gamepad++ row: while Gamepad++ is loaded and that slot holds a button it registers.
		if (a_function.target.gppSlot >= 0) { return gpp::SlotPad(a_function.target.gppSlot) != kUnbound; }
		if (g_dataPath.empty()) { return false; }
		const std::string& probe = a_function.target.requiresFile.empty() ? a_function.target.file : a_function.target.requiresFile;
		if (probe.empty()) { return false; }
		std::error_code ec;
		// Several names, comma-separated, when a listed row's mod has been seen under more than one.
		bool found = false;
		for (std::size_t from = 0; from <= probe.size() && !found;)
		{
			const auto comma = probe.find(',', from);
			found = std::filesystem::exists(std::filesystem::path(g_dataPath) / probe.substr(from, comma == std::string::npos ? std::string::npos : comma - from), ec) && !ec;
			from = comma == std::string::npos ? probe.size() + 1 : comma + 1;
		}
		if (!found) { return false; }
		if (a_function.target.readOnly && !a_function.target.key.empty() && !SettingOn(a_function.target)) { return false; }
		// An Input Manager row needs Input Manager too (its File is InputManager.dll), as well as the mod it is for.
		if (!a_function.target.api.empty() && !a_function.target.requiresFile.empty())
		{
			return std::filesystem::exists(std::filesystem::path(g_dataPath) / a_function.target.file, ec) && !ec;
		}
		return true;
	}

	bool IsPresentAt(std::size_t a_index)
	{
		Function copy;
		{
			std::scoped_lock l(g_lock);
			if (a_index >= g_functions.size()) { return false; }
			copy = g_functions[a_index];
		}
		return TargetPresent(copy);
	}

	bool SprintOrSneakPresent()
	{
		if (g_dataPath.empty()) { return false; }
		std::error_code ec;
		return std::filesystem::exists(std::filesystem::path(g_dataPath) / kSprintOrSneakFile, ec) && !ec;
	}

	std::vector<Function> GetPresentFunctions()
	{
		std::vector<Function> out;
		{
			std::scoped_lock l(g_lock);
			out = g_functions;
		}
		std::erase_if(out, [](const Function& a_f) { return !TargetPresent(a_f); });
		return out;
	}

	std::vector<Function> GetFunctions()
	{
		std::scoped_lock l(g_lock);
		return g_functions;
	}

	void SetFunctions(std::vector<Function> a_functions)
	{
		// Gamepad++'s rows (1.5.0) go last, after every row the INI declared, so no INI row's position moves. They are made
		// here every time, never saved (Settings.cpp skips them), and shown only while Gamepad++ reserves that button.
		std::erase_if(a_functions, [](const Function& a_f) { return a_f.target.gppSlot >= 0 || gpp::SlotOfRow(a_f.name) >= 0; });
		for (int slot = 0; slot < gpp::kSlotCount; ++slot)
		{
			Function f;
			f.name = gpp::SlotRow(slot);
			f.target.requiresFile = "Gamepad++.esp";
			f.target.none = -1;
			f.target.readOnly = true;
			f.target.gppSlot = slot;
			a_functions.push_back(std::move(f));
		}
		// Sprint or Sneak for Controller's row (1.6.0), made the same way: last, never saved, shown while its DLL is installed.
		std::erase_if(a_functions, [](const Function& a_f) { return a_f.target.sprintOrSneak || a_f.name == kSprintOrSneakRow; });
		{
			Function f;
			f.name = std::string(kSprintOrSneakRow);
			f.target.requiresFile = std::string(kSprintOrSneakFile);
			f.target.none = -1;
			f.target.readOnly = true;
			f.target.follows = "Sprint";
			f.target.sprintOrSneak = true;
			a_functions.push_back(std::move(f));
		}
		std::scoped_lock l(g_lock);
		g_functions = std::move(a_functions);
	}

	// One Click Power Attack already fires the power attack and already reads a key and a modifier; what it has no
	// place for is a player setting them where a player looks. MCM Helper keeps a mod's chosen values in
	// Data\MCM\Settings\<mod>.ini, which is the file OCPA reads over its shipped defaults, so that is what is written.
	// Shipped unbound: a row that arrived holding a button would take that button from whatever the player has on it.
	std::vector<Function> DefaultFunctions()
	{
		std::vector<Function> out;

		Function powerAttack;
		powerAttack.name = "Power Attack";
		powerAttack.target = { "MCM\\Settings\\OCPA.ini", "General", "", "iKeycode", "iModifierKey", -1,
							   "SKSE\\Plugins\\OneClickPowerAttack.dll" };
		out.push_back(std::move(powerAttack));

		// Stances (the owner, 2026-09-16: "we need to make a way for uvc to register stances then", then, after seeing
		// four rows: "the stances should just have a single Kiro that switches between stances when when toggled not a
		// bunch of different key rows"). So ONE row, not four. Stances NG has a cycling mode of its own - bUseCycling,
		// where the MID stance key steps through the stances - so the row drives that key and the other three are left
		// switched off. Its "off" value is 0, not -1 ("0 is to deactivate the key entirely"), which is why the no-key
		// value belongs to the target rather than to this mod.
		Function stance;
		stance.name = "Stance";
		stance.target = { "SKSE\\Plugins\\StancesNG.ini", "Keys", "", "iMidStanceKey", "iModifierKeyMidStance", 0,
						  "SKSE\\Plugins\\StancesNG.dll" };
		out.push_back(std::move(stance));

		// The wheel (the owner, 2026-09-16: "i want to add a wheeler row that says wheel menu. and overwrites
		// whatever is currently bound to our wheeler mod"). Wheeler keeps the key per DEVICE, so the row does too:
		// the gamepad Controls page drives [InputBindings.GamePad] and the keyboard page [InputBindings.MKB],
		// independently, which is what he asked for. Its "no key" value is 0, as the rest of that file uses.
		Function wheel;
		wheel.name = "Wheel Menu";
		wheel.target = { "SKSE\\Plugins\\wheeler\\Controls.ini", "InputBindings.MKB", "InputBindings.GamePad",
						 "toggleWheel", "toggleWheelModifier", 0, "SKSE\\Plugins\\wheeler.dll" };
		out.push_back(std::move(wheel));

		return out;
	}

	std::string Target::OptionsText() const
	{
		std::string out;
		if (gamepadFirst) { out = "padfirst"; }
		for (const auto& s : switches)
		{
			out += std::format("{}{}={}:{}={}/{}", out.empty() ? "" : ";", s.padOnly ? "padswitch" : "switch", s.section, s.key, s.bound, s.unbound);
		}
		if (!defaultsFile.empty()) { out += std::format("{}defaults={}", out.empty() ? "" : ";", defaultsFile); }
		if (!api.empty()) { out += std::format("{}api={}", out.empty() ? "" : ";", api); }
		if (!idCheck.empty()) { out += std::format("{}idcheck={}", out.empty() ? "" : ";", idCheck); }
		if (!block.empty()) { out += std::format("{}block={}", out.empty() ? "" : ";", block); }
		if (!alsoBlock.empty()) { out += std::format("{}also={}", out.empty() ? "" : ";", alsoBlock); }
		if (nativeCodes) { out += std::format("{}native", out.empty() ? "" : ";"); }
		if (readOnly) { out += std::format("{}readonly", out.empty() ? "" : ";"); }
		if (!follows.empty()) { out += std::format("{}follows={}", out.empty() ? "" : ";", follows); }
		return out;
	}

	bool Target::ParseOptions(const std::string& a_text, std::string& a_why)
	{
		std::size_t from = 0;
		while (from <= a_text.size())
		{
			const auto semi = a_text.find(';', from);
			const std::string token = Trim(a_text.substr(from, semi == std::string::npos ? std::string::npos : semi - from));
			from = semi == std::string::npos ? a_text.size() + 1 : semi + 1;
			if (token.empty()) { continue; }
			if (IEquals(token, "padfirst"))
			{
				gamepadFirst = true;
				continue;
			}
			if (IEquals(token, "native"))
			{
				nativeCodes = true;
				continue;
			}
			if (IEquals(token, "readonly"))
			{
				readOnly = true;
				continue;
			}
			const auto startsWith = [&](std::string_view a_prefix) {
				return token.size() > a_prefix.size() && IEquals(std::string_view(token).substr(0, a_prefix.size()), a_prefix);
			};
			constexpr std::string_view kAlso = "also=";
			if (startsWith(kAlso))
			{
				alsoBlock = Trim(token.substr(kAlso.size()));
				continue;
			}
			constexpr std::string_view kFollows = "follows=";
			if (startsWith(kFollows))
			{
				follows = Trim(token.substr(kFollows.size()));
				continue;
			}
			constexpr std::string_view kBlock = "block=";
			if (startsWith(kBlock))
			{
				block = Trim(token.substr(kBlock.size()));
				continue;
			}
			constexpr std::string_view kDefaults = "defaults=";
			if (startsWith(kDefaults))
			{
				defaultsFile = Trim(token.substr(kDefaults.size()));
				continue;
			}
			constexpr std::string_view kApi = "api=";
			if (startsWith(kApi))
			{
				api = Trim(token.substr(kApi.size()));
				if (!IEquals(api, "InputManager"))
				{
					a_why = std::format("api={} is not one this version drives (InputManager)", api);
					return false;
				}
				api = "InputManager";
				continue;
			}
			constexpr std::string_view kIdCheck = "idcheck=";
			if (startsWith(kIdCheck))
			{
				idCheck = Trim(token.substr(kIdCheck.size()));
				if (idCheck.find(':') == std::string::npos)
				{
					a_why = std::format("idcheck={} needs <JSON file>:<array key>", idCheck);
					return false;
				}
				continue;
			}
			const bool padOnly = startsWith("padswitch=");
			if (padOnly || startsWith("switch="))
			{
				// Section:Key=Bound/Unbound
				const std::string spec = token.substr(token.find('=') + 1);
				const auto colon = spec.find(':');
				const auto eq = spec.find('=', colon == std::string::npos ? 0 : colon);
				const auto slash = spec.find('/', eq == std::string::npos ? 0 : eq);
				if (colon == std::string::npos || eq == std::string::npos || slash == std::string::npos || colon == 0 || eq == colon + 1)
				{
					a_why = std::format("{} is Section:Key=Bound/Unbound", padOnly ? "padswitch" : "switch");
					return false;
				}
				Switch s;
				s.section = Trim(spec.substr(0, colon));
				s.key = Trim(spec.substr(colon + 1, eq - colon - 1));
				s.bound = Trim(spec.substr(eq + 1, slash - eq - 1));
				s.unbound = Trim(spec.substr(slash + 1));
				s.padOnly = padOnly;
				switches.push_back(std::move(s));
				continue;
			}
			a_why = std::format("unknown option \"{}\"", token);
			return false;
		}
		return true;
	}

	// The built-in adapters (1.2.0). One row per supported mod, named "<Function> (<Mod>)" so the row says which mod
	// it drives; each is shown only while that mod's file is there, and ships unbound - at the first load it adopts the
	// key the mod already has. Only mods that READ their key from a file can have one: a key kept in the save by a
	// Papyrus MCM (Convenient Horses ...) has no file to write, so those mods get no row - see DEFAULT-KEYS.md
	// (Immersive Horses 3.0 keeps its hotkeys in SKSE\plugins\Immersive Horses\Immersive Horses.json, "int" object, SKSE
	// codes, -1 = none - but its MCM script reads them only in OnConfigInit, once per save when SkyUI first starts its
	// menu; from then on the keys live in the save. A row would change nothing in the game being played, so it has none.) A mod that keeps its key in Input Manager (BFCO NG, Dodge for All) is driven through Input Manager's
	// API instead of a file (api=InputManager). Where each key lives was read from the mods' own files and source (2026-10-23). A mod picks the
	// new key up when IT reads its file: One Click Power Attack when the Journal closes, True Directional Movement and
	// DodgeFramework when their own MCM page closes, and the rest at the next game load (Simplest Horses, Press H to
	// Horse and BFCO read the key through a Papyrus script; the TK Dodge builds and Simple Lock-On at start-up).
	std::vector<Function> BuiltInAdapters()
	{
		std::vector<Function> out;
		const auto add = [&](const char* a_name, Target a_target) {
			Function f;
			f.name = a_name;
			f.target = std::move(a_target);
			out.push_back(std::move(f));
		};
		const auto target = [](const char* a_file, const char* a_section, const char* a_key, const char* a_modifierKey, int a_none,
								  const char* a_requires) {
			Target t;
			t.file = a_file;
			t.section = a_section;
			t.key = a_key;
			t.modifierKey = a_modifierKey;
			t.none = a_none;
			t.requiresFile = a_requires;
			return t;
		};

		// CALL HORSE. Simplest Horses: hold the key (0.7 s) and let go to call the horse, tap to make it follow or wait
		// (MCM Helper; RegisterForKey takes SKSE codes, so a pad button works). Press H to Horse: its horse key (MCM
		// Helper; hold 0.9 s for the treat / horse menu). One binding listed in GAMEPLAY and HORSEBACK (the owner, 2026-11-05: "it
		// should be in both horseback and gameplay, just like in The Witcher 3. Some keybinds are tied to multiple contexts").
		// Named for what the key does. Simplest Horses (its OnKeyUp, read from the script): a tap with the crosshair on your
		// mount, or while riding it, opens its inventory; any other tap toggles wait and follow; a hold calls it. Press H to
		// Horse: a tap at your horse opens its inventory, a tap on foot aimed at nothing calls it. A row name is the row's
		// identity on the page, so the second mod's row keeps its mod's name.
		{
			Target t = target("MCM\\Settings\\SimplestHorses.ini", "Main", "iHorse_hotkey", "", -1, "SimplestHorses.esp");
			t.alsoBlock = std::string(kHorseBlock);
			add("Call Horse / Horse Inventory", std::move(t));
		}
		{
			Target t = target("MCM\\Settings\\H2Horse.ini", "General", "iHorseKey", "", -1, "H2Horse.esp");
			t.alsoBlock = std::string(kHorseBlock);
			add("Call Horse / Horse Inventory (Press H to Horse)", std::move(t));
		}

		// LISTED ROWS IN HORSEBACK (the owner, 2026-11-03: "that should be listed in the horse context"). Each is something a
		// mod does with a key this mod cannot set for it.
		// Better Third Person Selection hooks the game's ActivateHandler, so it acts on the Activate user event: while
		// bIsHoldToDismountEnabled is on, holding Activate dismounts (fHoldToDismountTime, its MCM) and a tap only activates
		// what is selected (bIsEnabledOnHorseBack). Its keys therefore move with the HORSEBACK Activate row.
		{
			Target t = target("MCM\\Settings\\BetterThirdPersonSelection.ini", "General", "bIsHoldToDismountEnabled", "", -1, "SKSE\\Plugins\\BetterThirdPersonSelection.dll");
			t.block = std::string(kHorseBlock);
			t.readOnly = true;
			t.follows = "Activate";
			add("Hold Activate to Dismount (BTPS)", std::move(t));
		}
		{
			Target t = target("MCM\\Settings\\BetterThirdPersonSelection.ini", "General", "bIsEnabledOnHorseBack", "", -1, "SKSE\\Plugins\\BetterThirdPersonSelection.dll");
			t.block = std::string(kHorseBlock);
			t.readOnly = true;
			t.follows = "Activate";
			add("Tap Activate to Use Target (BTPS)", std::move(t));
		}
		// HorsePower's experimental horse attack: both attack user events pressed together with a weapon drawn. Off by default.
		// (Its petting is a real row, on the Sneak control: Unbinder.cpp, kHorsePetRow.)
		{
			Target t = target("SKSE\\Plugins\\HorsepowerCustom.ini", "Experimental", "bEnableManualHorseAttacks", "", -1, "SKSE\\Plugins\\HorsePower.dll");
			t.defaultsFile = "SKSE\\Plugins\\HorsePower.ini";
			t.block = std::string(kHorseBlock);
			t.readOnly = true;
			t.follows = "Right Attack/Block";
			add("Both Attacks for Horse Attack (HorsePower)", std::move(t));
		}
		// Convenient Horses keeps its keys in its Papyrus MCM, in the save (see above): nothing to write, so it is listed only,
		// and only while its plugin is there. Not on the owner's list when this was written, so the name and plugin come from
		// the owner's description and its public pages, not from its files.
		{
			Target t = target("", "", "", "", -1, "Convenient Horses.esp,ConvenientHorses.esp");
			t.block = std::string(kHorseBlock);
			t.readOnly = true;
			add("Horse Charge (Convenient Horses)", std::move(t));
		}

		// DODGE. The four TK Dodge "RE" builds all ship TK_Dodge_RE.dll, so each is told apart by its own settings file.
		// TK Dodge RE and TK Dodge NG: [Main] DodgeHotkey, no "none" of their own - 0 is a key no input produces.
		add("Dodge (TK Dodge RE)", target("SKSE\\Plugins\\TK Dodge RE.ini", "Main", "DodgeHotkey", "", 0, "SKSE\\Plugins\\TK Dodge RE.ini"));
		// TK Dodge RE Addon: tk-dodge.toml holds the defaults, the player's tk-dodge_custom.toml overrides it; its input
		// handler skips 1 ("no key").
		{
			Target t = target("SKSE\\Plugins\\tk-dodge_custom.toml", "Settings", "uDodgeKey", "", 1, "SKSE\\Plugins\\tk-dodge.toml");
			t.defaultsFile = "SKSE\\Plugins\\tk-dodge.toml";
			add("Dodge (TK Dodge RE Addon)", std::move(t));
		}
		// TK Dodge AIO (ours): the Addon's settings under its own file; 1 is "no key" as in the Addon.
		add("Dodge (TK Dodge AIO)", target("SKSE\\Plugins\\TK Dodge AIO.ini", "Settings", "uDodgeKey", "", 1, "SKSE\\Plugins\\TK Dodge AIO.ini"));
		// Dodge - MCO's DodgeFramework reads only the player's MCM Helper file, and ignores uDodgeKey while
		// bUseSprintButton is 1 (its default: dodge on a tap of Sprint) - so a bound row turns that off, and clearing
		// the row gives the dodge back to Sprint.
		{
			Target t = target("MCM\\Settings\\DodgeFramework.ini", "Controls", "uDodgeKey", "", -1, "SKSE\\Plugins\\DodgeFramework.dll");
			t.switches.push_back({ "Controls", "bUseSprintButton", "0", "1", false });
			add("Dodge (DMCO)", std::move(t));
		}
		// Dodge for All: its own Input Manager actions, found by name - one key tapped once to step, twice to roll, and
		// with Left Shift held to dash. The row moves the step's key, and the roll and dash with it while they share it.
		{
			Target t = target("SKSE\\Plugins\\InputManager.dll", "", "Dodge Step,Dodge Roll,Dash", "", 0, "SKSE\\Plugins\\DodgeAll.dll");
			t.api = "InputManager";
			add("Dodge (Dodge for All)", std::move(t));
		}

		// POWER ATTACK. One Click Power Attack is the shipped "Power Attack" row (DefaultFunctions). BFCO keeps its own
		// power-attack key and modifier (MCM Helper, SCSI-ACTbfco-Main). Told apart by its plugin, not BFCO.dll: BFCO NG
		// ships a BFCO.dll too but keeps its keys in Input Manager, which has no file this row could write.
		add("Power Attack (BFCO)", target("MCM\\Settings\\SCSI-ACTbfco-Main.ini", "Controls", "iKeyAttackPowerNUM", "iKeyAttackPowerNUMmodf", -1,
										  "SCSI-ACTbfco-Main.esp"));
		// Simple Power Attack SKSE: [General] in SimplePowerAttack.ini, SKSE codes, 0 = no key for keys and modifiers alike.
		// It reads the file once, at data load (or from its own "Reload from INI" button), so a key set here applies at the
		// next game start - and its "Save to INI" button writes back what IT holds, over an edit made since that start.
		add("Power Attack (Simple Power Attack)", target("SKSE\\Plugins\\SimplePowerAttack.ini", "General", "iKeycode", "iRightMod", 0,
														  "SKSE\\Plugins\\SimplePowerAttack.dll"));
		add("Left Power Attack (Simple Power Attack)", target("SKSE\\Plugins\\SimplePowerAttack.ini", "General", "iLeftKeycode", "iLeftMod", 0,
															   "SKSE\\Plugins\\SimplePowerAttack.dll"));
		add("Dual Power Attack (Simple Power Attack)", target("SKSE\\Plugins\\SimplePowerAttack.ini", "General", "iDualKeycode", "iDualMod", 0,
															   "SKSE\\Plugins\\SimplePowerAttack.dll"));
		// BFCO NG keeps no key of its own: the player picks which Input Manager actions are its power attack, and it saves
		// their ids in Settings.json. Ids are positions that move when a mod adds actions (test 4259 - Functions.h), so the
		// row drives Input Manager's own "Power Attack" action BY NAME, and BFCO NG's saved id is only checked against it
		// (idcheck): when that id names some other action now, the log says BFCO NG needs its power attack picked again.
		{
			Target t = target("SKSE\\Plugins\\InputManager.dll", "", "Power Attack", "", 0, "BFCO NG.esp");
			t.api = "InputManager";
			t.idCheck = "SKSE\\Plugins\\BFCO NG\\Settings.json:PowerAttackActionIDs";
			add("Power Attack (BFCO NG)", std::move(t));
		}

		// TARGET LOCK. (staalo18's Target Lock Extension, Nexus 160556, replaces TrueDirectionalMovement.dll and keeps the
		// same MCM Helper file, section and keys, so this row drives it too - tools\adapter-fixtures says so and
		// check_adapters.py holds the row to it.) True Directional Movement keeps ONE uTargetLockKey for every device, and on a pad the lock follows
		// the Toggle POV button unless bTargetLockUsePOVSwitchGamepad is 0 (the owner, 2026-10-23: "when the player binds
		// a gamepad button, set UsePOVSwitchGamepad=0 so the dedicated key wins"). So the pad binding wins the key, and
		// clearing it gives the lock back to Toggle POV.
		{
			Target t = target("MCM\\Settings\\TrueDirectionalMovement.ini", "Keys", "uTargetLockKey", "", -1, "SKSE\\Plugins\\TrueDirectionalMovement.dll");
			t.gamepadFirst = true;
			t.switches.push_back({ "TargetLock", "bTargetLockUsePOVSwitchGamepad", "0", "1", true });
			add("Target Lock (True Directional Movement)", std::move(t));
		}
		// Simple Lock-On SE: [Settings] uHotKey; a code past the last SKSE button never matches, so -1 is "no key".
		add("Target Lock (Simple Lock-On)", target("SKSE\\Plugins\\SimpleLockOn.ini", "Settings", "uHotKey", "", -1, "SKSE\\Plugins\\SimpleLockOn.dll"));

		// DUAL WIELD PARRYING (the owner, 2026-12-19: "Add the dual-wield parrying unbind row"; Nexus comment 181791558).
		// Dual Wield Parrying SKSE (Borgut1337, Nexus 85505) reads [DualWieldParrying] ParryKey and ParryKey2 - two keys it
		// listens to at once, both in the SKSE numbering (DX scan codes, 266-281 gamepad), "a big number like 1000000" for
		// none - once, at game start (its Settings::Load at plugin load). Read from its source (DennisSoemers/
		// DualWieldParryingSKSE 1.7.0, src/Settings.cpp, src/InputEventHandler.cpp). So the row is a split target on
		// those two names: the keyboard key goes to ParryKey, the controller button to ParryKey2, and binding one never
		// clears the other. Its Modifier and Modifier2 share the section under two names, which a split row cannot
		// tell apart, so the row leaves both alone. 1.7.0 keeps the file as DualWieldParryingSKSE.ini; the 1.6.1130+
		// build ("NG", itahol/DualWieldParryingNG, also shipped by the SKSE Menu Framework Integration, Nexus 175387)
		// keeps the same keys in DualWieldParryingNG.ini beside DualWieldParryingNG.dll - so two rows, each shown only
		// while its build is there. 1.7.0's DLL name is not proven from its archive, so its row is gated on the INI, which
		// the DLL itself writes at every start.
		{
			Target t = target("SKSE\\Plugins\\DualWieldParryingSKSE.ini", "DualWieldParrying", "ParryKey", "", 1000000, "SKSE\\Plugins\\DualWieldParryingSKSE.ini");
			t.gamepadSection = "DualWieldParrying";
			t.gamepadKey = "ParryKey2";
			add("Dual Wield Parrying", std::move(t));
		}
		{
			Target t = target("SKSE\\Plugins\\DualWieldParryingNG.ini", "DualWieldParrying", "ParryKey", "", 1000000, "SKSE\\Plugins\\DualWieldParryingNG.dll");
			t.gamepadSection = "DualWieldParrying";
			t.gamepadKey = "ParryKey2";
			add("Dual Wield Parrying (NG)", std::move(t));
		}

		// MAP SELECTOR. World Map Selector for Controller (ours): the key and button that open its map list on the world
		// map, [Controls] MapMenuKey / MapMenuButton, in the game's own codes in hex; 0 turns one off. It reads them each time
		// the world map opens, so a key set here applies at the next map. Listed with the other map buttons, in IN MAP.
		{
			Target t = target("SKSE\\Plugins\\WorldMapSelectorForController.ini", "Controls", "MapMenuKey", "", 0, "SKSE\\Plugins\\WorldMapSelectorForController.dll");
			t.gamepadSection = "Controls";
			t.gamepadKey = "MapMenuButton";
			t.block = "IN MAP";
			t.nativeCodes = true;
			add("Map Selector", std::move(t));
		}

		// SCAVENGER SENSE (KShakes, Nexus 188380, 0.10.1beta; the owner, 2026-11-01: "a row in UVC"). Its settings menu is
		// SKSE Menu Framework, it has no MCM Helper file and no control map: it reads built-in defaults, then the installer's
		// fragments in SKSE\Plugins\ScavengerSense_setup\ (10-kshakes.ini holds every key), then the player's own
		// SKSE\Plugins\ScavengerSense.ini key by key - the file its menu's "Save to INI" writes, and the only one these rows
		// write (never a setup fragment). One key per device, both in one section under two names, in the SKSE numbering
		// (DX scan codes, 256+ mouse, 266-281 gamepad), -1 = no key - so each row is a split target like Back Pocket's.
		//   Sense Sweep  [Hotkey] keyboard / gamepad (Y / A; the press is not swallowed, so A keeps its vanilla job).
		//   Trail Key    [Tracks] key / gamepad - the trail key of its "single" key layout (keyMode); the shipped
		//                "allinone" layout puts marking and wiping on the sweep key instead.
		//   Mark / Show Trails / Wipe Trails  [Tracks] markKey / markGamepad, showKey / showGamepad, wipeKey / wipeGamepad -
		//                the "multi" layout's keys, unbound out of the box.
		{
			Target t = target("SKSE\\Plugins\\ScavengerSense.ini", "Hotkey", "keyboard", "", -1, "SKSE\\Plugins\\ScavengerSense.dll");
			t.gamepadSection = "Hotkey";
			t.gamepadKey = "gamepad";
			t.defaultsFile = "SKSE\\Plugins\\ScavengerSense_setup\\10-kshakes.ini";
			add("Sense Sweep (Scavenger Sense)", std::move(t));
		}
		{
			Target t = target("SKSE\\Plugins\\ScavengerSense.ini", "Tracks", "key", "", -1, "SKSE\\Plugins\\ScavengerSense.dll");
			t.gamepadSection = "Tracks";
			t.gamepadKey = "gamepad";
			t.defaultsFile = "SKSE\\Plugins\\ScavengerSense_setup\\10-kshakes.ini";
			add("Trail Key (Scavenger Sense)", std::move(t));
		}
		{
			Target t = target("SKSE\\Plugins\\ScavengerSense.ini", "Tracks", "markKey", "", -1, "SKSE\\Plugins\\ScavengerSense.dll");
			t.gamepadSection = "Tracks";
			t.gamepadKey = "markGamepad";
			t.defaultsFile = "SKSE\\Plugins\\ScavengerSense_setup\\10-kshakes.ini";
			add("Mark (Scavenger Sense)", std::move(t));
		}
		{
			Target t = target("SKSE\\Plugins\\ScavengerSense.ini", "Tracks", "showKey", "", -1, "SKSE\\Plugins\\ScavengerSense.dll");
			t.gamepadSection = "Tracks";
			t.gamepadKey = "showGamepad";
			t.defaultsFile = "SKSE\\Plugins\\ScavengerSense_setup\\10-kshakes.ini";
			add("Show Trails (Scavenger Sense)", std::move(t));
		}
		{
			Target t = target("SKSE\\Plugins\\ScavengerSense.ini", "Tracks", "wipeKey", "", -1, "SKSE\\Plugins\\ScavengerSense.dll");
			t.gamepadSection = "Tracks";
			t.gamepadKey = "wipeGamepad";
			t.defaultsFile = "SKSE\\Plugins\\ScavengerSense_setup\\10-kshakes.ini";
			add("Wipe Trails (Scavenger Sense)", std::move(t));
		}
		return out;
	}

	int MergeBuiltIns(std::vector<Function>& a_list)
	{
		int added = 0;
		// Back Pocket is a shipped [Functions] line, not a built-in, and acts only in the item menus: listed in ITEMS, where the
		// Inventory's own Charge Item is (the owner, 2026-11-05). An INI saved before that keeps its keys and takes the block.
		for (auto& f : a_list)
		{
			if (IEquals(f.name, "Back Pocket") && f.target.block.empty())
			{
				logger::info("[Functions]: \"{}\" is listed in ITEMS now", f.name);
				f.target.block = "ITEMS";
			}
		}
		for (auto& b : BuiltInAdapters())
		{
			// A 1.2.0 test INI saved the BFCO NG row with "ids=..." as its Key: ids are positions (Functions.h), so the row
			// takes the built-in's by-name Key and idcheck, keeping its keys and its place.
			for (auto& f : a_list)
			{
				if (!b.target.api.empty() && IEquals(f.name, b.name) && !f.target.api.empty() && f.target.key.rfind("ids=", 0) == 0)
				{
					logger::info("[Functions]: \"{}\" - Key \"{}\" names Input Manager ids, which move; now \"{}\" by name (idcheck={})",
								 f.name, f.target.key, b.target.key, b.target.idCheck);
					f.target.key = b.target.key;
					f.target.idCheck = b.target.idCheck;
				}
			}
			// A row saved before it moved to another block of the page (Call Horse out of HORSEBACK, 2026-11-05) keeps its keys and takes the block.
			for (auto& f : a_list)
			{
				// Call Horse's rows took a new name with their second place (2026-11-05): the saved row is the same setting of the same mod.
				if (!IEquals(f.name, b.name) && f.name.rfind("Call Horse (", 0) == 0 && IEquals(f.target.file, b.target.file) && IEquals(f.target.key, b.target.key))
				{
					logger::info("[Functions]: \"{}\" is \"{}\" now", f.name, b.name);
					f.name = b.name;
				}
				if (!IEquals(f.target.block, b.target.block) && IEquals(f.name, b.name))
				{
					logger::info("[Functions]: \"{}\" is listed in {} now", f.name, b.target.block.empty() ? "GAMEPLAY" : b.target.block);
					f.target.block = b.target.block;
				}
				if (IEquals(f.name, b.name)) { f.target.alsoBlock = b.target.alsoBlock; }
			}
			const bool have = std::any_of(a_list.begin(), a_list.end(), [&](const Function& a_f) {
				return IEquals(a_f.name, b.name) ||
				       (IEquals(a_f.target.file, b.target.file) && IEquals(a_f.target.section, b.target.section) && IEquals(a_f.target.key, b.target.key));
			});
			if (have) { continue; }
			a_list.push_back(std::move(b));
			++added;
		}
		return added;
	}

	namespace
	{
		constexpr std::string_view kSecondPlace = "also:";
	}

	std::string SecondPlaceKey(std::string_view a_name) { return std::string(kSecondPlace) + std::string(a_name); }

	std::string RowNameOf(std::string_view a_rowKey)
	{
		return std::string(a_rowKey.starts_with(kSecondPlace) ? a_rowKey.substr(kSecondPlace.size()) : a_rowKey);
	}

	bool IsFunctionRow(std::string_view a_rowKey, std::size_t* a_index)
	{
		const std::string a_name = RowNameOf(a_rowKey);
		std::scoped_lock l(g_lock);
		for (std::size_t i = 0; i < g_functions.size(); ++i)
		{
			if (IEquals(g_functions[i].name, a_name))
			{
				// Absent mod, absent row: the Controls page does not draw it, so nothing may remap it either.
				if (!TargetPresent(g_functions[i])) { return false; }
				if (a_index) { *a_index = i; }
				return true;
			}
		}
		return false;
	}

	Binding ShownBinding(std::size_t a_index, bool a_gamepad)
	{
		std::scoped_lock l(g_lock);
		if (a_index >= g_functions.size()) { return {}; }
		return ShownFor(g_functions[a_index], a_gamepad);
	}

	std::string ShownText(std::size_t a_index, bool a_gamepad)
	{
		std::scoped_lock l(g_lock);
		if (a_index >= g_functions.size()) { return {}; }
		const Binding b = ShownFor(g_functions[a_index], a_gamepad);
		if (b.key == kUnbound) { return {}; }
		const int device = a_gamepad ? 2 : (g_functions[a_index].bind[0].key != kUnbound ? 0 : 1);
		const std::string key = KeyText(b.key, device);
		if (b.modifier == 0) { return key; }
		return KeyText(b.modifier, device) + " + " + key;
	}

	bool Bind(std::size_t a_index, int a_device, std::uint16_t a_key, std::string& a_why)
	{
		std::scoped_lock l(g_lock);
		if (a_index >= g_functions.size() || a_device < 0 || a_device > 2) { a_why = "no such row"; return false; }
		if (g_functions[a_index].target.readOnly)
		{
			a_why = "the mod in its name owns this key";
			return false;
		}
		if (a_device == 0 && IsAmfReserved(a_key))
		{
			a_why = "AMF reserves that key";
			return false;
		}
		if (a_device == 1 && g_functions[a_index].target.nativeCodes)
		{
			a_why = "this row takes a keyboard key or a controller button";
			return false;
		}
		for (std::size_t i = 0; i < g_functions.size(); ++i)
		{
			if (i == a_index) { continue; }
			// a row whose mod is not installed is not on the page and drives nothing: it cannot hold a key against this one
			if (!TargetPresent(g_functions[i])) { continue; }
			// a listed row holds no key of its own
			if (g_functions[i].target.readOnly) { continue; }
			// another block is another context: the same button means something else there. HORSEBACK is not one for a mod's
			// key: the mod reads it on foot and mounted alike.
			const auto contextOf = [](const std::string& a_block) { return IEquals(a_block, kHorseBlock) ? std::string_view{} : std::string_view(a_block); };
			if (!IEquals(contextOf(g_functions[i].target.block), contextOf(g_functions[a_index].target.block))) { continue; }
			const auto& other = g_functions[i].bind[a_device];
			if (other.key == a_key && other.modifier == g_functions[a_index].bind[a_device].modifier)
			{
				a_why = std::format("\"{}\" already holds it", g_functions[i].name);
				return false;
			}
		}
		g_functions[a_index].bind[a_device].key = a_key;
		g_functions[a_index].clearedByPlayer = false;
		return true;
	}

	bool IsReadOnlyRow(std::size_t a_index)
	{
		std::scoped_lock l(g_lock);
		return a_index < g_functions.size() && g_functions[a_index].target.readOnly;
	}

	bool ManualPettingOn()
	{
		if (g_dataPath.empty()) { return false; }
		std::error_code ec;
		if (!std::filesystem::exists(std::filesystem::path(g_dataPath) / "SKSE" / "Plugins" / "HorsePower.dll", ec) || ec) { return false; }
		// HorsePower reads HorsePower.ini, then the player's HorsepowerCustom.ini over it.
		Target t;
		t.file = "SKSE\\Plugins\\HorsepowerCustom.ini";
		t.defaultsFile = "SKSE\\Plugins\\HorsePower.ini";
		t.section = "Settings";
		t.key = "bManualPetting";
		return SettingOn(t);
	}

	bool Unbind(std::size_t a_index, int a_device)
	{
		std::scoped_lock l(g_lock);
		if (a_index >= g_functions.size() || a_device < 0 || a_device > 2) { return false; }
		g_functions[a_index].bind[a_device] = {};
		g_functions[a_index].clearedByPlayer = true;
		return true;
	}

	bool HoldsKey(std::size_t a_index, int a_device, std::uint16_t a_key)
	{
		std::scoped_lock l(g_lock);
		if (a_index >= g_functions.size() || a_device < 0 || a_device > 2) { return false; }
		return g_functions[a_index].bind[a_device].key == a_key && a_key != kUnbound;
	}

	// SKSE's Input Script numbering (SKSE::InputMap): 0-255 keyboard DX scan codes, 256-263 mouse buttons,
	// 266-281 gamepad buttons. The gamepad half is an ORDER, not the XInput mask, so it is converted rather than
	// cast - the mask is what controlmap.txt and the ControlMap use, the order is what an SKSE mod's settings use.
	int ToInputCode(std::uint16_t a_key, int a_device)
	{
		if (a_key == kUnbound) { return -1; }
		switch (a_device)
		{
		case 0:
			return static_cast<int>(a_key);
		case 1:
			return SKSE::InputMap::kMacro_MouseButtonOffset + static_cast<int>(a_key);
		case 2:
			return static_cast<int>(SKSE::InputMap::GamepadMaskToKeycode(a_key));
		default:
			return -1;
		}
	}

	std::uint16_t FromInputCode(int a_code, int& a_device)
	{
		if (a_code < 0) { a_device = -1; return kUnbound; }
		if (a_code < SKSE::InputMap::kMacro_NumKeyboardKeys)
		{
			a_device = 0;
			return static_cast<std::uint16_t>(a_code);
		}
		if (a_code < SKSE::InputMap::kMacro_MouseWheelOffset)
		{
			a_device = 1;
			return static_cast<std::uint16_t>(a_code - SKSE::InputMap::kMacro_MouseButtonOffset);
		}
		if (a_code >= SKSE::InputMap::kMacro_GamepadOffset && a_code < SKSE::InputMap::kMaxMacros)
		{
			a_device = 2;
			return static_cast<std::uint16_t>(SKSE::InputMap::GamepadKeycodeToMask(static_cast<std::uint32_t>(a_code)));
		}
		a_device = -1;
		return kUnbound;
	}

	// Reads one key out of a section of an INI on disk. "" when the file, the section or the key is not there.
	namespace
	{
		std::string ReadKey(const std::filesystem::path& a_path, const std::string& a_section, const std::string& a_key)
		{
			std::ifstream in(a_path, std::ios::binary);
			if (!in) { return {}; }
			std::string line;
			bool inside = false;
			bool first = true;
			while (std::getline(in, line))
			{
				if (!line.empty() && line.back() == '\r') { line.pop_back(); }
				if (first && line.rfind("\xEF\xBB\xBF", 0) == 0) { line.erase(0, 3); }
				first = false;
				const std::string t = Trim(line);
				if (IsSectionHeader(t))
				{
					inside = IEquals(t.substr(1, t.size() - 2), a_section);
					continue;
				}
				if (!inside || t.empty() || t[0] == ';' || t[0] == '#') { continue; }
				const auto eq = t.find('=');
				if (eq == std::string::npos) { continue; }
				if (IEquals(Trim(t.substr(0, eq)), a_key)) { return Trim(t.substr(eq + 1)); }
			}
			return {};
		}

		// MCM Helper keeps a mod's DEFAULTS in MCM\Config\<id>\settings.ini and writes MCM\Settings\<id>.ini only once
		// the player changes something in its menu. A target in MCM\Settings whose file or key is not there yet is in
		// force at its default, so that is what a row adopts (1.2.0: Simplest Horses' H was "no key" on the page while
		// H called the horse). "" when the target is not an MCM Helper settings file.
		std::filesystem::path McmDefaultsFor(const std::string& a_file)
		{
			constexpr std::string_view kPrefix = "MCM\\Settings\\";
			if (a_file.size() <= kPrefix.size() + 4 || !IEquals(std::string_view(a_file).substr(0, kPrefix.size()), kPrefix)) { return {}; }
			std::string id = a_file.substr(kPrefix.size());
			if (id.find('\\') != std::string::npos || !IEquals(std::string_view(id).substr(id.size() - 4), ".ini")) { return {}; }
			id.resize(id.size() - 4);
			return std::filesystem::path(g_dataPath) / "MCM" / "Config" / id / "settings.ini";
		}

		// The value in force for a target setting: the file itself, else MCM Helper's default for it.
		std::string ReadTargetValue(const Target& a_target, const std::string& a_section, const std::string& a_key)
		{
			std::string value = ReadKey(std::filesystem::path(g_dataPath) / a_target.file, a_section, a_key);
			if (value.empty() && !a_target.defaultsFile.empty())
			{
				value = ReadKey(std::filesystem::path(g_dataPath) / a_target.defaultsFile, a_section, a_key);
			}
			if (value.empty())
			{
				if (const auto defaults = McmDefaultsFor(a_target.file); !defaults.empty())
				{
					value = ReadKey(defaults, a_section, a_key);
				}
			}
			return value;
		}
	}

	// INPUT MANAGER rows (api=InputManager, 1.2.0). The key lives in Input Manager's action list, not in a file this mod
	// could edit, so it is read with GetActionInfo and written with UpdateActionMappingV2, which checks the new key against
	// every other action, saves Input Manager's action files and puts the key in force at once. Read from Input Manager's
	// source (2026-10-23): a PC key is the SKSE code, a gamepad key is the controller mask + 266, 0 is "no key" on both;
	// action ids are positions in its list, so actions are found by name each time.
	namespace
	{
		InputManagerAPI::IInputManagerV2* InputManager()
		{
			static InputManagerAPI::IInputManagerV2* api = nullptr;
			if (api) { return api; }
			const auto module = REX::W32::GetModuleHandleA("InputManager.dll");
			if (!module) { return nullptr; }
			using func_t = void* (*)(std::uint32_t);
			const auto func = static_cast<func_t>(REX::W32::GetProcAddress(module, "GetInputManagerAPIEx"));
			if (!func) { return nullptr; }
			api = static_cast<InputManagerAPI::IInputManagerV2*>(func(InputManagerAPI::kAPIVersion2));
			return api;
		}

		// Input Manager fills its action list in its own kDataLoaded handler; until then there is nothing to read or write.
		InputManagerAPI::IInputManagerV2* InputManagerReady()
		{
			auto* im = InputManager();
			return im && im->GetInputCount(0) > 0 ? im : nullptr;
		}

		// The row's actions, the row's own first, found BY NAME ("Dodge Step,Dodge Roll,Dash") each time - the ids are
		// positions and move (Functions.h). A 1.2.0 "ids=..." key from an older INI finds nothing, and says why once.
		std::vector<int> ActionIds(InputManagerAPI::IInputManagerV2* a_im, const Target& a_target)
		{
			std::vector<int> ids;
			const int count = static_cast<int>(a_im->GetInputCount(0));
			constexpr std::string_view kIds = "ids=";
			if (a_target.key.size() > kIds.size() && IEquals(std::string_view(a_target.key).substr(0, kIds.size()), kIds))
			{
				static std::set<std::string> told;
				if (told.insert(a_target.key).second)
				{
					logger::warn("functions: Input Manager actions are found by name now - \"{}\" names ids, which move when a mod adds "
								 "actions; write the action's name in Key (and the JSON as idcheck=)", a_target.key);
				}
				return ids;
			}
			std::size_t from = 0;
			while (from <= a_target.key.size())
			{
				const auto comma = a_target.key.find(',', from);
				const std::string name = Trim(a_target.key.substr(from, comma == std::string::npos ? std::string::npos : comma - from));
				from = comma == std::string::npos ? a_target.key.size() + 1 : comma + 1;
				if (name.empty()) { continue; }
				for (int i = 0; i < count; ++i)
				{
					const char* have = a_im->GetInputName(0, i);
					if (have && IEquals(have, name))
					{
						ids.push_back(i);
						break;
					}
				}
			}
			return ids;
		}

		// idcheck (Functions.h): the first id the mod saved, against the row's named action. Logged when the answer changes -
		// a mismatch as a warning (the mod listens to whatever now sits at that position), agreement at debug.
		void CheckSavedIds(InputManagerAPI::IInputManagerV2* a_im, const Function& a_function, int a_rowAction)
		{
			const std::string& spec = a_function.target.idCheck;
			if (spec.empty()) { return; }
			const auto colon = spec.rfind(':');
			std::vector<int> saved;
			if (std::ifstream in(std::filesystem::path(g_dataPath) / spec.substr(0, colon), std::ios::binary); in)
			{
				const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				saved = jsoncore::ReadIntArray(text, spec.substr(colon + 1));
			}
			const char* rowName = a_im->GetInputName(0, a_rowAction);
			const std::string want = rowName ? rowName : "?";
			if (!saved.empty())
			{
				const int count = static_cast<int>(a_im->GetInputCount(0));
				const char* at = saved.front() >= 0 && saved.front() < count ? a_im->GetInputName(0, saved.front()) : nullptr;
				const std::string state = std::format("{}={}", saved.front(), at ? at : "(no action)");
				static std::map<std::string, std::string> last;
				if (last[a_function.name] == state) { return; }
				last[a_function.name] = state;
				if (saved.front() == a_rowAction)
				{
					logger::debug("functions: \"{}\" - {} lists Input Manager action {} (\"{}\"), the row's own", a_function.name, spec,
								  saved.front(), want);
				}
				else
				{
					logger::warn("functions: \"{}\" - {} lists Input Manager action {}, which is \"{}\" now, not \"{}\": Input Manager's "
								 "ids are positions and moved when a mod added actions, so that mod listens to the wrong action until "
								 "its power attack is picked again in its own menu (this row sets \"{}\" by name)",
						a_function.name, spec, saved.front(), at ? at : "(no action)", want, want);
				}
				return;
			}
			static std::set<std::string> toldNone;
			if (toldNone.insert(a_function.name).second)
			{
				logger::info("functions: \"{}\" - {} lists no Input Manager action yet; this row sets \"{}\" by name", a_function.name, spec,
							 want);
			}
		}

		std::uint32_t ImPadCode(std::uint16_t a_mask) { return a_mask == kUnbound ? 0 : InputManagerAPI::kGamepadOffset + a_mask; }

		// Adopts the unbound sides of every Input Manager row from its first action. a_snapshot is the FULL list.
		int AdoptInputManagerRows(const char* a_reason, const std::vector<Function>& a_snapshot)
		{
			auto* im = InputManagerReady();
			if (!im) { return 0; }
			int adopted = 0;
			for (std::size_t i = 0; i < a_snapshot.size(); ++i)
			{
				const auto& f = a_snapshot[i];
				if (f.target.api.empty() || !TargetPresent(f)) { continue; }
				const auto ids = ActionIds(im, f.target);
				if (ids.empty()) { continue; }
				CheckSavedIds(im, f, ids.front());
				const auto info = im->GetActionInfo(ids.front());
				if (!info.isValid) { continue; }
				bool took = false;
				// the PC key is one value for the keyboard and mouse family, like a single-key target
				int device = -1;
				const std::uint16_t pcKey = info.pcMainKey == 0 ? kUnbound : FromInputCode(static_cast<int>(info.pcMainKey), device);
				const std::uint16_t padKey = info.gamepadMainKey > InputManagerAPI::kGamepadOffset ?
				                                 static_cast<std::uint16_t>(info.gamepadMainKey - InputManagerAPI::kGamepadOffset) : kUnbound;
				{
					std::scoped_lock l(g_lock);
					if (i >= g_functions.size()) { continue; }
					auto& row = g_functions[i];
					if (pcKey != kUnbound && (device == 0 || device == 1) && row.bind[0].key == kUnbound && row.bind[1].key == kUnbound)
					{
						row.bind[device] = { pcKey, 0 };
						took = true;
					}
					if (padKey != kUnbound && row.bind[2].key == kUnbound)
					{
						row.bind[2] = { padKey, 0 };
						took = true;
					}
				}
				if (!took) { continue; }
				++adopted;
				logger::info("functions ({}): \"{}\" took the keys Input Manager's \"{}\" already had - PC {} gamepad {}", a_reason, f.name,
							 info.name ? info.name : "?", info.pcMainKey, info.gamepadMainKey);
			}
			return adopted;
		}

		// Delivers the Input Manager rows of a_rows (already filtered as Deliver filters). Returns the actions updated.
		int DeliverInputManagerRows(const char* a_reason, const std::vector<Function>& a_rows)
		{
			if (std::none_of(a_rows.begin(), a_rows.end(), [](const Function& a_f) { return !a_f.target.api.empty(); })) { return 0; }
			auto* im = InputManagerReady();
			if (!im)
			{
				logger::debug("functions ({}): Input Manager's actions are not loaded yet; its rows wait for the first game load", a_reason);
				return 0;
			}
			int updated = 0;
			for (const auto& f : a_rows)
			{
				if (f.target.api.empty()) { continue; }
				const auto ids = ActionIds(im, f.target);
				if (ids.empty())
				{
					logger::warn("functions ({}): \"{}\" - Input Manager has no action named {} to set", a_reason, f.name, f.target.key);
					continue;
				}
				CheckSavedIds(im, f, ids.front());
				// keyboard first, then mouse, for the PC key; the gamepad key on its own
				const int pcDevice = f.bind[0].key != kUnbound ? 0 : (f.bind[1].key != kUnbound ? 1 : -1);
				const std::uint32_t wantPc = pcDevice < 0 ? 0 : static_cast<std::uint32_t>(ToInputCode(f.bind[pcDevice].key, pcDevice));
				const std::uint32_t wantPad = ImPadCode(f.bind[2].key);
				const auto lead = im->GetActionInfo(ids.front());
				if (!lead.isValid) { continue; }
				const std::uint32_t oldPc = lead.pcMainKey;
				const std::uint32_t oldPad = lead.gamepadMainKey;
				if (oldPc == wantPc && oldPad == wantPad)
				{
					logger::debug("functions ({}): Input Manager's \"{}\" already has what the Controls page shows (\"{}\")", a_reason,
								  lead.name ? lead.name : "?", f.name);
					continue;
				}
				for (std::size_t n = 0; n < ids.size(); ++n)
				{
					auto info = im->GetActionInfo(ids[n]);
					if (!info.isValid) { continue; }
					const std::string actionName = info.name ? info.name : "?";
					info.name = nullptr;  // null keeps the action's name
					bool change = false;
					// the row's own action always; the others only while they still share its key (a key of 0 shares nothing)
					if (oldPc != wantPc && (n == 0 || (oldPc != 0 && info.pcMainKey == oldPc)))
					{
						info.pcMainKey = wantPc;
						if (wantPc != 0 && info.pcMainAction == 0) { info.pcMainAction = 4; }  // none -> press, or the key would do nothing
						change = true;
					}
					if (oldPad != wantPad && (n == 0 || (oldPad != 0 && info.gamepadMainKey == oldPad)))
					{
						info.gamepadMainKey = wantPad;
						if (wantPad != 0 && info.gamepadMainAction == 0) { info.gamepadMainAction = 4; }
						change = true;
					}
					if (!change) { continue; }
					const auto result = im->UpdateActionMappingV2(ids[n], info);
					if (result.success)
					{
						++updated;
						logger::info("functions ({}): Input Manager's \"{}\" -> PC {} gamepad {} [\"{}\"]", a_reason, actionName, info.pcMainKey,
									 info.gamepadMainKey, f.name);
					}
					else
					{
						logger::warn("functions ({}): Input Manager refused \"{}\" for \"{}\": {} (code {})", a_reason, actionName, f.name,
									 result.message, static_cast<std::uint32_t>(result.code));
					}
				}
			}
			return updated;
		}
	}

	int Adopt(const char* a_reason)
	{
		if (g_dataPath.empty()) { return 0; }
		// The FULL list, so `i` is the row's index in g_functions - the index every write below uses. 1.2.0 walked the
		// installed-only list and wrote by its index into the full one: with the built-in rows, an absent mod's row sat in
		// between, and TK Dodge AIO's Left Shift and TDM's R3 landed on "Call Horse (Press H to Horse)" and "Dodge (TK Dodge
		// RE)" (combined run 2026-10-23, batch 11). A row whose mod is absent is skipped here instead.
		std::vector<Function> snapshot = GetFunctions();

		int adopted = 0;
		for (std::size_t i = 0; i < snapshot.size(); ++i)
		{
			const auto& f = snapshot[i];
			if (!TargetPresent(f)) { continue; }
			if (f.target.file.empty() || f.target.key.empty()) { continue; }
			if (!f.target.api.empty()) { continue; }  // AdoptInputManagerRows, below
			if (f.target.readOnly) { continue; }  // its Key is an on/off setting, not a key
			// A SPLIT target is adopted PER DEVICE, because the INI stores only one device's binding per row: the
			// save writes the first device that is bound, so a row holding both a keyboard and a gamepad key loses
			// one of them on the next save. Re-adopting the missing side from the target on every load is what
			// makes that lossless - and it is free, because the target file is where that value lives anyway.
			// (Seen live 2026-09-16: the Wheel Menu row adopted D-pad Down and B, saved only B, and the gamepad
			// half then came back as "unbound" and wrote -1 over Wheeler's key.)
			//
			// A single-key target still adopts only when the whole row is unbound - there is one value, so one
			// binding, and adopting over a deliberate choice would undo it.
			const bool bound = std::any_of(f.bind.begin(), f.bind.end(), [](const Binding& a_b) { return a_b.key != kUnbound; });
			if (bound && f.target.gamepadSection.empty()) { continue; }

			// Read through ReadTargetValue: the target file, else MCM Helper's default for it (1.2.0).
			// A split target holds one key per device, so each section is read into the device it belongs to and
			// the row can end up bound on both. A single-key target keeps the old behaviour: whichever device the
			// number decodes to is the one it lands on.
			if (!f.target.gamepadSection.empty())
			{
				bool took = false;
				for (const auto& [sectionName, forDevice] : { std::pair<const std::string&, int>{ f.target.gamepadSection, 2 },
															  std::pair<const std::string&, int>{ f.target.section, 0 } })
				{
					if (sectionName.empty()) { continue; }
					// This device already has a binding of its own - the INI kept it, so it is not missing.
					{
						std::scoped_lock l(g_lock);
						if (i < g_functions.size() && g_functions[i].bind[forDevice].key != kUnbound) { continue; }
					}
					const std::string raw = ReadTargetValue(f.target, sectionName, f.target.KeyFor(forDevice));
					if (raw.empty()) { continue; }
					int code = f.target.none;
					// stoi with base 0 reads the 0x prefix a native target writes
					try { code = f.target.nativeCodes ? std::stoi(raw, nullptr, 0) : std::stoi(raw); } catch (...) { continue; }
					if (code == f.target.none) { continue; }
					int decoded = -1;
					const std::uint16_t key = f.target.nativeCodes ? static_cast<std::uint16_t>(code) : FromInputCode(code, decoded);
					if (key == kUnbound) { continue; }
					// The SECTION says which device it is; the number only has to give the button.
					std::uint16_t modifier = 0;
					if (!f.target.modifierKey.empty())
					{
						const std::string modRaw = ReadTargetValue(f.target, sectionName, f.target.modifierKey);
						int modCode = f.target.none;
						try { modCode = std::stoi(modRaw); } catch (...) { modCode = f.target.none; }
						if (modCode != f.target.none)
						{
							int ignored = -1;
							const std::uint16_t parsed = FromInputCode(modCode, ignored);
							if (parsed != kUnbound) { modifier = parsed; }
						}
					}
					{
						std::scoped_lock l(g_lock);
						if (i >= g_functions.size()) { continue; }
						g_functions[i].bind[forDevice].key = key;
						g_functions[i].bind[forDevice].modifier = modifier;
					}
					took = true;
					const char* name = unbinder::ButtonName(key, forDevice);
					logger::info("functions ({}): \"{}\" took the {} key the target already had - {} (code {})", a_reason, f.name,
								 unbinder::DeviceName(forDevice), (name && name[0]) ? name : "?", code);
				}
				if (took) { ++adopted; }
				continue;
			}

			const std::string value = ReadTargetValue(f.target, f.target.section, f.target.key);
			if (value.empty()) { continue; }
			int code = f.target.none;
			try { code = std::stoi(value); } catch (...) { continue; }
			if (code == f.target.none) { continue; }
			int device = -1;
			const std::uint16_t key = FromInputCode(code, device);
			if (device < 0 || device > 2 || key == kUnbound) { continue; }

			std::uint16_t modifier = 0;
			if (!f.target.modifierKey.empty())
			{
				const std::string modValue = ReadTargetValue(f.target, f.target.section, f.target.modifierKey);
				int modCode = f.target.none;
				try { modCode = std::stoi(modValue); } catch (...) { modCode = f.target.none; }
				if (modCode != f.target.none)
				{
					int modDevice = -1;
					const std::uint16_t parsed = FromInputCode(modCode, modDevice);
					if (parsed != kUnbound) { modifier = parsed; }
				}
			}

			{
				std::scoped_lock l(g_lock);
				if (i >= g_functions.size()) { continue; }
				g_functions[i].bind[device].key = key;
				g_functions[i].bind[device].modifier = modifier;
			}
			++adopted;
			const char* name = unbinder::ButtonName(key, device);
			logger::info("functions ({}): \"{}\" took the key the target already had - {} {} (code {}){}", a_reason, f.name,
						 unbinder::DeviceName(device), (name && name[0]) ? name : "?", code,
						 modifier ? std::format(", modifier {}", unbinder::ButtonName(modifier, device)) : "");
		}
		return adopted + AdoptInputManagerRows(a_reason, snapshot);
	}

	namespace
	{
		std::vector<Function> RowsToDeliver(const char* a_reason, bool a_writeUnbound)
		{
			std::vector<Function> snapshot = GetPresentFunctions();
			if (snapshot.empty()) { return snapshot; }
			if (g_dataPath.empty())
			{
				logger::warn("functions ({}): the game's Data folder is not known yet; nothing delivered", a_reason);
				return {};
			}
			// A row bound to nothing is left alone unless the caller says otherwise: it would write the target's "none"
			// value over a setting the target mod's own menu put there, which is how the first load of this feature wiped
			// One Click Power Attack's key (2026-09-16). Adopt() is what fills such a row in instead.
			// 1.2.1: even when the caller asks for unbound rows too (the Controls menu, the DevBench tool), only a row the
			// PLAYER cleared is written as "no key" - every other unbound row leaves its mod's setting alone. A bind on one
			// row delivered "no key" into every other unbound row's file (TK Dodge AIO's uDodgeKey 42 -> 1, batch 11).
			std::erase_if(snapshot, [a_writeUnbound](const Function& a_f) {
				const bool bound = std::any_of(a_f.bind.begin(), a_f.bind.end(), [](const Binding& a_b) { return a_b.key != kUnbound; });
				return a_f.target.readOnly || (!bound && !(a_writeUnbound && a_f.clearedByPlayer));
			});
			return snapshot;
		}
	}

	int ApiRowsAtFirstLoad(const char* a_reason)
	{
		static bool done = false;
		if (done || !InputManagerReady()) { return 0; }
		done = true;
		const int adopted = AdoptInputManagerRows(a_reason, GetFunctions());
		DeliverInputManagerRows(a_reason, RowsToDeliver(a_reason, false));
		return adopted;
	}

	int Deliver(const char* a_reason, bool a_writeUnbound)
	{
		std::vector<Function> snapshot = RowsToDeliver(a_reason, a_writeUnbound);
		if (snapshot.empty()) { return 0; }

		// Several rows can share one target file, so the file is read once, every row that writes into it is applied,
		// and it is written once - otherwise the second row would be applied to a copy read before the first.
		std::vector<std::string> files;
		for (const auto& f : snapshot)
		{
			if (f.target.file.empty() || f.target.key.empty() || !f.target.api.empty()) { continue; }
			if (std::none_of(files.begin(), files.end(), [&](const std::string& a_f) { return IEquals(a_f, f.target.file); })) { files.push_back(f.target.file); }
		}

		// Input Manager rows have no file: their actions are set through its API (each one counted like a file written).
		int written = DeliverInputManagerRows(a_reason, snapshot);
		for (const auto& file : files)
		{
			const std::filesystem::path path = std::filesystem::path(g_dataPath) / file;
			std::vector<std::string> lines;
			bool bom = false;
			bool lfOnly = false;   // the file's own line ends go back on (batch 13: a file is never restyled)
			{
				std::ifstream in(path, std::ios::binary);
				std::string line;
				bool sawCr = false;
				bool sawLine = false;
				while (in && std::getline(in, line))
				{
					sawLine = true;
					if (!line.empty() && line.back() == '\r') { line.pop_back(); sawCr = true; }
					// MCM Helper writes its settings files with a UTF-8 BOM. Left on the first line it becomes part
					// of that line's text, so "[General]" is not recognised as a section header and a SECOND
					// [General] would be appended to a file that already had one. Stripped for the parse and put
					// back on write, because the file belongs to another mod and its encoding is not ours to change.
					if (lines.empty() && line.rfind("\xEF\xBB\xBF", 0) == 0)
					{
						bom = true;
						line.erase(0, 3);
					}
					lines.push_back(line);
				}
				lfOnly = sawLine && !sawCr;
			}
			const bool existed = !lines.empty();
			const std::vector<std::string> before = lines;

			std::string applied;
			for (const auto& f : snapshot)
			{
				if (!IEquals(f.target.file, file) || f.target.key.empty()) { continue; }
				// One row, one value: the device that has a key wins, keyboard first, because the target setting is a
				// single key and the SKSE numbering puts all three devices in the same space.
				// Split target: each device writes into its own section and leaves the other alone, so the
				// gamepad Controls page drives the mod's gamepad binding and the keyboard page its keyboard one.
				if (!f.target.gamepadSection.empty())
				{
					for (const auto& [sectionName, forDevice] : { std::pair<const std::string&, int>{ f.target.gamepadSection, 2 },
																  std::pair<const std::string&, int>{ f.target.section, 0 } })
					{
						if (sectionName.empty()) { continue; }
						const auto& bound = f.bind[forDevice];
						const int code = bound.key == kUnbound ? f.target.none : (f.target.nativeCodes ? static_cast<int>(bound.key) : ToInputCode(bound.key, forDevice));
						// A native target's own format: 0x2E for a key, 0x0001 for a button (it refuses anything else).
						WriteKey(lines, sectionName, f.target.KeyFor(forDevice),
								 f.target.nativeCodes ? std::format("0x{:0{}X}", code, forDevice == 2 ? 4 : 2) : std::to_string(code));
						// The modifier is written on EVERY delivery, so a wrong "no key" value corrupts it even when
						// the row is bound - which is how Wheeler's toggleWheelModifier ended up -1 where it wanted 0
						// and the wheel stopped opening (2026-09-16). It is logged for the same reason: the key was
						// visible in the log and the modifier was not, so the damage was invisible.
						int modifierWritten = f.target.none;
						if (!f.target.modifierKey.empty())
						{
							modifierWritten = (bound.key != kUnbound && bound.modifier != 0) ? ToInputCode(bound.modifier, forDevice) : f.target.none;
							WriteKey(lines, sectionName, f.target.modifierKey, std::to_string(modifierWritten));
						}
						applied += std::format("{}\"{}\" {} -> key {} modifier {}", applied.empty() ? "" : ", ", f.name,
											   unbinder::DeviceName(forDevice), code, modifierWritten);
					}
					continue;
				}

				int code = f.target.none;
				int device = -1;
				// Keyboard first, unless the target says the gamepad wins (padfirst, 1.2.0).
				const std::array<int, 3> order = f.target.gamepadFirst ? std::array<int, 3>{ 2, 0, 1 } : std::array<int, 3>{ 0, 1, 2 };
				for (int d : order)
				{
					if (f.bind[d].key != kUnbound) { code = ToInputCode(f.bind[d].key, d); device = d; break; }
				}
				WriteKey(lines, f.target.section, f.target.key, std::to_string(code));
				for (const auto& s : f.target.switches)
				{
					// padswitch follows the gamepad binding; switch follows a binding on any device
					const bool on = s.padOnly ? f.bind[2].key != kUnbound : device >= 0;
					WriteKey(lines, s.section, s.key, on ? s.bound : s.unbound);
					applied += std::format("{}\"{}\" {} -> {}", applied.empty() ? "" : ", ", f.name, s.key, on ? s.bound : s.unbound);
				}
				int modifierWritten = f.target.none;
				if (!f.target.modifierKey.empty())
				{
					modifierWritten = (device >= 0 && f.bind[device].modifier != 0) ? ToInputCode(f.bind[device].modifier, device) : f.target.none;
					WriteKey(lines, f.target.section, f.target.modifierKey, std::to_string(modifierWritten));
				}
				applied += std::format("{}\"{}\" -> key {} modifier {}", applied.empty() ? "" : ", ", f.name, code, modifierWritten);
			}

			// Nothing to say that the file does not already say: leave another mod's file alone rather than rewrite
			// it to the byte. Delivery runs at every data load, and a rewrite that changes nothing still restyles
			// that mod's spacing and rewrites its timestamp.
			if (lines == before)
			{
				logger::debug("functions ({}): {} already says what the Controls page shows; not rewritten [{}]", a_reason, path.string(), applied);
				continue;
			}

			// The parent is only created for a mod that IS installed - TargetPresent has already said so.
			std::error_code ec;
			std::filesystem::create_directories(path.parent_path(), ec);
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			if (!out)
			{
				logger::error("functions ({}): could not write {}", a_reason, path.string());
				continue;
			}
			// The BOM the file arrived with goes back on: the file belongs to another mod (MCM Helper writes its
			// settings with one) and its encoding is not ours to change.
			if (bom) { out << "\xEF\xBB\xBF"; }
			for (const auto& line : lines) { out << line << (lfOnly ? "\n" : "\r\n"); }
			++written;
			logger::info("functions ({}): {} {} [{}]", a_reason, existed ? "updated" : "created", path.string(), applied);
		}
		return written;
	}

	void Install()
	{
		std::error_code ec;
		const auto data = std::filesystem::current_path(ec) / "Data";
		if (ec)
		{
			logger::warn("functions: the working folder is unknown; rows cannot be delivered");
			return;
		}
		g_dataPath = data.string();
		logger::debug("functions: Data is {}", g_dataPath);
	}

	std::string StateJson()
	{
		std::scoped_lock l(g_lock);
		std::string out = "\"functions\":[";
		for (std::size_t i = 0; i < g_functions.size(); ++i)
		{
			const auto& f = g_functions[i];
			out += std::format(
				"{}{{\"name\":\"{}\",\"file\":\"{}\",\"section\":\"{}\",\"key\":\"{}\",\"modifierKey\":\"{}\",\"block\":\"{}\",\"readOnly\":{},\"follows\":\"{}\",\"present\":{}",
				i ? "," : "", JsonText(f.name), JsonText(f.target.file), JsonText(f.target.section), JsonText(f.target.key), JsonText(f.target.modifierKey),
				JsonText(f.target.block), f.target.readOnly ? "true" : "false", JsonText(f.target.follows), TargetPresent(f) ? "true" : "false");
			for (int d = 0; d < 3; ++d)
			{
				out += std::format(",\"{}\":{{\"key\":{},\"modifier\":{},\"code\":{}}}", unbinder::DeviceName(d),
								   f.bind[d].key, f.bind[d].modifier, ToInputCode(f.bind[d].key, d));
			}
			out += "}";
		}
		out += "]";
		return out;
	}
}
