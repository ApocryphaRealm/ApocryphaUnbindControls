#include "PCH.h"

#include "Settings.h"

#include "Functions.h"
#include "SystemMenu.h"

#include "Unbinder.h"
#include "utils/INISettingCollection.h"
#include "utils/Logger.h"
#include "utils/Setting.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace settings
{
	namespace
	{
		std::string iniPath;

		struct Defaults
		{
			std::uint32_t logLevel;
			bool enabled;
			bool keepRemapsInIni;
			controls::Faces gamepadFaces;
		} defaults{};

		std::string Lower(std::string a_s)
		{
			for (char& c : a_s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
			return a_s;
		}

		std::string Trim(const std::string& a_s)
		{
			const auto b = a_s.find_first_not_of(" \t\r\n");
			if (b == std::string::npos) { return {}; }
			const auto e = a_s.find_last_not_of(" \t\r\n");
			return a_s.substr(b, e - b + 1);
		}

		bool ParseBool(const std::string& a_text, bool& a_out)
		{
			const std::string v = Lower(Trim(a_text));
			if (v == "1" || v == "true" || v == "yes") { a_out = true; return true; }
			if (v == "0" || v == "false" || v == "no") { a_out = false; return true; }
			return false;
		}

		bool ParseUInt(const std::string& a_text, std::uint32_t& a_out)
		{
			try { a_out = static_cast<std::uint32_t>(std::stoull(Trim(a_text), nullptr, 0)); return true; } catch (...) { return false; }
		}

		bool ParseFaces(const std::string& a_text, controls::Faces& a_out)
		{
			const std::string v = Lower(Trim(a_text));
			if (v == "auto" || v == "0") { a_out = controls::Faces::kAuto; return true; }
			if (v == "xbox" || v == "1") { a_out = controls::Faces::kXbox; return true; }
			if (v == "playstation" || v == "ps" || v == "2") { a_out = controls::Faces::kPlayStation; return true; }
			if (v == "steam" || v == "3") { a_out = controls::Faces::kSteam; return true; }
			return false;
		}

		bool IsSectionHeader(const std::string& a_t) { return a_t.size() >= 2 && a_t.front() == '[' && a_t.back() == ']'; }

		// Scalars go into the key:section map; each [Unbound] line - "Context|Control|Device", an "=..."
		// after it is accepted and ignored - becomes an entry.
		// Each [Bound] line - "Context|Control|Device|Button" - becomes a bind; a_sawBound says the section exists.
		void ReadFile(std::map<std::string, std::string>& a_keys, std::vector<unbinder::Entry>& a_entries, std::vector<unbinder::Bind>& a_binds, std::vector<unbinder::Bind>& a_swim, std::vector<unbinder::Bind>& a_horse, std::vector<unbinder::Bind>& a_boat, bool& a_sawBound, std::vector<std::string>& a_rows, bool& a_sawSystemMenu, std::vector<functions::Function>& a_functions, bool& a_sawFunctions, std::vector<unbinder::Remappable>& a_remappable, bool& a_sawRemappable, std::vector<unbinder::ModifierKey>& a_modifiers, bool& a_sawModifier, std::vector<unbinder::RequestChoice>& a_requestChoices, int& a_badLines)
		{
			std::vector<std::string> a_seenRows;  // tokens of every [SystemMenu] row already read
			std::ifstream in(iniPath);
			if (!in) { return; }
			std::string line, section;
			while (std::getline(in, line))
			{
				const std::string t = Trim(line);
				if (t.empty() || t[0] == ';' || t[0] == '#') { continue; }
				if (IsSectionHeader(t))
				{
					section = Lower(t.substr(1, t.size() - 2));
					if (section == "bound") { a_sawBound = true; }
					if (section == "systemmenu") { a_sawSystemMenu = true; }
					if (section == "functions") { a_sawFunctions = true; }
					if (section == "remappable") { a_sawRemappable = true; }
					if (section == "modifier") { a_sawModifier = true; }
					continue;
				}
				const auto eq = t.find('=');
				if (section == "bound")
				{
					std::vector<std::string> parts;
					std::size_t from = 0;
					while (true)
					{
						const auto bar = t.find('|', from);
						parts.push_back(Trim(t.substr(from, bar == std::string::npos ? std::string::npos : bar - from)));
						if (bar == std::string::npos) { break; }
						from = bar + 1;
					}
					// 4 fields, or 5 with an optional modifier: Context|Control|Device|Button[|Modifier].
					if (parts.size() != 4 && parts.size() != 5) { ++a_badLines; logger::warn("INI [Bound] line \"{}\" is not Context|Control|Device|Button[|Modifier]; ignored", t); continue; }
					unbinder::Bind b;
					b.context = parts[0];
					b.event = parts[1];
					b.device = unbinder::DeviceIndex(parts[2]);
					if (unbinder::ContextIndex(b.context) < 0) { ++a_badLines; logger::warn("INI [Bound] line \"{}\": unknown context \"{}\"; ignored", t, b.context); continue; }
					if (b.device < 0) { ++a_badLines; logger::warn("INI [Bound] line \"{}\": unknown device; ignored (keyboard, mouse or gamepad)", t); continue; }
					b.key = unbinder::ParseButton(parts[3], b.device);
					if (b.key == 0xFF) { ++a_badLines; logger::warn("INI [Bound] line \"{}\": \"{}\" is not a button name or code; ignored", t, parts[3]); continue; }
					if (parts.size() == 5 && !parts[4].empty())
					{
						// The word "Modifier" means the device's designated modifier row rather than a button, so
						// moving that row moves this combination with it.
						if (Lower(parts[4]) == Lower(unbinder::kModifierRowName))
						{
							b.useDesignatedModifier = true;
							a_binds.push_back(std::move(b));
							continue;
						}
						const std::uint16_t mod = unbinder::ParseButton(parts[4], b.device);
						// 0xFF is the parser's "not a button"; it is also the value that would make the mapping
						// unreachable, so a bad modifier drops the line rather than being stored.
						if (mod == 0xFF) { ++a_badLines; logger::warn("INI [Bound] line \"{}\": modifier \"{}\" is not a button name or code; ignored", t, parts[4]); continue; }
						b.modifier = mod;
					}
					const bool dup = std::any_of(a_binds.begin(), a_binds.end(), [&](const unbinder::Bind& o) { return o.device == b.device && Lower(o.context) == Lower(b.context) && Lower(o.event) == Lower(b.event); });
					if (dup) { logger::warn("INI [Bound] line \"{}\" repeats an earlier line; ignored", t); continue; }
					a_binds.push_back(std::move(b));
					continue;
				}
				if (section == "modrequests")
				{
					// Plugin|Action|Context|Device|Button: what the player gave a row another mod asked for (none: cleared it).
					std::vector<std::string> parts;
					std::size_t from = 0;
					while (true)
					{
						const auto bar = t.find('|', from);
						parts.push_back(Trim(t.substr(from, bar == std::string::npos ? std::string::npos : bar - from)));
						if (bar == std::string::npos) { break; }
						from = bar + 1;
					}
					if (parts.size() != 5) { ++a_badLines; logger::warn("INI [ModRequests] line \"{}\" is not Plugin|Action|Context|Device|Button; ignored", t); continue; }
					unbinder::RequestChoice c;
					c.plugin = parts[0];
					c.action = parts[1];
					c.context = parts[2];
					c.device = unbinder::DeviceIndex(parts[3]);
					if (c.device < 0) { ++a_badLines; logger::warn("INI [ModRequests] line \"{}\": unknown device; ignored (keyboard, mouse or gamepad)", t); continue; }
					if (Lower(parts[4]) != "none")
					{
						c.key = unbinder::ParseButton(parts[4], c.device);
						if (c.key == 0xFF) { ++a_badLines; logger::warn("INI [ModRequests] line \"{}\": \"{}\" is not a button name or code; ignored", t, parts[4]); continue; }
					}
					a_requestChoices.push_back(std::move(c));
					continue;
				}
				if (section == "swimming" || section == "horseback" || section == "boat")
				{
					// Swimming|Control|Device|Button, Horseback|Control|Device|Button or Boat|Control|Device|Button, Button "none" for
					// no key in that state: the control's key while the player is in water, mounted, or in a boat.
					const bool horse = section == "horseback";
					const bool boat = section == "boat";
					auto& list = boat ? a_boat : (horse ? a_horse : a_swim);
					const char* block = boat ? "Boat" : (horse ? "Horseback" : "Swimming");
					std::vector<std::string> parts;
					std::size_t from = 0;
					while (true)
					{
						const auto bar = t.find('|', from);
						parts.push_back(Trim(t.substr(from, bar == std::string::npos ? std::string::npos : bar - from)));
						if (bar == std::string::npos) { break; }
						from = bar + 1;
					}
					if (parts.size() != 4 || Lower(parts[0]) != section) { ++a_badLines; logger::warn("INI [{0}] line \"{1}\" is not {0}|Control|Device|Button; ignored", block, t); continue; }
					unbinder::Bind b;
					b.context = block;
					b.event = parts[1];
					b.device = unbinder::DeviceIndex(parts[2]);
					if (b.device < 0) { ++a_badLines; logger::warn("INI [{}] line \"{}\": unknown device; ignored (keyboard, mouse or gamepad)", block, t); continue; }
					if (Lower(parts[3]) != "none")
					{
						b.key = unbinder::ParseButton(parts[3], b.device);
						if (b.key == 0xFF) { ++a_badLines; logger::warn("INI [{}] line \"{}\": \"{}\" is not a button name or code; ignored", block, t, parts[3]); continue; }
					}
					const bool dup = std::any_of(list.begin(), list.end(), [&](const unbinder::Bind& o) { return o.device == b.device && Lower(o.event) == Lower(b.event); });
					if (dup) { logger::warn("INI [{}] line \"{}\" repeats an earlier line; ignored", block, t); continue; }
					list.push_back(std::move(b));
					continue;
				}
				if (section == "modifier")
				{
					// Device|Button - the ONE button that a [Bound] line means when it writes "Modifier".
					const std::string key = Trim(t);
					const auto bar = key.find('|');
					if (bar == std::string::npos) { ++a_badLines; logger::warn("INI [Modifier] line \"{}\" is not Device|Button; ignored", key); continue; }
					unbinder::ModifierKey mk;
					mk.device = unbinder::DeviceIndex(Trim(key.substr(0, bar)));
					if (mk.device < 0) { ++a_badLines; logger::warn("INI [Modifier] line \"{}\": unknown device; ignored (keyboard, mouse or gamepad)", key); continue; }
					const std::string button = Trim(key.substr(bar + 1));
					// Empty is meaningful: that device has no designated modifier.
					mk.key = button.empty() ? 0xFF : unbinder::ParseButton(button, mk.device);
					if (!button.empty() && mk.key == 0xFF) { ++a_badLines; logger::warn("INI [Modifier] line \"{}\": \"{}\" is not a button name or code; ignored", key, button); continue; }
					const bool dup = std::any_of(a_modifiers.begin(), a_modifiers.end(), [&](const unbinder::ModifierKey& o) { return o.device == mk.device; });
					if (dup) { logger::warn("INI [Modifier] line \"{}\" repeats a device already given one; ignored", key); continue; }
					a_modifiers.push_back(mk);
					continue;
				}
				if (section == "remappable")
				{
					// Context|Control|Device - a vanilla control the game refuses to let the player rebind on that
					// device, forced remappable so its row appears on the game's own Controls page.
					const std::string key = Trim(t);
					const auto p1 = key.find('|');
					const auto p2 = p1 == std::string::npos ? std::string::npos : key.find('|', p1 + 1);
					if (p1 == std::string::npos || p2 == std::string::npos) { ++a_badLines; logger::warn("INI [Remappable] line \"{}\" is not Context|Control|Device; ignored", key); continue; }
					unbinder::Remappable r;
					r.context = Trim(key.substr(0, p1));
					r.event = Trim(key.substr(p1 + 1, p2 - p1 - 1));
					r.device = unbinder::DeviceIndex(Trim(key.substr(p2 + 1)));
					if (unbinder::ContextIndex(r.context) < 0) { ++a_badLines; logger::warn("INI [Remappable] line \"{}\": unknown context \"{}\"; ignored", key, r.context); continue; }
					if (r.device < 0) { ++a_badLines; logger::warn("INI [Remappable] line \"{}\": unknown device; ignored (keyboard, mouse or gamepad)", key); continue; }
					const bool dup = std::any_of(a_remappable.begin(), a_remappable.end(), [&](const unbinder::Remappable& o) { return o.device == r.device && Lower(o.context) == Lower(r.context) && Lower(o.event) == Lower(r.event); });
					if (dup) { logger::warn("INI [Remappable] line \"{}\" repeats an earlier line; ignored", key); continue; }
					a_remappable.push_back(std::move(r));
					continue;
				}
				if (section == "functions")
				{
					// An extra row on the game's Controls page for a function the game has no control for, delivered to
					// another mod's own settings file (the owner, 2026-09-16: "we would just provide the rows"):
					// Name|Device|Button|Modifier|File|Section|Key[|ModifierKey]. Device, Button and Modifier may be
					// empty - that is a row the player has not bound yet, which is how every row ships.
					std::vector<std::string> parts;
					std::size_t from = 0;
					while (true)
					{
						const auto bar = t.find('|', from);
						parts.push_back(Trim(t.substr(from, bar == std::string::npos ? std::string::npos : bar - from)));
						if (bar == std::string::npos) { break; }
						from = bar + 1;
					}
					if (parts.size() < 7 || parts.size() > 12) { ++a_badLines; logger::warn("INI [Functions] line \"{}\" is not Name|Device|Button|Modifier|File|Section|Key[|ModifierKey[|NoKeyValue[|GamepadSection[|RequiresFile[|Options]]]]]; ignored", t); continue; }
					functions::Function f;
					f.name = parts[0];
					if (f.name.empty()) { ++a_badLines; logger::warn("INI [Functions] line \"{}\" has no name; ignored", t); continue; }
					f.target.file = parts[4];
					f.target.section = parts[5];
					f.target.key = parts[6];
					if (parts.size() >= 8) { f.target.modifierKey = parts[7]; }
					// A target that keeps one key PER DEVICE rather than one in the unified numbering. Wheeler does:
					// the gamepad Controls page drives its [InputBindings.GamePad] and the keyboard page its
					// [InputBindings.MKB], independently. Empty means the mod keeps a single key.
					if (parts.size() >= 10) { f.target.gamepadSection = parts[9]; }
					// "Section:Key" when the gamepad setting has a name of its own (Back Pocket's
					// controller_toggle_item_key_code beside toggle_item_scan_code, both in [input]).
					if (const auto colon = f.target.gamepadSection.find(':'); colon != std::string::npos)
					{
						f.target.gamepadKey = f.target.gamepadSection.substr(colon + 1);
						f.target.gamepadSection.resize(colon);
					}
					// A file whose presence means the target MOD is installed. Without it the row is not shown
					// and writes nothing, so this mod is safe to install without the mods its rows point at.
					if (parts.size() >= 11) { f.target.requiresFile = parts[10]; }
					// 1.2.0: padfirst / padswitch=Section:Key=Bound/Unbound (True Directional Movement's target lock).
					if (parts.size() == 12 && !parts[11].empty())
					{
						std::string why;
						if (!f.target.ParseOptions(parts[11], why)) { ++a_badLines; logger::warn("INI [Functions] line \"{}\": {}; ignored", t, why); continue; }
					}
					// What the TARGET writes for "no key" - not a constant across mods: One Click Power Attack uses
					// -1, Stances NG uses 0 ("0 is to deactivate the key entirely"). Writing the wrong one would
					// leave a cleared row pointing at a real key.
					// >= 9, not == 9: a line that ALSO names a gamepad section has ten fields, and an equality test
					// silently dropped its no-key value back to the default. Wheeler's "unset" is 0, so unbinding
					// the Wheel Menu row wrote -1 into its config instead (seen live, 2026-09-16).
					if (parts.size() >= 9 && !parts[8].empty())
					{
						try { f.target.none = std::stoi(parts[8]); }
						catch (...) { ++a_badLines; logger::warn("INI [Functions] line \"{}\": \"{}\" is not a number for the no-key value; ignored", t, parts[8]); continue; }
					}
					if (f.target.file.empty() || f.target.key.empty()) { ++a_badLines; logger::warn("INI [Functions] line \"{}\": a row needs a File and a Key to deliver to; ignored", t); continue; }
					// A row with no device is simply unbound; only a device that IS named has to be one this mod knows.
					if (!parts[1].empty())
					{
						const int device = unbinder::DeviceIndex(parts[1]);
						if (device < 0) { ++a_badLines; logger::warn("INI [Functions] line \"{}\": unknown device \"{}\"; ignored (keyboard, mouse or gamepad)", t, parts[1]); continue; }
						if (!parts[2].empty())
						{
							const std::uint16_t key = unbinder::ParseButton(parts[2], device);
							if (key == 0xFF) { ++a_badLines; logger::warn("INI [Functions] line \"{}\": \"{}\" is not a button name or code; ignored", t, parts[2]); continue; }
							f.bind[device].key = key;
							if (!parts[3].empty())
							{
								const std::uint16_t mod = unbinder::ParseButton(parts[3], device);
								if (mod == 0xFF) { ++a_badLines; logger::warn("INI [Functions] line \"{}\": modifier \"{}\" is not a button name or code; ignored", t, parts[3]); continue; }
								f.bind[device].modifier = mod;
							}
						}
					}
					const bool dup = std::any_of(a_functions.begin(), a_functions.end(), [&](const functions::Function& o) { return Lower(o.name) == Lower(f.name); });
					if (dup) { logger::warn("INI [Functions] line \"{}\" repeats an earlier row; ignored", t); continue; }
					a_functions.push_back(std::move(f));
					continue;
				}
				if (section == "systemmenu")
				{
					// Row=1 shows the row, Row=0 hides it.
					const std::string row = Trim(eq == std::string::npos ? t : t.substr(0, eq));
					if (systemmenu::TokenFor(row).empty()) { ++a_badLines; logger::warn("INI [SystemMenu] line \"{}\": \"{}\" is not a System row (Quicksave, Save, Load, Installed Content, Creations, Settings, Mod Configuration, Controls, Help, Quit); ignored", t, row); continue; }
					bool visible = true;
					if (eq == std::string::npos || !ParseBool(t.substr(eq + 1), visible)) { ++a_badLines; logger::warn("INI [SystemMenu] line \"{}\" is not Row=1 or Row=0; ignored", t); continue; }
					const std::string token = systemmenu::TokenFor(row);
					if (std::find(a_seenRows.begin(), a_seenRows.end(), token) != a_seenRows.end()) { logger::warn("INI [SystemMenu] line \"{}\" repeats an earlier row; ignored", t); continue; }
					a_seenRows.push_back(token);
					if (!visible) { a_rows.push_back(row); }
					continue;
				}
				if (section == "unbound")
				{
					const std::string key = Trim(eq == std::string::npos ? t : t.substr(0, eq));
					const auto p1 = key.find('|');
					const auto p2 = p1 == std::string::npos ? std::string::npos : key.find('|', p1 + 1);
					if (p1 == std::string::npos || p2 == std::string::npos) { ++a_badLines; logger::warn("INI [Unbound] line \"{}\" is not Context|Control|Device; ignored", key); continue; }
					unbinder::Entry e;
					e.context = Trim(key.substr(0, p1));
					e.event = Trim(key.substr(p1 + 1, p2 - p1 - 1));
					e.device = unbinder::DeviceIndex(Trim(key.substr(p2 + 1)));
					if (unbinder::ContextIndex(e.context) < 0) { ++a_badLines; logger::warn("INI [Unbound] line \"{}\": unknown context \"{}\"; ignored", key, e.context); continue; }
					if (e.device < 0) { ++a_badLines; logger::warn("INI [Unbound] line \"{}\": unknown device; ignored (keyboard, mouse or gamepad)", key); continue; }
					const bool dup = std::any_of(a_entries.begin(), a_entries.end(), [&](const unbinder::Entry& o) { return o.device == e.device && Lower(o.context) == Lower(e.context) && Lower(o.event) == Lower(e.event); });
					if (dup) { logger::warn("INI [Unbound] line \"{}\" repeats an earlier line; ignored", key); continue; }
					a_entries.push_back(std::move(e));
					continue;
				}
				if (eq == std::string::npos) { continue; }
				a_keys[Lower(Trim(t.substr(0, eq))) + ":" + section] = Trim(t.substr(eq + 1));
			}
		}

		bool LoadFileValues()
		{
			if (!std::filesystem::exists(iniPath))
			{
				logger::warn("INI not found at {}; keeping compiled defaults and the shipped list ({} entries)", iniPath, unbinder::GetEntries().size());
				return false;
			}
			std::map<std::string, std::string> k;
			std::vector<unbinder::Entry> entries;
			std::vector<unbinder::Bind> binds;
			bool sawBound = false;
			std::vector<std::string> rows;
			bool sawSystemMenu = false;
			std::vector<functions::Function> funcs;
			bool sawFunctions = false;
			std::vector<unbinder::Remappable> remappable;
			bool sawRemappable = false;
			std::vector<unbinder::ModifierKey> modifiers;
			bool sawModifier = false;
			int bad = 0;
			std::vector<unbinder::Bind> swim;
			std::vector<unbinder::Bind> horse;
			std::vector<unbinder::Bind> boat;
			std::vector<unbinder::RequestChoice> requestChoices;
			ReadFile(k, entries, binds, swim, horse, boat, sawBound, rows, sawSystemMenu, funcs, sawFunctions, remappable, sawRemappable, modifiers, sawModifier, requestChoices, bad);
			auto get = [&](const char* a_key, auto& a_out, auto a_parse) {
				const auto it = k.find(a_key);
				if (it == k.end()) { logger::debug("INI key {} missing; keeping current value", a_key); return; }
				if (!a_parse(it->second, a_out)) { logger::warn("INI value \"{}\" for {} is not valid; keeping current value", it->second, a_key); }
			};
			get("uloglevel:debug", debug::logLevel, ParseUInt);
			get("benabled:general", general::enabled, ParseBool);
			get("bkeepremapsinini:general", general::keepRemapsInIni, ParseBool);
			get("gamepadfaces:controls", controls::gamepadFaces, ParseFaces);
			logger::info("Controls sheet gamepad faces: {}", controls::FacesName(controls::gamepadFaces));
			const std::size_t count = entries.size();
			unbinder::SetEntries(std::move(entries));
			// An INI from before 1.0.5 has no [Bound] section: it keeps the shipped binds rather than losing them.
			const std::size_t bindCount = sawBound ? binds.size() : unbinder::GetBinds().size();
			if (sawBound) { unbinder::SetBinds(std::move(binds)); }
			logger::info("swimming context: {} [Swimming] line(s)", swim.size());
			unbinder::SetSwimBinds(std::move(swim));
			logger::info("horseback context: {} [Horseback] line(s)", horse.size());
			unbinder::SetHorseBinds(std::move(horse));
			logger::info("boat context: {} [Boat] line(s)", boat.size());
			unbinder::SetBoatBinds(std::move(boat));
			{
				// [BoatDetection]: a missing key keeps the shipped default (an INI from before 1.6.0 has none of them)
				const auto list = [&](const char* a_key, std::vector<std::string> a_default) {
					const auto it = k.find(a_key);
					if (it == k.end()) { return a_default; }
					std::vector<std::string> out;
					std::size_t from = 0;
					const std::string& v = it->second;
					while (from <= v.size())
					{
						const auto comma = v.find(',', from);
						std::string part = Trim(v.substr(from, comma == std::string::npos ? std::string::npos : comma - from));
						if (!part.empty()) { out.push_back(std::move(part)); }
						if (comma == std::string::npos) { break; }
						from = comma + 1;
					}
					return out;
				};
				bool seatedRide = true;
				get("bseatedride:boatdetection", seatedRide, ParseBool);
				auto plugins = list("splugins:boatdetection", { "OarsAndSails.esl", "Longship.esp" });
				auto keywords = list("skeywords:boatdetection", {});
				logger::info("boat context: [BoatDetection] {} plugin(s), {} keyword(s), seated ride {}", plugins.size(), keywords.size(), seatedRide ? "on" : "off");
				unbinder::SetBoatDetection(std::move(plugins), std::move(keywords), seatedRide);
			}
			logger::info("mod requests: {} [ModRequests] choice(s) of the player's", requestChoices.size());
			unbinder::SetRequestChoices(std::move(requestChoices));
			// An INI from before 1.0.6 has no [SystemMenu] section: it gets the shipped hidden rows.
			if (sawSystemMenu) { systemmenu::SetHidden(std::move(rows)); }
			logger::info("System tab rows hidden: {}{}", systemmenu::GetHidden().size(), sawSystemMenu ? "" : " (no [SystemMenu] section - shipped rows kept)");
			// An INI from before 1.0.8 has no [Functions] section: it gets the shipped rows, unbound, rather than none.
			// An INI from before 1.0.8 has no [Modifier] section: it gets the shipped one.
			if (sawModifier) { unbinder::SetModifiers(std::move(modifiers)); }
			{
				const std::uint16_t pad = unbinder::ModifierFor(2);
				logger::info("designated modifier: gamepad {}{}", pad == 0xFF ? "none" : unbinder::ButtonName(pad, 2),
							 sawModifier ? "" : " (no [Modifier] section - shipped value kept)");
			}
			// An INI from before 1.0.8 has no [Remappable] section: it gets the shipped list.
			const std::size_t remappableCount = sawRemappable ? remappable.size() : unbinder::GetRemappable().size();
			if (sawRemappable) { unbinder::SetRemappable(std::move(remappable)); }
			logger::info("controls forced remappable: {}{}", remappableCount, sawRemappable ? "" : " (no [Remappable] section - shipped list kept)");
			// The built-in adapter rows (1.2.0) join whatever the INI listed, so an INI from an older version gets them;
			// a row the INI already has for the same mod setting keeps its place and its name.
			if (sawFunctions)
			{
				if (const int merged = functions::MergeBuiltIns(funcs); merged > 0)
				{
					logger::info("[Functions]: {} built-in adapter row(s) added to the INI's list", merged);
				}
			}
			const std::size_t functionCount = sawFunctions ? funcs.size() : functions::GetFunctions().size();
			if (sawFunctions) { functions::SetFunctions(std::move(funcs)); }
			// Declared AND present, because they differ whenever a row points at a mod that is not installed -
			// and the count on its own reads as "three rows will appear" when the answer may be none.
			const std::size_t presentCount = functions::GetPresentFunctions().size();
			logger::info("Controls page extra rows: {} declared, {} shown ({} whose mod is not installed){}",
						 functionCount, presentCount, functionCount - presentCount,
						 sawFunctions ? "" : " - no [Functions] section, shipped rows kept");
			logger::info("settings loaded from {}: enabled={} keepRemapsInIni={} logLevel={} unbound entries={} binds={}{}{}", iniPath, general::enabled, general::keepRemapsInIni, debug::logLevel,
						 count, bindCount, sawBound ? "" : " (no [Bound] section - shipped binds kept)", bad ? std::format(" ({} bad line(s) ignored)", bad) : "");
			return true;
		}

		bool WriteKey(std::vector<std::string>& a_lines, const char* a_section, const char* a_key, const std::string& a_value)
		{
			const std::string wantSection = Lower(a_section);
			const std::string wantKey = Lower(a_key);
			std::string section;
			for (auto& line : a_lines)
			{
				const std::string t = Trim(line);
				if (IsSectionHeader(t)) { section = Lower(t.substr(1, t.size() - 2)); continue; }
				const auto eq = t.find('=');
				if (eq == std::string::npos || section != wantSection) { continue; }
				if (Lower(Trim(t.substr(0, eq))) == wantKey)
				{
					line = std::string(a_key) + "=" + a_value;
					return true;
				}
			}
			// A key an older INI does not have yet (bKeepRemapsInIni before 1.0.7) is added at the end of its section.
			for (std::size_t h = 0; h < a_lines.size(); ++h)
			{
				const std::string t = Trim(a_lines[h]);
				if (!IsSectionHeader(t) || Lower(t.substr(1, t.size() - 2)) != wantSection) { continue; }
				std::size_t end = h + 1;
				while (end < a_lines.size() && !IsSectionHeader(Trim(a_lines[end]))) { ++end; }
				while (end > h + 1 && Trim(a_lines[end - 1]).empty()) { --end; }
				a_lines.insert(a_lines.begin() + static_cast<std::ptrdiff_t>(end), std::string(a_key) + "=" + a_value);
				logger::info("Save: {} was not in [{}]; added", a_key, a_section);
				return true;
			}
			logger::warn("Save: section [{}] not found; {} not written", a_section, a_key);
			return false;
		}

		// Rewrites a list section's entry lines ([Unbound] or [Bound]; used by the DevBench tool's unbind/rebind and the
		// Controls menu's remap watch). The header and the comment block under it are kept; a missing section is appended.
		void WriteSection(std::vector<std::string>& a_lines, const char* a_header, const std::vector<std::string>& a_fresh)
		{
			const std::vector<std::string>& fresh = a_fresh;
			const std::string wantHeader = Lower(a_header);
			std::size_t header = a_lines.size();
			for (std::size_t i = 0; i < a_lines.size(); ++i)
			{
				const std::string t = Trim(a_lines[i]);
				if (IsSectionHeader(t) && Lower(t) == wantHeader) { header = i; break; }
			}
			if (header == a_lines.size())
			{
				if (!a_lines.empty() && !Trim(a_lines.back()).empty()) { a_lines.push_back(""); }
				a_lines.push_back(a_header);
				a_lines.insert(a_lines.end(), fresh.begin(), fresh.end());
				return;
			}
			// The header's own comment block stays; so do blank lines between it and the entries - but only when there are
			// entries. With none, the blank lines after the comments are part of what is replaced: they used to be kept as
			// "leading" lines while the separator below was added again in front of the next header, so every save of an
			// empty section ([Boat], [ModRequests] ...) left one more blank line in the INI (1.6.0 test f16d).
			std::size_t keep = header + 1;
			std::size_t afterComments = header + 1;
			while (keep < a_lines.size())
			{
				const std::string t = Trim(a_lines[keep]);
				if (IsSectionHeader(t)) { break; }
				if (t.empty()) { ++keep; continue; }
				if (t[0] == ';' || t[0] == '#')
				{
					++keep;
					afterComments = keep;
					continue;
				}
				break;
			}
			if (fresh.empty()) { keep = afterComments; }
			std::size_t next = keep;
			while (next < a_lines.size() && !IsSectionHeader(Trim(a_lines[next]))) { ++next; }
			a_lines.erase(a_lines.begin() + static_cast<std::ptrdiff_t>(keep), a_lines.begin() + static_cast<std::ptrdiff_t>(next));
			a_lines.insert(a_lines.begin() + static_cast<std::ptrdiff_t>(keep), fresh.begin(), fresh.end());
			const std::size_t after = keep + fresh.size();
			if (after < a_lines.size() && IsSectionHeader(Trim(a_lines[after]))) { a_lines.insert(a_lines.begin() + static_cast<std::ptrdiff_t>(after), ""); }
		}
	}

	void Init(const std::string& a_iniFileName)
	{
		iniPath = (std::filesystem::current_path() / "Data" / "SKSE" / "Plugins" / a_iniFileName).string();

		defaults = { debug::logLevel, general::enabled, general::keepRemapsInIni, controls::gamepadFaces };
		// Compiled default list = the shipped INI's [Unbound] lines (rule 16). An INI that exists replaces it
		// with whatever it lists, including nothing.
		unbinder::SetEntries(unbinder::DefaultEntries());
		unbinder::SetBinds(unbinder::DefaultBinds());
		systemmenu::SetHidden(systemmenu::DefaultHidden());
		{
			auto shipped = functions::DefaultFunctions();
			functions::MergeBuiltIns(shipped);
			functions::SetFunctions(std::move(shipped));
		}
		unbinder::SetRemappable(unbinder::DefaultRemappable());
		unbinder::SetModifiers(unbinder::DefaultModifiers());

		auto* collection = utils::INISettingCollection::GetSingleton();
		collection->AddSettings(
			utils::MakeSetting("uLogLevel:Debug", static_cast<unsigned int>(debug::logLevel)),
			utils::MakeSetting("bEnabled:General", general::enabled),
			utils::MakeSetting("bKeepRemapsInIni:General", general::keepRemapsInIni));

		LoadFileValues();
	}

	bool Reload()
	{
		const bool ok = LoadFileValues();
		ApplyLogLevel();
		return ok;
	}

	bool Save()
	{
		std::vector<std::string> lines;
		{
			std::ifstream in(iniPath);
			if (!in) { logger::error("Save: could not open {} for reading", iniPath); return false; }
			std::string line;
			while (std::getline(in, line)) { lines.push_back(line); }
		}

		bool ok = true;
		ok &= WriteKey(lines, "Debug", "uLogLevel", std::to_string(debug::logLevel));
		ok &= WriteKey(lines, "General", "bEnabled", general::enabled ? "1" : "0");
		ok &= WriteKey(lines, "General", "bKeepRemapsInIni", general::keepRemapsInIni ? "1" : "0");
		const auto entries = unbinder::GetEntries();
		std::vector<std::string> unboundLines;
		for (const auto& e : entries) { unboundLines.push_back(std::format("{}|{}|{}", e.context, e.event, unbinder::DeviceName(e.device))); }
		WriteSection(lines, "[Unbound]", unboundLines);
		std::vector<std::string> boundLines;
		for (const auto& b : unbinder::GetBinds())
		{
			const char* name = unbinder::ButtonName(b.key, b.device);
			const std::string keyText = name[0] ? std::string(name) : std::format("0x{:02x}", b.key);
			// The modifier is written back only when there is one, so an INI that never used one is unchanged.
			// Without this the field would be parsed and then dropped by the next save (every Controls-menu remap saves).
			if (b.useDesignatedModifier)
			{
				boundLines.push_back(std::format("{}|{}|{}|{}|{}", b.context, b.event, unbinder::DeviceName(b.device), keyText, unbinder::kModifierRowName));
			}
			else if (b.modifier != 0)
			{
				const char* modName = unbinder::ButtonName(b.modifier, b.device);
				const std::string modText = modName[0] ? std::string(modName) : std::format("0x{:02x}", b.modifier);
				boundLines.push_back(std::format("{}|{}|{}|{}|{}", b.context, b.event, unbinder::DeviceName(b.device), keyText, modText));
			}
			else
			{
				boundLines.push_back(std::format("{}|{}|{}|{}", b.context, b.event, unbinder::DeviceName(b.device), keyText));
			}
		}
		WriteSection(lines, "[Bound]", boundLines);
		std::vector<std::string> swimLines;
		for (const auto& b : unbinder::GetSwimBinds())
		{
			const char* name = b.key == 0xFF ? "none" : unbinder::ButtonName(b.key, b.device);
			swimLines.push_back(std::format("Swimming|{}|{}|{}", b.event, unbinder::DeviceName(b.device), name[0] ? std::string(name) : std::format("0x{:02x}", b.key)));
		}
		WriteSection(lines, "[Swimming]", swimLines);
		std::vector<std::string> horseLines;
		for (const auto& b : unbinder::GetHorseBinds())
		{
			const char* name = b.key == 0xFF ? "none" : unbinder::ButtonName(b.key, b.device);
			horseLines.push_back(std::format("Horseback|{}|{}|{}", b.event, unbinder::DeviceName(b.device), name[0] ? std::string(name) : std::format("0x{:02x}", b.key)));
		}
		WriteSection(lines, "[Horseback]", horseLines);
		std::vector<std::string> boatLines;
		for (const auto& b : unbinder::GetBoatBinds())
		{
			const char* name = b.key == 0xFF ? "none" : unbinder::ButtonName(b.key, b.device);
			boatLines.push_back(std::format("Boat|{}|{}|{}", b.event, unbinder::DeviceName(b.device), name[0] ? std::string(name) : std::format("0x{:02x}", b.key)));
		}
		WriteSection(lines, "[Boat]", boatLines);
		std::vector<std::string> requestLines;
		for (const auto& c : unbinder::GetRequestChoices())
		{
			const char* name = c.key == 0xFF ? "none" : unbinder::ButtonName(c.key, c.device);
			requestLines.push_back(std::format("{}|{}|{}|{}|{}", c.plugin, c.action, c.context, unbinder::DeviceName(c.device), name[0] ? std::string(name) : std::format("0x{:02x}", c.key)));
		}
		WriteSection(lines, "[ModRequests]", requestLines);
		// The extra Controls-page rows, with whatever the player bound them to in the Controls menu. A row keeps its
		// line even while unbound: the line is what MAKES the row exist, so dropping it would delete the row.
		std::vector<std::string> functionLines;
		for (const auto& f : functions::GetFunctions())
		{
			if (f.target.gppSlot >= 0) { continue; }  // Gamepad++'s rows (1.5.0) are made at runtime from what it uses, never saved
			if (f.target.sprintOrSneak) { continue; }  // and so is Sprint or Sneak for Controller's row (1.6.0)
			std::string device, keyText, modText;
			// The line holds one device's binding: the one the target takes (padfirst: the gamepad), so a reload
			// delivers the same key it did before the save.
			for (const int d : f.target.gamepadFirst ? std::array<int, 3>{ 2, 0, 1 } : std::array<int, 3>{ 0, 1, 2 })
			{
				if (f.bind[d].key == 0xFF) { continue; }
				device = unbinder::DeviceName(d);
				const char* name = unbinder::ButtonName(f.bind[d].key, d);
				keyText = name[0] ? std::string(name) : std::format("0x{:02x}", f.bind[d].key);
				if (f.bind[d].modifier != 0)
				{
					const char* modName = unbinder::ButtonName(f.bind[d].modifier, d);
					modText = modName[0] ? std::string(modName) : std::format("0x{:02x}", f.bind[d].modifier);
				}
				break;
			}
			// Nine fields only when there is neither a gamepad section nor a RequiresFile: the short form had dropped
			// the eleventh field on every save, so Power Attack and Stance lost their DLL probe (found 2026-09-28).
			if (f.target.HasOptions())
			{
				// Twelve fields (1.2.0): the options follow RequiresFile.
				functionLines.push_back(std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}", f.name, device, keyText, modText,
													f.target.file, f.target.section, f.target.key, f.target.modifierKey, f.target.none,
													f.target.gamepadKey.empty() ? f.target.gamepadSection : f.target.gamepadSection + ":" + f.target.gamepadKey,
													f.target.requiresFile, f.target.OptionsText()));
			}
			else if (f.target.gamepadSection.empty() && f.target.requiresFile.empty())
			{
				functionLines.push_back(std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}", f.name, device, keyText, modText,
													f.target.file, f.target.section, f.target.key, f.target.modifierKey, f.target.none));
			}
			else
			{
				functionLines.push_back(std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}", f.name, device, keyText, modText,
													f.target.file, f.target.section, f.target.key, f.target.modifierKey, f.target.none,
													f.target.gamepadKey.empty() ? f.target.gamepadSection : f.target.gamepadSection + ":" + f.target.gamepadKey,
													f.target.requiresFile));
			}
		}
		std::vector<std::string> modifierLines;
		for (const auto& m : unbinder::GetModifiers())
		{
			const char* name = m.key == 0xFF ? "" : unbinder::ButtonName(m.key, m.device);
			const std::string text = m.key == 0xFF ? std::string() : (name[0] ? std::string(name) : std::format("0x{:02x}", m.key));
			modifierLines.push_back(std::format("{}|{}", unbinder::DeviceName(m.device), text));
		}
		WriteSection(lines, "[Modifier]", modifierLines);
		std::vector<std::string> remappableLines;
		for (const auto& r : unbinder::GetRemappable()) { remappableLines.push_back(std::format("{}|{}|{}", r.context, r.event, unbinder::DeviceName(r.device))); }
		WriteSection(lines, "[Remappable]", remappableLines);
		WriteSection(lines, "[Functions]", functionLines);

		std::ofstream out(iniPath, std::ios::trunc);
		if (!out) { logger::error("Save: could not open {} for writing", iniPath); return false; }
		for (const auto& line : lines) { out << line << '\n'; }
		logger::info("settings saved to {} ({} unbound entr{})", iniPath, entries.size(), entries.size() == 1 ? "y" : "ies");
		return ok;
	}

	void RestoreDefaults()
	{
		debug::logLevel = defaults.logLevel;
		general::enabled = defaults.enabled;
		general::keepRemapsInIni = defaults.keepRemapsInIni;
		controls::gamepadFaces = defaults.gamepadFaces;
		ApplyLogLevel();
	}

	void ApplyLogLevel()
	{
		const auto lvl = static_cast<spdlog::level::level_enum>(std::clamp<std::uint32_t>(debug::logLevel, 0u, 6u));
		SKSE::log::set_level(lvl, lvl);
	}

	const std::string& GetIniPath() { return iniPath; }

	const char* controls::FacesName(Faces a_faces)
	{
		switch (a_faces)
		{
		case Faces::kXbox: return "Xbox";
		case Faces::kPlayStation: return "PlayStation";
		case Faces::kSteam: return "Steam";
		default: return "Auto";
		}
	}
}
