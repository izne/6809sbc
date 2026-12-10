/*
main_tui.cpp
6809 SBC terminal UI built on FTXUI. Drives the shared emulator core with a
background execution thread; the ACIA is bridged through event queues so the
UI owns all terminal IO.

Keys:
  <char>  send to emulated ACIA (input to the guest)
  F5      single-step one instruction
  Space   pause / resume the execution thread
  q       quit
2026, Dimitar Angelov https://github.com/izne/6809sbc/
*/

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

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

int main(int argc, char** argv)
{
	std::string load_path;
	std::string rom_path;
	uint16_t pc_start = 0;

	for (int i = 1; i < argc; ++i)
	{
		std::string arg = argv[i];
		if (arg == "--load" && i + 1 < argc) { load_path = argv[++i]; }
		else if (arg == "--rom" && i + 1 < argc) { rom_path = argv[++i]; }
		else {
			fprintf(stderr, "Usage:\n  %s --load <file[.hex|.s19|.s09|.srec]>\n  %s --rom <file.bin>\n", argv[0], argv[0]);
			return 1;
		}
	}

	bool rom_present = !rom_path.empty();

	Emulator emu;
	emu.reset_memory();

	TuiAcia acia;
	emu.set_acia_io(&acia);

	if (!rom_path.empty())
	{
		if (!emu.load_bin_to_rom(rom_path))
		{
			fprintf(stderr, "Error: failed to load ROM from '%s'\n", rom_path.c_str());
			return 1;
		}
	}

	uint16_t first_addr = 0;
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
		else { fprintf(stderr, "Error: unsupported load format '%s'\n", load_path.c_str()); return 1; }

		if (!ok) { fprintf(stderr, "Error: failed to load '%s'\n", load_path.c_str()); return 1; }
		pc_start = first_addr ? first_addr : 0x1000;
	}
	else
	{
		pc_start = emu.reset_vector();
	}

	emu.init_cpu(pc_start, rom_present);

	// --- execution thread ----------------------------------------------------
	// The Emulator's CPU is touched only from this thread. The UI reads a
	// snapshot and a prebuilt disassembly line, both published under mu_.
	// running == false means paused; F5 single-steps even while paused.
	std::mutex mu_;
	std::atomic<bool> running{true};
	std::atomic<bool> step_request{false};
	std::atomic<bool> stop{false};
	CpuSnapshot snap;
	std::string disasm_line;

	std::thread worker([&] {
		char buf[512];
		while (!stop)
		{
			// One step per wake: either a single-step request or, when
			// running, one instruction of free execution.
			bool do_step = false;
			if (step_request.exchange(false)) do_step = true;
			else if (running) do_step = true;
			else { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }

			uint16_t pc = emu.snapshot().pc;
			int n = std::snprintf(buf, sizeof(buf), "%04x ", pc);
			uint16_t used = emu.disassemble(buf + n, sizeof(buf) - n - 1, pc);
			if (emu.disassemble_ok() && n + used < (int)sizeof(buf) - 1) buf[n + used] = 0;
			else std::snprintf(buf + n, sizeof(buf) - n - 1, "???");

			emu.step();

			{
				std::lock_guard<std::mutex> lk(mu_);
				snap = emu.snapshot();
				disasm_line = buf;
			}
		}
	});

	auto screen = App::Fullscreen();
	auto exit_closure = screen.ExitLoopClosure();

	// --- UI ------------------------------------------------------------------
	auto registers = Renderer([&] {
		CpuSnapshot s;
		{ std::lock_guard<std::mutex> lk(mu_); s = snap; }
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
		{ std::lock_guard<std::mutex> lk(mu_); line = disasm_line; }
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
		return window(text(" Terminal (ACIA) "), text(escaped) | flex);
	});

	auto body = Container::Horizontal({ registers, disasm });
	auto split = Container::Vertical({ body, terminal });

	auto ui = CatchEvent(split, [&](Event event) {
		if ((event == Event::Character('q') || event == Event::Character('Q')) || event == Event::Escape) {
			stop = true;
			exit_closure();
			return true;
		}
		if (event == Event::F5) { step_request = true; return true; }
		if (event == Event::Character(' ')) { running = !running; return true; }
		if (event.is_character()) {
			for (char c : event.character()) acia.push_input(c);
			return true;
		}
		return false;
	});

	screen.Loop(ui);

	stop = true;
	worker.join();
	return 0;
}