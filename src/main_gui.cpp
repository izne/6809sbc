/*
main_gui.cpp
6809 SBC graphical UI built on SDL3 + ImGui. Drives the shared emulator core with a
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
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "imgui.h"
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlrenderer3.h"

#include "emulator.hpp"

// ---------------------------------------------------------------------------
// ACIA bridge: guest input comes from ImGui/SDL key events, guest output goes
// to a buffer rendered in the terminal pane.
// ---------------------------------------------------------------------------
class GuiAcia : public AciaIo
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
        if (c == '\n') { out_ += "\r\n"; return; }
        if (out_.size() < 64 * 1024) out_ += c;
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
    std::string load_path;
    std::string rom_path;
    std::string error;
    bool rom_present = false;

    std::mutex mu_;
    std::atomic<bool> running{true};
    std::atomic<bool> step_request{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> reset_request{false};
    std::atomic<int> speed_hz{0};
    CpuSnapshot snap;
    std::string disasm_line;
    std::atomic<double> measured_cps{0};

    // Memory pane view state (UI thread only).
    uint16_t mem_base = 0x0000;
    bool mem_follow = true;

    // Dialog state (UI thread only).
    enum class Dialog { None, LoadProgram, LoadRom };
    Dialog dialog = Dialog::None;
    std::string dialog_path;
};

static constexpr int MEM_ROWS = 8;
static constexpr int MEM_BYTES = 16;
static constexpr int MEM_TERM_LINES = 20;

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
    auto init_emulator = [](const std::string& load_path, const std::string& rom_path,
                            Emulator& emu, GuiAcia& acia, std::string& err) -> uint16_t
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
    Emulator emu;
    GuiAcia acia;
    uint16_t pc_start = init_emulator(S.load_path, S.rom_path, emu, acia, S.error);
    S.rom_present = !S.rom_path.empty();
    if (!S.error.empty())
    {
        fprintf(stderr, "Error: %s\n", S.error.c_str());
        return 1;
    }

    std::thread worker([&] {
        char buf[512];
        auto rate_start = std::chrono::steady_clock::now();
        uint64_t rate_cycles = 0;
        auto deadline = std::chrono::steady_clock::now();

        while (!S.stop)
        {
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
            }

            bool do_step = false;
            if (S.step_request.exchange(false)) do_step = true;
            else if (S.running) do_step = true;
            else { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }

            uint16_t pc = emu.snapshot().pc;
            int n = std::snprintf(buf, sizeof(buf), "%04x ", pc);
            uint16_t used = emu.disassemble(buf + n, sizeof(buf) - n - 1, pc);
            if (emu.disassemble_ok() && n + used < (int)sizeof(buf) - 1) buf[n + used] = 0;
            else std::snprintf(buf + n, sizeof(buf) - n - 1, "???");

            auto step_begin = std::chrono::steady_clock::now();
            uint16_t cyc = emu.step();

            rate_cycles += cyc;
            auto now = std::chrono::steady_clock::now();
            double elapsed = std::chrono::duration<double>(now - rate_start).count();
            if (elapsed >= 1.0)
            {
                S.measured_cps = (double)rate_cycles / elapsed;
                rate_start = now;
                rate_cycles = 0;
            }

            int cap = S.speed_hz.load();
            if (cap > 0)
            {
                if (now > deadline) deadline = now;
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

    // --- SDL3 + ImGui initialization -----------------------------------------
    if (!SDL_Init(SDL_INIT_VIDEO))
    {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        S.stop = true;
        worker.join();
        return 1;
    }

    SDL_Window* window = SDL_CreateWindow(
        "6809 SBC - ImGui",
        1280, 720,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY
    );
    if (!window)
    {
        fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        S.stop = true;
        worker.join();
        return 1;
    }

    SDL_Renderer* renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer)
    {
        fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        S.stop = true;
        worker.join();
        return 1;
    }

    SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO(); (void)io;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    ImGui::StyleColorsDark();

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    // --- Main loop -----------------------------------------------------------
    bool done = false;
    ImVec4 clear_color = ImVec4(0.1f, 0.1f, 0.12f, 1.00f);

    while (!done)
    {
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT)
                done = true;
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                event.window.windowID == SDL_GetWindowID(window))
                done = true;

            // Handle dialog input
            if (S.dialog != Session::Dialog::None)
            {
                if (event.type == SDL_EVENT_KEY_DOWN)
                {
                    SDL_Keycode sym = event.key.key;
                    if (sym == SDLK_ESCAPE)
                    {
                        S.dialog = Session::Dialog::None;
                        S.dialog_path.clear();
                    }
                    else if (sym == SDLK_RETURN)
                    {
                        if (!S.dialog_path.empty())
                        {
                            if (S.dialog == Session::Dialog::LoadProgram) S.load_path = S.dialog_path;
                            else S.rom_path = S.dialog_path;
                            S.reset_request = true;
                        }
                        S.dialog = Session::Dialog::None;
                        S.dialog_path.clear();
                    }
                    else if (sym == SDLK_BACKSPACE)
                    {
                        if (!S.dialog_path.empty()) S.dialog_path.pop_back();
                    }
                }
                else if (event.type == SDL_EVENT_TEXT_INPUT)
                {
                    S.dialog_path += event.text.text;
                }
                continue;
            }

            // Global hotkeys
            if (event.type == SDL_EVENT_KEY_DOWN)
            {
                SDL_Keycode sym = event.key.key;
                if (sym == SDLK_Q || sym == SDLK_ESCAPE)
                {
                    S.stop = true;
                    done = true;
                }
                else if (sym == SDLK_F5)
                {
                    S.step_request = true;
                }
                else if (sym == SDLK_SPACE)
                {
                    S.running = !S.running;
                }
                else if (sym == SDLK_F2)
                {
                    S.reset_request = true;
                }
                else if (sym == SDLK_F3)
                {
                    S.dialog = Session::Dialog::LoadProgram;
                    S.dialog_path.clear();
                }
                else if (sym == SDLK_F4)
                {
                    S.dialog = Session::Dialog::LoadRom;
                    S.dialog_path.clear();
                }
                else if (sym == SDLK_F6)
                {
                    S.mem_follow = !S.mem_follow;
                }
                else if (sym == SDLK_F7 || sym == SDLK_F8)
                {
                    static const int caps[] = { 0, 1000000, 500000, 100000, 50000, 10000, 5000, 1000 };
                    static constexpr int NCAPS = sizeof(caps) / sizeof(caps[0]);
                    if (sym == SDLK_F8) { S.speed_hz = 0; }
                    else
                    {
                        int cur = S.speed_hz.load();
                        int idx = 0;
                        for (int i = 0; i < NCAPS; ++i) if (caps[i] == cur) { idx = i; break; }
                        S.speed_hz = caps[(idx + 1) % NCAPS];
                    }
                }
                else if (sym == SDLK_UP || sym == SDLK_DOWN ||
                         sym == SDLK_PAGEUP || sym == SDLK_PAGEDOWN)
                {
                    S.mem_follow = false;
                    int delta = 0;
                    if (sym == SDLK_UP) delta = -MEM_BYTES;
                    else if (sym == SDLK_DOWN) delta = MEM_BYTES;
                    else if (sym == SDLK_PAGEUP) delta = -MEM_ROWS * MEM_BYTES;
                    else delta = MEM_ROWS * MEM_BYTES;
                    int32_t next = (int32_t)S.mem_base + delta;
                    S.mem_base = (uint16_t)(next < 0 ? 0 : (next > 0xFFF0 ? 0xFFF0 : next));
                }
            }
            else if (event.type == SDL_EVENT_TEXT_INPUT)
            {
                for (const char* c = event.text.text; *c; ++c)
                    acia.push_input(*c);
            }
        }

        if (done) break;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        // Main menu bar
        if (ImGui::BeginMainMenuBar())
        {
            if (ImGui::BeginMenu("File"))
            {
                if (ImGui::MenuItem("Load Program", "F3")) { S.dialog = Session::Dialog::LoadProgram; S.dialog_path.clear(); }
                if (ImGui::MenuItem("Load ROM", "F4")) { S.dialog = Session::Dialog::LoadRom; S.dialog_path.clear(); }
                ImGui::Separator();
                if (ImGui::MenuItem("Reset", "F2")) { S.reset_request = true; }
                ImGui::Separator();
                if (ImGui::MenuItem("Quit", "Q")) { S.stop = true; done = true; }
                ImGui::EndMenu();
            }
            if (ImGui::BeginMenu("Control"))
            {
                if (ImGui::MenuItem("Step", "F5")) { S.step_request = true; }
                if (ImGui::MenuItem(S.running ? "Pause" : "Resume", "Space")) { S.running = !S.running; }
                if (ImGui::MenuItem("Follow PC", nullptr, S.mem_follow)) { S.mem_follow = !S.mem_follow; }
                ImGui::EndMenu();
            }
            ImGui::EndMainMenuBar();
        }

        ImGuiViewport* viewport = ImGui::GetMainViewport();
        ImVec2 work_pos = viewport->WorkPos;
        ImVec2 work_size = viewport->WorkSize;
        float status_height = 30.0f;

        // Left column: Registers and Disassembly
        ImGui::SetNextWindowPos(ImVec2(work_pos.x, work_pos.y));
        ImGui::SetNextWindowSize(ImVec2(220.0f, work_size.y - status_height));
        ImGui::Begin("Registers", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
        {
            CpuSnapshot s;
            { std::lock_guard<std::mutex> lk(S.mu_); s = S.snap; }
            auto hex = [](int v) { char b[16]; std::snprintf(b, sizeof(b), "0x%04X", v); return std::string(b); };
            auto hex8 = [](int v) { char b[16]; std::snprintf(b, sizeof(b), "0x%02X", v); return std::string(b); };

            ImGui::Text("PC:  %s", hex(s.pc).c_str());
            ImGui::Text("A:   %s", hex8(s.ac).c_str());
            ImGui::Text("B:   %s", hex8(s.br).c_str());
            ImGui::Text("X:   %s", hex(s.xr).c_str());
            ImGui::Text("Y:   %s", hex(s.yr).c_str());
            ImGui::Text("SP:  %s", hex(s.us).c_str());
            ImGui::Text("DP:  %s", hex8(s.dp).c_str());
            ImGui::Text("CC:  %s", hex8(s.cc).c_str());
        }
        ImGui::End();

        // Disassembly below registers
        ImGui::SetNextWindowPos(ImVec2(work_pos.x, work_pos.y + 220.0f));
        ImGui::SetNextWindowSize(ImVec2(220.0f, work_size.y - 220.0f - status_height));
        ImGui::Begin("Disassembly", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
        {
            std::string line;
            { std::lock_guard<std::mutex> lk(S.mu_); line = S.disasm_line; }
            ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "%s", line.empty() ? "..." : line.c_str());
        }
        ImGui::End();

        // Right side: Memory and Terminal
        float right_x = work_pos.x + 220.0f;
        float right_w = work_size.x - 220.0f;

        // Memory (top right)
        ImGui::SetNextWindowPos(ImVec2(right_x, work_pos.y));
        ImGui::SetNextWindowSize(ImVec2(right_w, (work_size.y - status_height) * 0.5f));
        ImGui::Begin("Memory", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
        {
            CpuSnapshot s;
            { std::lock_guard<std::mutex> lk(S.mu_); s = S.snap; }
            if (S.mem_follow) S.mem_base = (uint16_t)(s.pc & 0xFFF0);

            ImGui::Text("Memory (%s)", S.mem_follow ? "follow PC" : "manual");
            ImGui::Separator();

            ImGui::PushFont(ImGui::GetIO().Fonts->Fonts[0]);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

            for (int r = 0; r < MEM_ROWS; ++r)
            {
                uint32_t addr = (uint32_t)S.mem_base + r * MEM_BYTES;
                if (addr > 0xFFFF) { ImGui::Text(""); continue; }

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
                std::snprintf(line + n, sizeof(line) - n, "  %s", ascii);

                bool at_pc = (s.pc >= addr && s.pc < addr + MEM_BYTES);
                if (at_pc) ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "%s", line);
                else ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s", line);
            }

            ImGui::PopStyleVar();
            ImGui::PopFont();
        }
        ImGui::End();

        // Terminal (bottom right)
        float term_y = work_pos.y + (work_size.y - status_height) * 0.5f;
        float term_h = (work_size.y - status_height) * 0.5f;
        ImGui::SetNextWindowPos(ImVec2(right_x, term_y));
        ImGui::SetNextWindowSize(ImVec2(right_w, term_h));
        ImGui::Begin("Terminal (ACIA)", nullptr, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
        {
            std::string out = acia.output();
            if (out.size() > 4096) out = out.substr(out.size() - 4096);

            std::string escaped;
            escaped.reserve(out.size());
            for (char c : out) {
                if (c == '\r') continue;
                escaped += c;
            }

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

            ImGui::PushFont(ImGui::GetIO().Fonts->Fonts[0]);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

            for (size_t i = 0; i < lines.size(); ++i) {
                ImGui::Text("%s", lines[i].c_str());
            }

            ImGui::PopStyleVar();
            ImGui::PopFont();

            ImGui::SetScrollHereY(1.0f);
        }
        ImGui::End();

        // Status bar at bottom
        ImGui::SetNextWindowPos(ImVec2(work_pos.x, work_pos.y + work_size.y - status_height));
        ImGui::SetNextWindowSize(ImVec2(work_size.x, status_height));
        ImGui::Begin("Status", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar);
        {
            std::string err;
            double cps;
            int cap;
            {
                std::lock_guard<std::mutex> lk(S.mu_);
                err = S.error;
                cps = S.measured_cps.load();
                cap = S.speed_hz.load();
            }

            std::string state = S.running ? "RUNNING" : "PAUSED";
            ImGui::TextColored(S.running ? ImVec4(0.0f, 1.0f, 0.0f, 1.0f) : ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "%s", state.c_str());
            ImGui::SameLine(); ImGui::Text("  ");
            ImGui::SameLine();

            char rate[64];
            if (cps > 0) std::snprintf(rate, sizeof(rate), "%.0f cps", cps);
            else std::snprintf(rate, sizeof(rate), "-- cps");
            ImGui::TextColored(ImVec4(0.0f, 1.0f, 1.0f, 1.0f), "%s", rate);
            ImGui::SameLine(); ImGui::Text("  ");
            ImGui::SameLine();

            char capstr[32];
            if (cap > 0) std::snprintf(capstr, sizeof(capstr), "cap %d Hz", cap);
            else std::snprintf(capstr, sizeof(capstr), "cap full");
            ImGui::TextColored(cap > 0 ? ImVec4(1.0f, 1.0f, 0.0f, 1.0f) : ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "%s", capstr);
            ImGui::SameLine(); ImGui::Text("  |  F2 reset  F3 load program  F4 load ROM  F5 step  Space pause  F6 follow  F7/F8 speed  q quit");

            if (!err.empty()) {
                ImGui::SameLine(); ImGui::TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "  ! %s", err.c_str());
            }
        }
        ImGui::End();

        // ---- Dialog ----
        if (S.dialog != Session::Dialog::None)
        {
            ImGui::OpenPopup("Load Dialog");
            ImVec2 center = ImGui::GetMainViewport()->GetCenter();
            ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            if (ImGui::BeginPopupModal("Load Dialog", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                std::string title = (S.dialog == Session::Dialog::LoadProgram)
                    ? "Load program (Enter to load, Esc to cancel)"
                    : "Load ROM (Enter to load, Esc to cancel)";
                ImGui::Text("%s", title.c_str());
                ImGui::Separator();

                static char path_buf[1024];
                std::strncpy(path_buf, S.dialog_path.c_str(), sizeof(path_buf) - 1);
                path_buf[sizeof(path_buf) - 1] = '\0';
                if (ImGui::InputText("Path", path_buf, sizeof(path_buf), ImGuiInputTextFlags_EnterReturnsTrue)) {
                    S.dialog_path = path_buf;
                }
                ImGui::Text("Full path to a .hex/.s19/.s09/.srec program, or .bin ROM.");

                if (ImGui::Button("Load", ImVec2(120, 0))) {
                    if (!S.dialog_path.empty()) {
                        if (S.dialog == Session::Dialog::LoadProgram) S.load_path = S.dialog_path;
                        else S.rom_path = S.dialog_path;
                        S.reset_request = true;
                    }
                    S.dialog = Session::Dialog::None;
                    S.dialog_path.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(120, 0))) {
                    S.dialog = Session::Dialog::None;
                    S.dialog_path.clear();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            }
        }

        ImGui::Render();

        SDL_SetRenderDrawColor(renderer,
            (Uint8)(clear_color.x * 255),
            (Uint8)(clear_color.y * 255),
            (Uint8)(clear_color.z * 255),
            (Uint8)(clear_color.w * 255));
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);
    }

    // --- Cleanup -------------------------------------------------------------
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();

    S.stop = true;
    worker.join();
    return 0;
}
