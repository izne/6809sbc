/*
emulator.cpp
Shared 6809 SBC core implementation. Memory map, ACIA and loaders are ported
verbatim from the original CLI so behaviour is unchanged.
2026, Dimitar Angelov https://github.com/izne/6809sbc/
*/

#include "emulator.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

#ifdef _WIN32
    #include <conio.h>
#else
    #include <termios.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <sys/select.h>
#endif  // _WIN32

#include <mc6809.hpp>

uint16_t acia_base = 0xA000;

// ---------------------------------------------------------------------------
// Host keyboard input. The CLI reads the console directly; the TUI supplies
// its own source through the same two hooks, so conio stays out of the core.
// ---------------------------------------------------------------------------

#ifndef _WIN32
static int console_kbhit()
{
	struct termios oldt;
	struct termios newt;
	tcgetattr(STDIN_FILENO, &oldt);
	newt = oldt;
	newt.c_lflag &= ~(ICANON | ECHO);
	tcsetattr(STDIN_FILENO, TCSANOW, &newt);

	fd_set readfds;
	struct timeval tv;
	FD_ZERO(&readfds);
	FD_SET(STDIN_FILENO, &readfds);
	tv.tv_sec = 0;
	tv.tv_usec = 0;

	int ready = select(STDIN_FILENO + 1, &readfds, nullptr, nullptr, &tv);

	tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
	return ready > 0 ? 1 : 0;
}

static int console_getch()
{
	unsigned char c = 0;
	ssize_t n = read(STDIN_FILENO, &c, 1);
	return n == 1 ? (int)c : -1;
}
#else
static int console_kbhit() { return _kbhit(); }
static int console_getch() { return _getch(); }
#endif

// Default ACIA host IO: the host console, exactly as the CLI behaved before
// the core was extracted.
class ConsoleIo : public AciaIo
{
public:
	bool kbhit() override { return console_kbhit() != 0; }
	int  getch() override { return console_getch(); }
	void putch(char c) override
	{
		if (c == 0) return; // do not print null values
		fprintf(stdout, "%c", c);
		fflush(stdout);
	}
};

static ConsoleIo console_io;

// ---------------------------------------------------------------------------

class Emulator::Cpu : public mc6809
{
public:
	Cpu(Emulator* owner) : owner(owner) {}

	uint8_t read8(uint16_t address) const override
	{
		AciaIo& io = owner->acia_io() ? *owner->acia_io() : console_io;

		if (address == acia_base)
		{
			uint8_t status = 0x02;              // TDRE: always ready to write
			if (io.kbhit()) status |= 0x01;     // RDRF: key is pressed
			return status;
		}
		if (address == acia_base + 1)
		{
			if (!io.kbhit()) return 0;
			int c = io.getch();
			return c < 0 ? 0 : (uint8_t)c;
		}

		if (address >= ROM_BASE) { return owner->rom_at(address - ROM_BASE); }
		if (address <= RAM_LIMIT) { return owner->ram_at(address); }

		return 0xFF;
	}

	void write8(uint16_t address, uint8_t value) const override
	{
		AciaIo& io = owner->acia_io() ? *owner->acia_io() : console_io;

		if (address == acia_base + 1)
		{
			io.putch((char)value);
			return;
		}

		if (address >= ROM_BASE) { return; }   // ROM is read-only
		if (address <= RAM_LIMIT) { owner->ram_at(address) = value; return; }
	}

private:
	Emulator* owner;
};

// ---------------------------------------------------------------------------

static bool file_to_buffer(const std::string& path, std::vector<uint8_t>& out)
{
	std::ifstream f(path, std::ios::binary | std::ios::ate);
	if (!f) return false;

	std::ifstream::pos_type sz = f.tellg();
	f.seekg(0, std::ios::beg);
	out.resize((size_t)sz);

	if (!f.read(reinterpret_cast<char*>(out.data()), sz)) return false;

	return true;
}

// ---------------------------------------------------------------------------

Emulator::Emulator() = default;

void Emulator::reset_memory()
{
	std::fill(ram, ram + sizeof(ram), 0x00);
	std::fill(rom, rom + sizeof(rom), 0xFF);
}

bool Emulator::load_bin_to_rom(const std::string& path)
{
	std::fill(rom, rom + sizeof(rom), 0xFF);
	std::vector<uint8_t> buf;

	if (!file_to_buffer(path, buf)) return false;

	size_t to_copy = std::min(buf.size(), sizeof(rom));
	memcpy(rom, buf.data(), to_copy);

	// Last two bytes of the ROM hold the reset vector, big-endian.
	s_reset_vector = (uint16_t(rom[0x3FFE]) << 8) | uint16_t(rom[0x3FFF]);
	rom_present = true;

	return true;
}

