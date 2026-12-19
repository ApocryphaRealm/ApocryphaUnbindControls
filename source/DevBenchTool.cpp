#include "PCH.h"

#include "DevBenchTool.h"
#include "PadCodes.h"

#include "GamepadPP.h"

#include "DevBench/DevBenchAPI.h"
#include "ControlsList.h"
#include "Functions.h"
#include "DevicePin.h"
#include "PadToKey.h"
#include "Settings.h"
#include "SystemMenu.h"
#include "TweenWait.h"
#include "UVCRequestAPI.h"
#include "Unbinder.h"
#include "utils/Logger.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace DevBenchTool
{
	namespace
	{
		std::string EscapeJson(std::string_view a_in)
		{
			std::string out;
			out.reserve(a_in.size() + 8);
			for (const char c : a_in)
			{
				switch (c)
				{
				case '\\': out += "\\\\"; break;
				case '"': out += "\\\""; break;
				case '\n': out += "\\n"; break;
				default: out += c; break;
				}
			}
			return out;
		}

		// The value of a top-level JSON member, as text: a quoted string or a bare word. Empty when absent.
		std::string Get(std::string_view a_json, const char* a_name)
		{
			const std::string key = std::format("\"{}\"", a_name);
			auto pos = a_json.find(key);
			if (pos == std::string_view::npos) { return {}; }
			pos = a_json.find(':', pos + key.size());
			if (pos == std::string_view::npos) { return {}; }
			++pos;
			while (pos < a_json.size() && (a_json[pos] == ' ' || a_json[pos] == '\t')) { ++pos; }
			if (pos >= a_json.size()) { return {}; }
			if (a_json[pos] == '"')
			{
				std::string out;
				for (++pos; pos < a_json.size() && a_json[pos] != '"'; ++pos)
				{
					if (a_json[pos] == '\\' && pos + 1 < a_json.size()) { ++pos; }
					out += a_json[pos];
				}
				return out;
			}
			std::string out;
			while (pos < a_json.size() && a_json[pos] != ',' && a_json[pos] != '}' && a_json[pos] != ' ') { out += a_json[pos++]; }
			return out;
		}

		// What a queued task and the DevBench thread waiting on it share. The callers' lambdas capture their locals by
		// reference, so a_fn must never run once the caller returns: the task runs it under the same lock the caller takes
		// on a timeout, and skips it when the caller has already given up (logic library: a task that outlives its
		// caller's timeout writes into a dead stack frame - 1.1.1's first boot crashed that way, a dump sent during data load).
		struct Shared
		{
			std::mutex m;
			std::condition_variable cv;
			bool done = false;
			bool cancelled = false;
		};

		void RunGuarded(Shared& a_st, const std::function<void()>& a_fn)
		{
			std::scoped_lock l(a_st.m);
			if (a_st.cancelled) { return; }  // the caller gave up; its locals are gone
			a_fn();
			a_st.done = true;
			a_st.cv.notify_all();
		}

		bool WaitFor(Shared& a_st, int a_timeoutMs)
		{
			std::unique_lock l(a_st.m);
			if (a_st.cv.wait_for(l, std::chrono::milliseconds(a_timeoutMs), [&]() { return a_st.done; })) { return true; }
			a_st.cancelled = true;
			return false;
		}

		// Runs a_fn on the game's main thread and waits (the handler runs on DevBench's own thread; the ControlMap is only
		// touched on the main thread). NO Scaleform here: SKSE's AddTask queue runs as its own job beside the UI job that
		// advances menu movies, so a GFx call from it races the movie (Dragon's Eye Minimap 1.7.5) - use RunOnUIThread.
		bool RunOnMainThread(std::function<void()> a_fn, int a_timeoutMs = 4000)
		{
			auto* tasks = SKSE::GetTaskInterface();
			if (!tasks) { return false; }
			auto st = std::make_shared<Shared>();
			tasks->AddTask([st, a_fn]() { RunGuarded(*st, a_fn); });
			return WaitFor(*st, a_timeoutMs);
		}

		// 1.2.0 (after the first in-game pass): runs a_fn on the UI thread - the thread that advances the journal movie - and waits. Every op that reads or
		// writes the journal's Scaleform objects (rows, rowclips, gfxget/gfxset, systemrows, opencontrols) goes through
		// here; until then they were queued with AddTask (gate row scaleform-helpers-only-on-the-ui-thread). One task per request,
		// never re-queued (logic library: a UI task that re-queues itself runs every pass in the same frame). The wait is
		// on DevBench's thread, not the UI thread, and is bounded: with the journal closed the helpers answer "the journal
		// is not open"; if the UI queue does not run in time the request fails and the task, when it does run, does nothing.
		bool RunOnUIThread(std::function<void()> a_fn, int a_timeoutMs = 4000)
		{
			auto* tasks = SKSE::GetTaskInterface();
			if (!tasks) { return false; }
			auto st = std::make_shared<Shared>();
			tasks->AddUITask([st, a_fn]() { RunGuarded(*st, a_fn); });
			return WaitFor(*st, a_timeoutMs);
		}

		int ContextArg(std::string_view a_args)
		{
			const std::string c = Get(a_args, "context");
			if (c.empty()) { return -1; }
			const int byName = unbinder::ContextIndex(c);
			if (byName >= 0) { return byName; }
			try { return std::stoi(c); } catch (...) { return -2; }
		}

		void ControlTool(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
		{
			const std::string_view args = a_argsJson ? a_argsJson : "";
			const std::string op = Get(args, "op");

			if (op == "dump")
			{
				const int ctx = ContextArg(args);
				if (ctx == -2) { a_write(a_sink, R"({"ok":false,"op":"dump","error":"unknown context"})"); return; }
				std::string out;
				if (!RunOnMainThread([&]() { out = unbinder::DumpJson(ctx); })) { a_write(a_sink, R"({"ok":false,"op":"dump","error":"main thread did not run the task in time"})"); return; }
				a_write(a_sink, out.c_str());
				return;
			}
			if (op == "unbind" || op == "rebind")
			{
				const int ctx = ContextArg(args);
				const std::string event = Get(args, "event");
				const int dev = unbinder::DeviceIndex(Get(args, "device"));
				if (ctx < 0 || event.empty() || dev < 0)
				{
					a_write(a_sink, std::format("{{\"ok\":false,\"op\":\"{}\",\"error\":\"need context (name or index), event and device (keyboard, mouse or gamepad)\"}}", op).c_str());
					return;
				}
				bool ok = false;
				std::string why;
				const bool ran = RunOnMainThread([&]() {
					ok = op == "unbind" ? unbinder::Unbind(ctx, event, dev, why) : unbinder::Rebind(ctx, event, dev, why);
					if (ok) { settings::Save(); }
				});
				if (!ran) { a_write(a_sink, std::format("{{\"ok\":false,\"op\":\"{}\",\"error\":\"main thread did not run the task in time\"}}", op).c_str()); return; }
				a_write(a_sink, std::format("{{\"ok\":{},\"op\":\"{}\",\"context\":\"{}\",\"event\":\"{}\",\"device\":\"{}\",\"why\":\"{}\"}}", ok ? "true" : "false", op,
											unbinder::ContextName(ctx), EscapeJson(event), unbinder::DeviceName(dev), EscapeJson(why)).c_str());
				return;
			}
			if (op == "listen")
			{
				int seconds = 20;
				try { const std::string s = Get(args, "seconds"); if (!s.empty()) { seconds = std::stoi(s); } } catch (...) {}
				controlslist::Listen(seconds);
				a_write(a_sink, std::format("{{\"ok\":true,\"op\":\"listen\",\"seconds\":{},\"log\":\"UnbindControls.log, lines starting listen:\"}}", seconds).c_str());
				return;
			}
			if (op == "systemrows")
			{
				std::string out;
				if (!RunOnUIThread([&]() { out = systemmenu::RowsJson(); })) { a_write(a_sink, R"({"ok":false,"op":"systemrows","error":"UI thread did not run the task in time"})"); return; }
				a_write(a_sink, out.c_str());
				return;
			}
			if (op == "gfxget" || op == "gfxset")
			{
				auto result = std::make_shared<std::string>();
				const std::string path = Get(args, "path"), member = Get(args, "member"), value = Get(args, "value");
				const bool set = op == "gfxset";
				if (!RunOnUIThread([result, path, member, value, set]() { *result = controlslist::GfxMember(path, member, value, set); })) { a_write(a_sink, R"({"ok":false,"error":"UI thread did not run the task in time"})"); return; }
				a_write(a_sink, result->c_str());
				return;
			}
			if (op == "sheetblock")
			{
				int delta = 1;
				try { delta = std::stoi(Get(args, "value")); }
				catch (...) { delta = 1; }
				auto result = std::make_shared<std::string>();
				if (!RunOnUIThread([result, delta]() {
						std::string title;
						const bool ok = controlslist::SwitchSheetBlock(delta, title);
						*result = std::format(R"({{"ok":{},"op":"sheetblock","block":"{}"}})", ok, title);
					})) { a_write(a_sink, R"({"ok":false,"op":"sheetblock","error":"UI thread did not run the task in time"})"); return; }
				a_write(a_sink, result->c_str());
				return;
			}
			if (op == "rowclips")
			{
				auto result = std::make_shared<std::string>();
				if (!RunOnUIThread([result]() { *result = controlslist::RowClipsJson(); })) { a_write(a_sink, R"({"ok":false,"op":"rowclips","error":"UI thread did not run the task in time"})"); return; }
				a_write(a_sink, result->c_str());
				return;
			}
			if (op == "rows")
			{
				std::string out;
				if (!RunOnUIThread([&]() { out = controlslist::RowsJson(); })) { a_write(a_sink, R"({"ok":false,"op":"rows","error":"UI thread did not run the task in time"})"); return; }
				a_write(a_sink, out.c_str());
				return;
			}
			if (op == "own")
			{
				int imported = 0;
				bool removed = false;
				const bool ran = RunOnMainThread([&]() {
					imported = unbinder::ImportLiveRemaps("tool");
					if (imported > 0) { settings::Save(); }
					removed = unbinder::RemoveCustomMap("tool");
				});
				a_write(a_sink, std::format("{{\"ok\":{},\"op\":\"own\",\"imported\":{},\"customMapRemoved\":{},\"path\":\"{}\"}}", ran ? "true" : "false", imported,
											removed ? "true" : "false", EscapeJson(unbinder::CustomMapPath())).c_str());
				return;
			}
			// The driving half of this feature (rule 64): bind, unbind and deliver an extra Controls-page row without
			// opening the journal and pushing the buttons by hand.
			if (op == "function")
			{
				const std::string name = Get(args, "event");
				const std::string deviceText = Get(args, "device");
				const std::string keyText = Get(args, "key");
				std::size_t index = 0;
				if (!functions::IsFunctionRow(name, &index))
				{
					a_write(a_sink, std::format(R"({{"ok":false,"op":"function","error":"no extra row named \"{}\""}})", EscapeJson(name)).c_str());
					return;
				}
				const int device = unbinder::DeviceIndex(deviceText);
				if (device < 0)
				{
					a_write(a_sink, R"({"ok":false,"op":"function","error":"device must be keyboard, mouse or gamepad"})");
					return;
				}
				bool ok = false;
				int files = 0;
				std::string why;
				const bool ran = RunOnMainThread([&]() {
					if (keyText.empty() || keyText == "none")
					{
						ok = functions::Unbind(index, device);
					}
					else
					{
						// 1.2.1: a plain decimal number is an SKSE input code - the numbering the target mods' files and
						// this tool's own state use (0-255 keyboard, 256+ mouse, 266-281 gamepad). It was read as the
						// unbinder's internal code, so a gamepad "273" (R3) was taken as an XInput mask and wrote 282
						// (batch 11, 2026-10-23). Names ("Left Shift", "LShift", "RightStick") and 0x masks parse as before.
						std::uint16_t key = 0xFF;
						const bool decimal = !keyText.empty() && std::all_of(keyText.begin(), keyText.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
						if (decimal)
						{
							int codeDevice = -1;
							key = functions::FromInputCode(std::stoi(keyText), codeDevice);
							if (key != 0xFF && codeDevice != device)
							{
								why = std::format("SKSE code {} is a {} button, not {}", keyText, unbinder::DeviceName(codeDevice), deviceText);
								return;
							}
						}
						else
						{
							key = unbinder::ParseButton(keyText, device);
						}
						if (key == 0xFF) { why = "not a button name, an SKSE code (decimal) or a 0x code"; return; }
						ok = functions::Bind(index, device, key, why);
					}
					if (ok) { settings::Save(); files = functions::Deliver("tool"); }
				});
				a_write(a_sink, std::format(R"({{"ok":{},"op":"function","row":"{}","device":"{}","filesWritten":{},"error":"{}"}})", (ran && ok) ? "true" : "false",
											EscapeJson(name), EscapeJson(deviceText), files, EscapeJson(why)).c_str());
				return;
			}
			if (op == "opencontrols")
			{
				bool ok = false;
				std::string why;
				const bool ran = RunOnUIThread([&]() { ok = controlslist::OpenControlsPanel(why); });
				a_write(a_sink, std::format(R"({{"ok":{},"op":"opencontrols","error":"{}"}})", (ran && ok) ? "true" : "false", EscapeJson(why)).c_str());
				return;
			}
			if (op == "deliver")
			{
				int files = 0;
				const bool ran = RunOnMainThread([&]() { files = functions::Deliver("tool"); });
				a_write(a_sink, std::format(R"({{"ok":{},"op":"deliver","filesWritten":{}}})", ran ? "true" : "false", files).c_str());
				return;
			}
			if (op == "swim" || op == "horse" || op == "boat")
			{
				a_write(a_sink, std::format("{{\"ok\":true,\"op\":\"{}\",{}}}", op, unbinder::SwimStateJson()).c_str());
				return;
			}
			// Requests from other mods. These go through the public header and the DLL's own exports, the path another mod takes,
			// so the tool is the test caller: no other mod is needed to prove them in game.
			if (op == "requests")
			{
				a_write(a_sink, unbinder::RequestsJson().c_str());
				return;
			}
			if (op == "why")
			{
				std::string event = Get(args, "event");
				if (event.empty()) { event = "Sneak"; }
				std::string out;
				if (!RunOnMainThread([&]() { out = unbinder::ControlWhyJson(event); })) { a_write(a_sink, R"({"ok":false,"op":"why","error":"main thread did not run the task in time"})"); return; }
				a_write(a_sink, out.c_str());
				return;
			}
			if (op == "request" || op == "release" || op == "query")
			{
				const auto api = UVCRequestAPI::GetAPI();
				const std::string plugin = Get(args, "plugin").empty() ? std::string("UVC Test") : Get(args, "plugin");
				const std::string action = Get(args, "event");
				const std::string label = Get(args, "label");
				const std::string contextName = Get(args, "context").empty() ? std::string("Gameplay") : Get(args, "context");
				const int device = unbinder::DeviceIndex(Get(args, "device"));
				const auto keyArg = [&](const char* a_name) -> std::uint32_t {
					const std::string text = Get(args, a_name);
					return text.empty() || text == "none" ? UVCRequestAPI::kNoKey : unbinder::ParseButton(text, device);
				};
				if (!api.IsAvailable())
				{
					a_write(a_sink, std::format(R"({{"ok":false,"op":"{}","error":"the DLL's exports were not found through the public header"}})", op).c_str());
					return;
				}
				UVCRequestAPI::Answer answer;
				const bool ran = RunOnMainThread([&]() {
					if (op == "request") { answer = api.Request(plugin.c_str(), action.c_str(), label.c_str(), contextName.c_str(), device, keyArg("key"), keyArg("alt")); }
					else if (op == "release") { answer = api.Release(plugin.c_str(), action.c_str(), contextName.c_str(), device); }
					else { answer = api.Query(plugin.c_str(), action.c_str(), contextName.c_str(), device); }
				});
				a_write(a_sink, std::format(R"({{"ok":{},"op":"{}","status":"{}","key":"{:#x}","why":"{}"}})", ran ? "true" : "false", op, UVCRequestAPI::StatusName(answer.status), answer.key, EscapeJson(answer.why)).c_str());
				return;
			}
			if (op == "requesttest")
			{
				// Three answers in one call, on the keyboard so it does not depend on a controller: a key a control holds with no
				// alternative (refused, names the holder), a free key (granted), a held key with a free alternative (alternative).
				// release=1 takes all three back. The two accepted ones are rows on the Controls page until then.
				const auto api = UVCRequestAPI::GetAPI();
				if (!api.IsAvailable()) { a_write(a_sink, R"({"ok":false,"op":"requesttest","error":"the DLL's exports were not found through the public header"})"); return; }
				constexpr const char* kPlugin = "UVC Test";
				const bool release = Get(args, "release") == "1";
				std::string out;
				const bool ran = RunOnMainThread([&]() {
					const auto line = [&](const char* a_step, const UVCRequestAPI::Answer& a_answer) {
						out += std::format(R"({}{{"step":"{}","status":"{}","key":"{:#x}","why":"{}"}})", out.empty() ? "" : ",", a_step, UVCRequestAPI::StatusName(a_answer.status), a_answer.key, EscapeJson(a_answer.why));
					};
					if (release)
					{
						for (const char* action : { "UVC Test Taken", "UVC Test Free", "UVC Test Alternative" }) { line(action, api.Release(kPlugin, action, "Gameplay", UVCRequestAPI::kKeyboard)); }
						return;
					}
					std::uint16_t taken = 0xFF, modifier = 0;
					unbinder::LiveBinding(0, "Activate", 0, taken, modifier);
					line("taken", api.Request(kPlugin, "UVC Test Taken", "Test: Taken", "Gameplay", UVCRequestAPI::kKeyboard, taken));
					// F10, F8 ... until one is free on this player's map.
					constexpr std::uint32_t kCandidates[] = { 0x44, 0x42, 0x41, 0x40, 0x3e, 0x3d, 0x3c, 0x3b, 0x0a, 0x09, 0x08, 0x07 };
					std::size_t next = 0;
					UVCRequestAPI::Answer free;
					for (; next < std::size(kCandidates); ++next)
					{
						free = api.Request(kPlugin, "UVC Test Free", "Test: Free", "Gameplay", UVCRequestAPI::kKeyboard, kCandidates[next]);
						if (free.status == UVCRequestAPI::kGranted || free.status == UVCRequestAPI::kPlayerChoice) { break; }
					}
					line("free", free);
					++next;
					UVCRequestAPI::Answer alternative;
					for (; next < std::size(kCandidates); ++next)
					{
						alternative = api.Request(kPlugin, "UVC Test Alternative", "Test: Alternative", "Gameplay", UVCRequestAPI::kKeyboard, taken, kCandidates[next]);
						if (alternative.status == UVCRequestAPI::kAlternative || alternative.status == UVCRequestAPI::kPlayerChoice) { break; }
					}
					line("alternative", alternative);
					line("query free", api.Query(kPlugin, "UVC Test Free", "Gameplay", UVCRequestAPI::kKeyboard));
					line("query Activate, not requested", api.Query(kPlugin, "Activate", "Gameplay", UVCRequestAPI::kKeyboard));
				});
				a_write(a_sink, std::format(R"({{"ok":{},"op":"requesttest","answers":[{}]}})", ran ? "true" : "false", out).c_str());
				return;
			}
			if (op == "gamepadpp")
			{
				// 1.5.0: what was read from Gamepad++ (refresh=1 reads it again first, on the main thread).
				std::string out;
				const bool refresh = Get(args, "refresh") == "1";
				if (!RunOnMainThread([&]() {
						if (refresh) { gpp::Refresh("DevBench"); }
						out = gpp::StateJson();
					})) { a_write(a_sink, R"({"ok":false,"op":"gamepadpp","error":"main thread did not run the task in time"})"); return; }
				a_write(a_sink, std::format(R"({{"ok":true,"op":"gamepadpp",{}}})", out).c_str());
				return;
			}
			if (op == "devicepin" || op == "padtokey")
			{
				// The Controls page's section pin (toggle=1 switches it as Square does, only while the page is open) and [PadToKey].
				const bool flip = Get(args, "toggle") == "1";
				bool toggled = false;
				std::string out;
				if (!RunOnMainThread([&]() {
						if (flip) { toggled = devicepin::Toggle("DevBench"); }
						out = devicepin::StateJson() + "," + padtokey::StateJson();
					})) { a_write(a_sink, R"({"ok":false,"op":"devicepin","error":"main thread did not run the task in time"})"); return; }
				a_write(a_sink, std::format(R"({{"ok":true,"op":"{}","toggled":{},{}}})", op, toggled ? "true" : "false", out).c_str());
				return;
			}
			if (op == "padcodes")
			{
				// 1.6.0: which code family the live gamepad table is in (the game's gamePadMapType on 1.6.1130+), and a way to test the
				// PlayStation path with no PlayStation pad: emulate=1 has the game switch the table to PlayStation codes, emulate=0
				// back (op=apply after either). op=dump shows the raw table either way. press=<raw code, 0x100000 = the touch pad>:
				// the control the game's own lookup gives that button now; nothing is pressed.
				const std::string emulate = Get(args, "emulate");
				const std::string press = Get(args, "press");
				std::string control;
				bool ok = true;
				std::string why;
				std::string out;
				if (!RunOnMainThread([&]() {
						if (emulate == "1" || emulate == "0") { ok = padcodes::SetEmulation(emulate == "1", why); }
						padcodes::NoteMode("DevBench");
						if (!press.empty()) { control = padcodes::ResolvePress(static_cast<std::uint32_t>(std::strtoul(press.c_str(), nullptr, 0))); }
						out = padcodes::StateJson();
					})) { a_write(a_sink, R"({"ok":false,"op":"padcodes","error":"main thread did not run the task in time"})"); return; }
				a_write(a_sink, std::format(R"({{"ok":{},"op":"padcodes","why":"{}","press":"{}","control":"{}",{}}})", ok ? "true" : "false", EscapeJson(why), EscapeJson(press), EscapeJson(control), out).c_str());
				return;
			}
			if (op == "apply")
			{
				const bool ran = RunOnMainThread([]() { unbinder::ApplyAll("tool"); });
				a_write(a_sink, std::format("{{\"ok\":{},\"op\":\"apply\"}}", ran ? "true" : "false").c_str());
				return;
			}
			if (op == "tweenwait")
			{
				// fire=1 sends the request Tween Menu Overhaul's own menu sends when Wait is picked (use it with the tween menu open)
				bool fired = false;
				const bool fire = Get(args, "fire") == "1";
				const bool ran = !fire || RunOnMainThread([&]() { fired = tweenwait::Fire(); });
				a_write(a_sink, std::format("{{\"ok\":{},\"op\":\"tweenwait\",\"fired\":{},{}}}", ran ? "true" : "false", fired ? "true" : "false", tweenwait::StateJson()).c_str());
				return;
			}
			if (op == "reload")
			{
				bool ok = false;
				const bool ran = RunOnMainThread([&]() {
					unbinder::RestoreAll("tool reload");
					ok = settings::Reload();
					padtokey::Load(settings::GetIniPath());  // the hook stays as installed at start; the lines are re-read
					// An INI line holds ONE device's binding of an extra row, so a row bound on both families (Wheel Menu: B and D-pad
					// down) has its other key only from adopting it from the target at data load. A reload re-reads the lines, so it
					// adopts again, as the data load does - without it Wheel Menu and Sense Sweep lost their gamepad keys (1.5.0 test).
					if (functions::Adopt("tool reload") > 0) { settings::Save(); }
					unbinder::RedecideRequests();
					unbinder::ApplyAll("tool reload");
				});
				a_write(a_sink, std::format("{{\"ok\":{},\"op\":\"reload\"}}", (ran && ok) ? "true" : "false").c_str());
				return;
			}

			const std::string json = std::format(
				"{{\"ok\":true,\"op\":\"state\",\"settings\":{{\"enabled\":{},\"keepRemapsInIni\":{},\"logLevel\":{},\"gamepadFaces\":\"{}\",\"iniPath\":\"{}\"}},{},{},{},{},{}}}",
				settings::general::enabled ? "true" : "false", settings::general::keepRemapsInIni ? "true" : "false", settings::debug::logLevel,
				settings::controls::FacesName(settings::controls::gamepadFaces), EscapeJson(settings::GetIniPath()), unbinder::StateJson(), controlslist::StateJson(), systemmenu::StateJson(), functions::StateJson(), tweenwait::StateJson());
			a_write(a_sink, json.c_str());
		}
	}

	void Init(bool a_lastAttempt)
	{
		static bool registered = false;
		if (registered) { return; }

		DevBenchAPI::IDevBenchInterface001* devBench = DevBenchAPI::GetDevBenchInterface001();
		if (!devBench)
		{
			if (a_lastAttempt) { logger::info("DevBench not detected; skipping the \"uvc.control\" tool"); }
			else { logger::debug("DevBench not detected yet; will retry at the next message"); }
			return;
		}

		constexpr const char* descriptor =
			"{"
			"\"description\":\"Unbind Vanilla Controls live state and driver. op=state (default): settings, the INI list with the "
			"keys captured this session, last apply. op=dump [context]: every mapping of the live ControlMap (event, key, modifier, "
			"remappable) per context and device. op=unbind / op=rebind with context (name or index), event, device "
			"(keyboard|mouse|gamepad): add to or remove from the list, applied and written to the INI. op=apply re-applies the list; op=devicepin [toggle=1]: the Controls page's section switch (whether Auto Input Switch was found and is standing down for the page, which section) and [PadToKey] state; toggle=1 switches the section as Square does (only with the page open); "
			"op=reload gives the keys back, re-reads the INI and applies. op=rows (journal open): every row of the game's Controls list - event, the buttonName and buttonID the game sent, whether this mod draws it blank and why. op=listen [seconds, default 20, 1-120]: log every button event - device, code, the user event the game attached, value, held time - to the mod's log. op=systemrows (journal open): the System page - whether it picks rows by name, every row it knows (canonical), the rows it shows, the [SystemMenu] list and the rows removed this open. op=own: controls with no INI line whose live keys differ from controlmap.txt are written into the INI, and ControlMap_Custom.txt is removed from the game folder; op=state reports customMap, lastOwn and ownLines. op=function with event (the extra row's name), device and key (a button name or code, or \"none\" to unbind): binds an extra [Functions] row and writes its value into the target mod's settings file. op=deliver writes every extra row's value to its target file now. op=opencontrols opens the System page's Controls panel (journal open, System tab) by setting the page's own state, never by driving keys. op=state lists the extra rows with the SKSE input code each one delivers. op=tweenwait: Tween Menu Overhaul Wait requests seen, answered (keyboard Wait had no key) and the last result; fire=1 (tween menu open) sends the request its Wait option sends. op=requests: every request other mods made, its answer and why, and the player's saved choices. op=request (plugin, event, label, context, device, key, alt), op=release, op=query (plugin, event, context, device): the request API through its public header, as another mod calls it. op=requesttest [release=1]: refused, granted and alternative answers in one call on the keyboard, with two rows left on the Controls page until release=1. op=why [event, default Sneak]: the game's switches for Sneak, movement and fighting, and the control's default and live keys, modifier and group flags per device. op=gamepadpp [refresh=1]: Gamepad++ - whether it is loaded, where its buttons were read from (script or globals), each slot (A1-A4 action, C1-C4 combo) with its SKSE code, pad code and whether it is reserved; refresh=1 reads them again first. op=padcodes [emulate=1|0]: whether the live gamepad table is in Xbox or PlayStation codes (the game's gamePadMapType; UVC converts its Xbox-coded keys on every read and write while it is PlayStation); emulate=1 has the game switch the table as it does for a PlayStation pad (a test with no such pad: pad presses resolve wrongly until emulate=0), emulate=0 switches it back - op=apply after either; press=<raw code, 0x100000 = the touch pad> says which control the game's own lookup gives that button now; op=dump shows the raw table and its padCodes.\","
			"\"inputSchema\":{\"type\":\"object\",\"properties\":{\"op\":{\"type\":\"string\"},\"context\":{\"type\":\"string\"},\"event\":{\"type\":\"string\"},\"device\":{\"type\":\"string\"},\"key\":{\"type\":\"string\"},\"seconds\":{\"type\":\"string\"},\"fire\":{\"type\":\"string\"},\"toggle\":{\"type\":\"string\"},\"plugin\":{\"type\":\"string\"},\"label\":{\"type\":\"string\"},\"alt\":{\"type\":\"string\"},\"release\":{\"type\":\"string\"},\"refresh\":{\"type\":\"string\"},\"emulate\":{\"type\":\"string\"},\"press\":{\"type\":\"string\"}}},"
			"\"readOnly\":false"
			"}";

		if (devBench->RegisterTool("uvc.control", descriptor, &ControlTool, nullptr))
		{
			logger::info("Registered \"uvc.control\" with DevBench (build {})", devBench->GetBuildNumber());
			registered = true;
		}
	}
}
