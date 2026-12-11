/*
main_gui.cpp
6809 SBC graphical UI built on NanoGUI. Drives the shared emulator core with a
background execution thread; the ACIA is bridged through queues so the
UI owns all terminal IO.

Keys:
  <char>  send to emulated ACIA (input to the guest)
  F2      reset (reload the current program/ROM and restart)
  F3      load a program (.hex/.s19/.s09/.srec) from a path and reset
  F4      load a ROM (.bin) from a path and reset
  F5      single-step one instruction
  Space   pause / resume the execution thread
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

#include <nanogui/screen.h>
#include <nanogui/layout.h>
#include <nanogui/button.h>
#include <nanogui/window.h>
#include <nanogui/widget.h>
#include <nanogui/opengl.h>
#include <nanogui/label.h>
#include <nanogui/textbox.h>
#include <nanogui/checkbox.h>
#include <nanogui/slider.h>
#include <nanogui/filedialog.h>
#include <nanovg.h>

#include "emulator.hpp"

using namespace nanogui;

// ---------------------------------------------------------------------------
// ACIA bridge: guest input comes from NanoGUI key events, guest output goes to
// a buffer rendered in the terminal pane.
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
// State shared between the UI thread and the execution thread.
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
};

static constexpr int MEM_ROWS = 16;
static constexpr int MEM_BYTES = 16;

// ---------------------------------------------------------------------------
// Base widget that renders monospaced lines with NanoVG
// ---------------------------------------------------------------------------
class MonoPane : public Widget
{
public:
    MonoPane(Widget* parent, const std::string& title, const std::string& font_name = "mono")
        : Widget(parent), m_title(title), m_font(font_name) {}

    void set_font_name(const std::string& font_name) { m_font = font_name; }

protected:
    void draw_frame_and_title(NVGcontext* ctx, NVGcolor border_col = nvgRGBA(120, 120, 120, 200)) const
    {
        float x = (float)m_pos.x();
        float y = (float)m_pos.y();
        float w = (float)m_size.x();
        float h = (float)m_size.y();

        nvgBeginPath(ctx);
        nvgRect(ctx, x, y, w, h);
        nvgStrokeColor(ctx, border_col);
        nvgStrokeWidth(ctx, 1.0f);
        nvgStroke(ctx);

        nvgFontFace(ctx, m_font.c_str());
        nvgFontSize(ctx, 15.0f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        nvgFillColor(ctx, nvgRGBA(180, 180, 180, 255));
        nvgText(ctx, x + 8.0f, y + 4.0f, m_title.c_str(), nullptr);
    }

    std::string m_title;
    std::string m_font;
};

// ---------------------------------------------------------------------------
// Registers pane
// ---------------------------------------------------------------------------
class RegistersPane : public MonoPane
{
public:
    RegistersPane(Widget* parent, const CpuSnapshot& snap)
        : MonoPane(parent, "Registers"), m_snap(snap) {}

    void set_snapshot(const CpuSnapshot& snap) { m_snap = snap; }

    void draw(NVGcontext* ctx) override
    {
        MonoPane::draw_frame_and_title(ctx);

        float x0 = (float)m_pos.x() + 10.0f;
        float y0 = (float)m_pos.y() + 26.0f;
        float line_h = 20.0f;
        char buf[64];

        nvgFontFace(ctx, m_font.c_str());
        nvgFontSize(ctx, 15.0f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);

        auto draw_reg = [&](int row, const char* name, uint16_t val, int width, NVGcolor val_col)
        {
            float y = y0 + row * line_h;
            nvgFillColor(ctx, nvgRGBA(210, 210, 210, 255));
            std::snprintf(buf, sizeof(buf), "%-3s", name);
            nvgText(ctx, x0, y, buf, nullptr);

            nvgFillColor(ctx, val_col);
            if (width == 2)
                std::snprintf(buf, sizeof(buf), "0x%X", val);
            else
                std::snprintf(buf, sizeof(buf), "0x%04X", val);
            nvgText(ctx, x0 + 36.0f, y, buf, nullptr);
        };

        NVGcolor yellow = nvgRGBA(230, 210, 60, 255);
        NVGcolor cyan   = nvgRGBA(80, 210, 230, 255);
        NVGcolor white  = nvgRGBA(235, 235, 235, 255);

        draw_reg(0, "A:",  m_snap.ac, 2, yellow);
        draw_reg(1, "B:",  m_snap.br, 2, yellow);
        draw_reg(2, "X:",  m_snap.xr, 2, cyan);
        draw_reg(3, "Y:",  m_snap.yr, 2, cyan);

        float div_y = y0 + 4 * line_h + 4.0f;
        nvgBeginPath(ctx);
        nvgMoveTo(ctx, (float)m_pos.x() + 4.0f, div_y);
        nvgLineTo(ctx, (float)(m_pos.x() + m_size.x()) - 4.0f, div_y);
        nvgStrokeColor(ctx, nvgRGBA(110, 110, 110, 200));
        nvgStroke(ctx);

        float pc_y0 = div_y + 8.0f;
        nvgFillColor(ctx, white);
        std::snprintf(buf, sizeof(buf), "PC: 0x%04X", m_snap.pc);
        nvgText(ctx, x0, pc_y0, buf, nullptr);

        std::snprintf(buf, sizeof(buf), "SP: 0x%X", m_snap.us);
        nvgText(ctx, x0, pc_y0 + line_h, buf, nullptr);

        std::snprintf(buf, sizeof(buf), "DP: 0x%02X", m_snap.dp);
        nvgText(ctx, x0, pc_y0 + 2 * line_h, buf, nullptr);

        std::snprintf(buf, sizeof(buf), "CC: 0x%02X", m_snap.cc);
        nvgText(ctx, x0, pc_y0 + 3 * line_h, buf, nullptr);

        Widget::draw(ctx);
    }

private:
    CpuSnapshot m_snap;
};

// ---------------------------------------------------------------------------
// Disassembly pane
// ---------------------------------------------------------------------------
class DisasmPane : public MonoPane
{
public:
    DisasmPane(Widget* parent)
        : MonoPane(parent, "Disassembly") {}

    void set_disasm(const std::string& line) { m_disasm_line = line; }

    void draw(NVGcontext* ctx) override
    {
        MonoPane::draw_frame_and_title(ctx);

        float x0 = (float)m_pos.x() + 10.0f;
        float y0 = (float)m_pos.y() + 26.0f;
        float line_h = 20.0f;

        nvgFontFace(ctx, m_font.c_str());
        nvgFontSize(ctx, 15.0f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);

        if (!m_disasm_line.empty())
        {
            nvgFillColor(ctx, nvgRGBA(80, 235, 110, 255));
            nvgText(ctx, x0, y0, m_disasm_line.c_str(), nullptr);
        }
        else
        {
            nvgFillColor(ctx, nvgRGBA(175, 175, 175, 255));
            nvgText(ctx, x0, y0, "...", nullptr);
        }

        Widget::draw(ctx);
    }

private:
    std::string m_disasm_line;
};

// ---------------------------------------------------------------------------
// Memory pane
// ---------------------------------------------------------------------------
class MemoryPane : public MonoPane
{
public:
    MemoryPane(Widget* parent, Emulator* emu, Session* session)
        : MonoPane(parent, "Memory"), m_emu(emu), m_session(session) {}

    void draw(NVGcontext* ctx) override
    {
        MonoPane::draw_frame_and_title(ctx);

        float x0 = (float)m_pos.x() + 10.0f;
        float y0 = (float)m_pos.y() + 26.0f;
        float line_h = 20.0f;
        char line[256];

        nvgFontFace(ctx, m_font.c_str());
        nvgFontSize(ctx, 15.0f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        nvgFillColor(ctx, nvgRGBA(185, 185, 185, 255));

        uint16_t base = m_session->mem_base;
        CpuSnapshot s = m_session->snap;

        for (int r = 0; r < MEM_ROWS; ++r)
        {
            uint32_t addr = (uint32_t)base + r * MEM_BYTES;
            if (addr > 0xFFFF) break;

            int n = std::snprintf(line, sizeof(line), "%04X ", addr);
            char ascii[MEM_BYTES + 1];
            for (int c = 0; c < MEM_BYTES; ++c)
            {
                uint32_t a = addr + c;
                uint8_t b = (a <= 0xFFFF) ? m_emu->read8((uint16_t)a) : 0xFF;
                n += std::snprintf(line + n, sizeof(line) - n, "%02X ", b);
                ascii[c] = (b >= 0x20 && b < 0x7F) ? (char)b : '.';
            }
            ascii[MEM_BYTES] = 0;
            std::snprintf(line + n, sizeof(line) - n, " %s", ascii);

            bool at_pc = (s.pc >= addr && s.pc < addr + MEM_BYTES);
            nvgFillColor(ctx, at_pc ? nvgRGBA(80, 235, 110, 255) : nvgRGBA(185, 185, 185, 255));
            nvgText(ctx, x0, y0 + r * line_h, line, nullptr);
        }

        Widget::draw(ctx);
    }

private:
    Emulator* m_emu;
    Session* m_session;
};

// ---------------------------------------------------------------------------
// Terminal pane
// ---------------------------------------------------------------------------
class TerminalPane : public MonoPane
{
public:
    TerminalPane(Widget* parent, GuiAcia* acia)
        : MonoPane(parent, "Terminal (ACIA)"), m_acia(acia) {}

    void draw(NVGcontext* ctx) override
    {
        MonoPane::draw_frame_and_title(ctx);

        float x0 = (float)m_pos.x() + 10.0f;
        float y0 = (float)m_pos.y() + 28.0f;
        float line_h = 20.0f;

        nvgFontFace(ctx, m_font.c_str());
        nvgFontSize(ctx, 15.0f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
        nvgFillColor(ctx, nvgRGBA(225, 225, 225, 255));

        std::string out = m_acia->output();
        if (out.size() > 4096) out = out.substr(out.size() - 4096);

        std::string escaped;
        escaped.reserve(out.size());
        for (char c : out) {
            if (c == '\r') continue;
            escaped += c;
        }

        static constexpr int MEM_TERM_LINES = 20;
        std::vector<std::string> lines;
        size_t start = 0;
        while (true) {
            size_t nl = escaped.find('\n', start);
            lines.push_back(escaped.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
            if (nl == std::string::npos) break;
            start = nl + 1;
        }
        if (lines.size() > (size_t)MEM_TERM_LINES)
            lines.erase(lines.begin(), lines.end() - MEM_TERM_LINES);

        for (size_t i = 0; i < lines.size(); ++i) {
            nvgText(ctx, x0, y0 + i * line_h, lines[i].c_str(), nullptr);
        }

        Widget::draw(ctx);
    }

private:
    GuiAcia* m_acia;
};

// ---------------------------------------------------------------------------
// Status bar
// ---------------------------------------------------------------------------
class StatusBar : public Widget
{
public:
    StatusBar(Widget* parent, Session* session)
        : Widget(parent), m_session(session) {}

    void draw(NVGcontext* ctx) override
    {
        float x0 = (float)m_pos.x() + 10.0f;
        float y0 = (float)m_pos.y() + 4.0f;

        nvgFontFace(ctx, "mono");
        nvgFontSize(ctx, 14.0f);
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);

        std::string err;
        double cps;
        int cap;
        {
            std::lock_guard<std::mutex> lk(m_session->mu_);
            err = m_session->error;
            cps = m_session->measured_cps.load();
            cap = m_session->speed_hz.load();
        }
        std::string state = m_session->running ? "RUNNING" : "PAUSED";

        char rate[64];
        if (cps > 0) std::snprintf(rate, sizeof(rate), "%.0f cps", cps);
        else std::snprintf(rate, sizeof(rate), "-- cps");
        char capstr[32];
        if (cap > 0) std::snprintf(capstr, sizeof(capstr), "cap %d Hz", cap);
        else std::snprintf(capstr, sizeof(capstr), "cap full");

        // Draw background
        nvgBeginPath(ctx);
        nvgRect(ctx, (float)m_pos.x(), (float)m_pos.y(), (float)m_size.x(), (float)m_size.y());
        nvgFillColor(ctx, nvgRGBA(30, 30, 30, 255));
        nvgFill(ctx);

        // Draw status elements
        nvgFillColor(ctx, m_session->running ? nvgRGBA(80, 235, 110, 255) : nvgRGBA(230, 210, 60, 255));
        nvgText(ctx, x0, y0, state.c_str(), nullptr);
        float x = x0 + nvgTextBounds(ctx, x0, y0, state.c_str(), nullptr, nullptr) + 10;

        nvgFillColor(ctx, nvgRGBA(180, 180, 180, 255));
        nvgText(ctx, x, y0, rate, nullptr);
        x += nvgTextBounds(ctx, x, y0, rate, nullptr, nullptr) + 10;

        nvgFillColor(ctx, cap > 0 ? nvgRGBA(230, 210, 60, 255) : nvgRGBA(180, 180, 180, 255));
        nvgText(ctx, x, y0, capstr, nullptr);
        x += nvgTextBounds(ctx, x, y0, capstr, nullptr, nullptr) + 20;

        nvgFillColor(ctx, nvgRGBA(150, 150, 150, 255));
        nvgText(ctx, x, y0, "F2 reset | F3 load program | F4 load ROM | F5 step | Space pause | q quit", nullptr);

        if (!err.empty()) {
            nvgFillColor(ctx, nvgRGBA(235, 60, 60, 255));
            nvgText(ctx, x0, y0 + 20.0f, ("Error: " + err).c_str(), nullptr);
        }

        Widget::draw(ctx);
    }

private:
    Session* m_session;
};

// ---------------------------------------------------------------------------
// Main screen
// ---------------------------------------------------------------------------
class EmulatorScreen : public Screen
{
public:
    EmulatorScreen(Emulator* emu, GuiAcia* acia, Session* session)
        : Screen(Vector2i(1024, 700), "6809 Emulator", true, true),
          m_emu(emu), m_acia(acia), m_session(session)
    {
        // Load font
        nvgCreateFont(m_nvg_context, "mono", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf");
        
        // Fallback to bundled font if system font not found
        int font_id = nvgFindFont(m_nvg_context, "mono");
        if (font_id == -1) {
            // Try to create from a known path
            // For now just use the default
        }

        set_background(Color(0, 0, 0, 255));

        // Root layout
        Widget* root = new Widget(this);
        root->set_position({0, 0});
        root->set_size(size());
        root->set_layout(new BoxLayout(Orientation::Vertical, Alignment::Fill, 8, 8));

        // Top row: Registers | Disassembly | Memory
        Widget* top_row = new Widget(root);
        top_row->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Fill, 0, 8));

        int w = size().x() - 16;
        m_regs = new RegistersPane(top_row, m_session->snap);
        m_regs->set_fixed_size(Vector2i((int)(w * 0.18f), 220));

        m_disasm = new DisasmPane(top_row);
        m_disasm->set_fixed_size(Vector2i((int)(w * 0.46f), 220));

        m_mem = new MemoryPane(top_row, m_emu, m_session);
        m_mem->set_fixed_size(Vector2i((int)(w * 0.34f), 220));

        // Button row
        Widget* btn_row = new Widget(root);
        btn_row->set_layout(new BoxLayout(Orientation::Horizontal, Alignment::Minimum, 0, 6));

        m_step_btn = new Button(btn_row, "Step");
        m_step_btn->set_callback([this]() { m_session->step_request = true; });

        m_run_btn = new Button(btn_row, "Halt/Run");
        m_run_btn->set_flags(Button::ToggleButton);
        m_run_btn->set_pushed(!m_session->running);
        m_run_btn->set_callback([this](bool pushed) { m_session->running = !pushed; });

        m_reset_btn = new Button(btn_row, "Reset");
        m_reset_btn->set_callback([this]() { m_session->reset_request = true; });

        // Speed slider
        m_speed_label = new Label(btn_row, "Speed: Full");
        m_speed_slider = new Slider(btn_row);
        m_speed_slider->set_range({0, 7});
        m_speed_slider->set_value(0);
        m_speed_slider->set_fixed_width(150);
        m_speed_slider->set_callback([this](float value) {
            static const int caps[] = { 0, 1000000, 500000, 100000, 50000, 10000, 5000, 1000 };
            int idx = (int)value;
            m_session->speed_hz = caps[idx];
            char buf[32];
            if (caps[idx] == 0) std::snprintf(buf, sizeof(buf), "Speed: Full");
            else std::snprintf(buf, sizeof(buf), "Speed: %d Hz", caps[idx]);
            m_speed_label->set_caption(buf);
        });

        // Load buttons
        m_load_prog_btn = new Button(btn_row, "Load Program");
        m_load_prog_btn->set_callback([this]() {
            file_dialog(
                { { "hex", "Intel HEX" }, { "s19", "S-Record" }, { "srec", "S-Record" }, { "s09", "S-Record" } },
                true,
                [this](const std::string& path) {
                    if (!path.empty()) {
                        m_session->load_path = path;
                        m_session->rom_path.clear();
                        m_session->reset_request = true;
                    }
                }
            );
        });

        m_load_rom_btn = new Button(btn_row, "Load ROM");
        m_load_rom_btn->set_callback([this]() {
            file_dialog(
                { { "bin", "Binary ROM" } },
                true,
                [this](const std::string& path) {
                    if (!path.empty()) {
                        m_session->rom_path = path;
                        m_session->load_path.clear();
                        m_session->reset_request = true;
                    }
                }
            );
        });

        // Terminal pane
        m_term = new TerminalPane(root, m_acia);
        m_term->set_fixed_size(Vector2i(w, size().y() - 350));

        // Status bar
        m_status = new StatusBar(root, m_session);
        m_status->set_fixed_height(40);

        perform_layout();
    }

    bool resize_event(const Vector2i& s) override
    {
        Screen::resize_event(s);
        if (child_count() > 0) {
            Widget* root = child(0);
            root->set_size(s);
            int w = s.x() - 16;
            m_regs->set_fixed_size(Vector2i((int)(w * 0.18f), 220));
            m_disasm->set_fixed_size(Vector2i((int)(w * 0.46f), 220));
            m_mem->set_fixed_size(Vector2i((int)(w * 0.34f), 220));
            m_term->set_fixed_size(Vector2i(w, std::max(120, s.y() - 350)));
            perform_layout();
        }
        return true;
    }

    bool keyboard_event(int key, int scancode, int action, int modifiers) override
    {
        if (Screen::keyboard_event(key, scancode, action, modifiers))
            return true;

        if (action == GLFW_PRESS || action == GLFW_REPEAT) {
            switch (key) {
                case GLFW_KEY_F2: m_session->reset_request = true; return true;
                case GLFW_KEY_F3: /* load program dialog */ return true;
                case GLFW_KEY_F4: /* load ROM dialog */ return true;
                case GLFW_KEY_F5: m_session->step_request = true; return true;
                case GLFW_KEY_SPACE: m_session->running = !m_session->running; return true;
                case GLFW_KEY_Q: m_session->stop = true; set_visible(false); return true;
            }
        }

        // Handle character input for ACIA
        if (action == GLFW_PRESS && key >= GLFW_KEY_SPACE && key <= GLFW_KEY_GRAVE_ACCENT) {
            char c = (char)key;
            if (modifiers & GLFW_MOD_SHIFT) {
                // Handle shift for uppercase/symbols - simplified
            }
            m_acia->push_input(c);
            return true;
        }

        return false;
    }

    bool char_event(unsigned int codepoint) override
    {
        if (codepoint < 128 && codepoint >= 32) {
            m_acia->push_input((char)codepoint);
            return true;
        }
        return Screen::char_event(codepoint);
    }

    void update_from_session()
    {
        // Called from UI thread to refresh widgets from session state
        std::lock_guard<std::mutex> lk(m_session->mu_);
        m_regs->set_snapshot(m_session->snap);
        m_disasm->set_disasm(m_session->disasm_line);
        // Memory and terminal panes read directly from emulator/acia
    }

    // Accessors for worker thread
    Session* session() { return m_session; }
    Emulator* emulator() { return m_emu; }
    GuiAcia* acia() { return m_acia; }

