/*
emulator.hpp
Shared 6809 SBC core: memory map, ACIA, ROM/RAM loaders and CPU bring-up.
Used by both the CLI (main.cpp) and the TUI (main_tui.cpp).
2026, Dimitar Angelov https://github.com/izne/6809sbc/
*/

#pragma once

#include <cstdint>
#include <string>

// Memory map
static constexpr uint16_t ROM_BASE  = 0xC000;
static constexpr uint16_t ROM_LIMIT = 0xFFFF;
static constexpr uint16_t RAM_LIMIT = 0x7FFF;

// Default ACIA base (6850): control at base, data at base+1
extern uint16_t acia_base;

// CPU state visible to the UI layers
struct CpuSnapshot
{
	uint16_t pc = 0;
	uint16_t sp = 0;
	uint16_t us = 0;
	uint8_t  ac = 0;
	uint8_t  br = 0;
	uint8_t  dp = 0;
	uint8_t  cc = 0;
	uint16_t xr = 0;
	uint16_t yr = 0;
};

// Pluggable host IO for the ACIA. The CLI uses the host console directly;
// the TUI supplies its own bridge so FTXUI can own stdin.
struct AciaIo
{
	virtual ~AciaIo() = default;
	virtual bool kbhit() = 0;      // true if a character is available
	virtual int getch() = 0;       // pop one character, -1 if none
	virtual void putch(char c) = 0;
};

// Emulated 6809 system: 32K RAM, 16K ROM window, ACIA bridged to host IO.
class Emulator
{
public:
	Emulator();

	// Replace the ACIA host IO (default: host console).
	void set_acia_io(AciaIo* io) { acia_io_ = io; }
	AciaIo* acia_io() const { return acia_io_; }

	// Loaders. Each returns true on success.
	bool load_bin_to_rom(const std::string& path);
	bool load_srec_to_ram(const std::string& path, uint16_t& first_addr);
	bool load_hex_to_ram(const std::string& path, uint16_t& first_addr);

	// Clear RAM/ROM to their power-on values.
	void reset_memory();

	// Configure and start the CPU. When rom_present is false, pc_start is
	// used; otherwise the reset vector read from the ROM drives execution.
	void init_cpu(uint16_t pc_start, bool rom_present);

	// Run a single instruction, returning cycles consumed.
	uint16_t step();

	// Direct memory access for the UI (memory dump, breakpoints, ...).
	uint8_t read8(uint16_t address) const;
	void    write8(uint16_t address, uint8_t value);

	// Disassemble one instruction at address into buffer; returns bytes consumed.
	uint16_t disassemble(char* buffer, size_t n, uint16_t address);
	bool     disassemble_ok() const;

	CpuSnapshot snapshot() const;

	uint16_t reset_vector() const { return s_reset_vector; }
	bool     rom_loaded() const { return rom_present; }

private:
	class Cpu;

	// Raw memory access used by Cpu::read8/write8.
	uint8_t& ram_at(uint16_t address) { return ram[address]; }
	uint8_t  rom_at(size_t offset) const { return rom[offset]; }

	uint8_t  ram[0x8000];  // 0x0000 - 0x7FFF
	uint8_t  rom[0x4000];  // 0xC000 - 0xFFFF
	uint16_t s_reset_vector = 0xFFFE;
	bool     rom_present = false;
	Cpu*     cpu = nullptr;
	AciaIo*  acia_io_ = nullptr;

	// Interrupt lines held asserted, as the CLI has always done.
	bool nmi_line = true;
	bool firq_line = true;
	bool irq_line = true;
};