bool Emulator::load_srec_to_ram(const std::string& path, uint16_t& first_addr)
{
	first_addr = 0;
	std::ifstream f(path);

	if (!f.is_open())
	{
		fprintf(stderr, "Failed to open file '%s'\n", path.c_str());
		return false;
	}

	std::string line;
	bool got = false;

	while (std::getline(f, line))
	{
		if (line.empty() || line[0] != 'S') continue;

		char type = line[1];
		int ll = 0;
		if (line.size() >= 4) ll = std::strtol(line.substr(2, 2).c_str(), nullptr, 16);
		int addr_len = 0;

		if (type == '1' || type == '9') addr_len = 2;
		else if (type == '2') addr_len = 3;
		else if (type == '3') addr_len = 4;
		else continue;

		if ((int)line.size() < 4 + addr_len * 2) continue;
		uint32_t addr = 0;

		for (int i = 0; i < addr_len; ++i)
		{
			std::string part = line.substr(4 + i * 2, 2);
			addr = (addr << 8) | (uint32_t)std::strtoul(part.c_str(), nullptr, 16);
		}

		int data_len = ll - (addr_len + 1);
		size_t data_start = 4 + addr_len * 2;

		for (int i = 0; i < data_len; ++i)
		{
			if (data_start + i * 2 + 2 > line.size()) break;

			std::string byte_str = line.substr(data_start + i * 2, 2);
			uint8_t byte = (uint8_t)std::strtoul(byte_str.c_str(), nullptr, 16);
			uint16_t a = (uint16_t)(addr + i);

			if (a <= RAM_LIMIT) { ram[a] = byte; if (!got) { first_addr = a; got = true; } }
		}

		if (type == '9') break; // EOF
	}

	f.close();
	return got;
}

bool Emulator::load_hex_to_ram(const std::string& path, uint16_t& first_addr)
{
	first_addr = 0;
	std::ifstream f(path);

	if (!f.is_open())
	{
		fprintf(stderr, "Failed to open file '%s'\n", path.c_str());
		return false;
	}

	std::string line;
	bool got_data = false;

	while (std::getline(f, line))
	{
		if (line.empty() || line[0] != ':') continue;
		int bc = 0; unsigned int addr = 0; int type = 0;
		std::string bc_str = line.substr(1, 2);
		std::string addr_str = line.substr(3, 4);
		std::string type_str = line.substr(7, 2);
		bc = std::strtol(bc_str.c_str(), nullptr, 16);
		addr = std::strtol(addr_str.c_str(), nullptr, 16);
		type = std::strtol(type_str.c_str(), nullptr, 16);

		if (type == 0)
		{
			const char* dptr = line.c_str() + 9;
			for (int i = 0; i < bc; ++i)
			{
				unsigned int byte = 0;
				std::string byte_str(dptr + i * 2, 2);
				byte = std::strtoul(byte_str.c_str(), nullptr, 16);
				uint16_t address = (uint16_t)(addr + i);
				if (address <= RAM_LIMIT) { ram[address] = (uint8_t)byte; if (!got_data) { first_addr = address; got_data = true; } }
			}
		}
		else if (type == 1)
		{
			break;
		}
	}

	f.close();
	return got_data;
}

void Emulator::init_cpu(uint16_t pc_start, bool rom_present)
{
	this->rom_present = rom_present;

	if (!cpu) cpu = new Cpu(this);

	cpu->assign_nmi_line(&nmi_line);
	cpu->assign_firq_line(&firq_line);
	cpu->assign_irq_line(&irq_line);

	cpu->set_sp(0x7FF0);
	cpu->reset();

	if (!rom_present) cpu->set_pc(pc_start);
}

uint16_t Emulator::step()
{
	return cpu ? cpu->execute() : 0;
}

uint8_t Emulator::read8(uint16_t address) const
{
	if (address >= ROM_BASE) { return rom[address - ROM_BASE]; }
	if (address <= RAM_LIMIT) { return ram[address]; }
	return 0xFF;
}

void Emulator::write8(uint16_t address, uint8_t value)
{
	if (address >= ROM_BASE) { return; }
	if (address <= RAM_LIMIT) { ram[address] = value; }
}

uint16_t Emulator::disassemble(char* buffer, size_t n, uint16_t address)
{
	return cpu ? cpu->disassemble_instruction(buffer, n, address) : 0;
}

bool Emulator::disassemble_ok() const
{
	return cpu ? cpu->disassemble_successfull() : false;
}

CpuSnapshot Emulator::snapshot() const
{
	CpuSnapshot s;
	if (!cpu) return s;
	s.pc = cpu->get_pc();
	s.sp = cpu->get_sp();
	s.us = cpu->get_us();
	s.ac = cpu->get_ac();
	s.br = cpu->get_br();
	s.dp = cpu->get_dp();
	s.cc = cpu->get_cc();
	s.xr = cpu->get_xr();
	s.yr = cpu->get_yr();
	return s;
}