private:
    Emulator* m_emu;
    GuiAcia* m_acia;
    Session* m_session;

    RegistersPane* m_regs = nullptr;
    DisasmPane* m_disasm = nullptr;
    MemoryPane* m_mem = nullptr;
    TerminalPane* m_term = nullptr;
    StatusBar* m_status = nullptr;
    Button* m_step_btn = nullptr;
    Button* m_run_btn = nullptr;
    Button* m_reset_btn = nullptr;
    Button* m_load_prog_btn = nullptr;
    Button* m_load_rom_btn = nullptr;
    Label* m_speed_label = nullptr;
    Slider* m_speed_slider = nullptr;
};

// ---------------------------------------------------------------------------
// Worker thread function
// ---------------------------------------------------------------------------
static void worker_thread(EmulatorScreen* screen)
{
    Session* S = screen->session();
    Emulator* emu = screen->emulator();
    GuiAcia* acia = screen->acia();

    char buf[512];
    auto rate_start = std::chrono::steady_clock::now();
    uint64_t rate_cycles = 0;
    auto deadline = std::chrono::steady_clock::now();

    while (!S->stop)
    {
        // Handle reset request
        if (S->reset_request.exchange(false))
        {
            std::string err;
            emu->reset_memory();
            emu->set_acia_io(acia);

            bool rom_present = !S->rom_path.empty();
            if (rom_present && !emu->load_bin_to_rom(S->rom_path))
            {
                err = "failed to load ROM '" + S->rom_path + "'";
            }

            uint16_t first_addr = 0;
            uint16_t pc_start = 0;
            if (!S->load_path.empty())
            {
                bool ok = false;
                std::string lower = S->load_path;
                for (auto& ch : lower) ch = (char)tolower(ch);
                auto ends = [&](const char* ext) {
                    size_t n = strlen(ext);
                    return lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0;
                };
                if (ends(".hex")) ok = emu->load_hex_to_ram(S->load_path, first_addr);
                else if (ends(".s19") || ends(".s09") || ends(".srec")) ok = emu->load_srec_to_ram(S->load_path, first_addr);
                else { err = "unsupported load format '" + S->load_path + "'"; }

                if (!ok) { err = "failed to load '" + S->load_path + "'"; }
                pc_start = first_addr ? first_addr : 0x1000;
            }
            else
            {
                pc_start = emu->reset_vector();
            }

            emu->init_cpu(pc_start, rom_present);
            S->rom_present = rom_present;

            {
                std::lock_guard<std::mutex> lk(S->mu_);
                S->error = err;
            }

            rate_start = std::chrono::steady_clock::now();
            rate_cycles = 0;
            deadline = std::chrono::steady_clock::now();
        }

        // One step per wake: either a single-step request or, when
        // running, one instruction of free execution.
        bool do_step = false;
        if (S->step_request.exchange(false)) do_step = true;
        else if (S->running) do_step = true;
        else { std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }

        uint16_t pc = emu->snapshot().pc;
        int n = std::snprintf(buf, sizeof(buf), "%04x ", pc);
        uint16_t used = emu->disassemble(buf + n, sizeof(buf) - n - 1, pc);
        if (emu->disassemble_ok() && n + used < (int)sizeof(buf) - 1) buf[n + used] = 0;
        else std::snprintf(buf + n, sizeof(buf) - n - 1, "???");

        auto step_begin = std::chrono::steady_clock::now();
        uint16_t cyc = emu->step();

        // Publish the measured execution rate over a one-second window.
        rate_cycles += cyc;
        auto now = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(now - rate_start).count();
        if (elapsed >= 1.0)
        {
            S->measured_cps = (double)rate_cycles / elapsed;
            rate_start = now;
            rate_cycles = 0;
        }

        // Throttle with a deadline. Cap 0 = full speed.
        int cap = S->speed_hz.load();
        if (cap > 0)
        {
            if (now > deadline) deadline = now;
            deadline += std::chrono::microseconds((int64_t)((double)cyc * 1000000.0 / (double)cap));
            if (deadline > now)
                std::this_thread::sleep_until(deadline);
        }

        {
            std::lock_guard<std::mutex> lk(S->mu_);
            S->snap = emu->snapshot();
            S->disasm_line = buf;
        }
    }
}

