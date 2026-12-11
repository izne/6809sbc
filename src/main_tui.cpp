/*
main_tui.cpp
6809 SBC terminal UI built on FTXUI. Drives the shared emulator core with a
background execution thread; the ACIA is bridged through event queues so the
UI owns all terminal IO.

Keys:
  <char>  send to emulated ACIA (input to the guest)
  F2      reset (reload the current program/ROM and restart)
  F3      load a program (.hex/.s19/.s09/.srec) from a path and reset
  F4      load a ROM (.bin) from a path and reset
  F5      single-step one instruction
  Space   pause / resume the execution thread
  F7      cycle execution speed cap; F8 back to full speed
  Up/Dn   scroll the memory pane; PgUp/PgDn page; F6 toggles PC-follow
  q / Q   quit
2026, Dimitar Angelov https://github.com/izne/6809sbc/
*/

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include <ftxui/component/animation.hpp>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>

#include "emulator.hpp"

using namespace ftxui;

// ---------------------------------------------------------------------------
// ACIA bridge: guest input comes from FTXUI key events, guest output goes to
// a buffer rendered in the terminal pane.
// ---------------------------------------------------------------------------
class TuiAcia : public AciaIo
{
public:
	bool kbhit() override
	{
		std::lock_guard<std::mutex> lk(mu_);
		return !in_.empty();
	}

	int getch() override
	{
		std::lock_guard<std::mutex> lk(mu_);
		if (in_.empty()) return -1;
		int c = in_.front();
		in_.pop_front();
		return c;
	}

	void putch(char c) override
	{
		std::lock_guard<std::mutex> lk(mu_);
		if (c == '\n') { out_ += "\r\n"; return; }   // terminal pane wants CRLF
		if (out_.size() < 64 * 1024) out_ += c;      // cap the buffer
	}

	void push_input(char c)
	{
		std::lock_guard<std::mutex> lk(mu_);
		in_.push_back((uint8_t)c);
	}

	std::string output()
	{
		std::lock_guard<std::mutex> lk(mu_);
		return out_;
	}

private:
	std::mutex mu_;
	std::deque<uint8_t> in_;
	std::string out_;
};

// ---------------------------------------------------------------------------
// State shared between the UI thread and the execution thread. Everything the
// worker touches (Emulator, CPU) is mutated only by the worker; the UI only
// reads published snapshots and posts requests.
// ---------------------------------------------------------------------------
struct Session
{
	std::string load_path;      // --load argument, kept for reset/load
	std::string rom_path;       // --rom argument, kept for reset/load
	std::string error;          // last load error, shown in the status bar
	bool rom_present = false;

	std::mutex mu_;
	std::atomic<bool> running{true};
	std::atomic<bool> step_request{false};
	std::atomic<bool> stop{false};
	std::atomic<bool> reset_request{false};
	std::atomic<bool> halted{false};    // program ended (PC reached 0xFFFF)
	std::atomic<int> speed_hz{0};   // execution cap in cycles/sec; 0 = full speed
	CpuSnapshot snap;
	std::string disasm_line;
	std::atomic<double> measured_cps{0};  // cycles/sec measured by the worker

	// Memory pane view state (UI thread only).
	uint16_t mem_base = 0x0000;
	bool mem_follow = true;
};

static constexpr int MEM_ROWS = 8;    // bytes per row in the memory pane
static constexpr int MEM_BYTES = 16;  // columns: hex bytes + ASCII gutter

// ---------------------------------------------------------------------------

