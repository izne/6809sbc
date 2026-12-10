/*
6809sbc
A 6809 software-based computer system emulator, that can run .SREC/.HEX programs and ROM images. It is using the MC6809 library for CPU emulation.
2026, Dimitar Angelov https://github.com/izne/6809sbc/
*/

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <fstream>
#include <vector>
#include <iostream>
#include <algorithm>
#include <sstream>
#include <chrono>
#include <thread>
// Platform-specific includes for keyboard input
#ifdef _WIN32
    #include <conio.h>
#else
    #include <termios.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <sys/select.h>
#endif  // _WIN32
#include "emulator.hpp"

struct Version
{
	int major = 0;
	int minor = 2;
	const char* build_date = __DATE__;
	const char* build_time = __TIME__;
} v;

bool verbose = false, disassemble = false;

char text_buffer[512];

static void usage(const char* progname)
{
	fprintf(stderr, "Usage:\n  %s --verbose \n--disassemble \n--load <filename[.hex|.s19|.s09|.srec]> \n--load-addr 0xXXXX \n--rom <filename.bin>\n", progname);
}

static void dump_memory(const Emulator& emu, uint16_t start, uint16_t end)
{
	for (uint16_t a = start; a <= end; ++a) printf("%04x: %02x\n", a, emu.read8(a));
}

int main(int argc, char** argv)
{
	std::string load_path;
	std::string rom_path;
	uint16_t first_addr = 0;
	uint16_t explicit_load_addr = 0;
	bool has_explicit_load_addr = false;
	bool keep_on_moving = true;
	uint32_t cycles = 0;
	uint16_t pc_start = 0;
	
	printf("\n6809sbc v%i.%i, Dimitar Angelov 2026, built %s %s\n", v.major, v.minor, v.build_time, v.build_date);

	for (int i = 1; i < argc; ++i)
	{
		std::string arg = argv[i];
		if (arg == "--load" && i+1 < argc) { load_path = argv[++i]; }
		else if (arg == "--load-addr" && i+1 < argc) { explicit_load_addr = (uint16_t)strtoul(argv[++i], nullptr, 16); has_explicit_load_addr = true; }
		else if (arg == "--acia-addr" && i + 1 < argc) { acia_base = (uint16_t)strtoul(argv[++i], nullptr, 16); }
		else if (arg == "--rom" && i+1 < argc) { rom_path = argv[++i]; }
		else if (arg == "--verbose" && i + 1 < argc) { verbose = true; }
		else if (arg == "--disassemble" && i + 1 < argc) { disassemble = true; }
		else { usage(argv[0]); return 1; }
	}

	bool rom_present = !rom_path.empty();

	Emulator emu;
	emu.reset_memory();

	// load ROM
	if (!rom_path.empty()) {
		if (!emu.load_bin_to_rom(rom_path)) {
			fprintf(stderr, "Error: failed to load ROM from '%s'\n", rom_path.c_str());
			return 1;
		}
		if (verbose) printf("Reset vector (ROM): 0x%x\n", emu.reset_vector());
	}
	
	// load program
	if (!load_path.empty())
	{
		std::string path_lower = load_path;
		std::transform(path_lower.begin(), path_lower.end(), path_lower.begin(), ::tolower);
		bool ok = false;
		if (path_lower.size() >= 4 && path_lower.substr(path_lower.size()-4) == ".hex") {
			ok = emu.load_hex_to_ram(load_path, first_addr);
		} else if ((path_lower.size() >= 4 && (path_lower.substr(path_lower.size()-4) == ".s19" || path_lower.substr(path_lower.size()-4) == ".s09")) ||
			(path_lower.size() >= 5 && path_lower.substr(path_lower.size()-5) == ".srec")) {
			ok = emu.load_srec_to_ram(load_path, first_addr);
		} else {
			fprintf(stderr, "Error: unsupported load format '%s'\n", load_path.c_str());
			return 1;
		}
		if (!ok) {
			fprintf(stderr, "Error: failed to load file '%s' into RAM\n", load_path.c_str());
			return 1;
		}

		uint16_t load_addr = (has_explicit_load_addr ? explicit_load_addr : first_addr);
		if (load_addr == 0) load_addr = 0x1000;
		if(verbose) printf("Loaded %s to address 0x%04X\n", load_path.c_str(), load_addr);
		pc_start = load_addr;
	}
	else pc_start = emu.reset_vector();

	if (verbose) printf("ACIA: Control 0x%X Data 0x%X\n", acia_base, acia_base + 1);

	emu.init_cpu(pc_start, rom_present);

	if (!rom_present)
	{
		if (verbose) printf("Setting PC: 0x%x\n\n", pc_start); else puts("\n");
	}

	// run
	while (keep_on_moving)
	{
		if (disassemble && cycles < 1200)
		{
			uint16_t temp_pc = emu.snapshot().pc;
			temp_pc += emu.disassemble(text_buffer, 512, temp_pc);
			printf("%s\n", text_buffer);
		}

		if (emu.snapshot().pc == 0xFFFF) keep_on_moving = false;

		uint16_t c = emu.step();
		cycles += c;
	}

	if (verbose)
	{
		CpuSnapshot s = emu.snapshot();
		printf("\n\nPC:0x%04X A:0x%02X B:0x%02X X:0x%04X Y:0x%04X SP:0x%04X CC:0x%02X Cycles:%u\n",
			s.pc, s.ac, s.br, s.xr, s.yr, s.sp, s.cc, cycles);
	}
	else
		puts("\n");

	return 0;
}