// ---------------------------------------------------------------------------
// Main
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

    // Initialize emulator and ACIA
    Emulator emu;
    GuiAcia acia;

    emu.reset_memory();
    emu.set_acia_io(&acia);

    bool rom_present = !S.rom_path.empty();
    if (rom_present && !emu.load_bin_to_rom(S.rom_path))
    {
        fprintf(stderr, "Error: failed to load ROM '%s'\n", S.rom_path.c_str());
        return 1;
    }

    uint16_t first_addr = 0;
    uint16_t pc_start = 0;
    if (!S.load_path.empty())
    {
        bool ok = false;
        std::string lower = S.load_path;
        for (auto& ch : lower) ch = (char)tolower(ch);
        auto ends = [&](const char* ext) {
            size_t n = strlen(ext);
            return lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0;
        };
        if (ends(".hex")) ok = emu.load_hex_to_ram(S.load_path, first_addr);
        else if (ends(".s19") || ends(".s09") || ends(".srec")) ok = emu.load_srec_to_ram(S.load_path, first_addr);
        else { fprintf(stderr, "Error: unsupported load format '%s'\n", S.load_path.c_str()); return 1; }

        if (!ok) { fprintf(stderr, "Error: failed to load '%s'\n", S.load_path.c_str()); return 1; }
        pc_start = first_addr ? first_addr : 0x1000;
    }
    else
    {
        pc_start = emu.reset_vector();
    }

    emu.init_cpu(pc_start, rom_present);
    S.rom_present = rom_present;

    // Initialize NanoGUI
    nanogui::init();

    {
        nanogui::ref<EmulatorScreen> gui = new EmulatorScreen(&emu, &acia, &S);
        gui->draw_all();
        gui->set_visible(true);

        // Start worker thread
        std::thread worker(worker_thread, gui.get());

        // Main loop - run at ~60 Hz
        while (gui->visible() && !S.stop)
        {
            gui->update_from_session();
            nanogui::mainloop(16); // ~60 Hz
        }

        S.stop = true;
        worker.join();
    }

    nanogui::shutdown();
    return 0;
}