int main(int argc, char** argv)
{
	Session S;

	for (int i = 1; i < argc; ++i)
	{
		std::string arg = argv[i];
		if (arg == "--load" && i + 1 < argc) { S.load_path = argv[++i]; }
		else if (arg == "--rom" && i + 1 < argc) { S.rom_path = argv[++i]; }
		else if (arg == "--cap" && i + 1 < argc) { S.speed_hz = atoi(argv[++i]); }
		else {
			fprintf(stderr, "Usage:\n  %s --load <file[.hex|.s19|.s09|.srec]>\n  %s --rom <file.bin>\n  [--cap <Hz> initial speed cap, 0 = full]\n", argv[0], argv[0]);
			return 1;
		}
	}

	// --- (re)initialisation, also callable from the worker thread on reset ---
	// Loads program/ROM into the Emulator and returns the start PC.
	auto init_emulator = [](const std::string& load_path, const std::string& rom_path,
	                        Emulator& emu, TuiAcia& acia, std::string& err) -> uint16_t
	{
		err.clear();
		emu.reset_memory();
		emu.set_acia_io(&acia);

		bool rom_present = !rom_path.empty();
		if (rom_present && !emu.load_bin_to_rom(rom_path))
		{
			err = "failed to load ROM '" + rom_path + "'";
			return 0;
		}

		uint16_t first_addr = 0;
		uint16_t pc_start = 0;
		if (!load_path.empty())
		{
			bool ok;
			std::string lower = load_path;
			for (auto& ch : lower) ch = (char)tolower(ch);
			auto ends = [&](const char* ext) {
				size_t n = strlen(ext);
				return lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0;
			};
			if (ends(".hex")) ok = emu.load_hex_to_ram(load_path, first_addr);
			else if (ends(".s19") || ends(".s09") || ends(".srec")) ok = emu.load_srec_to_ram(load_path, first_addr);
			else { err = "unsupported load format '" + load_path + "'"; return 0; }

			if (!ok) { err = "failed to load '" + load_path + "'"; return 0; }
			pc_start = first_addr ? first_addr : 0x1000;
		}
		else
		{
			pc_start = emu.reset_vector();
		}

		emu.init_cpu(pc_start, rom_present);
		return pc_start;
	};

	// --- execution thread ----------------------------------------------------
	// The Emulator's CPU is touched only from this thread. The UI reads a
	// snapshot and a prebuilt disassembly line, both published under mu_.
	// running == false means paused; F5 single-steps even while paused.
	Emulator emu;
	TuiAcia acia;
	uint16_t pc_start = init_emulator(S.load_path, S.rom_path, emu, acia, S.error);
	S.rom_present = !S.rom_path.empty();
	if (!S.error.empty())
	{
		fprintf(stderr, "Error: %s\n", S.error.c_str());
		return 1;
	}

	std::thread worker([&] {
		char buf[512];
		// Speed control: the worker measures how many cycles it actually
		// executed per second and holds the guest to the F7/F8 cap with a
		// deadline. Cap 0 ("full") means no throttling at all.
		auto rate_start = std::chrono::steady_clock::now();
		uint64_t rate_cycles = 0;
		auto deadline = std::chrono::steady_clock::now();

		while (!S.stop)
		{
			// A reset request rebuilds the CPU before the next step. Only
			// this thread touches the Emulator. The error string is
			// published under mu_ so the UI never reads it mid-write.
			if (S.reset_request.exchange(false))
			{
				std::string err;
				pc_start = init_emulator(S.load_path, S.rom_path, emu, acia, err);
				{
					std::lock_guard<std::mutex> lk(S.mu_);
					S.error = err;
				}
				rate_start = std::chrono::steady_clock::now();
				rate_cycles = 0;
				S.halted = false;
				S.running = true;
			}

			// One step per wake: either a single-step request or, when
			// running, one instruction of free execution.
			bool do_step = false;
			if (S.step_request.exchange(false)) do_step = true;
			else if (S.running) do_step = true;
			else { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }

			uint16_t pc = emu.snapshot().pc;

			// Program end: without a ROM the SWI vector is all 0xFF, so a
			// finished program's SWI lands the PC at 0xFFFF and further
			// steps would execute filler bytes. Stop instead (like the CLI).
			if (pc == 0xFFFF)
			{
				S.halted = true;
				S.running = false;
				continue;
			}

			int n = std::snprintf(buf, sizeof(buf), "%04x ", pc);
			uint16_t used = emu.disassemble(buf + n, sizeof(buf) - n - 1, pc);
			if (emu.disassemble_ok() && n + used < (int)sizeof(buf) - 1) buf[n + used] = 0;
			else std::snprintf(buf + n, sizeof(buf) - n - 1, "???");

			auto step_begin = std::chrono::steady_clock::now();
			uint16_t cyc = emu.step();

			// Publish the measured execution rate over a one-second window.
			rate_cycles += cyc;
			auto now = std::chrono::steady_clock::now();
			double elapsed = std::chrono::duration<double>(now - rate_start).count();
			if (elapsed >= 1.0)
			{
				S.measured_cps = (double)rate_cycles / elapsed;
				rate_start = now;
				rate_cycles = 0;
			}

			// Throttle with a deadline: a per-step sleep of a microsecond
			// budget would be rounded up by the OS timer granularity and
			// floor the rate, so instead accumulate the owed time and only
			// sleep when running ahead of the deadline. Cap 0 = full speed.
			int cap = S.speed_hz.load();
			if (cap > 0)
			{
				if (now > deadline) deadline = now;  // no debt while behind
				deadline += std::chrono::microseconds((int64_t)((double)cyc * 1000000.0 / (double)cap));
				if (deadline > now)
					std::this_thread::sleep_until(deadline);
			}

			{
				std::lock_guard<std::mutex> lk(S.mu_);
				S.snap = emu.snapshot();
				S.disasm_line = buf;
			}
		}
	});

	auto screen = App::Fullscreen();
	auto exit_closure = screen.ExitLoopClosure();

	// --- load dialog state ----------------------------------------------------
	// F3/F4 open a path prompt; the entered path is applied on Enter.
	enum class Dialog { None, LoadProgram, LoadRom };
	Dialog dialog = Dialog::None;
	std::string dialog_path;

	// --- UI ------------------------------------------------------------------
	auto registers = Renderer([&] {
		CpuSnapshot s;
		{ std::lock_guard<std::mutex> lk(S.mu_); s = S.snap; }
		auto hex = [](int v) { char b[8]; std::snprintf(b, sizeof(b), "0x%04X", v); return std::string(b); };
		auto hex8 = [](int v) { char b[8]; std::snprintf(b, sizeof(b), "0x%02X", v); return std::string(b); };
		return window(text(" Registers "), vbox({
			hbox(text(" PC: "), text(hex(s.pc)) | bold | color(Color::Green)),
			hbox(text(" A:  "), text(hex8(s.ac)) | color(Color::Yellow)),
			hbox(text(" B:  "), text(hex8(s.br)) | color(Color::Yellow)),
			hbox(text(" X:  "), text(hex(s.xr)) | color(Color::Cyan)),
			hbox(text(" Y:  "), text(hex(s.yr)) | color(Color::Cyan)),
			hbox(text(" SP: "), text(hex(s.us))),
			hbox(text(" DP: "), text(hex8(s.dp))),
			hbox(text(" CC: "), text(hex8(s.cc))),
		})) | size(WIDTH, EQUAL, 20);
	});

	auto disasm = Renderer([&] {
		std::string line;
		{ std::lock_guard<std::mutex> lk(S.mu_); line = S.disasm_line; }
		return window(text(" Disassembly "),
			vbox({ text(line.empty() ? "..." : line) | color(Color::Green) }) | flex);
	});

	auto terminal = Renderer([&] {
		std::string out = acia.output();
		// Show the tail so the pane stays bounded.
		if (out.size() > 4096) out = out.substr(out.size() - 4096);
		std::string escaped;
		escaped.reserve(out.size());
		for (char c : out) {
			if (c == '\r') continue;  // \n already widened to \r\n above
			escaped += c;
		}
		// Cap the line count as well: the pane's minimum height follows its
		// content, so a chatty guest would otherwise squeeze the status bar
		// off the screen. Keep only the last MEM_TERM_LINES lines.
		static constexpr int MEM_TERM_LINES = 20;
		std::vector<std::string> lines;
		{
			size_t start = 0;
			while (true) {
				size_t nl = escaped.find('\n', start);
				lines.push_back(escaped.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
				if (nl == std::string::npos) break;
				start = nl + 1;
			}
		}
		if (lines.size() > (size_t)MEM_TERM_LINES)
			lines.erase(lines.begin(), lines.end() - MEM_TERM_LINES);
		std::string shown;
		for (size_t i = 0; i < lines.size(); ++i) {
			if (i) shown += '\n';
			shown += lines[i];
		}
		return window(text(" Terminal (ACIA) "), text(shown) | flex) | flex;
	});

	auto memory = Renderer([&] {
		CpuSnapshot s;
		{ std::lock_guard<std::mutex> lk(S.mu_); s = S.snap; }
		if (S.mem_follow) S.mem_base = (uint16_t)(s.pc & 0xFFF0);  // follow PC, 16-byte aligned

		char head[32];
		std::snprintf(head, sizeof(head), " Memory (%s) ", S.mem_follow ? "follow PC" : "manual");

		Elements rows;
		for (int r = 0; r < MEM_ROWS; ++r)
		{
			uint32_t addr = (uint32_t)S.mem_base + r * MEM_BYTES;
			if (addr > 0xFFFF) { rows.push_back(text("")); continue; }

			char line[128];
			int n = std::snprintf(line, sizeof(line), "%04X ", addr);
			char ascii[MEM_BYTES + 1];
			for (int c = 0; c < MEM_BYTES; ++c)
			{
				uint32_t a = addr + c;
				uint8_t b = (a <= 0xFFFF) ? emu.read8((uint16_t)a) : 0xFF;
				n += std::snprintf(line + n, sizeof(line) - n, "%02X ", b);
				ascii[c] = (b >= 0x20 && b < 0x7F) ? (char)b : '.';
			}
			ascii[MEM_BYTES] = 0;
			std::snprintf(line + n, sizeof(line) - n, " %s", ascii);

			bool at_pc = (s.pc >= addr && s.pc < addr + MEM_BYTES);
			auto row = text(line) | color(at_pc ? Color::GreenLight : Color::GrayLight);
			rows.push_back(at_pc ? row | bold : row);
		}
		return window(text(head), vbox(rows)) | size(WIDTH, EQUAL, 8 + MEM_BYTES * 3 + 2);
	});

	auto status = Renderer([&] {
		// Keep redrawing while the UI is up so the measured rate and the
		// memory pane update without a keypress.
		animation::RequestAnimationFrame();
		std::string err;
		double cps;
		int cap;
		bool halted;
		{
			std::lock_guard<std::mutex> lk(S.mu_);
			err = S.error;
			cps = S.measured_cps.load();
			cap = S.speed_hz.load();
			halted = S.halted.load();
		}
		std::string state = halted ? "HALTED" : (S.running ? "RUNNING" : "PAUSED");

		char rate[64];
		if (cps > 0) std::snprintf(rate, sizeof(rate), "%.0f cps", cps);
		else std::snprintf(rate, sizeof(rate), "-- cps");
		char capstr[32];
		if (cap > 0) std::snprintf(capstr, sizeof(capstr), "cap %d Hz", cap);
		else std::snprintf(capstr, sizeof(capstr), "cap full");

		Elements bar = {
			text(state) | color(S.running ? Color::GreenLight : Color::YellowLight) | bold,
			text("  ") | color(Color::GrayLight),
			text(rate) | color(Color::CyanLight),
			text("  ") | color(Color::GrayLight),
			text(capstr) | color(cap > 0 ? Color::YellowLight : Color::GrayLight),
			text("  |  F2 reset  F3 load program  F4 load ROM  F5 step  Space pause  F6 follow  F7/F8 speed  q quit"),
		};
		Elements row = { hbox(std::move(bar)) };
		if (!err.empty())
			row.push_back(hbox(text("  ! ") | color(Color::RedLight) | bold,
				text(err) | color(Color::RedLight)));
		return hbox(row) | border;
	});

	auto dialog_pane = Renderer([&] {
		if (dialog == Dialog::None) return text("");
		std::string title = (dialog == Dialog::LoadProgram)
			? " Load program (Enter to load, Esc to cancel) "
			: " Load ROM (Enter to load, Esc to cancel) ";
		return window(text(title), vbox({
			hbox(text(" path: "), text(dialog_path) | color(Color::GreenLight), text("_")),
			text("Full path to a .hex/.s19/.s09/.srec program, or .bin ROM."),
		})) | border;
	});

	auto body = Container::Horizontal({ registers, disasm, memory });
	auto split = Container::Vertical({ body, terminal });
	auto root = Container::Vertical({ split, status, dialog_pane });

	auto ui = CatchEvent(root, [&](Event event) {
		// Dialog mode swallows every key except its own controls.
		if (dialog != Dialog::None)
		{
			if (event == Event::Escape) { dialog = Dialog::None; dialog_path.clear(); return true; }
			if (event == Event::Return)
			{
				if (!dialog_path.empty())
				{
					if (dialog == Dialog::LoadProgram) S.load_path = dialog_path;
					else S.rom_path = dialog_path;
					S.reset_request = true;
				}
				dialog = Dialog::None;
				dialog_path.clear();
				return true;
			}
			if (event == Event::Backspace)
			{
				if (!dialog_path.empty()) dialog_path.pop_back();
				return true;
			}
			if (event.is_character())
			{
				for (char c : event.character()) dialog_path += c;
				return true;
			}
			return true;  // swallow everything else while the dialog is open
		}

		if ((event == Event::Character('q') || event == Event::Character('Q')) || event == Event::Escape) {
			S.stop = true;
			exit_closure();
			return true;
		}
		if (event == Event::F5) { S.step_request = true; return true; }
		if (event == Event::Character(' ')) { S.running = !S.running; return true; }
		if (event == Event::F2) { S.reset_request = true; return true; }
		if (event == Event::F3) { dialog = Dialog::LoadProgram; dialog_path.clear(); return true; }
		if (event == Event::F4) { dialog = Dialog::LoadRom; dialog_path.clear(); return true; }
		if (event == Event::F6) { S.mem_follow = !S.mem_follow; return true; }
		if (event == Event::F7 || event == Event::F8)
		{
			// Speed caps to cycle through with F7; F8 jumps back to full.
			static const int caps[] = { 0, 1000000, 500000, 100000, 50000, 10000, 5000, 1000 };
			static constexpr int NCAPS = sizeof(caps) / sizeof(caps[0]);
			if (event == Event::F8) { S.speed_hz = 0; return true; }
			int cur = S.speed_hz.load();
			int idx = 0;
			for (int i = 0; i < NCAPS; ++i) if (caps[i] == cur) { idx = i; break; }
			S.speed_hz = caps[(idx + 1) % NCAPS];
			return true;
		}
		if (event == Event::ArrowUp || event == Event::ArrowDown ||
		    event == Event::PageUp || event == Event::PageDown)
		{
			S.mem_follow = false;
			int delta = 0;
			if (event == Event::ArrowUp) delta = -MEM_BYTES;
			else if (event == Event::ArrowDown) delta = MEM_BYTES;
			else if (event == Event::PageUp) delta = -MEM_ROWS * MEM_BYTES;
			else delta = MEM_ROWS * MEM_BYTES;
			int32_t next = (int32_t)S.mem_base + delta;
			S.mem_base = (uint16_t)(next < 0 ? 0 : (next > 0xFFF0 ? 0xFFF0 : next));
			return true;
		}
		if (event.is_character()) {
			for (char c : event.character()) acia.push_input(c);
			return true;
		}
		return false;
	});

	screen.Loop(ui);

	S.stop = true;
	worker.join();
	return 0;
}