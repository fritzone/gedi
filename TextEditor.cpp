#include "TextEditor.h"
#include "SyntaxHighlighter.h"
#include "ClangHighlighter.h"
#include "FileBrowser.h"
#include "PickTargetDialog.h"
#include "utils.h"
#include "TemplateEngine.h"
#include "CMakeImporter.h"
#include "MakefileImporter.h"
#include "FileSearch.h"
#include "QuickOpenDialog.h"
#include "ClangOutline.h"

#include "curses_compat.h"
#include <clang-c/Index.h>

// BUTTON1_MOTION is not universally defined; compute it from the ncurses mask formula.
// NCURSES_MOUSE_MASK(1, 040) = 040 shifted by (1-1)*6 = 0 positions = 0x20.
#ifndef BUTTON1_MOTION
#  define BUTTON1_MOTION static_cast<mmask_t>(0x20)
#endif

#include <filesystem>
#include <fstream>
#include <set>
#include <thread>
#include <chrono>
#include <iostream>
#include "platform_compat.h"
#include "utils.h"
#ifdef _WIN32
// Not <conio.h>: its deprecated getch()/ungetch() aliases collide with the
// identically-named functions curses_compat.h declares for the GUI build.
extern "C" int _getch(void);
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <termios.h>
#include <unistd.h>
#endif
#include <cstdio>
#include <regex>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
// The pseudo-terminal live-run path is POSIX-only. The graphical build also
// runs on Windows (where GEDI_GUI is defined too), so guard these out there -
// Windows uses run_process_captured() from platform_compat instead.
#if defined(GEDI_GUI) && !defined(_WIN32)
#include <pty.h>          // forkpty
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <csignal>
#include <cerrno>
#endif

// --- Key Code Defines ---
#define KEY_CTRL_F 6
#define KEY_CTRL_R 18
#define KEY_CTRL_LEFT 545
#define KEY_CTRL_RIGHT 560
#define KEY_CTRL_UP 566
#define KEY_CTRL_DOWN 525
#define KEY_SHIFT_CTRL_LEFT 546
#define KEY_SHIFT_CTRL_RIGHT 561
#define KEY_SHIFT_CTRL_UP 567
#define KEY_SHIFT_CTRL_DOWN 526
#define KEY_CTRL_W 23

void TextEditor::OpenFileBrowser() {
    static const std::vector<FilterEntry> kFilters = {
        {"C/C++ Files (*.cpp *.c *.h *.hpp *.cc)", "*.cpp;*.c;*.h;*.hpp;*.hxx;*.cc;*.cxx"},
        {"Source Files (*.cpp *.c *.cc)",           "*.cpp;*.c;*.cc;*.cxx"},
        {"Header Files (*.h *.hpp)",                "*.h;*.hpp;*.hxx"},
        {"Text Files (*.txt)",                      "*.txt"},
        {"All Files (*)",                           ""},
    };
    std::string filename = FileBrowser::open(*m_renderer, "Open File", kFilters);
    if (!filename.empty()) {
        addRecentFile(filename);
        for(size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
            if (m_bufferManager->getBuffer(i).filename == filename) {
                SwitchToBuffer(i);
                handleResize();
                return;
            }
        }
        DoNew();
        currentBuffer().filename = filename;
        read_file(currentBuffer());
        handleResize();
    }
}

void TextEditor::SaveFileBrowser() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();
    static const std::vector<FilterEntry> kFilters = {
        {"C/C++ Files (*.cpp *.c *.h *.hpp *.cc)", "*.cpp;*.c;*.h;*.hpp;*.hxx;*.cc;*.cxx"},
        {"Source Files (*.cpp *.c *.cc)",           "*.cpp;*.c;*.cc;*.cxx"},
        {"Header Files (*.h *.hpp)",                "*.h;*.hpp;*.hxx"},
        {"All Files (*)",                           ""},
    };
    std::string filename = FileBrowser::save(*m_renderer, buffer.filename, kFilters);
    if (!filename.empty()) {
        buffer.filename = filename;
        write_file(buffer);
        SyntaxHighlighter::setSyntaxType(buffer);
        handleResize();
    }
}

void TextEditor::addRecentFile(const std::string& path) {
    if (path.empty()) return;
    auto& rf = m_config.recent_files;
    rf.erase(std::remove(rf.begin(), rf.end(), path), rf.end());
    rf.insert(rf.begin(), path);
    if (rf.size() > 10) rf.resize(10);
    m_configManager->saveConfig(m_config);
}

void TextEditor::OpenRecentFile(const std::string& path) {
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        if (m_bufferManager->getBuffer(i).filename == path) {
            SwitchToBuffer(i);
            handleResize();
            return;
        }
    }
    DoNew();
    currentBuffer().filename = path;
    read_file(currentBuffer());
    handleResize();
}

void TextEditor::saveSession() {
    json session;

    if (currentBufferIdx() != -1 && !currentBuffer().is_new_file)
        session["active_file"] = get_full_path(currentBuffer().filename);

    if (!m_project.name.empty())
        session["project"] = m_project.projectFilePath();

    json buffers = json::array();
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        const EditorBuffer& buf = m_bufferManager->getBuffer(i);
        if (buf.is_new_file || buf.filename.empty()) continue;

        int fv_num = 1;
        Line* p = buf.document_head;
        while (p && p != buf.first_visible_line) { p = p->next; ++fv_num; }

        json entry;
        entry["filename"]           = get_full_path(buf.filename);
        entry["line"]               = buf.current_line_num;
        entry["col"]                = buf.cursor_col;
        entry["first_visible_line"] = fv_num;
        entry["hscroll"]            = buf.horizontal_scroll_offset;
        entry["insert_mode"]        = buf.insert_mode;
        buffers.push_back(entry);
    }
    session["buffers"] = buffers;

#ifdef GEDI_GUI
    // Graphical build: also persist window geometry and zoom. (Font smoothing is a
    // persistent preference stored in config.json, not session state.)
    {
        int wx, wy, ww, wh; float sc;
        gui_get_window_state(&wx, &wy, &ww, &wh, &sc);
        json g;
        g["win_x"] = wx;  g["win_y"] = wy;
        g["win_w"] = ww;  g["win_h"] = wh;
        g["scale"] = sc;
        session["gui"] = g;
    }
#else
    // Text build: preserve any window state written by the graphical build so it
    // isn't lost when the two are used alternately.
    {
        json prev = m_configManager->loadSession();
        if (prev.contains("gui")) session["gui"] = prev["gui"];
    }
#endif

    m_configManager->saveSession(session);
}

void TextEditor::restoreSession() {
    json session = m_configManager->loadSession();
    if (session.empty()) { DoNew(); return; }

    if (session.contains("project")) {
        std::string proj_path = session["project"];
        if (std::filesystem::exists(proj_path))
            GediProject::load(proj_path, m_project);
    }

    if (session.contains("buffers")) {
        try {
            for (const auto& entry : session["buffers"]) {
                std::string filename = entry["filename"];
                if (!std::filesystem::exists(filename)) continue;

                int line_num = entry.value("line", 1);
                int col      = entry.value("col", 1);
                int fv_num   = entry.value("first_visible_line", 1);
                int hscroll  = entry.value("hscroll", 1);

                m_bufferManager->addBuffer();
                currentBuffer().filename = filename;
                read_file(currentBuffer());

                int target_line = std::max(1, std::min(line_num, currentBuffer().total_lines));
                currentBuffer().current_line_num = target_line;
                currentBuffer().cursor_col       = std::max(1, col);
                currentBuffer().current_line     = currentBuffer().document_head;
                for (int i = 1; i < target_line; ++i) {
                    if (currentBuffer().current_line->next)
                        currentBuffer().current_line = currentBuffer().current_line->next;
                    else break;
                }

                int target_fv = std::max(1, std::min(fv_num, target_line));
                currentBuffer().first_visible_line = currentBuffer().document_head;
                for (int i = 1; i < target_fv; ++i) {
                    if (currentBuffer().first_visible_line->next)
                        currentBuffer().first_visible_line = currentBuffer().first_visible_line->next;
                    else break;
                }

                currentBuffer().horizontal_scroll_offset = std::max(1, hscroll);
                currentBuffer().insert_mode = entry.value("insert_mode", true);
                update_cursor_and_scroll();
            }
        } catch (...) {
            // partial restore is acceptable; empty-check below handles fallback
        }
    }

    if (m_bufferManager->bufferCount() == 0) { DoNew(); return; }

    if (session.contains("active_file")) {
        std::string active = session["active_file"];
        for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
            if (m_bufferManager->getBuffer(i).filename == active) {
                SwitchToBuffer(static_cast<int>(i));
                break;
            }
        }
    }

    handleResize();
}

void TextEditor::selectfile() {
    OpenFileBrowser();
}


void TextEditor::run(int argc, char* argv[]) {
    m_renderer = std::make_unique<Renderer>();

    // Let modal dialogs repaint the editor behind them after a window resize.
    // handleResize() recomputes the text-area / scrollbar bounds for the new size;
    // drawEditorState() then repaints the whole editor chrome with them.
    m_renderer->setBackgroundRepaint([this]() { handleResize(); drawEditorState(); });

    std::string configPath = "config.json";
    std::string colorsPath = "colors.json";

    // Determine executable directory for relative path fallback
    {
        std::error_code ec;
        auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
        if (!ec) m_exe_dir = exe.parent_path();
    }

    if (!std::filesystem::exists(configPath) && !m_exe_dir.empty())
        configPath = (m_exe_dir / "config.json").string();
    if (!std::filesystem::exists(configPath) && !m_exe_dir.empty())
        configPath = (m_exe_dir.parent_path() / "config.json").string();
    if (!std::filesystem::exists(configPath) && !m_exe_dir.empty())
        configPath = (m_exe_dir.parent_path() / "share/gedi/config.json").string();
    if (!std::filesystem::exists(configPath))
        configPath = "/usr/share/gedi/config.json";

    if (!std::filesystem::exists(colorsPath) && !m_exe_dir.empty())
        colorsPath = (m_exe_dir / "colors.json").string();
    if (!std::filesystem::exists(colorsPath) && !m_exe_dir.empty())
        colorsPath = (m_exe_dir.parent_path() / "colors.json").string();
    if (!std::filesystem::exists(colorsPath) && !m_exe_dir.empty())
        colorsPath = (m_exe_dir.parent_path() / "share/gedi/colors.json").string();
    if (!std::filesystem::exists(colorsPath))
        colorsPath = "/usr/share/gedi/colors.json";

    m_configManager = std::make_unique<ConfigManager>(configPath, colorsPath);
    m_configManager->loadConfig(m_config);
    m_configManager->loadToolchain(m_config);
    m_themes_data = m_configManager->loadThemes();

    m_keyBindings = std::make_unique<KeyBindings>();
    m_keyBindings->loadFromConfig(m_config.keybindings);

    // Compiler definitions (compilers/*.json and the user's own) before
    // anything asks which compiler is configured.
    compilers::Registry::instance().load(m_exe_dir);
    m_buildSystem = std::make_unique<BuildSystem>(m_config, m_exe_dir);
    m_completion  = std::make_unique<CompletionEngine>();
    m_helpProvider = std::make_unique<HelpProvider>();
    m_bufferManager = std::make_unique<BufferManager>();

    loadHelpFile();
    updateMenuLabels();

    if (m_themes_data.contains(m_config.color_scheme_name)) {
        m_renderer->loadColors(m_themes_data[m_config.color_scheme_name]);
    } else {
        msgwin("Theme not found, using first available.");
        if (!m_themes_data.empty()) {
            m_renderer->loadColors(m_themes_data.begin().value());
        }
    }

    m_text_area_start_x = 1;
    m_text_area_start_y = 2;
    m_text_area_end_x = m_renderer->getWidth() - 3;
    m_text_area_end_y = m_renderer->getHeight() - 4;

#ifdef GEDI_GUI
    // Apply the text-rendering and rounded-corner preferences from config.
    gui_set_render_mode(m_config.text_render_mode);
    gui_set_rounded_corners(m_config.rounded_corners ? 1 : 0);
    // Apply the selected editor-text font (map saved name → file path).
    {
        std::string path;   // empty = Default
        for (const auto& f : listEditorFonts())
            if (f.first == m_config.editor_font) { path = f.second; break; }
        gui_set_font(path.empty() ? nullptr : path.c_str());
    }

    // Restore the graphical window state (zoom, size, position) before any layout
    // happens, so the grid and text-area bounds match the restored window.
    {
        json sess = m_configManager->loadSession();
        if (sess.contains("gui")) {
            const auto& g = sess["gui"];
            int ww = g.value("win_w", 0), wh = g.value("win_h", 0);
            int wx = g.value("win_x", 0), wy = g.value("win_y", 0);
            float sc = g.value("scale", 1.5f);
            if (ww > 0 && wh > 0)
                gui_set_window_state(wx, wy, ww, wh, sc);
        }
    }
    handleResize();   // recompute text-area / scrollbar bounds for the restored grid
#endif

    if (argc < 2) {
        restoreSession();
    } else {
        std::string input = argv[1];
        int jump_line = -1;
        
        size_t last_colon = input.find_last_of(':');
        if (last_colon != std::string::npos && last_colon > 0) {
            std::string line_part = input.substr(last_colon + 1);
            bool is_numeric = !line_part.empty();
            for (char c : line_part) if (!std::isdigit(static_cast<unsigned char>(c))) { is_numeric = false; break; }

            if (is_numeric) {
                try {
                    jump_line = std::stoi(line_part);
                    input = input.substr(0, last_colon);
                } catch (...) {
                    jump_line = -1;
                }
            }
        }

        m_bufferManager->addBuffer();
        currentBuffer().filename = input;
        read_file(currentBuffer());

        if (jump_line > 0) {
            if (jump_line > currentBuffer().total_lines) jump_line = currentBuffer().total_lines;
            currentBuffer().current_line_num = jump_line;
            // Recalculate pointers
            currentBuffer().current_line = currentBuffer().document_head;
            for (int i = 1; i < jump_line; ++i) {
                if (currentBuffer().current_line->next) {
                    currentBuffer().current_line = currentBuffer().current_line->next;
                } else break;
            }
            update_cursor_and_scroll();
        }
    }

    // Scan available libraries in the background so New Project opens instantly
    m_lib_future = std::async(std::launch::async, &NewProjectDialog::loadLibraries);

    main_loop();
}

void TextEditor::read_file(EditorBuffer& buffer) {
    Line* p = buffer.document_head;
    while (p != nullptr) { Line* q = p; p = p->next; delete q; }
    buffer.document_head = nullptr;
    buffer.total_lines = 0;

    std::ifstream f(buffer.filename);
    Line* current = nullptr;
    std::string line_str;
    if (!f.is_open()) {
        buffer.document_head = new Line();
        buffer.total_lines = 1;
    } else {
        buffer.is_new_file = false;
        while (getline(f, line_str)) {
            buffer.total_lines++;
            if (!line_str.empty() && line_str.back() == '\r') { line_str.pop_back(); }
            Line* new_line = new Line();
            new_line->text = line_str;
            if (buffer.document_head == nullptr) { buffer.document_head = current = new_line; }
            else { current->next = new_line; new_line->prev = current; current = new_line; }
        }
        f.close();
    }
    if (buffer.document_head == nullptr) {
        buffer.document_head = new Line();
        buffer.total_lines = 1;
    }
    buffer.current_line = buffer.first_visible_line = buffer.document_head;
    buffer.current_line_num = 1; buffer.cursor_col = 1; buffer.cursor_screen_y = m_text_area_start_y; buffer.changed = false;
    buffer.saved_lines = buffer.snapshot_lines();
    
    // Check if it's a system file
    if (buffer.filename.rfind("/usr/include", 0) == 0 || buffer.filename.rfind("/usr/local/include", 0) == 0) {
        buffer.read_only = true;
    } else {
        buffer.read_only = false;
    }

    SyntaxHighlighter::setSyntaxType(buffer);
    applyProjectCodeModel(buffer);
    if (m_config.syntax_highlight >= 2)
        ClangHighlighter::requestHighlight(buffer, m_buildSystem.get());
}

void TextEditor::write_file(EditorBuffer& buffer) {
    std::ofstream f(buffer.filename);
    if (!f.is_open()) { msgwin("Error: Cannot write to file " + buffer.filename); return; }
    for (Line* p = buffer.document_head; p != nullptr; p = p->next) { f << p->text << std::endl; }
    f.close();
    buffer.changed = false;
    buffer.is_new_file = false;
    buffer.saved_lines = buffer.snapshot_lines();

    // Invalidate the compile command cache for this file, as its content has changed.
    m_buildSystem->invalidateCache(buffer.filename);

    // Re-run semantic highlighting with the saved (definitive) content.
    if (m_config.syntax_highlight >= 2)
        ClangHighlighter::requestHighlight(buffer, m_buildSystem.get());
}

void TextEditor::TryExit() {
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        EditorBuffer& buffer = m_bufferManager->getBuffer(i);
        if (buffer.changed) {
            SwitchToBuffer(i);
            drawEditorState();
            int res = msgwin_yesno("Save changes to:", buffer.filename);
            if (res == 1) { // Yes
                if (buffer.is_new_file) SaveFileBrowser();
                else write_file(buffer);
                
                // If they cancelled the save or it failed, don't exit
                if (buffer.changed) return;
            } else if (res == 0) { // No
                // Continue to next buffer without saving
            } else if (res == -1) { // Cancel/ESC
                return; 
            }
        }
    }
    killRunProgram();   // stop any program still running in the output pane
    saveSession();
    main_loop_running = false;
}

void TextEditor::clearSemanticColors(EditorBuffer& buffer) {
    if (buffer.semantic_cache) {
        std::lock_guard<std::mutex> lk(buffer.semantic_cache->mutex);
        buffer.semantic_cache->colors = nullptr;
        buffer.semantic_cache->texts  = nullptr;
        ++buffer.semantic_cache->version;  // discard any in-flight analysis
    }
}

// The parsed line texts (SemanticCache::texts) shifted the way the colour table
// is: `delta` > 0 inserts that many rows after `at`, < 0 removes -delta rows
// after it. Row `at` itself was edited, so it is blanked - and with it, any
// row that does not match its line any more falls back to lexical colours.
static std::shared_ptr<std::vector<std::string>>
shiftTexts(const std::shared_ptr<std::vector<std::string>>& old, int at, int delta)
{
    if (!old) return nullptr;
    auto out = std::make_shared<std::vector<std::string>>(*old);
    auto& v = *out;
    if (at < 0 || at >= (int)v.size()) return out;
    v[at].clear();
    if (delta > 0) {
        v.insert(v.begin() + at + 1, (size_t)delta, std::string());
    } else if (delta < 0) {
        const int first = at + 1;
        const int count = std::min(-delta, (int)v.size() - first);
        if (count > 0) v.erase(v.begin() + first, v.begin() + first + count);
    }
    return out;
}

void TextEditor::insertSemanticLine(EditorBuffer& buffer, int split_line_0based) {
    // Called when a new line is inserted after split_line_0based.
    // Builds a shifted copy of the color table so that lines whose content
    // didn't change keep their semantic colors immediately.
    if (!buffer.semantic_cache) return;

    std::shared_ptr<std::vector<std::vector<uint8_t>>> old_ptr;
    std::shared_ptr<std::vector<std::string>>          old_texts;
    {
        std::lock_guard<std::mutex> lk(buffer.semantic_cache->mutex);
        old_ptr   = buffer.semantic_cache->colors;
        old_texts = buffer.semantic_cache->texts;
    }
    if (!old_ptr || old_ptr->empty()) return;

    const auto& old = *old_ptr;
    int n = (int)old.size();
    split_line_0based = std::min(split_line_0based, n);
    auto new_texts = shiftTexts(old_texts, split_line_0based, +1);

    // New layout (size n+1):
    //   [0 .. split-1]      = old (unchanged)
    //   [split]             = {} (split line - content changed)
    //   [split+1]           = {} (new line - no colors yet)
    //   [split+2 .. n]      = old[split+1 .. n-1] (shifted down, content unchanged)
    auto new_ptr = std::make_shared<std::vector<std::vector<uint8_t>>>(n + 1);
    auto& nv = *new_ptr;
    for (int i = 0; i < split_line_0based; ++i)
        nv[i] = old[i];
    for (int i = split_line_0based + 1; i < n; ++i)
        nv[i + 1] = old[i];

    std::lock_guard<std::mutex> lk(buffer.semantic_cache->mutex);
    buffer.semantic_cache->colors = new_ptr;
    buffer.semantic_cache->texts  = new_texts;
    ++buffer.semantic_cache->version;
}

void TextEditor::removeSemanticLines(EditorBuffer& buffer, int merge_target_0based, int lines_removed) {
    // Shift the color table up after deleting lines_removed lines that started
    // immediately after merge_target_0based. The merge target row is cleared
    // (its content changed). Lines after the deleted range shift up.
    if (!buffer.semantic_cache || merge_target_0based < 0 || lines_removed <= 0) return;

    std::shared_ptr<std::vector<std::vector<uint8_t>>> old_ptr;
    std::shared_ptr<std::vector<std::string>>          old_texts;
    {
        std::lock_guard<std::mutex> lk(buffer.semantic_cache->mutex);
        old_ptr   = buffer.semantic_cache->colors;
        old_texts = buffer.semantic_cache->texts;
    }
    if (!old_ptr || old_ptr->empty()) return;

    const auto& old = *old_ptr;
    int n = (int)old.size();
    int new_size = std::max(0, n - lines_removed);
    auto new_texts = shiftTexts(old_texts, merge_target_0based, -lines_removed);

    // New layout (size n - lines_removed):
    //   [0 .. merge_target-1]            = old (unchanged)
    //   [merge_target]                   = {} (merge target - content changed)
    //   [merge_target+1 .. new_size-1]   = old[merge_target+lines_removed+1 .. n-1] (shifted up)
    auto new_ptr = std::make_shared<std::vector<std::vector<uint8_t>>>(new_size);
    auto& nv = *new_ptr;

    for (int i = 0; i < merge_target_0based && i < (int)nv.size(); ++i)
        nv[i] = old[i];
    // nv[merge_target_0based] stays default-constructed (empty = cleared)
    int dst = merge_target_0based + 1;
    int src = merge_target_0based + lines_removed + 1;
    for (; src < n && dst < (int)nv.size(); ++src, ++dst)
        nv[dst] = old[src];

    std::lock_guard<std::mutex> lk(buffer.semantic_cache->mutex);
    buffer.semantic_cache->colors = new_ptr;
    buffer.semantic_cache->texts  = new_texts;
    ++buffer.semantic_cache->version;
}

void TextEditor::shiftBreakpoints(const EditorBuffer& buffer, int after_line, int delta)
{
    if (delta == 0 || m_breakpoints.empty()) return;
    const std::string key = get_full_path(buffer.filename);
    auto it = m_breakpoints.find(key);
    if (it == m_breakpoints.end() || it->second.empty()) return;

    const bool live = m_debugging && m_debugger;
    std::set<int> moved;
    for (int line : it->second) {
        if (line <= after_line) { moved.insert(line); continue; }
        const bool gone = delta < 0 && line <= after_line - delta;
        // A live session was told the old numbers, so it has to be told again.
        if (live) m_debugger->removeBreakpoint(key, line);
        if (gone) continue;                        // the line itself was deleted
        moved.insert(line + delta);
        if (live) m_debugger->addBreakpoint(key, line + delta);
    }
    it->second = std::move(moved);
}

void TextEditor::removeSemanticLine(EditorBuffer& buffer, int removed_line_0based) {
    // Single-line removal: the line at removed_line_0based is deleted and its
    // content merged into removed_line_0based-1.
    if (removed_line_0based < 1) return;
    removeSemanticLines(buffer, removed_line_0based - 1, 1);
}

void TextEditor::insert_line_after(EditorBuffer& buffer, Line* current_p, const std::string& s) {
    if (!current_p) return;
    Line* p = new Line();
    p->text = s;
    p->next = current_p->next;
    p->prev = current_p;
    if (current_p->next) { current_p->next->prev = p; }
    current_p->next = p;
    buffer.changed = true;
    buffer.total_lines++;
}

void TextEditor::drawEmptyDesktop() {
    int w = m_renderer->getWidth();
    int h = m_renderer->getHeight();

    cchar_t shade;
    // U+2592 MEDIUM SHADE, which is CP437 0xB1 and in the VGA font. Not the
    // Legacy Computing shade this used to be: that one is above the BMP, so a
    // 16-bit wchar_t holds only its first surrogate (MSVC C4066) and the glyph
    // mapper has nothing to match - the desktop came out as a field of '?'.
    wchar_t shade_wch[] = { L'▒', L'\0' };
    setcchar(&shade, shade_wch, WA_NORMAL, Renderer::CP_DESKTOP, nullptr);

    for (int y = 1; y < h - 1; ++y)
        for (int x = 0; x < w; ++x)
            mvadd_wch(y, x, &shade);
}

void TextEditor::drawMainUI() {
    wbkgd(stdscr, COLOR_PAIR(Renderer::CP_DEFAULT_TEXT));

    int box_x = m_text_area_start_x - 1;
    int box_y = m_text_area_start_y - 1;
    int box_w = m_text_area_end_x - m_text_area_start_x + 3;
    int box_h = m_text_area_end_y - m_text_area_start_y + 3;

    m_renderer->drawBox(box_x, box_y, box_w, box_h, Renderer::CP_DIALOG_TITLE, Renderer::BoxStyle::DOUBLE);

    // Add connectors for the gutter if it's visible
    if (m_gutter_width > 0) {
        int connector_x = m_text_area_start_x + m_gutter_width - 1;
        
        cchar_t top_conn, bot_conn;
        setcchar(&top_conn, L"╤", WA_NORMAL, Renderer::CP_DIALOG_TITLE, NULL);
        setcchar(&bot_conn, L"╧", WA_NORMAL, Renderer::CP_DIALOG_TITLE, NULL);
        
        mvwadd_wch(stdscr, box_y, connector_x, &top_conn);
        mvwadd_wch(stdscr, box_y + box_h - 1, connector_x, &bot_conn);
    }

    if (currentBufferIdx() != -1) {
        std::string filename_part = " " + currentBuffer().filename + " ";
        filename_part = get_full_path(filename_part);
        std::string indicator_part = "* ";
        std::string bufferNr = "[" + std::to_string(currentBuffer().bufferNr) + "]";

        // Show project badge when the file lives inside the open project's root
        std::string proj_badge;
        if (!m_project.name.empty() && !m_project.root.empty() &&
            !currentBuffer().is_new_file) {
            auto rel = std::filesystem::path(currentBuffer().filename)
                           .lexically_relative(m_project.root);
            if (!rel.empty() && rel.generic_string().substr(0, 2) != "..")
                proj_badge = " · " + m_project.name;   // " · ProjectName"
        }

        int total_len = (currentBuffer().changed ? (int)indicator_part.length() : 0)
                      + (int)filename_part.length()
                      + (int)proj_badge.length();
        int title_x = box_x + (box_w - total_len) / 2;

        int current_x = title_x;
        if (currentBuffer().changed) {
            m_renderer->drawText(current_x, box_y, indicator_part, Renderer::CP_CHANGED_INDICATOR, A_BOLD);
            current_x += indicator_part.length();
        }
        m_renderer->drawText(current_x, box_y, filename_part, Renderer::CP_HIGHLIGHT);
        current_x += filename_part.length();
        if (!proj_badge.empty())
            m_renderer->drawText(current_x, box_y, proj_badge, Renderer::CP_DIALOG_TITLE, A_BOLD);

        m_renderer->drawText(box_w - 4, box_y, bufferNr, Renderer::CP_CHANGED_INDICATOR);
    }
}

void TextEditor::drawTextArea() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();

    buffer.in_multiline_comment = false;
    Line* p_find_comment = buffer.document_head;
    for (int i=1; i < buffer.current_line_num && p_find_comment != buffer.first_visible_line; ++i) {
        SyntaxHighlighter::parseLine(buffer, p_find_comment->text, *m_renderer);
        if (p_find_comment->next) p_find_comment = p_find_comment->next;
        else break;
    }

    Line* p = buffer.first_visible_line;
    int text_area_height = m_text_area_end_y - m_text_area_start_y + 1;
    int text_area_width = m_text_area_end_x - m_text_area_start_x + 1 - m_gutter_width;
    if (text_area_height <= 0 || text_area_width <= 0) return;

    int current_doc_line = 0;
    Line* temp = buffer.document_head;
    while(temp && temp != buffer.first_visible_line) {
        current_doc_line++;
        temp = temp->next;
    }

    // Grab a lock-free snapshot of the semantic color table (may be nullptr).
    // Use it even on a dirty buffer - stale-by-a-few-chars colours are far better
    // than no semantic highlighting. A debounced re-request will refresh them.
    std::shared_ptr<std::vector<std::vector<uint8_t>>> sem_snap;
    std::shared_ptr<std::vector<std::string>>          sem_texts;
    std::shared_ptr<std::vector<Diagnostic>>           diag_snap;
    if (m_config.syntax_highlight >= 2 && buffer.semantic_cache) {
        std::unique_lock<std::mutex> lk(buffer.semantic_cache->mutex, std::try_to_lock);
        if (lk.owns_lock()) {
            sem_snap  = buffer.semantic_cache->colors;
            sem_texts = buffer.semantic_cache->texts;
            diag_snap = buffer.semantic_cache->diagnostics;
        }
    }

    // Index the diagnostics by line: max severity per line (for the gutter marker)
    // and the per-line span list (for colouring the offending text).
    std::unordered_map<unsigned, int> diag_line_sev;
    std::unordered_map<unsigned, std::vector<const Diagnostic*>> diag_by_line;
    if (diag_snap) {
        for (const Diagnostic& d : *diag_snap) {
            int& s = diag_line_sev[d.line];
            if (d.severity > s) s = d.severity;
            diag_by_line[d.line].push_back(&d);
        }
    }

    // Absolute path of this buffer, for breakpoint / current-exec-line markers.
    std::string buf_abs;
    if (m_debugging || !m_breakpoints.empty())
        buf_abs = get_full_path(buffer.filename);

    for(int i = 0; i < text_area_height; ++i) {
        int current_screen_y = m_text_area_start_y + i;

        m_renderer->drawText(m_text_area_start_x, current_screen_y, std::string(m_gutter_width + text_area_width, ' '), Renderer::CP_DEFAULT_TEXT);

        if (m_gutter_width > 0) {
            m_renderer->drawText(m_text_area_start_x, current_screen_y, std::string(m_gutter_width, ' '), Renderer::CP_GUTTER_BG);
            m_renderer->drawText(m_text_area_start_x + m_gutter_width - 1, current_screen_y, "│", Renderer::CP_DIALOG_TITLE);
        }

        if (p != nullptr) {
            unsigned docline = static_cast<unsigned>(current_doc_line + i + 1);
            bool is_exec_line = !m_debug_cur_file.empty() && (int)docline == m_debug_cur_line &&
                                !buf_abs.empty() && buf_abs == m_debug_cur_file;

            if (m_gutter_width > 0) {
                auto dsev = diag_line_sev.find(docline);
                bool has_diag = (dsev != diag_line_sev.end());
                int  diag_cp = (has_diag && dsev->second >= 3) ? Renderer::CP_COMPILE_ERROR
                                                               : Renderer::CP_COMPILE_WARNING;
                bool is_bp   = !buf_abs.empty() && lineHasBreakpoint(buf_abs, (int)docline);
                bool is_exec = is_exec_line;

                // Line number (tinted red/yellow when the line has a diagnostic).
                if (m_config.show_line_numbers) {
                    std::string line_num_str = std::to_string(docline);
                    m_renderer->drawText(m_text_area_start_x + m_gutter_width - line_num_str.length() - 1,
                                         current_screen_y, line_num_str,
                                         has_diag ? diag_cp : Renderer::CP_GUTTER_FG);
                }

                // Far-left gutter marker, in priority order:
                //   current execution line (→) > breakpoint (●) > diagnostic (●).
                if (is_exec)
                    m_renderer->drawText(m_text_area_start_x, current_screen_y,
                                         "\xe2\x86\x92", Renderer::CP_HIGHLIGHT);   // →
                else if (is_bp)
                    m_renderer->drawText(m_text_area_start_x, current_screen_y,
                                         "\xe2\x80\xa2", Renderer::CP_COMPILE_ERROR); // • breakpoint
                else if (has_diag)
                    m_renderer->drawText(m_text_area_start_x, current_screen_y,
                                         "\xe2\x80\xa2", diag_cp);                    // •
            }

            std::vector<SyntaxToken> tokens;
            if (m_config.syntax_highlight >= 1 && buffer.syntax_type != EditorBuffer::ST_NONE) {
                tokens = SyntaxHighlighter::parseLine(buffer, p->text, *m_renderer);
            }
            // libclang's colours only for a line that still reads as it did when
            // they were computed; an edited line keeps its lexical colours until
            // the next parse rather than show old colours on new text.
            const unsigned sem_li = static_cast<unsigned>(current_doc_line + i);
            const bool sem_fresh = sem_snap &&
                (!sem_texts || (sem_li < sem_texts->size() && (*sem_texts)[sem_li] == p->text));

            const int tab_w     = std::max(1, m_config.indentation_width);
            const int text_left = m_text_area_start_x + m_gutter_width;
            const int base_vcol = visualColAt(p->text, buffer.horizontal_scroll_offset - 1);
            int vcol = 0;   // running 0-based visual column from the start of the line
            size_t token_idx = 0;
            size_t token_char_offset = 0;
            int line_end_x = text_left - 1;   // rightmost screen column used by this line

            // Current execution line: paint the whole row so the highlight extends
            // past the code; characters below are drawn in the same pair.
            if (is_exec_line) {
                int tw = m_text_area_end_x - text_left + 1;
                if (tw > 0)
                    m_renderer->drawText(text_left, current_screen_y,
                                         std::string(tw, ' '), Renderer::CP_DEBUG_LINE);
            }

            for (size_t char_idx = 0; char_idx < p->text.length(); ) {
                int current_col = char_idx + 1;
                char raw = p->text[char_idx];
                int blen = utf8Len((unsigned char)raw);          // bytes in this character
                if (char_idx + blen > p->text.length()) blen = 1;
                int cell_w = (raw == '\t') ? (tab_w - (vcol % tab_w)) : 1;  // visual width

                if (current_col >= buffer.horizontal_scroll_offset) {
                    int screen_x = text_left + (vcol - base_vcol);
                    if (screen_x > m_text_area_end_x) break;

                    bool is_char_selected = p->selected && (current_col >= p->selection_start_col && current_col < p->selection_end_col);

                    int color = Renderer::CP_DEFAULT_TEXT;
                    int flags = 0;

                    if (is_char_selected) {
                        color = Renderer::CP_SELECTION;
                    } else {
                        if (m_config.syntax_highlight >= 1 && buffer.syntax_type != EditorBuffer::ST_NONE) {
                            while (token_idx < tokens.size() && token_char_offset + tokens[token_idx].text.length() <= char_idx) {
                                token_char_offset += tokens[token_idx].text.length();
                                token_idx++;
                            }
                            if (token_idx < tokens.size()) {
                                color = tokens[token_idx].colorId;
                                flags = tokens[token_idx].flags;
                            }
                        }
                        // Semantic override: if libclang assigned a color for this
                        // character, it takes precedence over the regex token color.
                        if (sem_fresh) {
                            unsigned li = static_cast<unsigned>(current_doc_line + i);
                            unsigned ci = static_cast<unsigned>(char_idx);
                            if (li < sem_snap->size() && ci < (*sem_snap)[li].size()) {
                                uint8_t sc = (*sem_snap)[li][ci];
                                if (sc != 0) {
                                    color = sc;
                                    flags = m_renderer->getStyleFlags(
                                        static_cast<Renderer::ColorPairID>(sc));
                                }
                            }
                        }
                        // Inline diagnostic: recolour + underline the offending span.
                        if (!diag_by_line.empty()) {
                            auto dl = diag_by_line.find(static_cast<unsigned>(current_doc_line + i + 1));
                            if (dl != diag_by_line.end()) {
                                int worst = 0;
                                for (const Diagnostic* d : dl->second)
                                    if ((unsigned)current_col >= d->col_start &&
                                        (unsigned)current_col <  d->col_end)
                                        worst = std::max(worst, d->severity);
                                if (worst > 0) {
                                    color = (worst >= 3) ? Renderer::CP_COMPILE_ERROR
                                                         : Renderer::CP_COMPILE_WARNING;
                                    flags |= A_UNDERLINE;
                                }
                            }
                        }
                        // Current execution line wins over syntax/diagnostic colours.
                        if (is_exec_line) { color = Renderer::CP_DEBUG_LINE; flags = 0; }
                    }
                    // Bracket-match flash: highest-priority color override.
                    // Timer is checked here; expires after FLASH_DURATION_MS.
                    if (m_flash_match_line == p && current_col == m_flash_match_col) {
                        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - m_flash_start).count();
                        if (elapsed < FLASH_DURATION_MS) {
                            color = Renderer::CP_HIGHLIGHT;
                            flags = A_BOLD;
                        } else {
                            m_flash_match_line = nullptr;
                        }
                    }

                    if (raw == '\t') {
                        // Tab spans cell_w columns up to the next tab stop. Clip to
                        // the right edge of the text area.
                        int avail = m_text_area_end_x - screen_x + 1;
                        int span  = std::min(cell_w, avail);
                        if (is_char_selected) {
                            m_renderer->drawText(screen_x, current_screen_y,
                                                 std::string(span, ' '), color, flags);
                        } else if (m_config.show_whitespace) {
                            // Leading → arrow, then thin guide dots filling the stop.
                            std::string vis = "\xe2\x86\x92";          // →
                            for (int k = 1; k < span; ++k) vis += "\xc2\xb7"; // ·
                            m_renderer->drawText(screen_x, current_screen_y, vis,
                                                 Renderer::CP_WHITESPACE, 0);
                        }
                        // else: leave the pre-cleared default background showing.
                    } else if (m_config.show_whitespace && !is_char_selected && raw == ' ') {
                        m_renderer->drawText(screen_x, current_screen_y, "\xc2\xb7",
                                             Renderer::CP_WHITESPACE, 0);
                    } else {
                        // Draw the whole UTF-8 sequence as a single cell so accented
                        // characters render as one glyph (not byte-by-byte garbage).
                        // Editor text uses the selected font (A_FONT_EDITOR) - but never
                        // box-drawing/block code points, which stay on the default
                        // font so frames look the same regardless of the chosen font.
                        int altf = A_FONT_EDITOR;
                        if (blen == 3) {
                            unsigned b0 = (unsigned char)raw,
                                     b1 = (unsigned char)p->text[char_idx + 1],
                                     b2 = (unsigned char)p->text[char_idx + 2];
                            unsigned cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
                            if (cp >= 0x2500 && cp <= 0x259F) altf = 0;   // box/block
                        }
                        m_renderer->drawText(screen_x, current_screen_y,
                                             p->text.substr(char_idx, blen), color, flags | altf);
                    }
                    line_end_x = std::min(m_text_area_end_x, screen_x + cell_w - 1);
                }
                vcol += cell_w;
                char_idx += blen;
            }

            // Error-Lens style: print the most severe diagnostic for this line to
            // the right of the code, in the error/warning colour. (Opt-in setting.)
            if (m_config.show_inline_diagnostics && !diag_by_line.empty()) {
                auto dl = diag_by_line.find(static_cast<unsigned>(current_doc_line + i + 1));
                if (dl != diag_by_line.end() && !dl->second.empty()) {
                    const Diagnostic* worst = dl->second.front();
                    for (const Diagnostic* d : dl->second)
                        if (d->severity > worst->severity) worst = d;
                    int cp = (worst->severity >= 3) ? Renderer::CP_COMPILE_ERROR
                                                    : Renderer::CP_COMPILE_WARNING;
                    std::string msg = worst->message;
                    for (char& c : msg) if (c == '\n' || c == '\t' || c == '\r') c = ' ';

                    int right     = m_text_area_end_x;
                    int min_start = line_end_x + 2;      // leave a gap after the code
                    int avail     = right - min_start + 1;
                    if (avail >= 6) {
                        std::string full = " " + msg + " ";
                        if ((int)full.size() <= avail) {
                            int start = right - (int)full.size() + 1;   // right-aligned
                            m_renderer->drawText(start, current_screen_y, full, cp);
                        } else {
                            int room = avail - 1;                       // 1 for leading space
                            std::string body = ((int)msg.size() > room)
                                ? msg.substr(0, std::max(0, room - 1)) + "\xe2\x80\xa6"
                                : msg;
                            m_renderer->drawText(min_start, current_screen_y, " " + body, cp);
                        }
                    }
                }
            }
            p = p->next;
        }
    }
}

// Visual column (0-based) at the start of character index `char_idx`, expanding
// tabs to the next Tab-Size stop. char_idx may equal the line length (cursor at EOL).
int TextEditor::visualColAt(const std::string& text, int char_idx) const {
    int tw = std::max(1, m_config.indentation_width);
    int vc = 0;
    int n = std::min(char_idx, (int)text.size());
    for (int i = 0; i < n; ++i) {
        unsigned char b = (unsigned char)text[i];
        if (utf8IsCont(b)) continue;                   // continuation byte: no width
        vc += (b == '\t') ? (tw - (vc % tw)) : 1;
    }
    return vc;
}

// Inverse of visualColAt: the 1-based (byte) column whose visual span covers
// `target_vcol`. Clicking anywhere inside a tab or multi-byte char lands on its start.
int TextEditor::charColAtVisual(const std::string& text, int target_vcol) const {
    int tw = std::max(1, m_config.indentation_width);
    int vc = 0;
    for (int i = 0; i < (int)text.size(); ++i) {
        unsigned char b = (unsigned char)text[i];
        if (utf8IsCont(b)) continue;                   // not a character start
        int w = (b == '\t') ? (tw - (vc % tw)) : 1;
        if (target_vcol < vc + w) return i + 1;
        vc += w;
    }
    return (int)text.size() + 1;
}

void TextEditor::drawMenuBar(int active_menu_id) {
    int w = m_renderer->getWidth();
    m_renderer->drawText(0, 0, std::string(w, ' '), Renderer::CP_MENU_BAR);
    for (size_t i = 0; i < m_menus.size(); ++i) {
        int menu_id = i + 1;
        int x_pos = m_menu_positions[i];
        
        // If it is the last menu (Help), move it to the right
        if (i == m_menus.size() - 1) {
            x_pos = w - m_menus[i].length() - 2;
        }

        if (x_pos + m_menus[i].length() > (size_t)w) continue;
        
        bool is_active = (menu_id == active_menu_id);
        int bar_color = is_active ? Renderer::CP_MENU_SELECTED : Renderer::CP_MENU_BAR;
        m_renderer->drawStyledText(x_pos, 0, m_menus[i], bar_color);
    }
}

void TextEditor::drawStatusBar() {

    int w = m_renderer->getWidth();
    int h = m_renderer->getHeight();

    if (h <= 0 || w <= 0) return;

    m_renderer->drawText(0, h - 1, std::string(w, ' '), Renderer::CP_STATUS_BAR);

    if (m_search_mode) {
        std::string search_prompt = "Search: " + m_search_term;
        m_renderer->drawText(1, h - 1, search_prompt, Renderer::CP_STATUS_BAR);
        if (m_search_match_total > 0) {
            std::string info = std::to_string(m_search_match_current) + "/" + std::to_string(m_search_match_total);
            m_renderer->drawText(w - (int)info.size() - 2, h - 1, info, Renderer::CP_STATUS_BAR_HIGHLIGHT);
        } else if (m_search_term.length() > 2) {
            const std::string no_match = "No matches";
            m_renderer->drawText(w - (int)no_match.size() - 2, h - 1, no_match, Renderer::CP_CHANGED_INDICATOR);
        }
        return;
    }

    // A debug session: the debugging commands with their keys on the left, the
    // latest debugger message, then the session state and the cursor position.
    if (m_debugging) {
        int right = w - 1;
        if (currentBufferIdx() != -1 && w > 60) {
            char pos[48];
            snprintf(pos, sizeof pos, "Ln %d, Col %d",
                     currentBuffer().current_line_num, currentBuffer().cursor_col);
            right -= (int)strlen(pos) + 1;
            m_renderer->drawText(right + 1, h - 1, pos, Renderer::CP_STATUS_BAR);
        }
        const std::string badge = m_debug_running ? " RUNNING " : m_debug_cur_line > 0 ? " STOPPED " : " STARTING ";
        right -= (int)badge.size() + 1;
        m_renderer->drawText(right + 1, h - 1, badge, Renderer::CP_HIGHLIGHT, A_BOLD);

        struct DebugKey { EditorAction action; const char* label; };
        std::vector<DebugKey> keys;
        if (m_debug_running) {
            keys = { { EditorAction::ACT_DEBUG_STOP, "Stop" },
                     { EditorAction::ACT_DEBUG_FOCUS_PANEL, "Panel" } };
        } else {
            // Most used first: what does not fit on a narrow screen is the rest.
            keys = { { EditorAction::ACT_DEBUG_START, m_debug_cur_line > 0 ? "Continue" : "Run" },
                     { EditorAction::ACT_DEBUG_STEP_OVER, "Step" },
                     { EditorAction::ACT_DEBUG_STEP_INTO, "Into" },
                     { EditorAction::ACT_DEBUG_RUN_TO_CURSOR, "Cursor" },
                     { EditorAction::ACT_DEBUG_STOP, "Stop" },
                     { EditorAction::ACT_DEBUG_STEP_OUT, "Out" },
                     { EditorAction::ACT_DEBUG_TOGGLE_BREAKPOINT, "Break" },
                     { EditorAction::ACT_DEBUG_ADD_WATCH, "Watch" },
                     { EditorAction::ACT_DEBUG_FOCUS_PANEL, "Panel" } };
        }
        int x = 1;
        for (const DebugKey& k : keys) {
            const std::string key = m_keyBindings->getLabel(k.action);
            if (key.empty()) continue;                      // unbound: menu only
            const int need = (int)key.size() + 1 + (int)strlen(k.label) + 2;
            if (x + need > right) break;
            m_renderer->drawText(x, h - 1, key, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            x += (int)key.size() + 1;
            m_renderer->drawText(x, h - 1, k.label, Renderer::CP_STATUS_BAR);
            x += (int)strlen(k.label) + 2;
        }
        // The latest message ("Watching: x", "Breakpoint in main()") in what is left.
        if (!m_debug_status.empty()) {
            const int avail = right - x;
            if (avail > 10) {
                std::string msg = m_debug_status;
                if ((int)msg.size() > avail - 1) msg = msg.substr(0, avail - 4) + "...";
                m_renderer->drawText(x, h - 1, msg, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            }
        }
        return;
    }

    // Dragging the project panel's border: the width.
    if (m_panel_dragging) {
        const std::string width = "Panel width: " + std::to_string(panelWidth()) + " ";
        m_renderer->drawText(1, h - 1, "Release the mouse button to keep this width", Renderer::CP_STATUS_BAR);
        m_renderer->drawText(w - 1 - (int)width.size(), h - 1, width, Renderer::CP_STATUS_BAR_HIGHLIGHT);
        return;
    }

    // Resizing the project panel: its keys and the width.
    if (m_panel_resizing) {
        const std::pair<const char*, const char*> keys[] = {
            // Most needed first: a narrow screen drops the rest.
            { "Left/Right", "Width" }, { "Enter", "Keep" }, { "Esc", "Cancel" },
            { "Shift", "x5" }, { "Home/End", "Min/Max" } };
        const std::string width = "Panel width: " + std::to_string(panelWidth()) + " ";
        const int right = w - 1 - (int)width.size();
        m_renderer->drawText(right, h - 1, width, Renderer::CP_STATUS_BAR_HIGHLIGHT);
        int x = 1;
        for (const auto& [key, label] : keys) {
            const int need = (int)strlen(key) + 1 + (int)strlen(label) + 2;
            if (x + need > right) break;
            m_renderer->drawText(x, h - 1, key, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            x += (int)strlen(key) + 1;
            m_renderer->drawText(x, h - 1, label, Renderer::CP_STATUS_BAR);
            x += (int)strlen(label) + 2;
        }
        return;
    }

    // The results pane (references, Find in Files) takes the keys while it is open.
    if (m_refs_visible && !m_project_panel_focused && !m_compile_output_visible) {
        const std::pair<const char*, const char*> keys[] = {
            { "Enter", "Go to" }, { "Space", "Show" }, { "Up/Down", "Select" }, { "Esc", "Close" } };
        int x = 1;
        for (const auto& [key, label] : keys) {
            const int need = (int)strlen(key) + 1 + (int)strlen(label) + 2;
            if (x + need > w - 1) break;
            m_renderer->drawText(x, h - 1, key, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            x += (int)strlen(key) + 1;
            m_renderer->drawText(x, h - 1, label, Renderer::CP_STATUS_BAR);
            x += (int)strlen(label) + 2;
        }
        if (!m_refs_lines.empty()) {
            const std::string pos = std::to_string(m_refs_cursor_pos + 1) + "/" +
                                    std::to_string(m_refs_lines.size()) + " ";
            if (x + (int)pos.size() < w - 1)
                m_renderer->drawText(w - 1 - (int)pos.size(), h - 1, pos, Renderer::CP_STATUS_BAR);
        }
        return;
    }

    // The project panel has the focus: its keys, as the debug session shows its own.
    if (m_project_panel_open && m_project_panel_focused) {
        struct PanelKey { std::string key; const char* label; };
        // What the keys do on the entry under the cursor.
        const auto entries = buildPanelEntries();
        const PanelEntry* cur = (m_project_panel_cursor >= 0 && m_project_panel_cursor < (int)entries.size())
                              ? &entries[m_project_panel_cursor] : nullptr;
        std::vector<PanelKey> keys;
        if (cur && cur->kind == PanelEntry::TARGET_HEADER) {
            keys.push_back({ "Enter", cur->collapsed ? "Unfold" : "Fold" });
        } else {
            keys.push_back({ "Enter", "Open" });
            if (cur && cur->kind == PanelEntry::SOURCE_FILE) keys.push_back({ "M", "Move" });
        }
        keys.push_back({ "+/-", "All" });
        keys.push_back({ "Ins", "Add" });
        if (cur && cur->kind != PanelEntry::BUILD_FILE) keys.push_back({ "Del", "Remove" });
        if (currentBufferIdx() != -1) keys.push_back({ "Tab", "Editor" });
        keys.push_back({ "Esc", "Close" });
        const std::string size_key = m_keyBindings->getLabel(EditorAction::ACT_RESIZE_PROJECT_PANEL);
        if (!size_key.empty()) keys.push_back({ size_key, "Size" });
        int x = 1;
        for (const PanelKey& k : keys) {
            const int need = (int)k.key.size() + 1 + (int)strlen(k.label) + 2;
            if (x + need > w - 1) break;
            m_renderer->drawText(x, h - 1, k.key, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            x += (int)k.key.size() + 1;
            m_renderer->drawText(x, h - 1, k.label, Renderer::CP_STATUS_BAR);
            x += (int)strlen(k.label) + 2;
        }
        return;
    }

    if (w > 50) {
        m_renderer->drawText(1, h - 1, "F1", Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->drawText(4, h - 1, "Help", Renderer::CP_STATUS_BAR);
        m_renderer->drawText(10, h - 1, "F2", Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->drawText(13, h - 1, "Save", Renderer::CP_STATUS_BAR);
        m_renderer->drawText(19, h - 1, "F3", Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->drawText(22, h - 1, "Open", Renderer::CP_STATUS_BAR);
        m_renderer->drawText(28, h - 1, "F10", Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->drawText(32, h - 1, "Menu", Renderer::CP_STATUS_BAR);
        m_renderer->drawText(38, h - 1, "Alt-X", Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->drawText(44, h - 1, "Exit", Renderer::CP_STATUS_BAR);
    }

    // Show library scan progress in the centre of the status bar
    if (!m_libs_cached && m_lib_future.valid() &&
        m_lib_future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        const std::string lib_msg = " Scanning libraries... ";
        int mx = (w - (int)lib_msg.size()) / 2;
        if (mx > 50)
            m_renderer->drawText(mx, h - 1, lib_msg, Renderer::CP_STATUS_BAR_HIGHLIGHT);
    }

    if (currentBufferIdx() != -1) {
        EditorBuffer& buffer = currentBuffer();
        char status_buf[120];
        snprintf(status_buf, sizeof(status_buf), "%s Line: %-5d Col: %-5d %s", (buffer.read_only ? "[RO]" : ""), buffer.current_line_num, buffer.cursor_col, (buffer.insert_mode ? "INS" : "OVR"));
        int linecol_x = w - (int)strlen(status_buf) - 2;

        // Debug status takes the middle region while a session is active.
        if (!m_debug_status.empty()) {
            std::string full = " " + m_debug_status + " ";
            int left = 50, avail = linecol_x - left - 1;
            if (avail > 12) {
                if ((int)full.size() > avail) full = full.substr(0, avail - 1) + "\xe2\x80\xa6";
                m_renderer->drawText(left, h - 1, full, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            }
        }
        // Diagnostic on the cursor line → show its message in the middle region.
        else if (m_config.syntax_highlight >= 2 && buffer.semantic_cache) {
            std::string dmsg; int dsev = 0;
            {
                std::unique_lock<std::mutex> lk(buffer.semantic_cache->mutex, std::try_to_lock);
                if (lk.owns_lock() && buffer.semantic_cache->diagnostics) {
                    for (const Diagnostic& d : *buffer.semantic_cache->diagnostics)
                        if (d.line == (unsigned)buffer.current_line_num && d.severity > dsev) {
                            dsev = d.severity; dmsg = d.message;
                        }
                }
            }
            if (!dmsg.empty()) {
                std::string full = std::string(dsev >= 3 ? " Error: " : " Warning: ") + dmsg;
                int left = 50, avail = linecol_x - left - 1;
                if (avail > 12) {
                    if ((int)full.size() > avail) full = full.substr(0, avail - 1) + "\xe2\x80\xa6";
                    m_renderer->drawText(left, h - 1, full, Renderer::CP_STATUS_BAR_HIGHLIGHT);
                }
            }
        }

        if (w > 50 + (int)strlen(status_buf)) {
            m_renderer->drawText(linecol_x, h - 1, status_buf, Renderer::CP_STATUS_BAR);
        }
    }
}

void TextEditor::drawScrollbars() {
    if (m_renderer->getWidth() < 5 || m_renderer->getHeight() < 5 || currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();

    const int page_height = m_text_area_end_y - m_text_area_start_y + 1;
    const int page_width  = m_text_area_end_x - m_text_area_start_x + 1;

    int first_visible = 0;
    for (const Line* p = buffer.document_head; p && p != buffer.first_visible_line; p = p->next)
        ++first_visible;

    // Vertical: right of the frame, its arrows level with the frame's top and
    // bottom rows. The view can scroll until the last line is at the top.
    m_vbar.layout(m_text_area_end_x + 2, m_text_area_start_y - 1, page_height + 2, true,
                  buffer.total_lines + page_height - 1, page_height, first_visible);
    m_vbar.draw(*m_renderer, Renderer::CP_DIALOG_TITLE);

    // Horizontal: below the frame, over the text columns (the gutter excluded
    // from what is shown, not from the bar).
    const int text_width = std::max(1, page_width - m_gutter_width);
    m_hbar.layout(m_text_area_start_x - 1, m_text_area_end_y + 2, page_width + 2, false,
                  std::max(longestLineLength() + 1, text_width), text_width,
                  buffer.horizontal_scroll_offset - 1);
    m_hbar.draw(*m_renderer, Renderer::CP_DIALOG_TITLE);
}

int TextEditor::longestLineLength() {
    if (currentBufferIdx() == -1) return 0;
    int longest = 0;
    for (const Line* p = currentBuffer().document_head; p; p = p->next)
        longest = std::max(longest, (int)p->text.length());
    return longest;
}

void TextEditor::detachView() {
    if (currentBufferIdx() == -1) return;
    m_view_detached = true;
    m_detach_line   = currentBuffer().current_line;
    m_detach_col    = currentBuffer().cursor_col;
    m_detach_buf    = currentBufferIdx();
}

void TextEditor::scrollToLine(int first_line) {
    EditorBuffer& buf = currentBuffer();
    buf.first_visible_line = buf.document_head;
    for (int i = 0; i < first_line && buf.first_visible_line->next; ++i)
        buf.first_visible_line = buf.first_visible_line->next;
}

// A click on either scrollbar, or the moves and release of a thumb drag.
bool TextEditor::scrollbarMouse(int mx, int my, bool press, bool motion, bool release) {
    if (currentBufferIdx() == -1) { m_vbar.cancelDrag(); m_hbar.cancelDrag(); return false; }
    int pos;
    if ((press || m_vbar.dragging()) && m_vbar.mouse(mx, my, press, motion, release, pos)) {
        if (pos != m_vbar.pos) { scrollToLine(pos); m_vbar.pos = pos; }
        detachView();
        return true;
    }
    if ((press || m_hbar.dragging()) && m_hbar.mouse(mx, my, press, motion, release, pos)) {
        currentBuffer().horizontal_scroll_offset = pos + 1;
        detachView();
        m_hbar.pos = pos;
        return true;
    }
    return false;
}

void TextEditor::drawEditorState(int active_menu_id) {
    m_renderer->clear();
    if (currentBufferIdx() == -1) {
        drawEmptyDesktop();
        if (m_project_panel_open) drawProjectPanel();   // still usable with no window open
    } else {
        drawMainUI();
        drawTextArea();
        if (m_project_panel_open) drawProjectPanel();
        drawScrollbars();
        if (m_compile_output_visible) drawCompileOutputWindow();
        if (m_refs_visible) drawRefsWindow();
    }
    drawMenuBar(active_menu_id);
    drawStatusBar();
    drawDebugPanel();
    drawDiagnosticHover();
}

// Decide whether the mouse (mx,my) rests over the gutter of a line that has
// diagnostics, and if so remember that line so drawDiagnosticHover() can pop up
// its errors/warnings. Called on plain mouse movement.
void TextEditor::updateDiagnosticHover(int mx, int my) {
    m_diag_hover_mx = mx;
    m_diag_hover_my = my;
    int result = -1;

    if (currentBufferIdx() != -1 && m_gutter_width > 0 &&
        my >= m_text_area_start_y && my <= m_text_area_end_y &&
        mx >= m_text_area_start_x && mx < m_text_area_start_x + m_gutter_width) {
        EditorBuffer& buf = currentBuffer();
        int fvl_num = 1;
        for (const Line* p = buf.document_head; p && p != buf.first_visible_line; p = p->next)
            ++fvl_num;
        int line_offset = my - m_text_area_start_y;
        Line* l = buf.first_visible_line;
        bool reached = true;
        for (int i = 0; i < line_offset; ++i) {
            if (l && l->next) l = l->next;
            else { reached = false; break; }
        }
        int linenum = fvl_num + line_offset;
        if (reached && l && buf.semantic_cache) {
            std::unique_lock<std::mutex> lk(buf.semantic_cache->mutex, std::try_to_lock);
            if (lk.owns_lock() && buf.semantic_cache->diagnostics)
                for (const Diagnostic& d : *buf.semantic_cache->diagnostics)
                    if (d.line == (unsigned)linenum) { result = linenum; break; }
        }
    }
    m_diag_hover_line = result;
}

// Draw a tooltip listing every diagnostic on the hovered line (most severe first).
void TextEditor::drawDiagnosticHover() {
    if (m_diag_hover_line < 0 || currentBufferIdx() == -1) return;
    EditorBuffer& buf = currentBuffer();
    if (!buf.semantic_cache) return;

    std::vector<std::pair<int, std::string>> items;   // (severity, message)
    {
        std::unique_lock<std::mutex> lk(buf.semantic_cache->mutex, std::try_to_lock);
        if (!lk.owns_lock() || !buf.semantic_cache->diagnostics) return;
        for (const Diagnostic& d : *buf.semantic_cache->diagnostics)
            if (d.line == (unsigned)m_diag_hover_line)
                items.push_back({ d.severity, d.message });
    }
    if (items.empty()) return;
    std::sort(items.begin(), items.end(),
              [](const std::pair<int,std::string>& a, const std::pair<int,std::string>& b) {
                  return a.first > b.first;
              });

    int scr_w = m_renderer->getWidth();
    int scr_h = m_renderer->getHeight();

    int content_w = 8;
    for (auto& it : items) content_w = std::max(content_w, (int)it.second.size());
    content_w = std::min(content_w, scr_w - 6);
    int rows  = std::min((int)items.size(), std::max(1, scr_h - 4));
    int box_w = content_w + 4;   // 2 border + 2 padding
    int box_h = rows + 2;

    int sx = m_diag_hover_mx + 2;   // just right of the gutter marker
    int sy = m_diag_hover_my + 1;   // just below the hovered line
    if (sx + box_w > scr_w) sx = scr_w - box_w;
    if (sx < 0) sx = 0;
    if (sy + box_h > scr_h - 1) sy = m_diag_hover_my - box_h;   // flip above if no room
    if (sy < 1) sy = 1;

    m_renderer->drawShadow(sx, sy, box_w, box_h);
    m_renderer->drawBoxWithTitle(sx, sy, box_w, box_h, Renderer::CP_DIALOG,
                                 Renderer::SINGLE, " Problems ",
                                 Renderer::CP_DIALOG_TITLE, 0);
    for (int i = 1; i < box_h - 1; ++i)
        m_renderer->drawText(sx + 1, sy + i, std::string(box_w - 2, ' '), Renderer::CP_DIALOG);
    for (int i = 0; i < rows; ++i) {
        int cp = (items[i].first >= 3) ? Renderer::CP_COMPILE_ERROR
                                       : Renderer::CP_COMPILE_WARNING;
        std::string msg = items[i].second;
        for (char& c : msg) if (c == '\n' || c == '\t' || c == '\r') c = ' ';
        if ((int)msg.size() > content_w) msg = msg.substr(0, content_w - 1) + "\xe2\x80\xa6";
        m_renderer->drawText(sx + 2, sy + 1 + i, msg, cp);
    }
}

int TextEditor::msgwin_yesno(const std::string& question, const std::string& info) {
    return QuestionDialog::ask(*m_renderer, question, info);
}

void TextEditor::handleResize() {
    clearok(stdscr, TRUE); clear();
    m_renderer->updateDimensions();
    m_text_area_start_x = m_project_panel_open ? panelWidth() : 1;
    // The debug panel docks on the right during a debug session.
    m_text_area_end_x = m_renderer->getWidth() - 3 - debugPanelWidth();
    m_text_area_end_y = m_renderer->getHeight() - 4;
    if (m_text_area_end_x <= m_text_area_start_x) { m_text_area_end_x = m_text_area_start_x + 1; }
    if (m_text_area_end_y <= m_text_area_start_y) { m_text_area_end_y = m_text_area_start_y + 1; }
    update_cursor_and_scroll();
}

// Columns a menu string occupies on screen. The '&' marking the accelerator
// letter is not drawn (drawStyledText highlights the letter behind it instead),
// so counting raw bytes makes every label with one a column wider than it looks
// - which is what used to leave the shortcut column ragged from item to item.
int TextEditor::menuVisibleWidth(const std::string& s) {
    return (int)s.length() - (int)std::count(s.begin(), s.end(), '&');
}

std::string TextEditor::formatMenuItem(const std::string& label, EditorAction action, int width) {
    const std::string key_label = m_keyBindings->getLabel(action);
    // One leading and one trailing space, the shortcut flush against the right.
    int padding = width - menuVisibleWidth(label) - menuVisibleWidth(key_label) - 2;
    if (padding < 1) padding = 1;
    return " " + label + std::string(padding, ' ') + key_label + " ";
}

void TextEditor::updateMenuLabels() {
    m_menus = {" &File ", " &Edit ", " &Search ", " &Build ", " &Debug ", " &Project ", " &Window ", " &Options ", " &Help "};
    m_menu_positions = { 1, 7, 13, 21, 28, 35, 44, 52, 61 };

    {
        const std::string rf_label = "&Recent Files";
        const std::string rf_arrow = ">";
        int rf_pad = kMenuItemWidth - 2 - menuVisibleWidth(rf_label) - menuVisibleWidth(rf_arrow);
        if (rf_pad < 1) rf_pad = 1;
        std::string rf_item = " " + rf_label + std::string(rf_pad, ' ') + rf_arrow + " ";
        m_submenu_file = {
            formatMenuItem("&New", EditorAction::ACT_NEW),
            formatMenuItem("&Open...", EditorAction::ACT_OPEN),
            " -------------- ",
            formatMenuItem("&Save", EditorAction::ACT_SAVE),
            formatMenuItem("Save &As...", EditorAction::ACT_SAVE_AS),
            " -------------- ",
            rf_item,
            " -------------- ",
            formatMenuItem("E&xit", EditorAction::ACT_EXIT)
        };
    }

    m_submenu_project = {
        formatMenuItem("New &Project...",           EditorAction::ACT_NEW_PROJECT),        // sel 1
        formatMenuItem("&Open Project...",          EditorAction::ACT_OPEN_PROJECT),       // sel 2
        formatMenuItem("Project &Properties...",    EditorAction::ACT_PROJECT_PROPERTIES), // sel 3
        formatMenuItem("&Close Project",            EditorAction::ACT_CLOSE_PROJECT),      // sel 4
        " -------------- ",                                                    // sel 5
        formatMenuItem("Add &File to Project...",   EditorAction::ACT_ADD_FILE),           // sel 6
        formatMenuItem("Show File in Pa&nel",       EditorAction::ACT_SHOW_IN_PROJECT_PANEL) // sel 7
    };

    m_submenu_edit = {
        formatMenuItem("&Undo", EditorAction::ACT_UNDO),
        formatMenuItem("&Redo", EditorAction::ACT_REDO),
        " -------------- ",
        formatMenuItem("Cu&t", EditorAction::ACT_CUT),
        formatMenuItem("&Copy", EditorAction::ACT_COPY),
        formatMenuItem("&Paste", EditorAction::ACT_PASTE),
        formatMenuItem("&Delete", EditorAction::ACT_DELETE),
        " -------------- ",
        formatMenuItem("Comment Line", EditorAction::ACT_TOGGLE_COMMENT),
        formatMenuItem("Uncomment Line", EditorAction::ACT_TOGGLE_COMMENT)
    };

    m_submenu_search = {
        formatMenuItem("&Find...", EditorAction::ACT_FIND),
        formatMenuItem("Find &Next", EditorAction::ACT_FIND_NEXT),
        formatMenuItem("Find Pre&vious", EditorAction::ACT_FIND_PREV),
        formatMenuItem("&Replace...", EditorAction::ACT_REPLACE),
        formatMenuItem("Find &in Files...", EditorAction::ACT_FIND_IN_FILES),   // 5
        " -------------- ",                                                    // 6
        formatMenuItem("&Quick Open...", EditorAction::ACT_QUICK_OPEN),        // 7
        formatMenuItem("Go to S&ymbol...", EditorAction::ACT_GO_TO_SYMBOL),    // 8
        formatMenuItem("&Go To Line...", EditorAction::ACT_GOTO_LINE),         // 9
        formatMenuItem("Go To &Definition", EditorAction::ACT_GO_TO_DEFINITION),
        formatMenuItem("Find All &References", EditorAction::ACT_FIND_REFERENCES)
    };

    m_submenu_build = {
        formatMenuItem("&Run", EditorAction::ACT_RUN),
        formatMenuItem("&Compile", EditorAction::ACT_COMPILE),
        formatMenuItem("Compile &Options...", EditorAction::ACT_COMPILE_OPTIONS)
    };

    m_submenu_debug = {
        formatMenuItem("&Run / Go",          EditorAction::ACT_DEBUG_START),          // 1
        formatMenuItem("&Program Reset",     EditorAction::ACT_DEBUG_STOP),           // 2
        " -------------- ",                                                           // 3
        formatMenuItem("Step &Over",         EditorAction::ACT_DEBUG_STEP_OVER),      // 4
        formatMenuItem("Step &Into",         EditorAction::ACT_DEBUG_STEP_INTO),      // 5
        formatMenuItem("Step Ou&t",          EditorAction::ACT_DEBUG_STEP_OUT),       // 6
        formatMenuItem("Go to &Cursor",      EditorAction::ACT_DEBUG_RUN_TO_CURSOR),  // 7
        " -------------- ",                                                           // 8
        formatMenuItem("Toggle &Breakpoint", EditorAction::ACT_DEBUG_TOGGLE_BREAKPOINT), // 9
        formatMenuItem("Add / Remove &Watch",EditorAction::ACT_DEBUG_ADD_WATCH),      // 10
        " -------------- ",                                                           // 11
        formatMenuItem("&Variables Window",  EditorAction::ACT_DEBUG_FOCUS_PANEL)     // 12
    };

    m_submenu_window = {
        formatMenuItem("&Output Screen", EditorAction::ACT_TOGGLE_OUTPUT),      // 1
#ifdef GEDI_GUI
        formatMenuItem("F&ull Screen", EditorAction::ACT_TOGGLE_FULLSCREEN),    // 2
#endif
        " -------------- ",
        formatMenuItem("&Next Window", EditorAction::ACT_NEXT_BUFFER),
        formatMenuItem("&Previous Window", EditorAction::ACT_PREV_BUFFER),
        formatMenuItem("&Close Window", EditorAction::ACT_CLOSE_BUFFER)
    };

    m_submenu_options = {
        formatMenuItem("Editor &Settings...",   EditorAction::ACT_SETTINGS),
        formatMenuItem("&Compiler Options...",  EditorAction::ACT_COMPILER)
    };

    m_submenu_help = {
        formatMenuItem("&View Help...", EditorAction::ACT_HELP),
        formatMenuItem("&About...", EditorAction::ACT_ABOUT)
    };
}

void TextEditor::handleMouseEvent() {
    MEVENT ev;
    if (getmouse(&ev) != OK) return;

    // Separate a real press from motion-while-held (arrives as BUTTON1_PRESSED|REPORT_MOUSE_POSITION).
    bool is_pos_rpt   = (ev.bstate & REPORT_MOUSE_POSITION)               != 0;
    bool is_press     = (ev.bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED)) != 0 && !is_pos_rpt;
    bool is_release   = (ev.bstate & BUTTON1_RELEASED)                    != 0;
    bool is_dbl       = (ev.bstate & BUTTON1_DOUBLE_CLICKED)              != 0;
    bool is_motion    = (ev.bstate & (BUTTON1_MOTION | REPORT_MOUSE_POSITION)) != 0;
    bool is_scroll_up = (ev.bstate & BUTTON4_PRESSED)                     != 0;
    bool is_scroll_dn = (ev.bstate & BUTTON5_PRESSED)                     != 0;

    // bstate==0 or unknown flag: treat as drag motion only if button is currently held
    if (!is_press && !is_release && !is_dbl && !is_motion &&
        !is_scroll_up && !is_scroll_dn) {
        if (m_mouse_btn_down) is_motion = true;
        else return;
    }

    int mx = ev.x, my = ev.y;

    // A scrollbar thumb being dragged follows the pointer until the release.
    if (m_vbar.dragging() || m_hbar.dragging()) {
        scrollbarMouse(mx, my, false, !is_release, is_release);
        return;
    }
    if (m_panel_bar.dragging()) {
        int top;
        if (m_panel_bar.mouse(mx, my, false, !is_release, is_release, top)) projectPanelScrollTo(top);
        if (is_release) m_mouse_btn_down = false;
        return;
    }
    // The project panel's border being dragged: the width follows the pointer.
    if (m_panel_dragging) {
        if (is_release || is_press) {   // (a click ends it too, should a release go unreported)
            m_panel_dragging = false;
            m_mouse_btn_down = false;
            savePanelWidth();
        } else {
            m_project.panel_width = mx + 1;               // the border is the last column
            m_project.panel_width = panelWidth();         // ... within what fits
        }
        handleResize();
        return;
    }
    for (int k = 0; k < 3; ++k) {
        if (!m_dbg_bar[k].dragging()) continue;
        int top;
        if (m_dbg_bar[k].mouse(mx, my, false, !is_release, is_release, top)) debugPanelScrollTo(k, top);
        if (is_release) m_mouse_btn_down = false;
        return;
    }
    // The references and output windows lie over the editor (references on
    // top): each takes what lands on it.
    if (listPaneMouse(m_refs_pane, m_refs_visible, m_refs_scroll_pos, m_refs_cursor_pos,
                      (int)m_refs_lines.size(), mx, my, is_press, is_motion, is_release,
                      is_scroll_up, is_scroll_dn) ||
        listPaneMouse(m_out_pane, m_compile_output_visible, m_compile_output_scroll_pos,
                      m_compile_output_cursor_pos, (int)m_compile_output_lines.size(),
                      mx, my, is_press, is_motion, is_release, is_scroll_up, is_scroll_dn)) {
        if (is_release) m_mouse_btn_down = false;
        return;
    }

    // Track whether the button was down *before* this event clears it.
    // Used so release events can finalise the selection at the release position.
    bool btn_was_down = m_mouse_btn_down;

    if (is_release) {
        m_mouse_btn_down = false;
        if (!btn_was_down) return;      // spurious release - nothing to finalise
        is_motion = true;               // treat release position as final drag endpoint
    }

    // A click while resizing the project panel keeps the width it has now.
    if (m_panel_resizing && (is_press || is_dbl)) finishPanelResize(true);

    // A press on the project panel's right border starts dragging it.
    if (is_press && m_project_panel_open && !m_panel_resizing && mx == panelWidth() - 1 &&
        my >= m_text_area_start_y - 1 && my <= m_text_area_end_y + 1) {
        m_panel_dragging   = true;
        m_panel_resize_orig = m_project.panel_width;
        m_mouse_btn_down   = true;
        handleResize();
        return;
    }

    // Gutter diagnostic hover popup: update on plain mouse movement (no button);
    // any click/scroll dismisses it.
    if (is_motion && !m_mouse_btn_down && !is_press && !is_release)
        updateDiagnosticHover(mx, my);
    else if (is_press || is_scroll_up || is_scroll_dn)
        m_diag_hover_line = -1;

    // The docked debug panel: clicks and the wheel over it are its own.
    if (m_debugging && (is_press || is_dbl || is_scroll_up || is_scroll_dn) &&
        handleDebugPanelMouse(mx, my, is_press, is_dbl, is_scroll_up, is_scroll_dn))
        return;
    if (is_press && m_debug_panel_focused) {             // a click elsewhere leaves it
        if (m_dbg_editing) finishWatchEdit(true);
        m_debug_panel_focused = false;
        m_renderer->showCursor();
    }

    // Scroll wheel
    if (is_scroll_up || is_scroll_dn) {
        if (m_project_panel_open && mx < panelWidth()) {
            auto entries      = buildPanelEntries();
            int  count        = (int)entries.size();
            int  panel_h      = m_text_area_end_y - m_text_area_start_y + 3;
            int  visible_count = panel_h - 2;
            for (int i = 0; i < 3; ++i) {
                if (is_scroll_up && m_project_panel_scroll > 0)
                    --m_project_panel_scroll;
                else if (is_scroll_dn && m_project_panel_scroll + visible_count < count)
                    ++m_project_panel_scroll;
            }
            if (m_project_panel_cursor < m_project_panel_scroll)
                m_project_panel_cursor = m_project_panel_scroll;
            if (m_project_panel_cursor >= m_project_panel_scroll + visible_count)
                m_project_panel_cursor = m_project_panel_scroll + visible_count - 1;
        } else if (currentBufferIdx() != -1) {
            EditorBuffer& buf = currentBuffer();
            for (int i = 0; i < 3; ++i) {
                if (is_scroll_up && buf.first_visible_line->prev)
                    buf.first_visible_line = buf.first_visible_line->prev;
                else if (is_scroll_dn && buf.first_visible_line->next)
                    buf.first_visible_line = buf.first_visible_line->next;
            }
            detachView();
        }
        return;
    }

    // Menu bar row (y == 0)
    if ((is_press || is_dbl) && my == 0) {
        int w = m_renderer->getWidth();
        for (size_t i = 0; i < m_menus.size(); ++i) {
            int xp = (i == m_menus.size() - 1)
                     ? (w - (int)m_menus[i].length() - 2)
                     : m_menu_positions[i];
            if (mx >= xp && mx < xp + (int)m_menus[i].length()) {
                ActivateMenuBar(static_cast<int>(i) + 1);
                return;
            }
        }
        return;
    }

    // Project panel
    if ((is_press || is_dbl) && m_project_panel_open && mx < panelWidth()) {
        m_project_panel_focused = true;
        int top;
        if (m_panel_bar.needed() && m_panel_bar.length >= 3 &&
            m_panel_bar.mouse(mx, my, true, false, false, top)) {
            projectPanelScrollTo(top);
            return;
        }
        int panel_y = m_text_area_start_y - 1;
        int panel_h = m_text_area_end_y - m_text_area_start_y + 3;
        if (my >= panel_y + 1 && my < panel_y + panel_h - 1) {
            int idx = m_project_panel_scroll + (my - (panel_y + 1));
            auto entries = buildPanelEntries();
            if (idx >= 0 && idx < (int)entries.size()) {
                m_project_panel_cursor = idx;

                // Manual double-click detection (mouseinterval(0) suppresses DOUBLE_CLICKED)
                auto now = std::chrono::steady_clock::now();
                bool is_double = is_dbl ||
                    (mx == m_panel_last_click_x && my == m_panel_last_click_y &&
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         now - m_panel_last_click_time).count() < 400);
                m_panel_last_click_time = now;
                m_panel_last_click_x    = mx;
                m_panel_last_click_y    = my;

                if (entries[idx].kind == PanelEntry::TARGET_HEADER) {
                    // The +/- marker folds on a single click (each one: a quick
                    // second click there unfolds again); the rest of the row on a double click.
                    if (mx <= 2 || is_double) {
                        setPanelFolded(entries[idx].target_idx, !entries[idx].collapsed);
                        m_panel_last_click_time = {};   // no triple-click toggling back
                    }
                } else if (is_double) {
                    openProjectPanelFile(idx);
                }
            }
        }
        return;
    }

    if (is_press && m_project_panel_open && mx >= panelWidth() && currentBufferIdx() != -1)
        m_project_panel_focused = false;

    if (currentBufferIdx() == -1) return;

    // The scrollbars: arrows, track, the thumb (a drag continues above).
    if (is_press && scrollbarMouse(mx, my, true, false, false))
        return;

    // Text area click / drag
    if (my >= m_text_area_start_y && my <= m_text_area_end_y &&
        mx >= m_text_area_start_x && mx <= m_text_area_end_x) {

        m_project_panel_focused = false;
        EditorBuffer& buf = currentBuffer();

        // Resolve clicked line pointer + line number
        int fvl_num = 1;
        { const Line* p = buf.document_head; while (p && p != buf.first_visible_line) { p = p->next; ++fvl_num; } }

        int   line_offset   = my - m_text_area_start_y;
        Line* click_line    = buf.first_visible_line;
        int   click_linenum = fvl_num;
        for (int i = 0; i < line_offset && click_line->next; ++i) {
            click_line = click_line->next;
            ++click_linenum;
        }

        // Resolve column (1-based); gutter → col 1
        int col;
        if (mx < m_text_area_start_x + m_gutter_width) {
            col = 1;
        } else {
            // Convert the clicked screen cell to a visual column (accounting for the
            // horizontal scroll), then resolve which character occupies it.
            int target_vcol = (mx - m_text_area_start_x - m_gutter_width)
                            + visualColAt(click_line->text, buf.horizontal_scroll_offset - 1);
            col = charColAtVisual(click_line->text, target_vcol);
            if (col < 1) col = 1;
            if (col > (int)click_line->text.length() + 1)
                col = int(click_line->text.length()) + 1;
        }

        if (is_press) {
            bool shift = (ev.bstate & BUTTON_SHIFT) != 0;

            // Manual double-click detection (mouseinterval(0) suppresses BUTTON1_DOUBLE_CLICKED)
            auto now = std::chrono::steady_clock::now();
            bool is_double = is_dbl || (mx == m_text_last_click_x && my == m_text_last_click_y &&
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - m_text_last_click_time).count() < 400);
            m_text_last_click_time = now;
            m_text_last_click_x    = mx;
            m_text_last_click_y    = my;

            if (is_double) {
                // Select word under cursor
                ClearSelection();
                const std::string& text = click_line->text;
                int c0 = col - 1;
                if (c0 >= 0 && c0 < (int)text.length() &&
                    (std::isalnum((unsigned char)text[c0]) || text[c0] == '_')) {
                    int start = c0, end = c0;
                    while (start > 0 && (std::isalnum((unsigned char)text[start-1]) || text[start-1] == '_')) --start;
                    while (end < (int)text.length() && (std::isalnum((unsigned char)text[end]) || text[end] == '_')) ++end;
                    buf.current_line             = click_line;
                    buf.current_line_num         = click_linenum;
                    buf.selection_anchor_line    = click_line;
                    buf.selection_anchor_linenum = click_linenum;
                    buf.selection_anchor_col     = start + 1;
                    buf.cursor_col               = end + 1;
                    buf.cursor_screen_y          = my;
                    buf.selecting                = true;
                    UpdateSelection();
                }
                m_mouse_btn_down   = true;
                m_mouse_press_line = click_linenum;
                m_mouse_press_col  = col;
            } else if (shift && buf.selection_anchor_line) {
                // Shift+click: anchor stays, extend cursor to new position
                buf.current_line     = click_line;
                buf.current_line_num = click_linenum;
                buf.cursor_col       = col;
                buf.cursor_screen_y  = my;
                if (!buf.selecting) buf.selecting = true;
                UpdateSelection();
                m_mouse_btn_down   = true;
                m_mouse_press_line = click_linenum;
                m_mouse_press_col  = col;
            } else {
                ClearSelection();
                buf.current_line             = click_line;
                buf.current_line_num         = click_linenum;
                buf.cursor_col               = col;
                buf.cursor_screen_y          = my;
                buf.selection_anchor_line    = click_line;
                buf.selection_anchor_col     = col;
                buf.selection_anchor_linenum = click_linenum;
                m_mouse_btn_down   = true;
                m_mouse_press_line = click_linenum;
                m_mouse_press_col  = col;
            }

        } else if (is_motion && btn_was_down) {
            buf.current_line     = click_line;
            buf.current_line_num = click_linenum;
            buf.cursor_col       = col;
            buf.cursor_screen_y  = my;
            if (!buf.selecting && (click_linenum != m_mouse_press_line || col != m_mouse_press_col))
                buf.selecting = true;
            if (buf.selecting)
                UpdateSelection();

        } else if (is_dbl) {
            // Fallback: ncurses synthesised BUTTON1_DOUBLE_CLICKED (rare with mouseinterval(0))
            ClearSelection();
            const std::string& text = click_line->text;
            int c0 = col - 1;
            if (c0 >= 0 && c0 < (int)text.length() &&
                (std::isalnum((unsigned char)text[c0]) || text[c0] == '_')) {
                int start = c0, end = c0;
                while (start > 0 && (std::isalnum((unsigned char)text[start-1]) || text[start-1] == '_')) --start;
                while (end < (int)text.length() && (std::isalnum((unsigned char)text[end]) || text[end] == '_')) ++end;
                buf.current_line             = click_line;
                buf.current_line_num         = click_linenum;
                buf.selection_anchor_line    = click_line;
                buf.selection_anchor_linenum = click_linenum;
                buf.selection_anchor_col     = start + 1;
                buf.cursor_col               = end + 1;
                buf.cursor_screen_y          = my;
                buf.selecting = true;
                UpdateSelection();
            }
        }
    }

    // Clamp drag that strays outside the text area so selection extends to the nearest edge
    if (is_motion && btn_was_down && currentBufferIdx() != -1 &&
        !(my >= m_text_area_start_y && my <= m_text_area_end_y &&
          mx >= m_text_area_start_x && mx <= m_text_area_end_x)) {
        EditorBuffer& buf = currentBuffer();
        if (buf.selecting) {
            int eff_my = std::max(m_text_area_start_y, std::min(m_text_area_end_y, my));

            int fvl_num = 1;
            for (const Line* p = buf.document_head; p && p != buf.first_visible_line; p = p->next)
                ++fvl_num;

            int   offset    = eff_my - m_text_area_start_y;
            Line* edge_line = buf.first_visible_line;
            int   edge_num  = fvl_num;
            for (int i = 0; i < offset && edge_line->next; ++i) {
                edge_line = edge_line->next;
                ++edge_num;
            }

            int edge_col = (my < m_text_area_start_y) ? 1 : (int)edge_line->text.length() + 1;

            buf.current_line     = edge_line;
            buf.current_line_num = edge_num;
            buf.cursor_col       = edge_col;
            buf.cursor_screen_y  = eff_my;
            UpdateSelection();
        }
    }
}

void TextEditor::main_loop() {
    main_loop_running = true;
    while (main_loop_running) {
        pumpRunProgram();   // advance any running program (no-op if none / text build)

        if (m_output_screen_visible) {
#ifdef GEDI_GUI
            // Graphical build: render the captured output full-window and handle
            // its own input (scroll / select / copy / toggle). The terminal-based
            // ShowOutputScreen() can't run here - endwin() would destroy the window.
            drawRunOutputPane();
            m_renderer->refresh();
            wint_t oc = m_renderer->getChar();
            if (oc == KEY_RESIZE)      { handleResize(); continue; }
            if (oc == KEY_MOUSE)       { handleRunOutputMouse(); continue; }
            if (oc != (wint_t)ERR)     handleRunOutputKey(oc);
            continue;
#else
            ShowOutputScreen();
            continue;
#endif
        }

        // Calculate gutter width at the start of the loop. When line numbers are
        // off we still show a thin 2-column margin if the (C/C++) file currently
        // has diagnostics, so the error/warning markers have somewhere to live.
        m_gutter_width = 0;
        if (currentBufferIdx() != -1) {
            if (m_config.show_line_numbers) {
                m_gutter_width = std::to_string(currentBuffer().total_lines).length() + 2;
            } else {
                bool want = m_debugging;
                if (m_config.syntax_highlight >= 2 && currentBuffer().semantic_cache &&
                    currentBuffer().semantic_cache->has_diagnostics.load())
                    want = true;
                if (!want && !m_breakpoints.empty()) {
                    auto it = m_breakpoints.find(get_full_path(currentBuffer().filename));
                    if (it != m_breakpoints.end() && !it->second.empty()) want = true;
                }
                if (want) m_gutter_width = 2;   // thin margin for markers (marker + rule)
            }
        }

        if (m_debugger) pollDebugEvents();
        update_cursor_and_scroll();
        drawEditorState();
        if (m_debug_panel_focused) {
            // The debug panel has the keyboard: a cursor only in the watch
            // expression being typed there.
            int x0, y0, Wp, Hp, tr[3], cy[3], chh[3];
            if (m_dbg_editing && debugPanelLayout(x0, y0, Wp, Hp, tr, cy, chh)) {
                const int idx = m_dbg_edit_index < 0 ? (int)m_debug_watches.size() : m_dbg_edit_index;
                const int row = idx - m_dbg_scroll[1];
                if (row >= 0 && row < chh[1])
                    m_renderer->setCursor(std::min(x0 + 2 + m_dbg_edit_cursor, x0 + Wp - 2), cy[1] + row);
                else
                    m_renderer->hideCursor();
            } else {
                m_renderer->hideCursor();
            }
        } else if (m_project_panel_focused || currentBufferIdx() == -1) {
            m_renderer->hideCursor();
        } else {
            if (m_search_mode) {
                m_renderer->setCursor(1 + strlen("Search: ") + m_search_term.length(), m_renderer->getHeight() - 1);
            } else if (!m_compile_output_visible) {
                EditorBuffer& buffer = currentBuffer();
                int cur_x = m_text_area_start_x + m_gutter_width;
                if (buffer.current_line) {
                    const std::string& t = buffer.current_line->text;
                    cur_x += visualColAt(t, buffer.cursor_col - 1)
                           - visualColAt(t, buffer.horizontal_scroll_offset - 1);
                } else {
                    cur_x += buffer.cursor_col - buffer.horizontal_scroll_offset;
                }
                // Scrolled away from with the mouse: no cursor until it is back.
                if (buffer.cursor_screen_y < m_text_area_start_y || buffer.cursor_screen_y > m_text_area_end_y ||
                    cur_x < m_text_area_start_x + m_gutter_width || cur_x > m_text_area_end_x)
                    m_renderer->hideCursor();
                else
                    m_renderer->setCursor(cur_x, buffer.cursor_screen_y);
            }
        }
        m_renderer->refresh();

        wint_t ch = m_renderer->getChar();

        if (ch == KEY_RESIZE) { handleResize(); continue; }
        if (ch == KEY_MOUSE) { handleMouseEvent(); continue; }
        if (ch != (wint_t)ERR && m_view_detached) {         // a key brings the cursor back into view
            m_view_detached = false;
            update_cursor_and_scroll();
        }

        // Any keypress (Escape included) dismisses the gutter diagnostic popup
        // and clears a transient debug status message.
        if (ch != (wint_t)ERR) { m_diag_hover_line = -1; if (!m_debugging) m_debug_status.clear(); }

        if (ch != (wint_t)ERR) m_last_keystroke_time = std::chrono::steady_clock::now();

        if (ch != (wint_t)ERR) {
            if (m_panel_resizing) {
                handlePanelResizeKey(ch);
            } else if (m_debug_panel_focused) {
                handleDebugPanelKey(ch);
            } else if (m_project_panel_focused && !m_compile_output_visible) {
                handleProjectPanelKey(ch);
            } else if (m_compile_output_visible) {
                switch (ch) {
                case KEY_UP: {
                    int new_pos = m_compile_output_cursor_pos;
                    while (new_pos > 0) {
                        new_pos--;
                        if (m_compile_output_lines[new_pos].type != CompileMessage::CMSG_NONE) {
                            m_compile_output_cursor_pos = new_pos;
                            break; // Found the previous message
                        }
                    }
                    break;
                }
                case KEY_DOWN: {
                    int new_pos = m_compile_output_cursor_pos;
                    while (new_pos < (int)m_compile_output_lines.size() - 1) {
                        new_pos++;
                        if (m_compile_output_lines[new_pos].type != CompileMessage::CMSG_NONE) {
                            m_compile_output_cursor_pos = new_pos;
                            break; // Found the next message
                        }
                    }
                    break;
                }
                case 27: // ESC (or Alt+<key>)
                    if (handleEscOrAlt()) break;
                    // Restore original view state
                    currentBuffer().current_line_num = m_pre_compile_view_state.line_num;
                    currentBuffer().cursor_col = m_pre_compile_view_state.col;
                    // Recalculate pointers
                    currentBuffer().current_line = currentBuffer().document_head;
                    for(int i = 1; i < currentBuffer().current_line_num; ++i) {
                        if (currentBuffer().current_line->next) currentBuffer().current_line = currentBuffer().current_line->next;
                    }
                    m_compile_output_visible = false;
                    m_renderer->showCursor();
                    handleResize();
                    break;
                case KEY_ENTER:
                case 10:
                case 13:
                    if (m_compile_output_cursor_pos < (int)m_compile_output_lines.size()) {
                        const auto& msg = m_compile_output_lines[m_compile_output_cursor_pos];
                        if (msg.line != -1) {
                            if (!msg.filename.empty()) {
                                openFileAtLine(msg.filename, msg.line, std::max(1, msg.col));
                            } else if (currentBufferIdx() != -1) {
                                currentBuffer().current_line_num = msg.line;
                                currentBuffer().cursor_col = std::max(1, msg.col);
                                currentBuffer().current_line = currentBuffer().document_head;
                                for (int i = 1; i < msg.line; ++i) {
                                    if (currentBuffer().current_line->next)
                                        currentBuffer().current_line = currentBuffer().current_line->next;
                                }
                                update_cursor_and_scroll();
                            }
                        }
                    }
                    m_compile_output_visible = false;
                    m_renderer->showCursor();
                    handleResize();
                    break;
                }
            } else if (m_refs_visible) {
                switch (ch) {
                case KEY_UP:
                    if (m_refs_cursor_pos > 0) --m_refs_cursor_pos;
                    break;
                case KEY_DOWN:
                    if (m_refs_cursor_pos < (int)m_refs_lines.size() - 1) ++m_refs_cursor_pos;
                    break;
                case KEY_PPAGE:
                    m_refs_cursor_pos = std::max(0, m_refs_cursor_pos - 10);
                    break;
                case KEY_NPAGE:
                    m_refs_cursor_pos = std::min((int)m_refs_lines.size() - 1, m_refs_cursor_pos + 10);
                    break;
                case KEY_HOME:
                    m_refs_cursor_pos = 0;
                    break;
                case KEY_END:
                    m_refs_cursor_pos = std::max(0, (int)m_refs_lines.size() - 1);
                    break;
                case ' ':   // show it in the editor, the list stays
                    if (m_refs_cursor_pos < (int)m_refs_lines.size())
                        showResultLine(m_refs_lines[m_refs_cursor_pos]);
                    m_renderer->hideCursor();
                    break;
                case 27: // ESC (or Alt+<key>)
                    if (handleEscOrAlt()) break;
                    m_refs_visible = false;
                    m_renderer->showCursor();
                    handleResize();
                    break;
                case KEY_ENTER: case 10: case 13: {
                    if (m_refs_cursor_pos < (int)m_refs_lines.size()) {
                        const CompileMessage msg = m_refs_lines[m_refs_cursor_pos];
                        m_refs_visible = false;
                        showResultLine(msg);
                        m_renderer->showCursor();
                        handleResize();
                    }
                    break;
                }
                }
            } else if (ch == 27 || ch == KEY_F(10)) {
                process_key(ch);
            } else {
                std::vector<wint_t> input_buffer; input_buffer.push_back(ch);
                nodelay(stdscr, TRUE); timeout(1);
                wint_t next_ch;
                while ((next_ch = m_renderer->getChar()) != (wint_t)ERR) { input_buffer.push_back(next_ch); }
                timeout(-1); nodelay(stdscr, TRUE);
                // A burst of characters is a paste (or an escape sequence), not
                // interactive typing - don't pop autocomplete for every '.' in it.
                m_batch_input = input_buffer.size() > 1;
                for (size_t k = 0; k < input_buffer.size(); ++k) {
                    // An ESC inside the burst starts Alt+<key> or an escape
                    // sequence the terminal description did not decode (Shift+
                    // arrows on some terminals): give back what follows, so the
                    // ESC handling reads it as one key instead of it being typed.
                    if (input_buffer[k] == 27 && k + 1 < input_buffer.size()) {
                        for (size_t r = input_buffer.size(); r-- > k + 1; ) unget_wch(input_buffer[r]);
                        process_key(27);
                        break;
                    }
                    process_key(input_buffer[k]);
                }
                m_batch_input = false;
            }
        } else {
            // Idle - check whether a debounced semantic re-highlight is due.
            if (currentBufferIdx() != -1) {
                auto& buf = currentBuffer();
                if (m_config.syntax_highlight >= 2 &&
                    buf.changed && buf.semantic_cache &&
                    !buf.semantic_cache->in_progress.load() &&
                    m_last_keystroke_time != std::chrono::steady_clock::time_point{}) {
                    auto idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - m_last_keystroke_time).count();
                    // Short: a re-parse reuses the precompiled preamble (see
                    // ClangHighlighter), so it only costs the file itself.
                    if (idle_ms >= 300) {
                        m_last_keystroke_time = {};
                        ClangHighlighter::requestHighlight(buf, m_buildSystem.get());
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}


void TextEditor::update_cursor_and_scroll() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();
    if (!buffer.current_line) return;

    if (buffer.cursor_col > (int)buffer.current_line->text.length() + 1) {
        buffer.cursor_col = buffer.current_line->text.length() + 1;
    }
    if (buffer.cursor_col < 1) {
        buffer.cursor_col = 1;
    }

    int first_visible_linenum = 1;
    Line* p = buffer.document_head;
    while (p && p != buffer.first_visible_line) {
        p = p->next;
        first_visible_linenum++;
    }

    int page_height = m_text_area_end_y - m_text_area_start_y + 1;
    if (page_height <= 0) return;

    // A view scrolled with the mouse stays put while the cursor does; the
    // cursor may then be off screen (the main loop hides it).
    if (m_view_detached) {
        if (currentBufferIdx() == m_detach_buf && buffer.current_line == m_detach_line &&
            buffer.cursor_col == m_detach_col) {
            buffer.cursor_screen_y = m_text_area_start_y + (buffer.current_line_num - first_visible_linenum);
            return;
        }
        m_view_detached = false;
    }

    if (buffer.current_line_num < first_visible_linenum) {
        buffer.first_visible_line = buffer.current_line;
        first_visible_linenum = buffer.current_line_num;
    }
    else if (buffer.current_line_num >= first_visible_linenum + page_height) {
        Line* new_first_visible = buffer.current_line;
        for (int i = 0; i < page_height - 1; ++i) {
            if (new_first_visible->prev) {
                new_first_visible = new_first_visible->prev;
            } else {
                break;
            }
        }
        buffer.first_visible_line = new_first_visible;
        first_visible_linenum = buffer.current_line_num - (page_height - 1);
    }

    buffer.cursor_screen_y = m_text_area_start_y + (buffer.current_line_num - first_visible_linenum);

    int text_area_width = m_text_area_end_x - m_text_area_start_x + 1;
    if (text_area_width <= 0) return;

    // Horizontal scroll is tracked as a character column, but visibility must be
    // judged in visual columns so tab-expanded lines keep the cursor on screen.
    const std::string& cur_text = buffer.current_line->text;
    int cur_vcol   = visualColAt(cur_text, buffer.cursor_col - 1);
    int first_vcol = visualColAt(cur_text, buffer.horizontal_scroll_offset - 1);
    if (cur_vcol < first_vcol) {
        buffer.horizontal_scroll_offset = buffer.cursor_col;
    }
    else if (cur_vcol - first_vcol >= text_area_width) {
        buffer.horizontal_scroll_offset =
            charColAtVisual(cur_text, cur_vcol - text_area_width + 1);
    }
}

// Terminals and the SDL layer both deliver Alt+<key> as ESC followed by <key>.
// After reading an ESC, wait briefly for that follow-up: ERR means a lone Escape.
wint_t TextEditor::readAltFollower() {
    nodelay(stdscr, FALSE);
    timeout(50);
    wint_t next = m_renderer->getChar();
    timeout(-1);
    nodelay(stdscr, TRUE);
    return next;
}

// Modified function keys reach the editor in two more shapes than ESC + <key>:
//
//  - As one key code. ncurses numbers them F13..F63 by the xterm convention
//    (Shift+Fn = F(n+12), Ctrl = F(n+24), Ctrl+Shift = F(n+36), Alt = F(n+48)),
//    so Alt+F9 arrives as KEY_F(57). gedi binds Alt+Fn as KEY_ALT(KEY_F(n)) -
//    the form the ESC + <key> path and the SDL build produce - so map it there.
static wint_t normalizeFunctionKey(wint_t ch)
{
    if (ch >= (wint_t)KEY_F(49) && ch <= (wint_t)KEY_F(60))
        return KEY_ALT(KEY_F(ch - KEY_F(48)));
#ifndef GEDI_GUI
    // Ctrl+Insert arrives as whatever extended key number this terminal's
    // terminfo gives "kIC5" (ESC [2;5~ on xterm-likes); gedi's own code for it
    // is KEY_CTRL_INSERT.
    static const int ctrl_insert = []() {
        const char* seq = tigetstr(const_cast<char*>("kIC5"));
        if (!seq || seq == reinterpret_cast<char*>(-1)) return -1;
        const int code = key_defined(seq);
        return code > 0 ? code : -1;
    }();
    if (ctrl_insert > 0 && ch == (wint_t)ctrl_insert) return KEY_CTRL_INSERT;
#endif
    return ch;
}

//  - As the raw escape sequence, when the terminal description does not list
//    it (e.g. TERM=screen under tmux): ESC [ 2 0 ; 3 ~ for Alt+F9. The ESC has
//    been read and `intro` is the '[' or 'O' after it; read the rest and decode
//    it. Returns the key, 0 for a complete sequence gedi has no use for (so it
//    is dropped instead of being typed into the file), or ERR when nothing
//    followed `intro` - a real Alt+[ or Alt+O.
wint_t TextEditor::readEscSequence(wint_t intro)
{
    std::string params;
    wint_t final_ch = ERR;
    for (int i = 0; i < 16; ++i) {
        const wint_t c = readAltFollower();
        if (c == (wint_t)ERR) break;
        if ((c >= '0' && c <= '9') || c == ';') { params += (char)c; continue; }
        final_ch = c;
        break;
    }
    if (final_ch == (wint_t)ERR) {
        // Nothing followed, or the sequence broke off: give the digits back.
        if (params.empty()) return ERR;
        return 0;
    }

    // "n;m": key number and xterm modifier (1 + Shift:1 + Alt:2 + Ctrl:4).
    int n = 0, mod = 1;
    {
        const size_t semi = params.find(';');
        try {
            if (!params.empty() && semi != 0) n = std::stoi(params.substr(0, semi));
            if (semi != std::string::npos)    mod = std::stoi(params.substr(semi + 1));
        } catch (...) { return 0; }
    }
    const bool shift = (mod - 1) & 1, alt = (mod - 1) & 2, ctrl = (mod - 1) & 4;

    // Function keys: ESC [ n ~ (F5..F12, and F1..F4 on some terminals), or
    // ESC O P..S / ESC [ 1 ; m P..S (F1..F4).
    int fkey = 0;
    if (final_ch == '~') {
        switch (n) {
            case 11: fkey = 1;  break;  case 12: fkey = 2;  break;
            case 13: fkey = 3;  break;  case 14: fkey = 4;  break;
            case 15: fkey = 5;  break;  case 17: fkey = 6;  break;
            case 18: fkey = 7;  break;  case 19: fkey = 8;  break;
            case 20: fkey = 9;  break;  case 21: fkey = 10; break;
            case 23: fkey = 11; break;  case 24: fkey = 12; break;
            case 1:  return KEY_HOME;   case 4:  return KEY_END;
            case 2:  return ctrl ? KEY_CTRL_INSERT : shift ? KEY_SIC : KEY_IC;
            case 3:  return shift ? KEY_SDC : KEY_DC;
            case 5:  return shift ? KEY_SPREVIOUS : KEY_PPAGE;
            case 6:  return shift ? KEY_SNEXT     : KEY_NPAGE;
            default: return 0;
        }
    } else if (final_ch >= 'P' && final_ch <= 'S') {
        fkey = 1 + (int)(final_ch - 'P');
    }
    if (fkey) {
        if (alt && !ctrl) return KEY_ALT(KEY_F(fkey + (shift ? 12 : 0)));
        if (alt)          return 0;                               // Ctrl+Alt+Fn: unbound
        return KEY_F(fkey + (shift ? 12 : 0) + (ctrl ? 24 : 0));
    }

    // Cursor keys with modifiers: ESC [ 1 ; m A..D, H, F.
    (void)intro;
    switch (final_ch) {
        case 'A': return ctrl ? (shift ? KEY_SHIFT_CTRL_UP    : KEY_CTRL_UP)    : shift ? KEY_SR     : KEY_UP;
        case 'B': return ctrl ? (shift ? KEY_SHIFT_CTRL_DOWN  : KEY_CTRL_DOWN)  : shift ? KEY_SF     : KEY_DOWN;
        case 'C': return ctrl ? (shift ? KEY_SHIFT_CTRL_RIGHT : KEY_CTRL_RIGHT) : shift ? KEY_SRIGHT : KEY_RIGHT;
        case 'D': return ctrl ? (shift ? KEY_SHIFT_CTRL_LEFT  : KEY_CTRL_LEFT)  : shift ? KEY_SLEFT  : KEY_LEFT;
        case 'H': return shift ? KEY_SHOME : KEY_HOME;
        case 'F': return shift ? KEY_SEND  : KEY_END;
        default:  return 0;
    }
}

// A popup with its own key loop got ESC and is closing: if it was Alt+<key>,
// push the pair back so the editor's main loop handles it once the popup is gone.
void TextEditor::requeueAltKey() {
    wint_t next = readAltFollower();
    if (next == (wint_t)ERR) return;
    unget_wch(next);            // unget is LIFO: ESC must end up first
    unget_wch(27);
}

// A panel got ESC: Alt+<key> is handled as everywhere else (Alt+X exits, Alt+F
// opens File, ...) and returns true; a lone Escape returns false so the panel
// can close. Without this, the panel closed on the ESC and <key> was typed into
// the editor.
bool TextEditor::handleEscOrAlt() {
    wint_t next = readAltFollower();
    if (next == (wint_t)ERR) return false;
    HandleAltKey(next);
    return true;
}

void TextEditor::HandleAltKey(wint_t key) {
    // ESC [ / ESC O followed by more: an escape sequence ncurses did not
    // decode itself (see readEscSequence), not Alt+[ / Alt+O.
    if (key == '[' || key == 'O') {
        const wint_t decoded = readEscSequence(key);
        if (decoded == 0) return;                       // known shape, nothing bound
        if (decoded != (wint_t)ERR) { process_key(decoded); return; }
    }

    wint_t lookup_key = key;
    if (key >= 'a' && key <= 'z') lookup_key = toupper(key);
    
    EditorAction action = m_keyBindings->getAction(KEY_ALT(lookup_key));
    if (action != EditorAction::ACT_UNKNOWN) {
        process_key(KEY_ALT(lookup_key)); // Dispatch via standard action mechanism
        return;
    }

    switch (tolower(key)) {
    case 'f': ActivateMenuBar(1); break; // File
    case 'e': ActivateMenuBar(2); break; // Edit
    case 's': ActivateMenuBar(3); break; // Search
    case 'b': ActivateMenuBar(4); break; // Build
    case 'd': ActivateMenuBar(5); break; // Debug
    case 'p': ActivateMenuBar(6); break; // Project
    case 'w': ActivateMenuBar(7); break; // Window
    case 'o': ActivateMenuBar(8); break; // Options
    case 'h': ActivateMenuBar(9); break; // Help
    case 'y': HandleRedo(); break;
    case KEY_BACKSPACE: HandleUndo(); break;
    case 'c': CloseWindow(); break;
    case '1': if (m_bufferManager->bufferCount() >= 1) SwitchToBuffer(0); break;
    case '2': if (m_bufferManager->bufferCount() >= 2) SwitchToBuffer(1); break;
    case '3': if (m_bufferManager->bufferCount() >= 3) SwitchToBuffer(2); break;
    case '4': if (m_bufferManager->bufferCount() >= 4) SwitchToBuffer(3); break;
    case '5': if (m_bufferManager->bufferCount() >= 5) SwitchToBuffer(4); break;
    case '6': if (m_bufferManager->bufferCount() >= 6) SwitchToBuffer(5); break;
    case '7': if (m_bufferManager->bufferCount() >= 7) SwitchToBuffer(6); break;
    case '8': if (m_bufferManager->bufferCount() >= 8) SwitchToBuffer(7); break;
    case '9': if (m_bufferManager->bufferCount() >= 9) SwitchToBuffer(8); break;
    }
}

// Every shifted movement key needs the same preamble: if nothing is selected
// yet, drop the anchor where the cursor is, so that moving and then calling
// UpdateSelection() selects what was moved over.
void TextEditor::StartSelectionIfNeeded() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();
    if (buffer.selecting) return;
    buffer.selecting              = true;
    buffer.selection_anchor_line  = buffer.current_line;
    buffer.selection_anchor_col   = buffer.cursor_col;
    buffer.selection_anchor_linenum = buffer.current_line_num;
}

void TextEditor::ClearSelection() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();
    if (!buffer.selecting && !buffer.selection_anchor_line) return;
    for(Line* p = buffer.document_head; p != nullptr; p = p->next) {
        p->selected = false;
        p->selection_start_col = 0;
        p->selection_end_col = 0;
    }
    buffer.selecting = false;
    buffer.selection_anchor_line = nullptr;
}

void TextEditor::UpdateSelection() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();

    for(Line* p = buffer.document_head; p != nullptr; p = p->next) { p->selected = false; }
    if (!buffer.selecting) return;
    Line* p_start = buffer.selection_anchor_line;
    int p_start_col = buffer.selection_anchor_col;
    int p_start_linenum = buffer.selection_anchor_linenum;
    Line* p_end = buffer.current_line;
    int p_end_col = buffer.cursor_col;
    int p_end_linenum = buffer.current_line_num;

    if (p_start_linenum > p_end_linenum || (p_start_linenum == p_end_linenum && p_start_col > p_end_col)) {
        std::swap(p_start, p_end);
        std::swap(p_start_col, p_end_col);
    }

    for (Line* p = p_start; p != nullptr; p = p->next) {
        p->selected = true;
        p->selection_start_col = (p == p_start) ? p_start_col : 1;
        p->selection_end_col = (p == p_end) ? p_end_col : p->text.length() + 1;
        if (p == p_end) break;
    }
}

void TextEditor::DeleteSelection() {
    if (currentBufferIdx() == -1 || !currentBuffer().selecting) return;
    CreateUndoPoint(currentBuffer());
    EditorBuffer& buffer = currentBuffer();
    int lines_deleted_count = 0;
    Line* p_start = buffer.selection_anchor_line;
    int p_start_col = buffer.selection_anchor_col;
    int p_start_linenum = buffer.selection_anchor_linenum;
    Line* p_end = buffer.current_line;
    int p_end_col = buffer.cursor_col;
    int p_end_linenum = buffer.current_line_num;

    if (p_start_linenum > p_end_linenum || (p_start_linenum == p_end_linenum && p_start_col > p_end_col)) {
        std::swap(p_start, p_end);
        std::swap(p_start_col, p_end_col);
        std::swap(p_start_linenum, p_end_linenum);
    }

    buffer.current_line = p_start;
    buffer.cursor_col = p_start_col;
    buffer.current_line_num = p_start_linenum;

    Line* p = buffer.first_visible_line;
    int line_offset = 0;
    bool found = false;
    while(p) {
        if (p == buffer.current_line) { found = true; break; }
        if (p->next == nullptr) break;
        p = p->next; line_offset++;
    }

    if (found && m_text_area_start_y + line_offset <= m_text_area_end_y) {
        buffer.cursor_screen_y = m_text_area_start_y + line_offset;
    } else {
        buffer.first_visible_line = buffer.current_line;
        buffer.cursor_screen_y = m_text_area_start_y;
    }

    if (p_start == p_end) {
        p_start->text.erase(p_start_col - 1, p_end_col - p_start_col);
    } else {
        p_start->text.erase(p_start_col - 1);
        p_end->text.erase(0, p_end_col - 1);
        p_start->text += p_end->text;
        Line* current = p_start->next;
        while(current && current != p_end) {
            Line* to_delete = current;
            current = current->next;
            delete to_delete;
            lines_deleted_count++;
        }
        p_start->next = p_end->next;
        if (p_end->next) { p_end->next->prev = p_start; }
        delete p_end;
        lines_deleted_count++;
    }
    buffer.total_lines -= lines_deleted_count;
    if (lines_deleted_count > 0)
        removeSemanticLines(buffer, p_start_linenum - 1, lines_deleted_count);
    shiftBreakpoints(buffer, p_start_linenum, -lines_deleted_count);
    buffer.changed = true;
    ClearSelection();
}

void TextEditor::HandleCopy() {
    if (currentBufferIdx() == -1 || !currentBuffer().selecting) return;
    EditorBuffer& buffer = currentBuffer();
    m_clipboard.clear();

    Line* p_start = buffer.selection_anchor_line;
    int p_start_col = buffer.selection_anchor_col;
    int p_start_linenum = buffer.selection_anchor_linenum;
    Line* p_end = buffer.current_line;
    int p_end_col = buffer.cursor_col;
    int p_end_linenum = buffer.current_line_num;

    if (p_start_linenum > p_end_linenum || (p_start_linenum == p_end_linenum && p_start_col > p_end_col)) {
        std::swap(p_start, p_end);
        std::swap(p_start_col, p_end_col);
    }

    std::string text_to_copy;
    Line* p = p_start;
    while(p) {
        int start = (p == p_start) ? p_start_col : 1;
        int end = (p == p_end) ? p_end_col : p->text.length() + 1;
        std::string line_part = p->text.substr(start - 1, end - start);
        m_clipboard.push_back(line_part);
        text_to_copy += line_part;
        if (p == p_end) break;
        text_to_copy += "\n";
        p = p->next;
    }

#ifdef _WIN32
    if (OpenClipboard(nullptr)) {
        EmptyClipboard();
        HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, text_to_copy.size() + 1);
        if (hmem) {
            memcpy(GlobalLock(hmem), text_to_copy.c_str(), text_to_copy.size() + 1);
            GlobalUnlock(hmem);
            SetClipboardData(CF_TEXT, hmem);
        }
        CloseClipboard();
    }
#else
    FILE* pipe = popen("xclip -selection clipboard -i", "w");
    if (pipe) { fputs(text_to_copy.c_str(), pipe); pclose(pipe); }
#endif
}

void TextEditor::HandleCut() {
    if (currentBufferIdx() == -1 || !currentBuffer().selecting) return;
    HandleCopy();
    DeleteSelection();
}

void TextEditor::HandlePaste() {
    if (currentBufferIdx() == -1) return;
    CreateUndoPoint(currentBuffer());
    EditorBuffer& buffer = currentBuffer();
    std::string pasted_text;
#ifdef _WIN32
    if (OpenClipboard(nullptr)) {
        HANDLE hmem = GetClipboardData(CF_TEXT);
        if (hmem) {
            const char* data = static_cast<const char*>(GlobalLock(hmem));
            if (data) pasted_text = data;
            GlobalUnlock(hmem);
        }
        CloseClipboard();
    }
#else
    FILE* pipe = popen("xclip -selection clipboard -o", "r");
    if (pipe) {
        char buf[128];
        while (fgets(buf, sizeof(buf), pipe) != nullptr) { pasted_text += buf; }
        pclose(pipe);
    }
#endif

    if (pasted_text.empty()) return;

    m_clipboard.clear();
    std::string current_line_str;
    std::stringstream ss(pasted_text);
    while (std::getline(ss, current_line_str, '\n')) { m_clipboard.push_back(current_line_str); }

    if (buffer.selecting) { DeleteSelection(); }

    std::string remainder = buffer.current_line->text.substr(buffer.cursor_col - 1);
    buffer.current_line->text.erase(buffer.cursor_col - 1);
    buffer.current_line->text += m_clipboard.front();
    Line* last_line = buffer.current_line;
    if (m_clipboard.size() > 1) {
        for (size_t i = 1; i < m_clipboard.size(); ++i) {
            std::string line_to_insert = m_clipboard[i];
            if (i == m_clipboard.size() - 1) {
                buffer.cursor_col = line_to_insert.length() + 1;
                line_to_insert += remainder;
            }
            insertSemanticLine(buffer, buffer.current_line_num - 1);
            shiftBreakpoints(buffer, buffer.current_line_num, +1);
            insert_line_after(buffer, last_line, line_to_insert);
            last_line = last_line->next;
            buffer.current_line_num++;
            buffer.cursor_screen_y++;
        }
        buffer.current_line = last_line;
    } else {
        buffer.cursor_col = buffer.current_line->text.length() - remainder.length() + 1;
        buffer.current_line->text += remainder;
    }
    buffer.changed = true;
}

void TextEditor::CreateUndoPoint(EditorBuffer& buffer) {
    UndoRecord record;
    for(Line* p = buffer.document_head; p != nullptr; p = p->next) {
        record.lines.push_back(p->text);
    }
    record.cursor_line_num = buffer.current_line_num;
    record.cursor_col = buffer.cursor_col;

    int fv_linenum = 1;
    Line* p = buffer.document_head;
    while (p && p != buffer.first_visible_line) {
        p = p->next;
        fv_linenum++;
    }
    record.first_visible_line_num = fv_linenum;

    buffer.undo_stack.push_back(record);
    if (buffer.undo_stack.size() > 100) {
        buffer.undo_stack.erase(buffer.undo_stack.begin());
    }
    buffer.redo_stack.clear();
}

void TextEditor::HandleUndo() {
    if (currentBufferIdx() == -1 || currentBuffer().undo_stack.empty()) return;

    EditorBuffer& buffer = currentBuffer();

    UndoRecord redo_record;
    for(Line* p = buffer.document_head; p != nullptr; p = p->next) {
        redo_record.lines.push_back(p->text);
    }
    redo_record.cursor_line_num = buffer.current_line_num;
    redo_record.cursor_col = buffer.cursor_col;
    int fv_linenum = 1;
    Line* p = buffer.document_head;
    while (p && p != buffer.first_visible_line) {
        p = p->next;
        fv_linenum++;
    }
    redo_record.first_visible_line_num = fv_linenum;
    buffer.redo_stack.push_back(redo_record);

    UndoRecord undo_record = buffer.undo_stack.back();
    buffer.undo_stack.pop_back();
    RestoreStateFromRecord(buffer, undo_record);
}

void TextEditor::HandleRedo() {
    if (currentBufferIdx() == -1 || currentBuffer().redo_stack.empty()) return;

    EditorBuffer& buffer = currentBuffer();

    UndoRecord undo_record;
    for(Line* p = buffer.document_head; p != nullptr; p = p->next) {
        undo_record.lines.push_back(p->text);
    }
    undo_record.cursor_line_num = buffer.current_line_num;
    undo_record.cursor_col = buffer.cursor_col;
    int fv_linenum = 1;
    Line* p = buffer.document_head;
    while (p && p != buffer.first_visible_line) {
        p = p->next;
        fv_linenum++;
    }
    undo_record.first_visible_line_num = fv_linenum;
    buffer.undo_stack.push_back(undo_record);

    UndoRecord redo_record = buffer.redo_stack.back();
    buffer.redo_stack.pop_back();
    RestoreStateFromRecord(buffer, redo_record);
}

void TextEditor::RestoreStateFromRecord(EditorBuffer& buffer, const UndoRecord& record) {
    Line* p = buffer.document_head;
    while (p != nullptr) { Line* q = p; p = p->next; delete q; }
    buffer.document_head = nullptr;

    Line* current = nullptr;
    for(const auto& line_str : record.lines) {
        Line* new_line = new Line{line_str};
        if (buffer.document_head == nullptr) { buffer.document_head = current = new_line; }
        else { current->next = new_line; new_line->prev = current; current = new_line; }
    }
    if (buffer.document_head == nullptr) {
        buffer.document_head = new Line();
    }
    buffer.total_lines = record.lines.size();
    clearSemanticColors(buffer);  // document rebuilt - old line/col indices are invalid

    buffer.current_line_num = record.cursor_line_num;
    buffer.cursor_col = record.cursor_col;

    buffer.current_line = buffer.document_head;
    for (int i = 1; i < buffer.current_line_num; ++i) {
        if (buffer.current_line && buffer.current_line->next) {
            buffer.current_line = buffer.current_line->next;
        }
    }

    buffer.first_visible_line = buffer.document_head;
    for (int i = 1; i < record.first_visible_line_num; ++i) {
        if (buffer.first_visible_line && buffer.first_visible_line->next) {
            buffer.first_visible_line = buffer.first_visible_line->next;
        }
    }

    buffer.cursor_screen_y = m_text_area_start_y + (record.cursor_line_num - record.first_visible_line_num);

    update_cursor_and_scroll();

    buffer.changed = !buffer.matches_saved();
}

void TextEditor::GoToDefinition() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();

    // 0. Extract symbol name for the status bar display
    std::string symbol_name;
    if (buffer.current_line) {
        int col = buffer.cursor_col - 1;
        const std::string& text = buffer.current_line->text;
        if (col < (int)text.length()) {
            int start = col;
            while (start > 0 && (isalnum(text[start-1]) || text[start-1] == '_')) start--;
            int end = col;
            if (end < (int)text.length() && (isalnum(text[end]) || text[end] == '_'))
                while (end < (int)text.length() && (isalnum(text[end]) || text[end] == '_')) end++;
            if (end > start) symbol_name = text.substr(start, end - start);
        }
    }

    //  Fast path: check pre-built definition indices of all open buffers 
    // ClangHighlighter populates SemanticCache::definition_map for each buffer
    // after every open/save. If the symbol has a unique definition across those
    // maps, we can jump immediately without spawning a new clang parse.
    if (!symbol_name.empty()) {
        std::vector<SymbolDef> candidates;
        for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
            auto& b = m_bufferManager->getBuffer(i);
            if (!b.semantic_cache) continue;
            // Only trust the index when the buffer hasn't been edited since
            // the last parse (line numbers would be stale otherwise).
            if (b.changed) continue;
            std::unique_lock<std::mutex> lk(b.semantic_cache->mutex, std::try_to_lock);
            if (!lk.owns_lock()) continue;
            auto it = b.semantic_cache->definition_map.find(symbol_name);
            if (it == b.semantic_cache->definition_map.end()) continue;
            for (const auto& d : it->second) candidates.push_back(d);
        }

        // Deduplicate by (file, line) - the same header definition can appear
        // in the index of multiple open buffers.
        std::sort(candidates.begin(), candidates.end(),
                  [](const SymbolDef& a, const SymbolDef& b) {
                      return a.file != b.file ? a.file < b.file : a.line < b.line;
                  });
        candidates.erase(
            std::unique(candidates.begin(), candidates.end(),
                        [](const SymbolDef& a, const SymbolDef& b) {
                            return a.file == b.file && a.line == b.line;
                        }),
            candidates.end());

        if (candidates.size() == 1) {
            // Unambiguous - navigate instantly, no re-parse needed.
            const SymbolDef& hit = candidates.front();
            std::string full_path = get_full_path(hit.file);
            bool found_buf = false;
            for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
                if (get_full_path(m_bufferManager->getBuffer(i).filename) == full_path) {
                    SwitchToBuffer(i);
                    found_buf = true;
                    break;
                }
            }
            if (!found_buf) {
                m_bufferManager->addBuffer();
                currentBuffer().filename = hit.file;
                read_file(currentBuffer());
            }
            EditorBuffer& nb = currentBuffer();
            nb.current_line_num = hit.line;
            nb.cursor_col       = hit.col;
            nb.current_line     = nb.document_head;
            for (unsigned i = 1; i < hit.line; ++i) {
                if (nb.current_line->next) nb.current_line = nb.current_line->next;
                else break;
            }
            handleResize();
            return;
        }
        // Zero or multiple matches → fall through to full clang parse below.
    }

    auto show_status = [&](const std::string& msg, const std::string& bold_part, char spin) {
        int w = m_renderer->getWidth();
        int h = m_renderer->getHeight();
        m_renderer->drawText(0, h - 1, std::string(w, ' '), Renderer::CP_STATUS_BAR);
        std::string prefix = msg + " ";
        m_renderer->drawText(1, h - 1, prefix, Renderer::CP_STATUS_BAR);
        int cx = 1 + (int)prefix.length();
        m_renderer->drawText(cx, h - 1, bold_part, Renderer::CP_STATUS_BAR, A_BOLD);
        cx += (int)bold_part.length();
        m_renderer->drawText(cx, h - 1, std::string(" ") + spin + "  (Esc to cancel)",
                             Renderer::CP_STATUS_BAR);
        m_renderer->refresh();
    };

    // 1. Snapshot everything we need from the main thread before going async
    std::string abs_path = get_full_path(buffer.filename);
    CompilerSettings settings_snap = buffer.compiler_settings;
    int target_line = buffer.current_line_num;
    int target_col  = buffer.cursor_col;

    std::string content;
    content.reserve(static_cast<size_t>(buffer.total_lines) * 60);
    for (Line* l = buffer.document_head; l != nullptr; l = l->next)
        content += l->text + "\n";

    // 2. Result shared between the background thread and the main thread
    struct GtdResult {
        std::atomic<bool> done{false};
        bool found        = false;
        std::string def_file;
        unsigned    def_line = 0;
        unsigned    def_col  = 0;
        std::string error_msg;
    };
    auto result = std::make_shared<GtdResult>();

    // 3. Launch background thread - all slow I/O happens here
    BuildSystem* build = m_buildSystem.get();
    std::thread([result, abs_path, content, settings_snap, target_line, target_col, build]() mutable {
        // Fetch compiler flags (may run cguess.py via popen - that's fine in a thread)
        std::vector<std::string> args_str =
            build->getClangArguments(abs_path, settings_snap);
        std::vector<const char*> args;
        args.reserve(args_str.size());
        for (const auto& s : args_str) args.push_back(s.c_str());

        CXUnsavedFile uf;
        uf.Filename = abs_path.c_str();
        uf.Contents = content.c_str();
        uf.Length   = content.size();

        CXIndex index = clang_createIndex(0, 0);

        CXTranslationUnit tu = clang_parseTranslationUnit(
            index, abs_path.c_str(),
            args.data(), static_cast<int>(args.size()),
            &uf, 1,
            CXTranslationUnit_DetailedPreprocessingRecord |
            CXTranslationUnit_KeepGoing);

        if (!tu) {
            result->error_msg = "Failed to parse file.";
            result->done.store(true);
            clang_disposeIndex(index);
            return;
        }

        CXFile file = clang_getFile(tu, abs_path.c_str());
        if (!file) {
            result->error_msg = "Clang could not locate the file in the TU.";
            result->done.store(true);
            clang_disposeTranslationUnit(tu);
            clang_disposeIndex(index);
            return;
        }

        // Try the cursor at the exact column, then one column back
        auto try_get_cursor = [&](int col) {
            CXSourceLocation loc = clang_getLocation(tu, file, target_line, col);
            return clang_getCursor(tu, loc);
        };

        CXCursor cursor = try_get_cursor(target_col);
        CXCursorKind ck = clang_getCursorKind(cursor);
        if (clang_Cursor_isNull(cursor) || clang_isInvalid(ck) ||
            ck == CXCursor_NoDeclFound || ck == CXCursor_TranslationUnit) {
            if (target_col > 1)
                cursor = try_get_cursor(target_col - 1);
        }

        // Resolve reference → definition, with fallbacks
        CXCursor referenced = clang_getCursorReferenced(cursor);
        CXCursor definition = clang_getCursorDefinition(referenced);

        if (clang_Cursor_isNull(definition) || clang_isInvalid(clang_getCursorKind(definition)))
            definition = referenced;
        if (clang_Cursor_isNull(definition) || clang_isInvalid(clang_getCursorKind(definition)))
            definition = clang_getCursorDefinition(cursor);

        if (!clang_Cursor_isNull(definition) &&
            !clang_isInvalid(clang_getCursorKind(definition))) {
            CXSourceLocation defLoc = clang_getCursorLocation(definition);
            CXFile defFile;
            unsigned line, col, offset;
            clang_getSpellingLocation(defLoc, &defFile, &line, &col, &offset);

            if (defFile) {
                CXString fn = clang_getFileName(defFile);
                result->def_file = clang_getCString(fn);
                clang_disposeString(fn);
                result->def_line  = line;
                result->def_col   = col;
                result->found     = true;
            } else {
                result->error_msg = "Definition location not found.";
            }
        } else {
            result->error_msg = "Definition not found.";
        }

        clang_disposeTranslationUnit(tu);
        clang_disposeIndex(index);
        result->done.store(true);
    }).detach();

    // 4. Spin on the main thread while the background thread works.
    //    The main thread stays responsive: the spinner actually moves and
    //    the user can press Esc to cancel.
    const char spinner[] = {'|', '/', '-', '\\'};
    int spin_idx = 0;
    bool cancelled = false;

    show_status("Looking for definition of", symbol_name, spinner[spin_idx]);

    while (!result->done.load()) {
        // Poll with a short timeout so the spinner is smooth
        timeout(120);
        wint_t ch = ERR;
        wget_wch(stdscr, &ch);
        timeout(-1);

        if (ch == 27) { requeueAltKey(); cancelled = true; break; }

        spin_idx = (spin_idx + 1) % 4;
        show_status("Looking for definition of", symbol_name, spinner[spin_idx]);
    }

    if (cancelled) {
        // The background thread still runs to completion (we can't kill it),
        // but its result is discarded. The shared_ptr keeps the Result alive
        // until the thread finishes on its own.
        return;
    }

    // 5. Act on the result - all back on the main thread
    if (!result->error_msg.empty()) {
        msgwin(result->error_msg);
        return;
    }

    if (!result->found) {
        msgwin("Definition not found.");
        return;
    }

    std::string fullDefPath = get_full_path(result->def_file);
    bool found_buffer = false;
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        if (get_full_path(m_bufferManager->getBuffer(i).filename) == fullDefPath) {
            SwitchToBuffer(i);
            found_buffer = true;
            break;
        }
    }
    if (!found_buffer) {
        m_bufferManager->addBuffer();
        currentBuffer().filename = result->def_file;
        read_file(currentBuffer());
    }

    EditorBuffer& newBuffer = currentBuffer();
    newBuffer.current_line_num = result->def_line;
    newBuffer.cursor_col       = result->def_col;
    newBuffer.current_line     = newBuffer.document_head;
    for (unsigned i = 1; i < result->def_line; ++i) {
        if (newBuffer.current_line->next) newBuffer.current_line = newBuffer.current_line->next;
        else break;
    }

    handleResize();
}

//  Code completion (libclang)

void TextEditor::TriggerCompletion() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();
    if (buffer.read_only || !buffer.current_line) return;
    if (buffer.syntax_type != EditorBuffer::ST_C_CPP) return;
    if (m_config.syntax_highlight < 2 || !m_completion) return;   // clang mode only

    // Partial identifier immediately before the cursor (what we complete on).
    const std::string& line0 = buffer.current_line->text;
    int cur = buffer.cursor_col - 1;
    if (cur > (int)line0.size()) cur = (int)line0.size();
    if (cur < 0) cur = 0;
    int pstart = cur;
    while (pstart > 0 && (std::isalnum((unsigned char)line0[pstart - 1]) || line0[pstart - 1] == '_'))
        --pstart;
    const int prefix_start_col = pstart + 1;   // 1-based column where the word begins

    // Snapshot everything the worker thread needs.
    std::string abs_path = get_full_path(buffer.filename);
    CompilerSettings settings_snap = buffer.compiler_settings;
    int comp_line = buffer.current_line_num;
    int comp_col  = buffer.cursor_col;
    std::string content;
    content.reserve(static_cast<size_t>(buffer.total_lines) * 60);
    for (Line* l = buffer.document_head; l; l = l->next) content += l->text + "\n";

    struct CompResult { std::atomic<bool> done{false}; std::vector<CompletionItem> items; };
    auto result = std::make_shared<CompResult>();
    BuildSystem*      build  = m_buildSystem.get();
    CompletionEngine* engine = m_completion.get();

    std::thread([result, engine, build, abs_path, content, settings_snap, comp_line, comp_col]() mutable {
        std::vector<std::string> args =
            build ? build->getClangArguments(abs_path, settings_snap) : std::vector<std::string>{};
        result->items = engine->complete(abs_path, content, args, comp_line, comp_col);
        result->done.store(true);
    }).detach();

    // Stay responsive while the (possibly slow first) parse runs.
    auto show_spin = [&](char s) {
        int w = m_renderer->getWidth(), h = m_renderer->getHeight();
        m_renderer->drawText(0, h - 1, std::string(w, ' '), Renderer::CP_STATUS_BAR);
        m_renderer->drawText(1, h - 1, std::string("Completing... ") + s + "   (Esc to cancel)",
                             Renderer::CP_STATUS_BAR);
        m_renderer->refresh();
    };
    const char spin[] = { '|', '/', '-', '\\' };
    int si = 0; bool cancelled = false;
    show_spin(spin[0]);
    while (!result->done.load()) {
        timeout(80); wint_t ch = ERR; wget_wch(stdscr, &ch); timeout(-1);
        if (ch == 27) { requeueAltKey(); cancelled = true; break; }
        si = (si + 1) % 4; show_spin(spin[si]);
    }
    if (cancelled) { handleResize(); drawEditorState(); m_renderer->refresh(); return; }

    auto& items = result->items;
    if (items.empty()) {
        handleResize(); drawEditorState();
        int h = m_renderer->getHeight();
        m_renderer->drawText(1, h - 1, "No completions.", Renderer::CP_STATUS_BAR);
        m_renderer->refresh();
        return;
    }

    //  Interactive filtered popup
    int sel = 0, top = 0;
    const int MAX_ROWS = 10;
    std::vector<const CompletionItem*> filtered;

    auto currentWord = [&]() -> std::string {
        const std::string& ln = currentBuffer().current_line->text;
        int ps = prefix_start_col - 1, cc = currentBuffer().cursor_col - 1;
        if (ps < 0) ps = 0;
        if (cc > (int)ln.size()) cc = (int)ln.size();
        if (cc < ps) cc = ps;
        return ln.substr(ps, cc - ps);
    };
    auto refilter = [&]() {
        std::string w = currentWord();
        for (auto& c : w) c = (char)std::tolower((unsigned char)c);
        filtered.clear();
        for (auto& it : items) {
            if (w.empty()) { filtered.push_back(&it); continue; }
            if (it.insert.size() < w.size()) continue;
            bool ok = true;
            for (size_t k = 0; k < w.size(); ++k)
                if ((char)std::tolower((unsigned char)it.insert[k]) != w[k]) { ok = false; break; }
            if (ok) filtered.push_back(&it);
        }
        if (sel >= (int)filtered.size()) sel = (int)filtered.size() - 1;
        if (sel < 0) sel = 0;
        if (sel < top) top = sel;
        if (sel >= top + MAX_ROWS) top = sel - MAX_ROWS + 1;
        if (top < 0) top = 0;
    };
    refilter();
    if (filtered.empty()) { handleResize(); drawEditorState(); m_renderer->refresh(); return; }

    nodelay(stdscr, FALSE); timeout(-1);
    bool accept = false;
    ScrollBar bar;           // in the popup's last column, when the list is longer
    while (true) {
        drawEditorState();   // repaint editor (+ any chars typed while filtering)

        int rows = std::min((int)filtered.size(), MAX_ROWS);
        int width = 16;
        for (auto* it : filtered) width = std::max(width, (int)it->display.size());
        width = std::min(width, 52) + 2;

        int anchor_x = m_text_area_start_x + m_gutter_width +
                       (prefix_start_col - currentBuffer().horizontal_scroll_offset);
        int anchor_y = currentBuffer().cursor_screen_y + 1;
        if (anchor_x + width > m_renderer->getWidth()) anchor_x = m_renderer->getWidth() - width;
        if (anchor_x < 0) anchor_x = 0;
        if (anchor_y + rows > m_renderer->getHeight() - 1)
            anchor_y = currentBuffer().cursor_screen_y - rows;   // not enough room below → above
        if (anchor_y < m_text_area_start_y) anchor_y = m_text_area_start_y;

        m_renderer->drawShadow(anchor_x, anchor_y, width, rows);
        for (int i = 0; i < rows; ++i) {
            int idx = top + i;
            std::string disp = filtered[idx]->display;
            if ((int)disp.size() > width - 2) disp = disp.substr(0, width - 2);
            disp.resize(width - 2, ' ');
            int cp = (idx == sel) ? Renderer::CP_MENU_SELECTED : Renderer::CP_LIST_BOX;
            m_renderer->drawText(anchor_x, anchor_y + i, " " + disp + " ", cp);
        }
        bar.layout(anchor_x + width - 1, anchor_y, rows, true, (int)filtered.size(), rows, top);
        const bool has_bar = bar.needed() && rows >= 3;
        if (has_bar) bar.draw(*m_renderer, Renderer::CP_LIST_BOX);
        m_renderer->refresh();

        // Shows the list from `t` on, the selection kept in view.
        auto scrollTo = [&](int t) {
            top = std::clamp(t, 0, std::max(0, (int)filtered.size() - rows));
            sel = std::clamp(sel, top, top + rows - 1);
        };

        wint_t ch = m_renderer->getChar();
        if (ch == KEY_MOUSE) {
            // The scrollbar and the wheel scroll; a click on an item takes it,
            // a click anywhere else closes the list.
            MEVENT ev;
            if (getmouse(&ev) != OK) continue;
            const bool pos_rpt = (ev.bstate & REPORT_MOUSE_POSITION) != 0;
            const bool press   = (ev.bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED)) != 0 && !pos_rpt;
            const bool release = (ev.bstate & BUTTON1_RELEASED) != 0;
            const bool motion  = (ev.bstate & (BUTTON1_MOTION | REPORT_MOUSE_POSITION)) != 0;
            int t;
            if ((press || bar.dragging()) && has_bar && bar.mouse(ev.x, ev.y, press, motion, release, t)) {
                scrollTo(t);
                continue;
            }
            if (ev.bstate & (BUTTON4_PRESSED | BUTTON5_PRESSED)) {
                scrollTo(top + ((ev.bstate & BUTTON4_PRESSED) ? -3 : 3));
                continue;
            }
            if (!press) continue;
            if (ev.y >= anchor_y && ev.y < anchor_y + rows && ev.x >= anchor_x && ev.x < anchor_x + width) {
                sel = top + (ev.y - anchor_y);
                accept = true;
            }
            break;
        }
        if (ch == 27) { requeueAltKey(); break; }
        else if (ch == KEY_UP)    { if (sel > 0) { --sel; if (sel < top) top = sel; } }
        else if (ch == KEY_DOWN)  { if (sel < (int)filtered.size() - 1) { ++sel; if (sel >= top + MAX_ROWS) top = sel - MAX_ROWS + 1; } }
        else if (ch == KEY_PPAGE) { sel = std::max(0, sel - MAX_ROWS); if (sel < top) top = sel; }
        else if (ch == KEY_NPAGE) { sel = std::min((int)filtered.size() - 1, sel + MAX_ROWS); if (sel >= top + MAX_ROWS) top = sel - MAX_ROWS + 1; }
        else if (ch == KEY_ENTER || ch == 10 || ch == 13 || ch == '\t' || ch == 9) { accept = true; break; }
        else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
            if (currentBuffer().cursor_col > prefix_start_col) {
                std::string& ln = currentBuffer().current_line->text;
                int idx = currentBuffer().cursor_col - 2;
                if (idx >= 0 && idx < (int)ln.size()) {
                    ln.erase(idx, 1); currentBuffer().cursor_col--; currentBuffer().changed = true;
                }
                refilter();
                if (filtered.empty()) break;
            } else break;   // backspaced past the trigger point → dismiss
        }
        else if (ch < 128 && (std::isalnum((int)ch) || ch == '_')) {
            std::string& ln = currentBuffer().current_line->text;
            int idx = currentBuffer().cursor_col - 1;
            if (idx < 0) idx = 0;
            ln.insert(ln.begin() + std::min(idx, (int)ln.size()), (char)ch);
            currentBuffer().cursor_col++; currentBuffer().changed = true;
            refilter();
            if (filtered.empty()) break;
        }
        else break;   // any other key dismisses the popup
    }
    nodelay(stdscr, TRUE);

    if (accept && sel >= 0 && sel < (int)filtered.size()) {
        const std::string ins = filtered[sel]->insert;
        std::string& ln = currentBuffer().current_line->text;
        int ps = prefix_start_col - 1, cc = currentBuffer().cursor_col - 1;
        if (ps < 0) ps = 0;
        if (cc > (int)ln.size()) cc = (int)ln.size();
        if (cc < ps) cc = ps;
        ln.erase(ps, cc - ps);
        ln.insert(ps, ins);
        currentBuffer().cursor_col = ps + (int)ins.size() + 1;
        currentBuffer().changed = true;
    }
    handleResize(); drawEditorState(); m_renderer->refresh();
}

void TextEditor::GoToDiagnostic(bool forward) {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();
    if (!buffer.semantic_cache) { msgwin("No diagnostics."); return; }

    std::vector<std::pair<unsigned, unsigned>> pts;   // (line, col_start)
    {
        std::unique_lock<std::mutex> lk(buffer.semantic_cache->mutex);
        if (buffer.semantic_cache->diagnostics)
            for (const Diagnostic& d : *buffer.semantic_cache->diagnostics)
                pts.push_back({ d.line, d.col_start });
    }
    if (pts.empty()) { msgwin("No diagnostics."); return; }
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

    unsigned cl = (unsigned)buffer.current_line_num;
    unsigned cc = (unsigned)buffer.cursor_col;
    std::pair<unsigned, unsigned> target;
    bool found = false;
    if (forward) {
        for (const auto& p : pts)
            if (p.first > cl || (p.first == cl && p.second > cc)) { target = p; found = true; break; }
        if (!found) target = pts.front();   // wrap to the first
    } else {
        for (auto it = pts.rbegin(); it != pts.rend(); ++it)
            if (it->first < cl || (it->first == cl && it->second < cc)) { target = *it; found = true; break; }
        if (!found) target = pts.back();     // wrap to the last
    }

    buffer.current_line_num = (int)target.first;
    buffer.current_line = buffer.document_head;
    for (unsigned i = 1; i < target.first && buffer.current_line->next; ++i)
        buffer.current_line = buffer.current_line->next;
    int llen = (int)buffer.current_line->text.length();
    buffer.cursor_col = std::min<int>(std::max(1u, target.second), llen + 1);
    handleResize();   // scroll the target into view + repaint
}

//  Debugger integration (dbg::IDebugger - GDB today, MSVC later)

bool TextEditor::lineHasBreakpoint(const std::string& absfile, int line) const {
    auto it = m_breakpoints.find(absfile);
    return it != m_breakpoints.end() && it->second.count(line) > 0;
}

void TextEditor::ToggleBreakpoint() {
    if (refuseForProject(EditorAction::ACT_DEBUG_TOGGLE_BREAKPOINT)) return;
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buf = currentBuffer();
    if (buf.is_new_file) { msgwin("Save the file before setting breakpoints."); return; }
    std::string file = get_full_path(buf.filename);
    int line = buf.current_line_num;
    auto& lines = m_breakpoints[file];
    if (lines.count(line)) {
        lines.erase(line);
        if (m_debugging && m_debugger) m_debugger->removeBreakpoint(file, line);
    } else {
        lines.insert(line);
        if (m_debugging && m_debugger) m_debugger->addBreakpoint(file, line);
    }
    handleResize();   // a gutter may need to appear/disappear
}

bool TextEditor::startDebugSession() {
    if (currentBufferIdx() == -1) { msgwin("Nothing to debug."); return false; }

    // Build first, so we debug a fresh binary.
    CompilationResult result = runCompilationProcess(BuildView::OpenOnFailure);
    if (!result.success) {
        m_compile_output_visible = true;
        m_renderer->hideCursor();
        return false;
    }
    std::string exe = result.executable_name;
    if (exe.empty() || !std::filesystem::exists(exe)) {
        msgwin("Build succeeded but no executable was found to debug.");
        return false;
    }

    m_debugger = dbg::createDebugger();
    if (!m_debugger) { msgwin("No debugger backend is available on this platform."); return false; }

    std::string wd = std::filesystem::path(exe).parent_path().string();
    if (!m_debugger->load(exe, "", wd) || !m_debugger->isActive()) {
        msgwin(std::string("Could not start ") + m_debugger->name() +
               ".\nMake sure it is installed and on PATH.");
        m_debugger.reset();
        return false;
    }

    m_debugging     = true;
    m_debug_running = false;
    m_output_content.clear();
    for (auto& [file, lines] : m_breakpoints)
        for (int ln : lines) m_debugger->addBreakpoint(file, ln);
    handleResize();
    return true;
}

void TextEditor::DebugStartOrContinue() {
    if (m_debugging && m_debugger) { m_debugger->run(); return; }   // resume a stopped session
    if (refuseForProject(EditorAction::ACT_DEBUG_START)) return;

    // Turbo "Run/Go": with no breakpoints set, just run the program normally
    // (visible/interactive in the output pane). Only start the debugger when there
    // are breakpoints to stop at - otherwise gdb would run it invisibly to exit.
    bool any_bp = false;
    for (const auto& kv : m_breakpoints) if (!kv.second.empty()) { any_bp = true; break; }
    if (!any_bp) { compileAndRun(); return; }

    if (startDebugSession()) m_debugger->run();                     // start debugging
}

void TextEditor::DebugRunToCursor() {
    if (!m_debugging && refuseForProject(EditorAction::ACT_DEBUG_RUN_TO_CURSOR)) return;
    if (currentBufferIdx() == -1 || !currentBuffer().current_line) return;
    if (currentBuffer().is_new_file) { msgwin("Save the file before debugging."); return; }
    std::string file = get_full_path(currentBuffer().filename);
    int line = currentBuffer().current_line_num;
    if (!m_debugging) { if (!startDebugSession()) return; }
    m_debugger->runToCursor(file, line);
}

void TextEditor::DebugStepOver() { if (m_debugging && m_debugger) m_debugger->stepOver(); }
void TextEditor::DebugStepInto() { if (m_debugging && m_debugger) m_debugger->stepInto(); }
void TextEditor::DebugStepOut()  { if (m_debugging && m_debugger) m_debugger->stepOut(); }

void TextEditor::DebugStop() {
    if (m_debugger) { m_debugger->terminate(); m_debugger.reset(); }
    m_debugging      = false;
    m_debug_running  = false;
    m_dbg_editing    = false;
    m_debug_cur_file.clear();
    m_debug_cur_line = 0;
    m_debug_status   = "Debugging stopped.";
    if (m_debug_panel_focused) { m_debug_panel_focused = false; m_renderer->showCursor(); }
    handleResize();
}

void TextEditor::pollDebugEvents() {
    if (!m_debugger) return;
    dbg::Event e;
    bool exited = false;
    int  exit_code = 0;
    std::string status;
    while (m_debugger->pollEvent(e)) {
        switch (e.type) {
            case dbg::Event::Running:
                m_debug_running  = true;
                m_debug_cur_file.clear();
                m_debug_cur_line = 0;
                status = "Running...";
                break;
            case dbg::Event::Stopped: {
                m_debug_running  = false;
                m_debug_cur_file = e.file;
                m_debug_cur_line = e.line;
                if (!e.file.empty() && e.line > 0 && std::filesystem::exists(e.file))
                    openFileAtLine(e.file, e.line, 1);
                const char* r = (e.reason == dbg::StopReason::Breakpoint) ? "Breakpoint" :
                                (e.reason == dbg::StopReason::Step)       ? "Stepped"    :
                                (e.reason == dbg::StopReason::Signal)     ? "Signal"     : "Paused";
                status = std::string(r) + (e.func.empty() ? "" : " in " + e.func + "()");
                refreshDebugData();   // locals / call stack / watches for this stop
                break;
            }
            case dbg::Event::Exited:
                m_output_content += "\n--- Program exited (code " +
                                    std::to_string(e.exitCode) + ") ---\n";
                exit_code = e.exitCode;
                exited = true;
                break;
            case dbg::Event::Output:
                m_output_content += e.text;
                break;
            default: break;
        }
    }
    if (!status.empty()) m_debug_status = status;
    if (exited) {
        DebugStop();
        m_debug_status = "Program exited (code " + std::to_string(exit_code) + ")";
    }
}

void TextEditor::refreshDebugData() {
    if (!m_debugger || !m_debugging) return;
    m_debug_locals = m_debugger->locals();
    // gdb's quick listing leaves out the value of aggregates (structs, arrays,
    // classes); ask for those in full so the panel does not show "p =".
    for (auto& v : m_debug_locals)
        if (v.value.empty()) v.value = m_debugger->evaluate(v.name);
    m_debug_stack  = m_debugger->backtrace();
    for (auto& w : m_debug_watches) w.second = m_debugger->evaluate(w.first);
}

void TextEditor::AddWatch() {
    if (!m_debugging && refuseForProject(EditorAction::ACT_DEBUG_ADD_WATCH)) return;
    if (currentBufferIdx() == -1 || !currentBuffer().current_line) return;
    const std::string& t = currentBuffer().current_line->text;
    int c0 = currentBuffer().cursor_col - 1;
    std::string expr;
    // A selection on one line is taken as it is - "p->next", "a[i]", "obj.member";
    // otherwise the identifier under the cursor.
    const Line* cl = currentBuffer().current_line;
    if (currentBuffer().selecting && cl->selected && cl->selection_end_col > cl->selection_start_col &&
        (!cl->prev || !cl->prev->selected) && (!cl->next || !cl->next->selected)) {
        const int a = std::max(0, cl->selection_start_col - 1);
        const int b = std::min((int)t.size(), cl->selection_end_col - 1);
        if (b > a) expr = t.substr(a, b - a);
        expr.erase(0, expr.find_first_not_of(" \t"));
        expr.erase(expr.find_last_not_of(" \t") + 1);
    }
    if (expr.empty() && c0 >= 0 && c0 < (int)t.size() && (std::isalnum((unsigned char)t[c0]) || t[c0] == '_')) {
        int s = c0, e = c0;
        while (s > 0 && (std::isalnum((unsigned char)t[s - 1]) || t[s - 1] == '_')) --s;
        while (e < (int)t.size() && (std::isalnum((unsigned char)t[e]) || t[e] == '_')) ++e;
        expr = t.substr(s, e - s);
    }
    if (expr.empty()) { msgwin("Place the cursor on a variable, or select an expression, to watch it."); return; }

    for (size_t i = 0; i < m_debug_watches.size(); ++i)
        if (m_debug_watches[i].first == expr) {
            m_debug_watches.erase(m_debug_watches.begin() + i);
            m_debug_status = "Removed watch: " + expr;
            return;
        }
    std::string val = (m_debugging && m_debugger) ? m_debugger->evaluate(expr) : "";
    m_debug_watches.push_back({ expr, val });
    m_debug_status = "Watching: " + expr;
}

int TextEditor::debugSectionCount(int section) const {
    switch (section) {
        case 0: return (int)m_debug_locals.size();
        case 1: return (int)m_debug_watches.size() + 1;    // + the "Add watch" row
        case 2: return (int)m_debug_stack.size();
    }
    return 0;
}

// The panel docks on the right for the whole debug session, a third of the
// screen or so. Too narrow a screen gets no panel rather than an unusable one.
int TextEditor::debugPanelWidth() const {
    if (!m_debugging) return 0;
    const int w = m_renderer->getWidth();
    if (w < 70) return 0;
    return std::clamp(w * 3 / 8, 30, 50);
}

bool TextEditor::debugPanelLayout(int& x0, int& y0, int& Wp, int& Hp,
                                  int titleRow[3], int contentY[3], int contentH[3]) const {
    Wp = debugPanelWidth();
    if (Wp <= 0 || currentBufferIdx() == -1) return false;
    x0 = m_renderer->getWidth() - Wp;
    y0 = m_text_area_start_y - 1;                        // level with the editor's frame
    Hp = m_text_area_end_y - m_text_area_start_y + 3;
    if (Hp < 11) return false;                           // status + 3 usable sections

    // Inside the frame: the status line, then three sections of (nearly) equal
    // height, each starting with its title rule.
    int interior = Hp - 2 - 1;
    int base = interior / 3;
    int h[3] = { base, base, interior - 2 * base };
    int ry = y0 + 2;
    for (int k = 0; k < 3; ++k) {
        titleRow[k] = ry;
        contentY[k] = ry + 1;
        contentH[k] = h[k] - 1;
        ry += h[k];
    }
    return true;
}

void TextEditor::drawDebugPanel() {
    int x0, y0, Wp, Hp, tr[3], cy[3], chh[3];
    if (!debugPanelLayout(x0, y0, Wp, Hp, tr, cy, chh)) return;

    // Clamp cursors to current data (it changes on every stop).
    for (int sct = 0; sct < 3; ++sct) {
        int cnt = debugSectionCount(sct);
        if (m_dbg_cursor[sct] >= cnt) m_dbg_cursor[sct] = cnt - 1;
        if (m_dbg_cursor[sct] < 0)    m_dbg_cursor[sct] = 0;
        if (m_dbg_scroll[sct] > m_dbg_cursor[sct]) m_dbg_scroll[sct] = m_dbg_cursor[sct];
        if (m_dbg_cursor[sct] >= m_dbg_scroll[sct] + chh[sct])
            m_dbg_scroll[sct] = m_dbg_cursor[sct] - chh[sct] + 1;
        if (m_dbg_scroll[sct] < 0) m_dbg_scroll[sct] = 0;
    }

    // The frame, in the editor window's style: part of the layout, not a popup.
    m_renderer->drawBoxWithTitle(x0, y0, Wp, Hp, Renderer::CP_DIALOG_TITLE, Renderer::BoxStyle::DOUBLE,
                                 " Debug ", Renderer::CP_DIALOG_TITLE,
                                 m_debug_panel_focused ? A_BOLD : A_NORMAL);
    const int inner_w = Wp - 2;
    for (int r = 1; r < Hp - 1; ++r)
        m_renderer->drawText(x0 + 1, y0 + r, std::string(inner_w, ' '), Renderer::CP_DEFAULT_TEXT);

    // Status line: where the program is, or that it is running.
    {
        std::string st;
        if (m_debug_running) {
            st = " \xe2\x96\xb6 Running...";                                   // ▶
        } else if (m_debug_cur_line > 0) {
            std::string fn = m_debug_stack.empty() ? std::string() : m_debug_stack.front().func;
            st = " \xe2\x96\xa0 Stopped" + (fn.empty() ? std::string() : " in " + fn + "()") +
                 ", line " + std::to_string(m_debug_cur_line);                // ■
        } else {
            st = " \xe2\x96\xa0 Starting...";
        }
        if ((int)st.size() > inner_w) st = st.substr(0, inner_w - 3) + "...";
        m_renderer->drawText(x0 + 1, y0 + 1, st,
                             m_debug_running ? Renderer::CP_HIGHLIGHT : Renderer::CP_DIALOG_TITLE, A_BOLD);
    }

    const char* titles[3] = { "Locals", "Watch", "Call Stack" };
    // Values are shown dimmed while the program runs: they are from the last stop.
    const int item_attr = m_debug_running ? A_DIM : A_NORMAL;

    auto itemText = [&](int sct, int k) -> std::string {
        if (sct == 0) return m_debug_locals[k].name + " = " + m_debug_locals[k].value;
        if (sct == 1) {
            if (k == (int)m_debug_watches.size()) return "+ Add watch...";
            const auto& wv = m_debug_watches[k];
            return wv.first + " = " + (wv.second.empty() ? (m_debug_running ? "..." : "<n/a>") : wv.second);
        }
        std::string loc = m_debug_stack[k].func.empty() ? "??" : m_debug_stack[k].func;
        if (m_debug_stack[k].line > 0) loc += " :" + std::to_string(m_debug_stack[k].line);
        return loc;
    };

    for (int sct = 0; sct < 3; ++sct) {
        const bool secFocused = m_debug_panel_focused && m_dbg_section == sct;

        // Section rule "╟─ Locals ─────╢", joined to the frame.
        std::string rule = std::string("\xe2\x95\x9f\xe2\x94\x80 ") + titles[sct] + " ";
        int used = 3 + (int)std::string(titles[sct]).size() + 1;
        for (int k = used; k < Wp - 1; ++k) rule += "\xe2\x94\x80";
        rule += "\xe2\x95\xa2";
        m_renderer->drawText(x0, tr[sct], rule, Renderer::CP_DIALOG_TITLE);
        m_renderer->drawText(x0 + 3, tr[sct], titles[sct],
                             secFocused ? Renderer::CP_HIGHLIGHT : Renderer::CP_DIALOG_TITLE, A_BOLD);

        const int cnt  = debugSectionCount(sct);
        const int rows = chh[sct];
        if (cnt == 0) {
            m_renderer->drawText(x0 + 2, cy[sct], m_debug_cur_line > 0 ? "(none)" : "",
                                 Renderer::CP_DEFAULT_TEXT, A_DIM);
            continue;
        }
        const int top = m_dbg_scroll[sct];
        for (int r = 0; r < rows; ++r) {
            const int idx = top + r;
            if (idx >= cnt) break;
            const bool sel = secFocused && idx == m_dbg_cursor[sct];

            // The watch being typed: an input field in its row.
            if (sct == 1 && m_dbg_editing &&
                idx == (m_dbg_edit_index < 0 ? (int)m_debug_watches.size() : m_dbg_edit_index)) {
                std::string field = " " + m_dbg_edit_text;
                field.resize(inner_w, ' ');
                m_renderer->drawText(x0 + 1, cy[sct] + r, field.substr(0, inner_w), Renderer::CP_LIST_BOX);
                continue;
            }

            std::string txt = itemText(sct, idx);
            for (char& c : txt) if (c == '\n' || c == '\t' || c == '\r') c = ' ';
            std::string cell = " " + txt;
            if ((int)cell.size() > inner_w) cell = cell.substr(0, inner_w - 1) + "\xe2\x80\xa6";
            else cell.resize(inner_w, ' ');
            const bool add_row = (sct == 1 && idx == (int)m_debug_watches.size());
            const int  pair = sel ? Renderer::CP_HIGHLIGHT
                                  : add_row ? Renderer::CP_DIALOG_TITLE : Renderer::CP_DEFAULT_TEXT;
            m_renderer->drawText(x0 + 1, cy[sct] + r, cell, pair,
                                 sel ? A_BOLD : (add_row ? A_DIM : item_attr));
        }
        // A section longer than its rows: the scrollbar on the frame's edge
        // (just its arrows when the section is too short for a track).
        m_dbg_bar[sct].layout(x0 + Wp - 1, cy[sct], rows, true, cnt, rows, top);
        if (m_dbg_bar[sct].needed()) {
            if (rows >= 3) {
                m_dbg_bar[sct].draw(*m_renderer, Renderer::CP_DIALOG_TITLE);
            } else {
                m_renderer->drawText(x0 + Wp - 1, cy[sct], "\xe2\x96\xb2", Renderer::CP_DIALOG_TITLE, A_BOLD);
                m_renderer->drawText(x0 + Wp - 1, cy[sct] + rows - 1, "\xe2\x96\xbc", Renderer::CP_DIALOG_TITLE, A_BOLD);
            }
        }
    }

    // What the keys do in the focused section, on the bottom border.
    if (m_debug_panel_focused) {
        std::string hint;
        if (m_dbg_editing)            hint = " Enter=OK  Esc=Cancel ";
        else if (m_dbg_section == 0)  hint = " Ins=Watch  Enter=View ";
        else if (m_dbg_section == 1)  hint = " Enter=Edit  Del=Remove ";
        else                          hint = " Enter=Go to ";
        if ((int)hint.size() < Wp - 2)
            m_renderer->drawText(x0 + (Wp - (int)hint.size()) / 2, y0 + Hp - 1, hint, Renderer::CP_STATUS_BAR);
    }
}

void TextEditor::FocusDebugPanel() {
    if (!m_debugging && refuseForProject(EditorAction::ACT_DEBUG_FOCUS_PANEL)) return;
    if (!m_debugging) {
        msgwin("The debug panel is there during a debug session.");
        return;
    }
    if (m_dbg_editing) finishWatchEdit(false);
    m_debug_panel_focused = !m_debug_panel_focused;
    if (m_debug_panel_focused) m_renderer->hideCursor();
    else                       m_renderer->showCursor();
}

// Start typing a watch expression in the panel: a new one (index -1, on the
// "+ Add watch" row) or an existing one to change.
void TextEditor::startWatchEdit(int index) {
    m_debug_panel_focused = true;
    m_dbg_section     = 1;
    m_dbg_editing     = true;
    m_dbg_edit_index  = (index >= 0 && index < (int)m_debug_watches.size()) ? index : -1;
    m_dbg_edit_text   = m_dbg_edit_index >= 0 ? m_debug_watches[m_dbg_edit_index].first : std::string();
    m_dbg_edit_cursor = (int)m_dbg_edit_text.size();
    m_dbg_cursor[1]   = m_dbg_edit_index >= 0 ? m_dbg_edit_index : (int)m_debug_watches.size();
}

void TextEditor::finishWatchEdit(bool commit) {
    if (!m_dbg_editing) return;
    m_dbg_editing = false;
    if (!commit) return;

    std::string expr = m_dbg_edit_text;
    expr.erase(0, expr.find_first_not_of(" \t"));
    expr.erase(expr.find_last_not_of(" \t") + 1);
    // An edited watch emptied out is removed; an empty new one is nothing.
    if (expr.empty()) {
        if (m_dbg_edit_index >= 0 && m_dbg_edit_index < (int)m_debug_watches.size())
            m_debug_watches.erase(m_debug_watches.begin() + m_dbg_edit_index);
        return;
    }
    const std::string val = (m_debugger && !m_debug_running) ? m_debugger->evaluate(expr) : "";
    if (m_dbg_edit_index >= 0 && m_dbg_edit_index < (int)m_debug_watches.size()) {
        m_debug_watches[m_dbg_edit_index] = { expr, val };
    } else {
        m_debug_watches.push_back({ expr, val });
        m_dbg_cursor[1] = (int)m_debug_watches.size() - 1;
    }
}

void TextEditor::watchLocal(int index) {
    if (index < 0 || index >= (int)m_debug_locals.size()) return;
    const std::string& name = m_debug_locals[index].name;
    for (const auto& wv : m_debug_watches) if (wv.first == name) return;   // already watched
    m_debug_watches.push_back({ name, m_debug_locals[index].value });
    m_debug_status = "Watching: " + name;
}

bool TextEditor::promptLine(const std::string& label, std::string& out) {
    out.clear();
    int h = m_renderer->getHeight(), w = m_renderer->getWidth();
    nodelay(stdscr, FALSE); timeout(-1);
    bool ok = false;
    while (true) {
        std::string shown = " " + label + ": " + out;
        m_renderer->drawText(0, h - 1, std::string(w, ' '), Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->drawText(0, h - 1, shown.substr(0, std::max(0, w - 1)),
                             Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->setCursor(std::min((int)shown.size(), w - 1), h - 1);
        m_renderer->refresh();
        wint_t c = m_renderer->getChar();
        if (c == 27) { requeueAltKey(); break; }
        if (c == KEY_ENTER || c == 10 || c == 13) { ok = !out.empty(); break; }
        if (c == KEY_BACKSPACE || c == 127 || c == 8) { if (!out.empty()) out.pop_back(); continue; }
        if (c >= 32 && c < 127) out += (char)c;
    }
    nodelay(stdscr, TRUE);
    return ok;
}

void TextEditor::handleDebugPanelKey(wint_t ch) {
    if (ch == KEY_RESIZE) { handleResize(); return; }
    if (!m_debugging) { m_debug_panel_focused = false; m_dbg_editing = false; m_renderer->showCursor(); return; }

    // Typing a watch expression: the field has every key.
    if (m_dbg_editing) {
        std::string& t = m_dbg_edit_text;
        int& c = m_dbg_edit_cursor;
        if (ch == 27) {
            if (handleEscOrAlt()) return;
            finishWatchEdit(false);
        } else if (ch == KEY_ENTER || ch == 10 || ch == 13) finishWatchEdit(true);
        else if (ch == KEY_LEFT)  { if (c > 0) --c; }
        else if (ch == KEY_RIGHT) { if (c < (int)t.size()) ++c; }
        else if (ch == KEY_HOME)  c = 0;
        else if (ch == KEY_END)   c = (int)t.size();
        else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) { if (c > 0) t.erase(--c, 1); }
        else if (ch == KEY_DC)    { if (c < (int)t.size()) t.erase(c, 1); }
        else if (ch >= 32 && ch < 127) t.insert(t.begin() + c++, (char)ch);
        return;
    }

    // Debugger controls keep working while the panel has focus.
    switch (m_keyBindings->getAction(ch)) {
        case EditorAction::ACT_DEBUG_START:     DebugStartOrContinue(); return;
        case EditorAction::ACT_DEBUG_STEP_OVER: DebugStepOver(); return;
        case EditorAction::ACT_DEBUG_STEP_INTO: DebugStepInto(); return;
        case EditorAction::ACT_DEBUG_STEP_OUT:  DebugStepOut(); return;
        case EditorAction::ACT_DEBUG_RUN_TO_CURSOR: DebugRunToCursor(); return;
        case EditorAction::ACT_DEBUG_STOP:      DebugStop(); return;
        case EditorAction::ACT_DEBUG_FOCUS_PANEL:
            m_debug_panel_focused = false; m_renderer->showCursor(); return;
        default: break;
    }

    int x0, y0, Wp, Hp, tr[3], cy[3], chh[3];
    if (!debugPanelLayout(x0, y0, Wp, Hp, tr, cy, chh)) { m_debug_panel_focused = false; return; }

    int  sec = m_dbg_section;
    int  cnt = debugSectionCount(sec);
    int  vis = std::max(1, chh[sec]);
    int& cur = m_dbg_cursor[sec];
    int& top = m_dbg_scroll[sec];
    auto clamp = [&]() {
        if (cnt <= 0) { cur = 0; top = 0; return; }
        if (cur < 0) cur = 0;
        if (cur >= cnt) cur = cnt - 1;
        if (cur < top) top = cur;
        if (cur >= top + vis) top = cur - vis + 1;
        if (top < 0) top = 0;
    };

    switch (ch) {
        case 27:
            if (handleEscOrAlt()) return;
            m_debug_panel_focused = false; m_renderer->showCursor(); return;
        case '\t':              m_dbg_section = (m_dbg_section + 1) % 3; return;
        case KEY_BTAB:          m_dbg_section = (m_dbg_section + 2) % 3; return;
        case KEY_UP:    cur--;        clamp(); return;
        case KEY_DOWN:  cur++;        clamp(); return;
        case KEY_PPAGE: cur -= vis;   clamp(); return;
        case KEY_NPAGE: cur += vis;   clamp(); return;
        case KEY_HOME:  cur = 0;      clamp(); return;
        case KEY_END:   cur = cnt-1;  clamp(); return;
        case KEY_ENTER: case 10: case 13:
            if (sec == 2 && cur >= 0 && cur < (int)m_debug_stack.size()) {
                const dbg::Frame& f = m_debug_stack[cur];
                if (!f.file.empty() && f.line > 0 && std::filesystem::exists(f.file)) {
                    m_debug_panel_focused = false; m_renderer->showCursor();
                    openFileAtLine(f.file, f.line, 1);
                }
            } else if (sec == 1) {
                startWatchEdit(cur);                 // the "+ Add" row starts a new one
            } else if (sec == 0 && cur >= 0 && cur < (int)m_debug_locals.size()) {
                msgwin(m_debug_locals[cur].name + " =\n" + m_debug_locals[cur].value);
            }
            return;
        default: break;
    }

    // Locals: put the selected one on the watch list.
    if (sec == 0 && (ch == KEY_IC || ch == 'w' || ch == 'W')) { watchLocal(cur); return; }

    // Watch: add, remove - or just start typing on the "+ Add watch" row.
    if (sec == 1) {
        if (ch == KEY_IC || ch == '+') { startWatchEdit(-1); return; }
        if (ch == KEY_DC && cur < (int)m_debug_watches.size()) {
            m_debug_watches.erase(m_debug_watches.begin() + cur);
            cnt = debugSectionCount(1);
            clamp();
            return;
        }
        if (cur == (int)m_debug_watches.size() && ch > 32 && ch < 127) {
            startWatchEdit(-1);
            m_dbg_edit_text.assign(1, (char)ch);
            m_dbg_edit_cursor = 1;
            return;
        }
    }
}

// Mouse on the docked panel. A click focuses it and selects what is under the
// pointer; the "+ Add watch" row starts a new watch; a double click views a
// local / edits a watch / goes to a stack frame. The wheel scrolls a section.
// Shows a debug panel section from row `top` on; its highlight stays in view.
void TextEditor::debugPanelScrollTo(int sec, int top) {
    int x0, y0, Wp, Hp, tr[3], cy[3], chh[3];
    if (!debugPanelLayout(x0, y0, Wp, Hp, tr, cy, chh)) return;
    const int cnt = debugSectionCount(sec);
    int& t = m_dbg_scroll[sec];
    t = std::clamp(top, 0, std::max(0, cnt - chh[sec]));
    m_dbg_cursor[sec] = std::clamp(m_dbg_cursor[sec], t, std::max(t, t + chh[sec] - 1));
}

bool TextEditor::handleDebugPanelMouse(int mx, int my, bool is_press, bool is_dbl,
                                       bool scroll_up, bool scroll_dn) {
    int x0, y0, Wp, Hp, tr[3], cy[3], chh[3];
    if (!debugPanelLayout(x0, y0, Wp, Hp, tr, cy, chh)) return false;
    if (mx < x0 || my < y0 || my >= y0 + Hp) return false;

    // Which section, and which of its rows, is under the pointer.
    int sec = -1, row = -1;
    for (int k = 0; k < 3; ++k) {
        if (my == tr[k]) { sec = k; break; }
        if (my >= cy[k] && my < cy[k] + chh[k]) { sec = k; row = my - cy[k]; break; }
    }

    if (scroll_up || scroll_dn) {
        if (sec >= 0) debugPanelScrollTo(sec, m_dbg_scroll[sec] + (scroll_up ? -3 : 3));
        return true;
    }
    if (!(is_press || is_dbl)) return true;

    // A section's scrollbar (a thumb drag continues in handleMouseEvent).
    if (sec >= 0 && row >= 0 && m_dbg_bar[sec].needed() && m_dbg_bar[sec].length >= 3) {
        int top;
        if (m_dbg_bar[sec].mouse(mx, my, true, false, false, top)) {
            debugPanelScrollTo(sec, top);
            return true;
        }
    }

    if (m_dbg_editing) finishWatchEdit(true);
    m_debug_panel_focused = true;
    m_renderer->hideCursor();
    if (sec < 0) return true;
    m_dbg_section = sec;
    if (row < 0) return true;

    const int idx = m_dbg_scroll[sec] + row;
    if (idx >= debugSectionCount(sec)) return true;
    m_dbg_cursor[sec] = idx;

    const auto now = std::chrono::steady_clock::now();
    const bool dbl = is_dbl || (mx == m_dbg_last_click_x && my == m_dbg_last_click_y &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - m_dbg_last_click_time).count() < 400);
    m_dbg_last_click_time = now;
    m_dbg_last_click_x = mx;
    m_dbg_last_click_y = my;

    if (sec == 1 && idx == (int)m_debug_watches.size()) { startWatchEdit(-1); return true; }
    if (!dbl) return true;
    if (sec == 0)      msgwin(m_debug_locals[idx].name + " =\n" + m_debug_locals[idx].value);
    else if (sec == 1) startWatchEdit(idx);
    else {
        const dbg::Frame& f = m_debug_stack[idx];
        if (!f.file.empty() && f.line > 0 && std::filesystem::exists(f.file)) {
            m_debug_panel_focused = false; m_renderer->showCursor();
            openFileAtLine(f.file, f.line, 1);
        }
    }
    return true;
}


void TextEditor::GoToNextWord() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();

    // If at end of line, jump to start of next line
    const std::string* text = &buffer.current_line->text;
    int pos = buffer.cursor_col - 1;
    int len = (int)text->length();

    if (pos >= len) {
        if (buffer.current_line->next) {
            buffer.current_line = buffer.current_line->next;
            buffer.current_line_num++;
            buffer.cursor_screen_y++;
            buffer.cursor_col = 1;
        }
        return;
    }

    unsigned char c = (unsigned char)(*text)[pos];
    if (isWordChar(c)) {
        // Skip identifier chars
        while (pos < len && isWordChar((unsigned char)(*text)[pos])) pos++;
    } else if (!std::isspace(c)) {
        // Skip a run of punctuation
        while (pos < len && !isWordChar((unsigned char)(*text)[pos]) &&
               !std::isspace((unsigned char)(*text)[pos])) pos++;
    }
    // Skip trailing whitespace so cursor lands on the next token
    while (pos < len && std::isspace((unsigned char)(*text)[pos])) pos++;

    buffer.cursor_col = pos + 1;
}

void TextEditor::GoToPreviousWord() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();

    // If at start of line, jump to end of previous line
    int pos = buffer.cursor_col - 2;   // 0-based index of char left of cursor
    if (pos < 0) {
        if (buffer.current_line->prev) {
            buffer.current_line = buffer.current_line->prev;
            buffer.current_line_num--;
            buffer.cursor_screen_y--;
            buffer.cursor_col = (int)buffer.current_line->text.length() + 1;
        }
        return;
    }

    const std::string& text = buffer.current_line->text;

    // Skip whitespace to the left
    while (pos >= 0 && std::isspace((unsigned char)text[pos])) pos--;

    if (pos < 0) { buffer.cursor_col = 1; return; }

    if (isWordChar((unsigned char)text[pos])) {
        // Skip identifier chars backward
        while (pos >= 0 && isWordChar((unsigned char)text[pos])) pos--;
    } else {
        // Skip punctuation run backward
        while (pos >= 0 && !isWordChar((unsigned char)text[pos]) &&
               !std::isspace((unsigned char)text[pos])) pos--;
    }

    buffer.cursor_col = pos + 2;   // +1 for 0→1 based, +1 to step past the separator
}

void TextEditor::GoToNextParagraph() {
    if (currentBufferIdx() == -1 || !currentBuffer().current_line->next) return;
    EditorBuffer& buffer = currentBuffer();
    Line* p = buffer.current_line;
    bool found_text_after_cursor = false;
    while(p->next) {
        if (!p->text.empty()) { found_text_after_cursor = true; }
        if (found_text_after_cursor && p->text.empty()) { break; }
        p = p->next; buffer.cursor_screen_y++; buffer.current_line_num++;
    }
    while(p->next && p->text.empty()) {
        p = p->next; buffer.cursor_screen_y++; buffer.current_line_num++;
    }
    buffer.current_line = p;
    buffer.cursor_col = 1;
}

void TextEditor::GoToPreviousParagraph() {
    if (currentBufferIdx() == -1 || !currentBuffer().current_line->prev) return;
    EditorBuffer& buffer = currentBuffer();
    Line* p = buffer.current_line;
    bool found_text_before_cursor = false;
    while(p->prev) {
        if (!p->text.empty()) { found_text_before_cursor = true; }
        if (p->prev && found_text_before_cursor && p->prev->text.empty()) {
            p = p->prev; buffer.cursor_screen_y--; buffer.current_line_num--;
            break;
        }
        p = p->prev; buffer.cursor_screen_y--; buffer.current_line_num--;
    }
    buffer.current_line = p;
    buffer.cursor_col = 1;
}

void TextEditor::handleSmartBlockClose(wint_t closing_char) {
    EditorBuffer& buffer = currentBuffer();

    char open_char;
    switch (closing_char) {
    case ')': open_char = '('; break;
    case ']': open_char = '['; break;
    case '}': open_char = '{'; break;
    default: return; // Should not happen
    }

    int nesting_level = 0;
    Line* search_line = buffer.current_line;
    int search_col = buffer.cursor_col - 1;

    while (search_line != nullptr) {
        const std::string& line_text = search_line->text;
        for (int i = search_col; i >= 0; --i) {
            if (i < (int)line_text.length()) {
                if (line_text[i] == (char)closing_char) {
                    nesting_level++;
                } else if (line_text[i] == (char)open_char) {
                    nesting_level--;
                    if (nesting_level < 0) {
                        // Found the matching brace
                        size_t indent_pos = search_line->text.find_first_not_of(" \t");
                        std::string indent_str = (indent_pos != std::string::npos) ? search_line->text.substr(0, indent_pos) : "";

                        // Check if the current line is only whitespace
                        size_t current_line_char_pos = buffer.current_line->text.find_first_not_of(" \t");
                        if (current_line_char_pos == std::string::npos) {
                            buffer.current_line->text = indent_str + wchar_to_utf8(closing_char);
                            buffer.cursor_col = indent_str.length() + 2;
                        } else {
                            // Line is not empty, just insert the character
                            buffer.current_line->text.insert(buffer.cursor_col - 1, wchar_to_utf8(closing_char));
                            buffer.cursor_col++;
                        }
                        buffer.changed = true;

                        // Flash the matching opener so the user sees the pairing
                        m_flash_match_line = search_line;
                        m_flash_match_col  = i + 1;   // convert 0-based index → 1-based col
                        m_flash_start      = std::chrono::steady_clock::now();
                        return;
                    }
                }
            }
        }
        search_line = search_line->prev;
        if (search_line) {
            search_col = search_line->text.length() - 1;
        }
    }

    // No matching brace found, just insert the character normally
    buffer.current_line->text.insert(buffer.cursor_col - 1, wchar_to_utf8(closing_char));
    buffer.cursor_col++;
    buffer.changed = true;
}


void TextEditor::process_key(wint_t ch) {
    ch = normalizeFunctionKey(ch);

    // When no buffer is open, only global (buffer-independent) actions fire.
    if (currentBufferIdx() == -1) {
        switch (m_keyBindings->getAction(ch)) {
            case EditorAction::ACT_NEW:          DoNew();              return;
            case EditorAction::ACT_NEW_PROJECT:  CreateNewProject();   return;
            case EditorAction::ACT_OPEN_PROJECT: OpenProject();        return;
            case EditorAction::ACT_OPEN:         selectfile();         return;
            case EditorAction::ACT_EXIT:         TryExit();            return;
            case EditorAction::ACT_TOGGLE_PROJECT_PANEL: ToggleProjectPanel(); return;
            case EditorAction::ACT_RESIZE_PROJECT_PANEL: StartPanelResize();   return;
            case EditorAction::ACT_FIND_IN_FILES:        FindInFiles();        return;
            case EditorAction::ACT_QUICK_OPEN:           QuickOpen();          return;
            case EditorAction::ACT_CLOSE_PROJECT:        CloseProject();       return;
            case EditorAction::ACT_SETTINGS:     EditorSettingsDialog(); return;
            case EditorAction::ACT_COMPILER:     ChooseCompilerDialog(); return;
            // A project builds without any of its files open.
            case EditorAction::ACT_COMPILE:
                if (!m_project.name.empty()) compileOnly();
                return;
            case EditorAction::ACT_HELP:         showHelpDialog();     return;
            case EditorAction::ACT_ABOUT:        AboutBox();           return;
            default: break;
        }
        // Fall through so that global hotkeys (Ctrl+N, F10, ESC/Alt…) below still fire.
    }

    if (currentBufferIdx() != -1) {
        EditorAction action = m_keyBindings->getAction(ch);
        if (action != EditorAction::ACT_UNKNOWN) {
            switch (action) {
                case EditorAction::ACT_NEW:          DoNew(); return;
                case EditorAction::ACT_NEW_PROJECT:  CreateNewProject(); return;
                case EditorAction::ACT_OPEN_PROJECT: OpenProject(); return;
                case EditorAction::ACT_OPEN:         selectfile(); return;
                case EditorAction::ACT_SAVE: if (currentBuffer().is_new_file) SaveFileBrowser(); else write_file(currentBuffer()); return;
                case EditorAction::ACT_SAVE_AS: SaveFileBrowser(); return;
                case EditorAction::ACT_EXIT: TryExit(); return;
                case EditorAction::ACT_UNDO: if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; } HandleUndo(); return;
                case EditorAction::ACT_REDO: if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; } HandleRedo(); return;
                case EditorAction::ACT_CUT: if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; } HandleCut(); return;
                case EditorAction::ACT_COPY: HandleCopy(); return;
                case EditorAction::ACT_PASTE: if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; } HandlePaste(); return;
                case EditorAction::ACT_FIND: ActivateSearch(); return;
                case EditorAction::ACT_REPLACE: if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; } ActivateReplace(); return;
                case EditorAction::ACT_GOTO_LINE: GoToLineDialog(); return;
                case EditorAction::ACT_GO_TO_DEFINITION: GoToDefinition(); return;
                case EditorAction::ACT_AUTOCOMPLETE:     TriggerCompletion(); return;
                case EditorAction::ACT_NEXT_DIAGNOSTIC:  GoToDiagnostic(true);  return;
                case EditorAction::ACT_PREV_DIAGNOSTIC:  GoToDiagnostic(false); return;
                case EditorAction::ACT_DEBUG_TOGGLE_BREAKPOINT: ToggleBreakpoint();   return;
                case EditorAction::ACT_DEBUG_START:      DebugStartOrContinue(); return;
                case EditorAction::ACT_DEBUG_STEP_OVER:  DebugStepOver();  return;
                case EditorAction::ACT_DEBUG_STEP_INTO:  DebugStepInto();  return;
                case EditorAction::ACT_DEBUG_STEP_OUT:   DebugStepOut();   return;
                case EditorAction::ACT_DEBUG_STOP:       DebugStop();      return;
                case EditorAction::ACT_DEBUG_ADD_WATCH:  AddWatch();       return;
                case EditorAction::ACT_DEBUG_RUN_TO_CURSOR: DebugRunToCursor(); return;
                case EditorAction::ACT_DEBUG_FOCUS_PANEL: FocusDebugPanel();  return;
                case EditorAction::ACT_FIND_REFERENCES:  findAllReferences(); return;
                case EditorAction::ACT_FIND_IN_FILES:    FindInFiles(); return;
                case EditorAction::ACT_SHOW_IN_PROJECT_PANEL: ShowFileInProjectPanel(); return;
                case EditorAction::ACT_QUICK_OPEN:       QuickOpen(); return;
                case EditorAction::ACT_GO_TO_SYMBOL:     GoToSymbol(); return;
                case EditorAction::ACT_COMPILE: compileOnly(); return;
                case EditorAction::ACT_RUN: compileAndRun(); return;
                case EditorAction::ACT_TOGGLE_OUTPUT:
                    m_output_screen_visible = !m_output_screen_visible;
                    if (!m_output_screen_visible) handleResize();
                    return;
                case EditorAction::ACT_NEXT_BUFFER: NextWindow(); return;
                case EditorAction::ACT_PREV_BUFFER: PreviousWindow(); return;
                case EditorAction::ACT_CLOSE_BUFFER: CloseWindow(); return;
                case EditorAction::ACT_SETTINGS: EditorSettingsDialog(); return;
                case EditorAction::ACT_COMPILER: ChooseCompilerDialog(); return;
                case EditorAction::ACT_HELP: showHelpDialog(); return;
                case EditorAction::ACT_ABOUT: AboutBox(); return;
                case EditorAction::ACT_TOGGLE_COMMENT: if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; } handleToggleComment(); return;
                case EditorAction::ACT_DELETE: {
                    if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; }
                    CreateUndoPoint(currentBuffer());
                    EditorBuffer& buf = currentBuffer();
                    if (buf.selecting) {
                        DeleteSelection();
                    } else if (buf.cursor_col <= (int)buf.current_line->text.length()) {
                        buf.current_line->text.erase(buf.cursor_col - 1, 1); buf.changed = true;
                    } else if (buf.current_line->next) {
                        Line* to_delete = buf.current_line->next;
                        buf.current_line->text += to_delete->text;
                        buf.current_line->next = to_delete->next;
                        if (to_delete->next) to_delete->next->prev = buf.current_line;
                        delete to_delete; buf.changed = true;
                        removeSemanticLine(buf, buf.current_line_num);
                        shiftBreakpoints(buf, buf.current_line_num, -1);
                    }
                    return;
                }
                case EditorAction::ACT_TOGGLE_PROJECT_PANEL: ToggleProjectPanel(); return;
                case EditorAction::ACT_RESIZE_PROJECT_PANEL: StartPanelResize();   return;
                case EditorAction::ACT_CLOSE_PROJECT:        CloseProject(); return;
                default: break;
            }
        }
    }

    if (m_search_mode) {
        switch(ch) {
        case 27: // ESC key
            DeactivateSearch();
            break;
        case KEY_ENTER: case 10: case 13:
            PerformSearch(true);
            break;
        case KEY_BACKSPACE: case 127: case 8:
            if (!m_search_term.empty()) {
                m_search_term.pop_back();
                if (m_search_term.length() <= 2) ClearSelection();
                m_search_match_total = m_search_match_current = 0;
            }
            break;
        default:
            if (ch > 31 && ch < KEY_MIN) {
                m_search_term += wchar_to_utf8(ch);
                if (m_search_term.length() > 2) {
                    PerformSearch(false);
                }
            }
            break;
        }
        return;
    }

    // Handle global hotkeys first
    switch(ch) {
    case 14: DoNew(); return; // Ctrl+N
    case 15: selectfile(); return; // Ctrl+O
    case 19: // Ctrl+S
        if (currentBufferIdx() != -1) {
            if (currentBuffer().is_new_file) { SaveFileBrowser(); } else { write_file(currentBuffer()); }
        }
        return;
    case KEY_CTRL_F: ActivateSearch(); return;
    case KEY_CTRL_R: ActivateReplace(); return;
    case KEY_F(9): compileAndRun(); return;
    case KEY_F(9+12): compileOnly(); return; // Shift+F9
    case KEY_F(5):
        m_output_screen_visible = !m_output_screen_visible;
        if (!m_output_screen_visible) {
            handleResize();
        }
        return;
    case 31: // Ctrl+/ (ASCII Unit Separator), a common mapping for this key combo
        handleToggleComment();
        return;
    }

    if (ch == KEY_F(10)) { ActivateMenuBar(1); return; }
    if (ch == 27) { // ESC key
        // A lone Escape clears the selection; ESC with something right behind
        // it is Alt+<key> or an escape sequence ncurses did not decode (Ctrl+
        // Insert on some terminals) and is handled as one, selection or not -
        // otherwise its remaining bytes would be typed into the buffer.
        wint_t next_ch = readAltFollower();
        if (next_ch != (wint_t)ERR) HandleAltKey(next_ch);
        else if (currentBufferIdx() != -1 && currentBuffer().selecting) ClearSelection();
        return;
    }
    // NOTE: we deliberately do NOT treat bytes 128-255 as 8-bit "Meta+key" here.
    // That legacy encoding collides with Latin-1/UTF-8 code points: e.g. ø=0xF8
    // would be read as Alt+x (exit), æ=0xE6 as Alt+f, å=0xE5 as Alt+e, ö=0xF6 as
    // Alt+v - breaking Norwegian/German/etc. keyboards. Alt is delivered via the
    // ESC-prefix path above (and push_alt() in the SDL build), so these code points
    // fall through to normal character insertion below.

    if (currentBufferIdx() == -1) return;

    if (ch == 3) { HandleCopy(); return; } if (ch == 24) { HandleCut(); return; } if (ch == 22) { HandlePaste(); return; }

    if ( (ch > 31 && ch < KEY_MIN) || ch == KEY_ENTER || ch == 10 || ch == 13 || ch == KEY_BACKSPACE || ch == 127 || ch == 8 || ch == 9 || ch == KEY_DC ) {
        if (currentBuffer().read_only) {
            msgwin("Buffer is Read-Only.");
            return;
        }
        CreateUndoPoint(currentBuffer());
    }

    EditorBuffer& buffer = currentBuffer();
    bool should_delete_selection = buffer.selecting;
    switch(ch) {
    case KEY_SR: case KEY_SF: case KEY_SLEFT: case KEY_SRIGHT: case KEY_SHOME: case KEY_SEND:
    case KEY_SPREVIOUS: case KEY_SNEXT:
    case KEY_SHIFT_CTRL_LEFT: case KEY_SHIFT_CTRL_RIGHT: case KEY_SHIFT_CTRL_UP: case KEY_SHIFT_CTRL_DOWN:
    case KEY_DC:  // Del handles its own selection deletion below
        should_delete_selection = false; break;
    case KEY_UP: case KEY_DOWN: case KEY_LEFT: case KEY_RIGHT: case KEY_HOME: case KEY_END:
    case KEY_PPAGE: case KEY_NPAGE:
    case KEY_CTRL_LEFT: case KEY_CTRL_RIGHT: case KEY_CTRL_UP: case KEY_CTRL_DOWN:
        ClearSelection(); should_delete_selection = false; break;
    }
    if(should_delete_selection) DeleteSelection();

    switch(ch) {
    case KEY_F(2): if (buffer.is_new_file) { SaveFileBrowser(); } else { write_file(buffer); } break;
    case KEY_F(3): selectfile(); break;
    case KEY_F(1): ActivateMenuBar(9); break;   // Help menu (now id 9)
    case KEY_F(6): NextWindow(); break;
    case KEY_F(18): PreviousWindow(); break;
    case KEY_CTRL_W: CloseWindow(); break;
    case KEY_UP: if (buffer.current_line->prev) { buffer.cursor_screen_y--; buffer.current_line = buffer.current_line->prev; buffer.current_line_num--; } break;
    case KEY_DOWN: if (buffer.current_line->next) { buffer.cursor_screen_y++; buffer.current_line = buffer.current_line->next; buffer.current_line_num++; } break;
    case KEY_LEFT: if (buffer.cursor_col > 1) { buffer.cursor_col--; while (buffer.cursor_col > 1 && utf8IsCont((unsigned char)buffer.current_line->text[buffer.cursor_col - 1])) buffer.cursor_col--; } else if (buffer.current_line->prev) { buffer.cursor_screen_y--; buffer.current_line = buffer.current_line->prev; buffer.current_line_num--; buffer.cursor_col = buffer.current_line->text.length() + 1; } break;
    case KEY_RIGHT: if (buffer.cursor_col <= (int)buffer.current_line->text.length()) { buffer.cursor_col += utf8Len((unsigned char)buffer.current_line->text[buffer.cursor_col - 1]); if (buffer.cursor_col > (int)buffer.current_line->text.length() + 1) buffer.cursor_col = (int)buffer.current_line->text.length() + 1; } else if (buffer.current_line->next) { buffer.cursor_screen_y++; buffer.current_line = buffer.current_line->next; buffer.current_line_num++; buffer.cursor_col = 1; } break;
    case KEY_HOME: buffer.cursor_col = 1; break;
    case KEY_END: buffer.cursor_col = buffer.current_line->text.length() + 1; break;
    case KEY_PPAGE: { int h = m_text_area_end_y - m_text_area_start_y + 1; for(int i=0;i<h && buffer.current_line->prev; ++i) {buffer.cursor_screen_y--; buffer.current_line=buffer.current_line->prev; buffer.current_line_num--;} } break;
    case KEY_NPAGE: { int h = m_text_area_end_y - m_text_area_start_y + 1; for(int i=0;i<h && buffer.current_line->next; ++i) {buffer.cursor_screen_y++; buffer.current_line=buffer.current_line->next; buffer.current_line_num++;} } break;
    case KEY_CTRL_LEFT: GoToPreviousWord(); break;
    case KEY_CTRL_RIGHT: GoToNextWord(); break;
    case KEY_CTRL_UP: GoToPreviousParagraph(); break;
    case KEY_CTRL_DOWN: GoToNextParagraph(); break;

    case KEY_SR: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } if (buffer.current_line->prev) { buffer.cursor_screen_y--; buffer.current_line = buffer.current_line->prev; buffer.current_line_num--; } UpdateSelection(); break;
    case KEY_SF: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } if (buffer.current_line->next) { buffer.cursor_screen_y++; buffer.current_line = buffer.current_line->next; buffer.current_line_num++; } UpdateSelection(); break;
    case KEY_SLEFT: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } if (buffer.cursor_col > 1) { buffer.cursor_col--; while (buffer.cursor_col > 1 && utf8IsCont((unsigned char)buffer.current_line->text[buffer.cursor_col - 1])) buffer.cursor_col--; } else if (buffer.current_line->prev) { buffer.cursor_screen_y--; buffer.current_line = buffer.current_line->prev; buffer.current_line_num--; buffer.cursor_col = buffer.current_line->text.length() + 1; } UpdateSelection(); break;
    case KEY_SRIGHT: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } if (buffer.cursor_col <= (int)buffer.current_line->text.length()) { buffer.cursor_col += utf8Len((unsigned char)buffer.current_line->text[buffer.cursor_col - 1]); if (buffer.cursor_col > (int)buffer.current_line->text.length() + 1) buffer.cursor_col = (int)buffer.current_line->text.length() + 1; } else if (buffer.current_line->next) { buffer.cursor_screen_y++; buffer.current_line = buffer.current_line->next; buffer.current_line_num++; buffer.cursor_col = 1; } UpdateSelection(); break;
    case KEY_SHOME: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } buffer.cursor_col = 1; UpdateSelection(); break;
    case KEY_SEND: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } buffer.cursor_col = buffer.current_line->text.length() + 1; UpdateSelection(); break;
    case KEY_SPREVIOUS: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } { int h = m_text_area_end_y - m_text_area_start_y + 1; for(int i=0;i<h && buffer.current_line->prev; ++i) {buffer.cursor_screen_y--; buffer.current_line=buffer.current_line->prev; buffer.current_line_num--;} } UpdateSelection(); break;
    case KEY_SNEXT: if (!buffer.selecting) { buffer.selecting = true; buffer.selection_anchor_line = buffer.current_line; buffer.selection_anchor_col = buffer.cursor_col; buffer.selection_anchor_linenum = buffer.current_line_num; } { int h = m_text_area_end_y - m_text_area_start_y + 1; for(int i=0;i<h && buffer.current_line->next; ++i) {buffer.cursor_screen_y++; buffer.current_line=buffer.current_line->next; buffer.current_line_num++;} } UpdateSelection(); break;
    case KEY_SHIFT_CTRL_LEFT:  StartSelectionIfNeeded(); GoToPreviousWord();      UpdateSelection(); break;
    case KEY_SHIFT_CTRL_RIGHT: StartSelectionIfNeeded(); GoToNextWord();          UpdateSelection(); break;
    case KEY_SHIFT_CTRL_UP:    StartSelectionIfNeeded(); GoToPreviousParagraph(); UpdateSelection(); break;
    case KEY_SHIFT_CTRL_DOWN:  StartSelectionIfNeeded(); GoToNextParagraph();     UpdateSelection(); break;
    case 9: { // Tab key
        const std::string& line_text = buffer.current_line->text;
        int cursor_idx = buffer.cursor_col - 1;

        size_t first_char_pos = line_text.find_first_not_of(" \t");

        if (first_char_pos != std::string::npos && cursor_idx < (int)first_char_pos)
        {
            buffer.cursor_col = first_char_pos + 1;
        }
        else
        {
            if (cursor_idx > (int)line_text.length()) {
                cursor_idx = line_text.length();
            }

            if (m_config.use_tab_character) {
                buffer.current_line->text.insert(cursor_idx, 1, '\t');
                buffer.cursor_col += 1;
            } else {
                buffer.current_line->text.insert(cursor_idx,
                    std::string(m_config.indentation_width, ' '));
                buffer.cursor_col += m_config.indentation_width;
            }
            buffer.changed = true;
        }
        break;
    }

    case KEY_ENTER: case 10: case 13: {
        std::string remainder = (buffer.cursor_col <= (int)buffer.current_line->text.length()) ? buffer.current_line->text.substr(buffer.cursor_col - 1) : "";
        if (buffer.cursor_col <= (int)buffer.current_line->text.length()) {
            buffer.current_line->text.erase(buffer.cursor_col - 1);
        }

        std::string indent_str;

        if (m_config.smart_indentation) {
            const std::string& prev_line_text = buffer.current_line->text;

            size_t indent_end_pos = prev_line_text.find_first_not_of(" \t");
            if (indent_end_pos != std::string::npos) {
                indent_str = prev_line_text.substr(0, indent_end_pos);
            } else {
                indent_str = prev_line_text;
            }

            std::string effective_line = prev_line_text;
            size_t comment_pos = effective_line.find("//");
            if (comment_pos != std::string::npos) {
                effective_line = effective_line.substr(0, comment_pos);
            }

            size_t last_char_pos = effective_line.find_last_not_of(" \t");
            if (last_char_pos != std::string::npos && effective_line[last_char_pos] == '{') {
                indent_str += m_config.use_tab_character
                                ? std::string(1, '\t')
                                : std::string(m_config.indentation_width, ' ');
            }
        }

        std::string new_line_text = indent_str + remainder;
        int new_cursor_col = indent_str.length() + 1;

        insertSemanticLine(buffer, buffer.current_line_num - 1);
        shiftBreakpoints(buffer, buffer.current_line_num, +1);
        insert_line_after(buffer, buffer.current_line, new_line_text);

        buffer.cursor_screen_y++;
        buffer.current_line = buffer.current_line->next;
        buffer.current_line_num++;
        buffer.cursor_col = new_cursor_col;
        buffer.horizontal_scroll_offset = 1;
        break;
    }

    case KEY_BACKSPACE: case 127: case 8:
        if (buffer.cursor_col > 1) { int from = buffer.cursor_col - 2; while (from > 0 && utf8IsCont((unsigned char)buffer.current_line->text[from])) --from; buffer.current_line->text.erase(from, (buffer.cursor_col - 1) - from); buffer.cursor_col = from + 1; buffer.changed = true; }
        else if (buffer.current_line->prev) {
            Line* to_delete = buffer.current_line; buffer.cursor_col = buffer.current_line->prev->text.length() + 1;
            buffer.current_line->prev->text += buffer.current_line->text; buffer.cursor_screen_y--; buffer.current_line = buffer.current_line->prev; buffer.current_line_num--;
            buffer.current_line->next = to_delete->next; if (to_delete->next) to_delete->next->prev = buffer.current_line;
            delete to_delete; buffer.changed = true;
            removeSemanticLine(buffer, buffer.current_line_num);  // removed line was at current_line_num (now decremented)
            shiftBreakpoints(buffer, buffer.current_line_num, -1);
        }
        break;
    case KEY_DC:
        if (buffer.selecting) {
            DeleteSelection();
        } else if (buffer.cursor_col <= (int)buffer.current_line->text.length()) {
            int del = utf8Len((unsigned char)buffer.current_line->text[buffer.cursor_col - 1]);
            if (buffer.cursor_col - 1 + del > (int)buffer.current_line->text.length()) del = 1;
            buffer.current_line->text.erase(buffer.cursor_col - 1, del); buffer.changed = true;
        } else if (buffer.current_line->next) {
            Line* to_delete = buffer.current_line->next; buffer.current_line->text += to_delete->text;
            buffer.current_line->next = to_delete->next; if(to_delete->next) to_delete->next->prev = buffer.current_line;
            delete to_delete; buffer.changed = true;
            removeSemanticLine(buffer, buffer.current_line_num);  // next line (0-based = current_line_num) was deleted
            shiftBreakpoints(buffer, buffer.current_line_num, -1);
        }
        break;
    case KEY_IC: buffer.insert_mode = !buffer.insert_mode; break;

    default:
        if (ch > 31 && ch < KEY_MIN) {
            if (buffer.selecting) {
                DeleteSelection();
            }
            // Check for smart brace closing
            if (ch == ')' || ch == ']' || ch == '}') {
                handleSmartBlockClose(ch);
            } else {
                // Standard character insertion (UTF-8 aware)
                std::string utf8_char = wchar_to_utf8(ch);
                std::string& t = currentBuffer().current_line->text;
                int idx = currentBuffer().cursor_col - 1;
                if (currentBuffer().insert_mode) {
                    t.insert(idx, utf8_char);
                } else {
                    if (idx < (int)t.length()) {
                        int existing = utf8Len((unsigned char)t[idx]);
                        if (idx + existing > (int)t.length()) existing = 1;
                        t.replace(idx, existing, utf8_char);
                    } else {
                        t += utf8_char;
                    }
                }
                currentBuffer().cursor_col += (int)utf8_char.length();
                currentBuffer().changed = true;

                // Auto-trigger completion right after a member-access operator
                // (".", "->", "::"). TriggerCompletion() itself no-ops unless this
                // is a C/C++ buffer with clang highlighting enabled.
                const std::string& tl = currentBuffer().current_line->text;
                int cc = currentBuffer().cursor_col;   // 1-based, just past the char
                char before = (cc >= 3) ? tl[cc - 3] : '\0';   // char before the operator
                bool trig = !m_batch_input && (
                    // "." after an identifier or expression end - but not a number (3.14)
                    (ch == '.' && (std::isalpha((unsigned char)before) || before == '_' ||
                                   before == ')' || before == ']')) ||
                    (ch == '>' && before == '-') ||
                    (ch == ':' && before == ':'));
                if (trig) TriggerCompletion();
            }
        }
        break;
    }
}


//  Project helpers 



void TextEditor::CreateNewProject()
{
    // Ensure library cache is populated, waiting if the background scan is still running
    if (!m_libs_cached) {
        if (m_lib_future.valid()) {
            int w = m_renderer->getWidth(), h = m_renderer->getHeight();
            const std::string wait_msg = " Waiting for library scan... ";
            m_renderer->drawText((w - (int)wait_msg.size()) / 2, h - 1,
                                 wait_msg, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            m_renderer->refresh();
            m_cached_libs = m_lib_future.get();
        }
        m_libs_cached = true;
    }

    ProjectTemplate temp;
    temp.name         = "MyNewProject";
    temp.build_system = 0;        // CMake
    temp.cpp_standard = "c++17";

    char cwd_buf[1024];
    if (getcwd(cwd_buf, sizeof(cwd_buf)))
        temp.path = cwd_buf;

    if (!NewProjectDialog::show(*m_renderer, temp, m_cached_libs))
        return;   // user cancelled

    std::filesystem::path root(temp.path);
    root /= temp.name;

    try {
        //  Directory 
        if (temp.create_project_dir) {
            if (std::filesystem::exists(root)) {
                if (msgwin_yesno("Directory already exists. Overwrite contents?",
                                 root.string()) != 1)
                    return;
            } else {
                std::filesystem::create_directories(root);
            }
        } else {
            if (!std::filesystem::exists(temp.path)) {
                msgwin("Directory does not exist: " + temp.path);
                return;
            }

            root = temp.path;
        }

        //  Source file (main.cpp, optional) 
        const std::string bs_key = kBuildSystemKeys[temp.build_system];
        const bool watcom = bs_key == "watcom";
        const std::filesystem::path srcFile = root / "main.cpp";
        if (temp.create_main) {
            std::ofstream s(srcFile);
            if (watcom) {
                // stdio works with every Watcom target, including 16-bit DOS
                s << "#include <stdio.h>\n\n"
                  << "int main( void )\n"
                  << "{\n"
                  << "    printf( \"Hello, " << temp.name << "!\\n\" );\n"
                  << "    return 0;\n"
                  << "}\n";
            } else {
                s << "#include <iostream>\n\n"
                  << "int main() {\n"
                  << "    std::cout << \"Hello, " << temp.name << "!\" << std::endl;\n"
                  << "    return 0;\n"
                  << "}\n";
            }
        }

        //  Project model - the single source of truth the build file is
        //  rendered from (see regenerateBuildFile / the templates/ engine).
        m_project              = GediProject{};
        m_project.name         = temp.name;
        m_project.root         = root.string();
        m_project.build_system = bs_key;
        m_project.watcom_platform = temp.watcom_platform;
        m_project.cpp_standard = temp.cpp_standard;
        m_project.compiler_settings.cpp_standard = temp.cpp_standard;
        if (temp.create_main) {
            ProjectTarget t{temp.name, {"main.cpp"} };
            m_project.targets.push_back(t);
        }
        m_project.libraries    = temp.selected_libraries;
        m_project.save();

        //  Build file - rendered from the shared cmake/make/meson templates.
        regenerateBuildFile();
        std::filesystem::path buildFile = root / m_project.buildFile();

        //  Git init (optional)
        if (temp.init_git) {
            // Windows: through the no-window shell. std::system() hands the
            // command to cmd.exe, and a Windows-subsystem process has no
            // console of its own to lend it, so Windows would put a visible
            // one on screen for as long as git takes to run.
#ifdef _WIN32
            auto t = gedi_shell("git -C \"" + root.string() + "\" init -q 2>NUL");
#else
            std::string cmd = "git -C \"" + root.string() + "\" init -q 2>/dev/null";
            auto t = std::system(cmd.c_str());
#endif
            (void)t;

            std::ofstream gi(root / ".gitignore");
            if (watcom) {
                gi << "*.obj\n*.exe\n*.lib\n*.map\n*.err\n";
                if (!*m_project.watcomPlatform().exe_ext)       // Linux: no extension
                    gi << temp.name << "\n";
            } else if (temp.build_system == 0) {
                gi << "build/\n.cache/\nCMakeFiles/\nCMakeCache.txt\n"
                      "cmake_install.cmake\ncompile_commands.json\n*.cmake\n";
            } else if (temp.build_system == 1) {
                gi << "*.o\n" << temp.name << "\n";
            } else {
                gi << "builddir/\n.ninja_deps\n.ninja_log\nbuild.ninja\n";
            }
        }

        //  Open source + build file in the editor
        if (temp.create_main) {
            m_bufferManager->addBuffer();
            currentBuffer().filename = srcFile.string();
            read_file(currentBuffer());
        }

        m_bufferManager->addBuffer();
        currentBuffer().filename = buildFile.string();
        read_file(currentBuffer());

        handleResize();

    } catch (const std::exception& e) {
        msgwin("Error creating project: " + std::string(e.what()));
    }
}

void TextEditor::OpenProject()
{
    std::string path = FileBrowser::open(*m_renderer, "Open Project", {
        {"Projects, CMake & Makefiles", "*.gproj;CMakeLists.txt;Makefile;makefile;GNUmakefile;*.mk;*.mak"},
        {"Project Files (*.gproj)",     "*.gproj"},
        {"CMake (CMakeLists.txt)",      "CMakeLists.txt"},
        {"Makefiles",                   "Makefile;makefile;GNUmakefile;*.mk;*.mak;*.make"},
        {"All Files (*)",               ""},
    });
    if (path.empty()) return;

    const bool is_gproj = path.size() >= 6 && path.substr(path.size() - 6) == ".gproj";
    if (!is_gproj) {
        if (CMakeImporter::looksLikeCMakeLists(path)) { ImportCMakeProject(path); return; }
        if (MakefileImporter::looksLikeMakefile(path) ||
            msgwin_yesno("Import this file as a Makefile project?", path) == 1)
            ImportMakefileProject(path);
        return;
    }

    GediProject proj;
    if (!GediProject::load(path, proj)) {
        msgwin("Failed to load project file.");
        return;
    }
    m_project = std::move(proj);
    activateLoadedProject();
}

void TextEditor::activateLoadedProject()
{
    namespace fs = std::filesystem;

    auto openFile = [&](const std::string& full) {
        for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i)
            if (m_bufferManager->getBuffer(i).filename == full) return;
        if (!fs::exists(full)) return;
        m_bufferManager->addBuffer();
        currentBuffer().filename = full;
        read_file(currentBuffer());
    };

    // Buffers that were already open pick up the project's include paths
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i)
        applyProjectCodeModel(m_bufferManager->getBuffer(i));

    if (m_project.hasExternalBuildFile()) {
        // Imported projects can be large: open just the makefile and show the
        // project panel to browse the rest.
        openFile((fs::path(m_project.root) / m_project.build_file).lexically_normal().string());
        m_project_panel_open    = true;
        m_project_panel_focused = true;
        m_project_panel_cursor  = 0;
        m_project_panel_scroll  = 0;
        handleResize();
        return;
    }

    // Open every tracked source file (from targets)
    for (const auto& tgt : m_project.targets)
        for (const auto& src : tgt.sources)
            openFile((fs::path(m_project.root) / src).lexically_normal().string());

    // Open the build file
    const std::string build_filename = m_project.buildFile();
    if (build_filename != "unknown")
        openFile((fs::path(m_project.root) / build_filename).lexically_normal().string());

    handleResize();
}

void TextEditor::ImportCMakeProject(const std::string& cmakelists_in, bool parent_settled)
{
    namespace fs = std::filesystem;

    std::string cmakelists = cmakelists_in;

    // A CMakeLists.txt from a subdirectory of a larger project cannot be
    // configured on its own: it has no project() of its own and leans on what
    // the top-level file sets up, so CMake stops with "no project() command is
    // present". Offer the top-level one before spending a configure on finding
    // that out.
    if (!parent_settled && !CMakeImporter::isTopLevel(cmakelists)) {
        const std::string root = CMakeImporter::findRootCMakeLists(cmakelists);
        if (!root.empty()) {
            const int ans = msgwin_yesno(
                "This CMakeLists.txt is part of a larger project and cannot be\n"
                "built on its own. Open the top-level one instead?", root);
            if (ans < 0) return;                       // Esc: not now
            if (ans == 1) cmakelists = root;
        } else {
            const int ans = msgwin_yesno(
                "This CMakeLists.txt has no project() of its own, so CMake cannot\n"
                "build it alone. Look for the top-level CMakeLists.txt?",
                fs::path(cmakelists).parent_path().string());
            if (ans < 0) return;
            if (ans == 1) {
                const std::string picked = FileBrowser::open(*m_renderer,
                    "Top-level CMakeLists.txt",
                    {{"CMake (CMakeLists.txt)", "CMakeLists.txt"}, {"All Files (*)", ""}},
                    fs::path(cmakelists).parent_path().string());
                if (picked.empty()) return;
                cmakelists = picked;
            }
        }
        parent_settled = true;
    }

    // Where to configure. CMake needs a build directory of its own and will not
    // use the source tree, so this is asked rather than assumed - but <root>/build
    // is what nearly everyone wants, so it is one keypress.
    std::string build_dir = CMakeImporter::defaultBuildDir(cmakelists);
    const int answer = msgwin_yesno("Configure CMake in this build directory?", build_dir);
    if (answer < 0) return;                       // Esc: not now
    if (answer != 1) {
        build_dir = FileBrowser::selectDirectory(*m_renderer);
        if (build_dir.empty()) return;
    }

    {
        int w = m_renderer->getWidth(), h = m_renderer->getHeight();
        const std::string wait_msg = " Configuring CMake... ";
        m_renderer->drawText((w - (int)wait_msg.size()) / 2, h - 1,
                             wait_msg, Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->refresh();
    }

    CMakeImportResult res = CMakeImporter::import(cmakelists, build_dir);
    if (!res.ok) {
        // Configure failed. If this file is part of a larger project after all,
        // the top-level one is the thing to try - CMake's own complaint about a
        // missing project() is only one of the ways this shows up.
        const std::string root = CMakeImporter::findRootCMakeLists(cmakelists);
        if (!root.empty() && root != cmakelists) {
            if (msgwin_yesno("CMake could not configure this directory. It belongs to a\n"
                             "larger project - try its top-level CMakeLists.txt?", root) == 1) {
                ImportCMakeProject(root, /*parent_settled=*/true);
                return;
            }
        }
        std::string msg = "Could not import this CMake project:\n" + res.error;
        // The configure log is where the real reason lives; the tail of it is
        // the part that says what went wrong.
        if (!res.cmake_output.empty() && res.error.find("CMake said:") == std::string::npos) {
            std::string tail = res.cmake_output;
            if (tail.size() > 600) tail = "..." + tail.substr(tail.size() - 600);
            msg += "\n\nCMake said:\n" + tail;
        }
        msgwin(msg);
        return;
    }

    //  Summary
    GediProject& proj = res.project;
    std::string summary = "Imported '" + proj.name + "' from CMake:\n";
    const size_t max_listed = 8;
    for (size_t i = 0; i < proj.targets.size() && i < max_listed; ++i) {
        const auto& t = proj.targets[i];
        summary += "  " + t.name + " [" + t.abbr() + "] - " +
                   std::to_string(t.sources.size()) + " file(s)\n";
    }
    if (proj.targets.size() > max_listed)
        summary += "  ... and " + std::to_string(proj.targets.size() - max_listed) + " more target(s)\n";
    summary += std::to_string(res.source_count) + " source/header file(s) in total.";
    if (!proj.include_dirs.empty())
        summary += "\n" + std::to_string(proj.include_dirs.size()) +
                   " include dir(s) used for code navigation.";
    if (!res.sources_json.empty())
        summary += "\n\nThe file list CMake reported is in\n" + res.sources_json;
    if (!res.warnings.empty()) {
        summary += "\n\nNotes:";
        for (size_t i = 0; i < res.warnings.size() && i < 4; ++i)
            summary += "\n- " + res.warnings[i];
        if (res.warnings.size() > 4)
            summary += "\n- (" + std::to_string(res.warnings.size() - 4) + " more)";
    }
    summary += "\n\nCMakeLists.txt stays in charge of the build;\ngedi runs 'cmake' but never rewrites it.";
    msgwin(summary);

    //  Offer to save a .gproj next to the CMakeLists.txt, so the project opens
    //  straight away next time instead of configuring again.
    const std::string gproj = proj.projectFilePath();
    bool save = msgwin_yesno("Save this project as a .gproj file?", gproj) == 1;
    std::error_code ec;
    if (save && fs::exists(gproj, ec) &&
        msgwin_yesno("Project file already exists. Overwrite?", gproj) != 1)
        save = false;
    if (save && !proj.save())
        msgwin("Could not write " + gproj);

    m_project = std::move(proj);
    activateLoadedProject();
}

void TextEditor::ImportMakefileProject(const std::string& makefile)
{
    namespace fs = std::filesystem;

    {
        int w = m_renderer->getWidth(), h = m_renderer->getHeight();
        const std::string wait_msg = " Reading makefiles... ";
        m_renderer->drawText((w - (int)wait_msg.size()) / 2, h - 1,
                             wait_msg, Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->refresh();
    }

    MakefileImportResult res = MakefileImporter::import(makefile);
    if (!res.ok) {
        msgwin("Could not import makefile:\n" + res.error);
        return;
    }

    //  Summary 
    GediProject& proj = res.project;
    const bool wmake = proj.make_tool == "wmake";
    std::string summary = "Imported '" + proj.name + "' from " +
                          std::to_string(1 + proj.aux_build_files.size()) +
                          (wmake ? " Open Watcom makefile(s):\n" : " makefile(s):\n");
    const size_t max_listed = 8;
    for (size_t i = 0; i < proj.targets.size() && i < max_listed; ++i) {
        const auto& t = proj.targets[i];
        summary += "  " + t.name + " [" + t.abbr() + "] - " +
                   std::to_string(t.sources.size()) + " file(s)\n";
    }
    if (proj.targets.size() > max_listed)
        summary += "  ... and " + std::to_string(proj.targets.size() - max_listed) + " more target(s)\n";
    summary += std::to_string(res.source_count) + " source/header file(s) in total.";
    if (!proj.include_dirs.empty())
        summary += "\n" + std::to_string(proj.include_dirs.size()) + " include dir(s) used for code navigation.";
    if (!res.warnings.empty()) {
        summary += "\n\nNotes:";
        for (size_t i = 0; i < res.warnings.size() && i < 4; ++i)
            summary += "\n- " + res.warnings[i];
        if (res.warnings.size() > 4)
            summary += "\n- (" + std::to_string(res.warnings.size() - 4) + " more)";
    }
    summary += "\n\nThe makefile stays in charge of the build;\ngedi runs '" +
               std::string(wmake ? "wmake" : "make") + "' but never rewrites it.";
    msgwin(summary);

    //  Offer to save a .gproj next to the makefile 
    const std::string gproj = proj.projectFilePath();
    bool save = msgwin_yesno("Save this project as a .gproj file?", gproj) == 1;
    if (save && fs::exists(gproj) &&
        msgwin_yesno("Project file already exists. Overwrite?", gproj) != 1)
        save = false;
    if (save && !proj.save())
        msgwin("Could not write " + gproj);

    m_project = std::move(proj);
    activateLoadedProject();
}

std::string TextEditor::unavailableReason(EditorAction action) const
{
    const bool watcom = m_project.usesWmake();
    switch (action) {
    case EditorAction::ACT_COMPILE_OPTIONS:
        if (m_project.hasExternalBuildFile())
            return "Compiler options for this project are set in its makefile (" +
                   m_project.build_file + "), which gedi builds with unchanged.";
        if (watcom)
            return "Open Watcom projects take their compiler options from their makefile "
                   "(CXXFLAGS, SYSTEM, MODEL), which gedi generates from the project's platform.";
        break;
    case EditorAction::ACT_PROJECT_PROPERTIES:
        // gedi-generated Watcom projects keep Properties (targets, build system);
        // for an imported Watcom makefile they have nothing to act on.
        if (watcom && m_project.hasExternalBuildFile())
            return "Project properties (build system, C++ standard, libraries) "
                   "don't apply to an Open Watcom project: its makefile defines the whole build.";
        break;
    case EditorAction::ACT_RUN:
    case EditorAction::ACT_DEBUG_START:
    case EditorAction::ACT_DEBUG_RUN_TO_CURSOR:
    case EditorAction::ACT_DEBUG_STEP_OVER:
    case EditorAction::ACT_DEBUG_STEP_INTO:
    case EditorAction::ACT_DEBUG_STEP_OUT:
    case EditorAction::ACT_DEBUG_TOGGLE_BREAKPOINT:
    case EditorAction::ACT_DEBUG_ADD_WATCH:
    case EditorAction::ACT_DEBUG_FOCUS_PANEL:
        if (watcom && !m_project.watcomRunsOnHost()) {
            std::string compile_key = m_keyBindings->getLabel(EditorAction::ACT_COMPILE);
            const std::string what = m_project.hasExternalBuildFile()
                ? std::string("this imported Open Watcom makefile builds for a platform gedi can't tell")
                : std::string("this project builds ") + m_project.watcomPlatform().label + " programs";
            return "Running and debugging aren't available here: " + what +
                   ", which gedi's debugger (gdb) can't run on this computer.\n\n"
                   "Use Build > Compile" + (compile_key.empty() ? "" : " (" + compile_key + ")") +
                   " to build with wmake" +
                   (m_project.hasExternalBuildFile() ? std::string(".")
                    : std::string(", or switch the platform to ") +
                      kWatcomPlatforms[watcomPlatformIndex(kWatcomHostPlatform)].label +
                      " in Project > Properties.");
        }
        if (!watcom && m_buildSystem) {
            // What the configured compiler's definition says its programs can do.
            const compilers::Definition& def = m_buildSystem->definition();
            std::string compile_key = m_keyBindings->getLabel(EditorAction::ACT_COMPILE);
            const std::string compile_hint = "Use Build > Compile" +
                (compile_key.empty() ? "" : " (" + compile_key + ")") + " to build them.";
            if (!def.runs_on_host)
                return "Programs built by " + def.name + " run on another machine, so gedi "
                       "can't run or debug them here.\n\n" + compile_hint;
            if (!def.debuggable && action != EditorAction::ACT_RUN)
                return "gedi's debugger can't debug programs built by " + def.name +
                       ". Build > Run runs them without it.";
        }
        break;
    default:
        break;
    }
    return "";
}

bool TextEditor::refuseForProject(EditorAction action)
{
    const std::string why = unavailableReason(action);
    if (why.empty()) return false;
    msgwin(why);
    return true;
}

void TextEditor::applyProjectCodeModel(EditorBuffer& buffer)
{
    namespace fs = std::filesystem;
    if (!m_project.hasExternalBuildFile() || buffer.filename.empty()) return;
    const std::string flags = m_project.codeModelFlags();

    // Only files that belong to the project: tracked sources, or anything below the root.
    std::error_code ec;
    const fs::path abs = fs::absolute(buffer.filename, ec).lexically_normal();
    const fs::path root = fs::path(m_project.root).lexically_normal();
    bool belongs = false;
    const std::string rel = abs.lexically_relative(root).generic_string();
    if (!rel.empty() && rel.rfind("..", 0) != 0) belongs = true;
    for (size_t t = 0; !belongs && t < m_project.targets.size(); ++t)
        for (const auto& s : m_project.targets[t].sources)
            if ((root / s).lexically_normal() == abs) { belongs = true; break; }
    if (!belongs) return;

    buffer.compiler_settings.cpp_standard = m_project.compiler_settings.cpp_standard;
    // Into the configured compiler's optional flags, where getClangArguments
    // picks up include directories and macros.
    std::string& of =
        buffer.compiler_settings.compilers[m_buildSystem->definition().settings_id].optional_flags;
    if (!flags.empty() && of.find(flags) == std::string::npos)
        of += (of.empty() ? "" : " ") + flags;
}



void TextEditor::CloseProject()
{
    if (m_project.name.empty()) return;

    if (msgwin_yesno("Close project '" + m_project.name + "'?",
                     "Open files will remain in the editor.") != 1)
        return;

    m_project = GediProject{};

    if (m_project_panel_open) {
        m_project_panel_open    = false;
        m_project_panel_focused = false;
        m_renderer->showCursor();
        handleResize();
    }
}

bool TextEditor::AddFileToProject(int target_idx, const std::string& start_dir,
                                  int* added_target, std::string* added_rel)
{
    namespace fs = std::filesystem;

    if (m_project.name.empty()) {
        msgwin("No project loaded. Create or open a project first.");
        return false;
    }

    AddFileInfo info;
    info.is_new   = true;
    info.filepath = (start_dir.empty() ? m_project.root : start_dir) + "/newfile.cpp";

    if (!AddFileDialog::show(*m_renderer, m_project.root, info))
        return false;

    if (info.filepath.empty()) return false;

    try {
        if (info.is_new) {
            if (fs::exists(info.filepath)) {
                if (msgwin_yesno("File already exists. Open it anyway?",
                                 info.filepath) != 1)
                    return false;
            } else {
                std::ofstream f(info.filepath);
                if (!f) { msgwin("Cannot create: " + info.filepath); return false; }

                std::string ext = fs::path(info.filepath).extension().string();
                if (ext == ".h" || ext == ".hpp" || ext == ".hxx") {
                    std::string stem = fs::path(info.filepath).stem().string();
                    std::string guard;
                    for (unsigned char c : stem)
                        guard += std::isalnum(c) ? (char)std::toupper(c) : '_';
                    f << "#ifndef " << guard << "_H\n"
                      << "#define " << guard << "_H\n\n\n\n"
                      << "#endif // " << guard << "_H\n";
                } else if (ext == ".cpp" || ext == ".cc" || ext == ".cxx") {
                    f << "#include <iostream>\n\n";
                }
            }
        } else {
            if (!fs::exists(info.filepath)) {
                msgwin("File not found: " + info.filepath);
                return false;
            }
        }

        // Compute path relative to project root
        std::string rel;
        try { rel = fs::relative(info.filepath, m_project.root).string(); }
        catch (...) { rel = info.filepath; }

        // Ensure there is at least one target
        if (m_project.targets.empty()) {
            ProjectTarget t {m_project.name};
            m_project.targets.push_back(t);
        }

        // Pick target (auto-select if only one), unless the caller named it
        if (target_idx < 0 || target_idx >= (int)m_project.targets.size())
            target_idx = PickTargetDialog::show(*m_renderer, m_project.targets, "Select Target", -1);
        if (target_idx < 0) return false;

        // Add to project target sources if not already tracked
        bool already = false;
        for (const auto& s : m_project.targets[target_idx].sources)
            if (s == rel) { already = true; break; }
        if (!already) {
            m_project.targets[target_idx].sources.push_back(rel);
            m_project.save();
        }

        // Update the build file (never an imported, user-maintained one)
        bool build_ok = false;
        std::string build_file;
        if (m_project.hasExternalBuildFile()) {
            build_ok = true;
        } else if (m_project.build_system == "watcom") {
            build_file = (fs::path(m_project.root) / m_project.buildFile()).string();
            regenerateBuildFile();                    // rendered from templates/watcom.tmpl
            build_ok = true;
        } else if (m_project.build_system == "cmake") {
            build_file = (fs::path(m_project.root) / "CMakeLists.txt").string();
            build_ok   = m_project.addFileToCMakeLists(build_file, info.filepath);
        } else if (m_project.build_system == "make") {
            build_file = (fs::path(m_project.root) / "Makefile").string();
            build_ok   = m_project.addFileToMakefile(m_project.root, rel);
        } else if (m_project.build_system == "meson") {
            build_file = (fs::path(m_project.root) / "meson.build").string();
            build_ok   = m_project.addFileToMesonBuild(m_project.root, rel);
        }

        // Reload the build file in the editor if it is currently open
        if (!build_file.empty()) {
            for (int i = 0; i < (int)m_bufferManager->bufferCount(); ++i) {
                auto& buf = m_bufferManager->getBuffer(i);
                if (buf.filename == build_file) { read_file(buf); break; }
            }
        }

        // Open the new file in the editor (or go to its window, when it is open)
        openFileAtLine(fs::path(info.filepath).lexically_normal().string(), 0, 1);

        if (m_project.hasExternalBuildFile())
            msgwin("File added to the project.\nRemember to add it to " + m_project.build_file +
                   " as well - gedi does not edit imported makefiles.");
        else if (!build_ok)
            msgwin("File added to project, but build file could not be updated automatically.");

        handleResize();
        if (added_target) *added_target = target_idx;
        if (added_rel)    *added_rel    = rel;
        return true;

    } catch (const std::exception& e) {
        msgwin("Error: " + std::string(e.what()));
    }
    return false;
}

void TextEditor::addFileFromProjectPanel()
{
    namespace fs = std::filesystem;
    const auto entries = buildPanelEntries();

    // The target the cursor is in (on a build file: ask), and the folder to offer:
    // the file's under the cursor, or the target's first file's.
    int ti = -1;
    std::string dir;
    if (m_project_panel_cursor >= 0 && m_project_panel_cursor < (int)entries.size()) {
        const PanelEntry& e = entries[m_project_panel_cursor];
        if (e.kind != PanelEntry::BUILD_FILE) ti = e.target_idx;
        // Not "near": windows.h defines that as an empty macro, so the variable
        // name would vanish and the Windows build would not compile.
        std::string nearby;
        if (e.kind == PanelEntry::SOURCE_FILE) nearby = e.display;
        else if (e.kind == PanelEntry::TARGET_HEADER && ti >= 0 && ti < (int)m_project.targets.size() &&
                 !m_project.targets[ti].sources.empty())
            nearby = m_project.targets[ti].sources.front();
        if (!nearby.empty())
            dir = (fs::path(m_project.root) / nearby).parent_path().lexically_normal().string();
    }

    int added_ti = -1;
    std::string rel;
    if (!AddFileToProject(ti, dir, &added_ti, &rel)) { handleResize(); return; }

    // Show it in the panel: its target unfolded, the cursor on it; the new
    // file's window takes the keys.
    if (added_ti >= 0 && added_ti < (int)m_project.targets.size())
        m_panel_collapsed.erase(m_project.targets[added_ti].name);
    const auto after = buildPanelEntries();
    for (int i = 0; i < (int)after.size(); ++i)
        if (after[i].kind == PanelEntry::SOURCE_FILE && after[i].target_idx == added_ti &&
            after[i].display == rel) { m_project_panel_cursor = i; break; }
    projectPanelKeepCursorVisible();
    m_project_panel_focused = currentBufferIdx() == -1;
    if (!m_project_panel_focused) m_renderer->showCursor();
    handleResize();
}

void TextEditor::DoNew() {
    static int new_file_counter = 0;
    std::string filename;

    // Loop to find a unique filename that doesn't exist in the current directory
    do {
        std::stringstream ss;
        ss << "noname" << std::setw(2) << std::setfill('0') << new_file_counter++ << ".cpp";
        filename = ss.str();
    } while (std::filesystem::exists(filename));

    // The loop found a unique name and the counter is now ready for the next file.

    m_bufferManager->addBuffer();

    // Now, override the default filename and call read_file to correctly initialize it as empty
    currentBuffer().filename = filename;
    currentBuffer().is_new_file = true; // Make sure it's marked as new
    read_file(currentBuffer()); // This will handle creating the empty line and setting syntax
}

void TextEditor::ActivateMenuBar(int initial_menu_id) {
    m_renderer->hideCursor();

    int max_visible_menu_id = 0;
    int w = m_renderer->getWidth();
    for (size_t i = 0; i < m_menus.size(); ++i) {
        if (m_menu_positions[i] + m_menus[i].length() <= (size_t)w) {
            max_visible_menu_id = i + 1;
        } else { break; }
    }

    if (max_visible_menu_id == 0) { m_renderer->showCursor(); return; }

    int current_id = initial_menu_id;
    if (current_id > max_visible_menu_id) { current_id = 1; }

    int help_x = w - m_menus.back().length() - 3;

    MenuAction action;
    std::map<int, std::pair<const std::vector<std::string>*, int>> menus_by_id = {
        {1, {&m_submenu_file,    m_menu_positions[0] - 1}},
        {2, {&m_submenu_edit,    m_menu_positions[1] - 1}},
        {3, {&m_submenu_search,  m_menu_positions[2] - 1}},
        {4, {&m_submenu_build,   m_menu_positions[3] - 1}},
        {5, {&m_submenu_debug,   m_menu_positions[4] - 1}},
        {6, {&m_submenu_project, m_menu_positions[5] - 1}},
        {7, {&m_submenu_window,  m_menu_positions[6] - 1}},
        {8, {&m_submenu_options, m_menu_positions[7] - 1}},
        {9, {&m_submenu_help,    help_x}}
    };

    while (true) {
        m_mouse_pending_menu_id = 0;
        drawEditorState(current_id);
        m_renderer->refresh();
        auto menu_info = menus_by_id.at(current_id);
        action = CallSubMenu(*menu_info.first, menu_info.second, 1, current_id);

        if (action == RESIZE_OCCURRED) { handleResize(); break; }
        if (action == ITEM_SELECTED || action == CLOSE_MENU) {
            if (m_mouse_pending_menu_id != 0) {
                current_id = m_mouse_pending_menu_id;
                m_mouse_pending_menu_id = 0;
                continue;
            }
            break;
        }
        if (action == NAVIGATE_RIGHT) { ++current_id; if (current_id > max_visible_menu_id) current_id = 1; }
        else if (action == NAVIGATE_LEFT) { --current_id; if (current_id < 1) current_id = max_visible_menu_id; }
        else break;
    }

    m_renderer->showCursor();
}

MenuAction TextEditor::CallSubMenu(const std::vector<std::string>& menuItems, int x, int y, int menu_id) {
    std::vector<std::string> finalMenuItems = menuItems;
    std::vector<bool> item_disabled(menuItems.size(), false);

    if (menu_id == 1 && m_config.recent_files.empty()) {
        if (item_disabled.size() > 6) item_disabled[6] = true; // disable "Recent Files" when empty
    }

    if (menu_id == 6) { // Project - disable certain items when no project is loaded
        bool no_project = m_project.name.empty();
        if (no_project && item_disabled.size() > 2) item_disabled[2] = true; // Project Properties
        if (no_project && item_disabled.size() > 3) item_disabled[3] = true; // Close Project
        if (no_project && item_disabled.size() > 5) item_disabled[5] = true; // Add File
        if ((no_project || currentBufferIdx() == -1) && item_disabled.size() > 6)
            item_disabled[6] = true;                                           // Show File in Panel
    }

    // Grey out what can't work for the loaded project (see unavailableReason)
    auto disableFor = [&](size_t idx, EditorAction a) {
        if (idx < item_disabled.size() && !unavailableReason(a).empty()) item_disabled[idx] = true;
    };
    if (menu_id == 4) {                                     // Build
        disableFor(0, EditorAction::ACT_RUN);
        disableFor(2, EditorAction::ACT_COMPILE_OPTIONS);
    } else if (menu_id == 5 && !m_debugging) {              // Debug (a live session stays usable)
        disableFor(0,  EditorAction::ACT_DEBUG_START);
        disableFor(1,  EditorAction::ACT_DEBUG_START);      // Program Reset: nothing to reset
        disableFor(3,  EditorAction::ACT_DEBUG_STEP_OVER);
        disableFor(4,  EditorAction::ACT_DEBUG_STEP_INTO);
        disableFor(5,  EditorAction::ACT_DEBUG_STEP_OUT);
        disableFor(6,  EditorAction::ACT_DEBUG_RUN_TO_CURSOR);
        disableFor(8,  EditorAction::ACT_DEBUG_TOGGLE_BREAKPOINT);
        disableFor(9,  EditorAction::ACT_DEBUG_ADD_WATCH);
        disableFor(11, EditorAction::ACT_DEBUG_FOCUS_PANEL);
    } else if (menu_id == 6) {                              // Project
        disableFor(2, EditorAction::ACT_PROJECT_PROPERTIES);
    }

    // Project > Run (sel 9): runs the project's program. With several
    // executable targets it opens a sub-menu with one entry per target.
    const std::vector<std::string> run_targets =
        (menu_id == 6) ? m_project.runnableTargets() : std::vector<std::string>{};
    const bool run_submenu = run_targets.size() > 1;
    if (menu_id == 6) {
        finalMenuItems.push_back(" -------------- ");                          // sel 8
        if (run_submenu) {
            const std::string label = "&Run", arrow = " >";
            finalMenuItems.push_back(" " + label +
                std::string(30 - 1 - label.size() - arrow.size(), ' ') + arrow);   // sel 9
        } else {
            finalMenuItems.push_back(formatMenuItem("&Run", EditorAction::ACT_RUN)); // sel 9
        }
        item_disabled.resize(finalMenuItems.size(), false);
        item_disabled[8] = m_project.name.empty() || run_targets.empty() ||
                           !unavailableReason(EditorAction::ACT_RUN).empty();
    }
    const bool run_enabled = menu_id == 6 && !item_disabled[8];

    if (menu_id == 7) { // Window menu
        finalMenuItems.push_back(" ----------------- ");
        for(size_t i = 0; i < m_bufferManager->bufferCount() && i < 10; ++i) {
            std::string hotkey_num = (i < 9) ? std::to_string(i + 1) : "0";
            std::string filename_to_display = get_filename_from_path(get_full_path(m_bufferManager->getBuffer(i).filename));
            // Laid out like formatMenuItem(): same visible width, same one-space
            // margins, so the Alt+n column lines up with the shortcuts above it.
            std::string text_part = " &" + hotkey_num + " " + filename_to_display;
            const std::string hotkey_part = "Alt+" + hotkey_num;
            int padding = kMenuItemWidth - menuVisibleWidth(text_part)
                                         - menuVisibleWidth(hotkey_part) - 1;
            if (padding < 1) {
                const int room = kMenuItemWidth - 1 - (int)hotkey_part.size() - 1 - 4 - 3;
                text_part = text_part.substr(0, std::max(8, room + 4)) + "...";
                padding = kMenuItemWidth - menuVisibleWidth(text_part)
                                         - menuVisibleWidth(hotkey_part) - 1;
                if (padding < 1) padding = 1;
            }
            finalMenuItems.push_back(text_part + std::string(padding, ' ') + hotkey_part + " ");
        }
        item_disabled.resize(finalMenuItems.size(), false);
    }

    int w = 0;
    for(const auto& item : finalMenuItems) {
        const int vis = menuVisibleWidth(item);
        if (vis > w) w = vis;
    }
    w += 4;
    int h = finalMenuItems.size() + 2;
    
    // Ensure menu fits on screen
    if (x + w > m_renderer->getWidth()) {
        x = m_renderer->getWidth() - w;
    }
    if (x < 0) x = 0;

    if (y + h > m_renderer->getHeight()) { return CLOSE_MENU; }

    WINDOW* behind = newwin(h + 1, w + 1, y, x);
    copywin(stdscr, behind, y, x, 0, 0, h, w, FALSE);

    m_renderer->drawShadow(x,y,w,h);
    nodelay(stdscr, FALSE);
    int selection = 1;
    // Start on the first usable item (the first may be greyed out)
    for (int k = 1; k <= (int)finalMenuItems.size(); ++k) {
        const bool off = finalMenuItems[k - 1].find("---") != std::string::npos ||
                         (k - 1 < (int)item_disabled.size() && item_disabled[k - 1]);
        if (!off) { selection = k; break; }
    }
    wint_t ch;
    while(true) {
        m_renderer->drawBox(x, y, w, h, Renderer::CP_MENU_ITEM, Renderer::SINGLE);
        for (size_t i = 0; i < finalMenuItems.size(); ++i) {
            if(finalMenuItems[i].find("---") != std::string::npos) {
                wattron(stdscr, COLOR_PAIR(Renderer::CP_MENU_ITEM));
                mvaddch(y + 1 + i, x, ACS_LTEE); mvhline(y + 1 + i, x + 1, ACS_HLINE, w-2); mvaddch(y + 1 + i, x + w -1, ACS_RTEE);
                wattroff(stdscr, COLOR_PAIR(Renderer::CP_MENU_ITEM));
                continue;
            }

            m_renderer->drawText(x + 1, y + 1 + i, std::string(w - 2, ' '), Renderer::CP_MENU_ITEM);
            bool is_selected = (static_cast<int>(i) + 1) == selection;
            bool is_disabled = (i < item_disabled.size() && item_disabled[i]);
            if (is_disabled) {
                // Greyed out, and no highlighted hotkey letter - it can't be picked
                std::string plain = finalMenuItems[i];
                plain.erase(std::remove(plain.begin(), plain.end(), '&'), plain.end());
                m_renderer->drawText(x + 2, y + 1 + i, plain, Renderer::CP_MENU_DISABLED);
                continue;
            }
            int text_color = is_selected ? Renderer::CP_MENU_SELECTED : Renderer::CP_MENU_ITEM;

            m_renderer->drawStyledText(x + 2, y + 1 + i, finalMenuItems[i], text_color);
        }

        m_renderer->refresh();
        ch = m_renderer->getChar();
        switch (ch) {
        case KEY_UP: {
            int tries = (int)finalMenuItems.size();
            do { if (selection > 1) selection--; else selection = finalMenuItems.size(); --tries; }
            while (tries > 0 && (finalMenuItems[selection-1].find("---") != std::string::npos ||
                                  (selection-1 < (int)item_disabled.size() && item_disabled[selection-1])));
            break;
        }
        case KEY_DOWN: {
            int tries = (int)finalMenuItems.size();
            do { if (selection < (int)finalMenuItems.size()) selection++; else selection = 1; --tries; }
            while (tries > 0 && (finalMenuItems[selection-1].find("---") != std::string::npos ||
                                  (selection-1 < (int)item_disabled.size() && item_disabled[selection-1])));
            break;
        }
        case KEY_LEFT:  copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE); delwin(behind); nodelay(stdscr, TRUE); return NAVIGATE_LEFT;
        case KEY_RIGHT:
            if (menu_id == 1 && selection == 7 && !m_config.recent_files.empty()) goto handle_selection;
            if (menu_id == 6 && selection == 9 && run_enabled && run_submenu) goto handle_selection;
            copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE); delwin(behind); nodelay(stdscr, TRUE); return NAVIGATE_RIGHT;
        case KEY_RESIZE: copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE); delwin(behind); nodelay(stdscr, TRUE); return RESIZE_OCCURRED;
        case 27: {
            // Peek for an Alt+key follow-up (same 50 ms window the main loop uses).
            // If found, push both characters back via unget_wch so the main loop
            // processes the Alt+key action in its own clean top-level context -
            // avoids calling TryExit / dialogs from deep inside the menu call stack.
            timeout(50);
            wint_t next_ch = m_renderer->getChar();
            timeout(-1);
            copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE);
            delwin(behind);
            nodelay(stdscr, TRUE);
            if (next_ch != (wint_t)ERR) {
                unget_wch(next_ch);
                unget_wch(27);
            }
            return CLOSE_MENU;
        }

        case KEY_MOUSE: {
            MEVENT mev;
            if (getmouse(&mev) == OK) {
                // A real button press must NOT carry a position-report bit: this
                // ncurses reports pointer motion (hover, or motion-while-held) as
                // BUTTON1_PRESSED|REPORT_MOUSE_POSITION (see handleMouseEvent), so
                // without this guard a plain hover would be mistaken for a click and
                // immediately activate the item under the pointer.
                bool is_pos_rpt = (mev.bstate & REPORT_MOUSE_POSITION) != 0;
                bool is_click   = (mev.bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED)) != 0 && !is_pos_rpt;
                // Scroll wheel: move highlight
                if (mev.bstate & BUTTON4_PRESSED) {
                    int tries = (int)finalMenuItems.size();
                    do { if (selection > 1) --selection; else selection = (int)finalMenuItems.size(); --tries; }
                    while (tries > 0 && (finalMenuItems[selection-1].find("---") != std::string::npos ||
                                         (selection-1 < (int)item_disabled.size() && item_disabled[selection-1])));
                } else if (mev.bstate & BUTTON5_PRESSED) {
                    int tries = (int)finalMenuItems.size();
                    do { if (selection < (int)finalMenuItems.size()) ++selection; else selection = 1; --tries; }
                    while (tries > 0 && (finalMenuItems[selection-1].find("---") != std::string::npos ||
                                         (selection-1 < (int)item_disabled.size() && item_disabled[selection-1])));
                } else if (is_click) {
                    if (mev.y == 0) {
                        // Click on menu bar: switch to that menu
                        int sw = m_renderer->getWidth();
                        for (size_t k = 0; k < m_menus.size(); ++k) {
                            int xp = (k == m_menus.size() - 1)
                                     ? (sw - (int)m_menus[k].length() - 2)
                                     : m_menu_positions[k];
                            if (mev.x >= xp && mev.x < xp + (int)m_menus[k].length()) {
                                m_mouse_pending_menu_id = (int)k + 1;
                                break;
                            }
                        }
                        copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE);
                        delwin(behind); nodelay(stdscr, TRUE); return CLOSE_MENU;
                    } else if (mev.x >= x+1 && mev.x < x+w-1 &&
                               mev.y >= y+1 && mev.y < y+h-1) {
                        // Click on an item in the menu
                        int clicked = mev.y - y;  // 1-based item index
                        if (clicked >= 1 && clicked <= (int)finalMenuItems.size()) {
                            if (finalMenuItems[clicked-1].find("---") == std::string::npos &&
                                !(clicked-1 < (int)item_disabled.size() && item_disabled[clicked-1])) {
                                selection = clicked;
                                goto handle_selection;
                            }
                        }
                    } else {
                        // Click outside menu: close
                        copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE);
                        delwin(behind); nodelay(stdscr, TRUE); return CLOSE_MENU;
                    }
                } else if (mev.bstate & (REPORT_MOUSE_POSITION | BUTTON1_MOTION)) {
                    if (mev.y == 0) {
                        // Hover over the menu bar: if the pointer is over a *different*
                        // top-level menu, close this dropdown and let ActivateMenuBar
                        // reopen the one under the pointer (same mechanism as a click
                        // on the bar). This gives the classic "slide across the bar to
                        // switch menus" behaviour.
                        int sw = m_renderer->getWidth();
                        for (size_t k = 0; k < m_menus.size(); ++k) {
                            int xp = (k == m_menus.size() - 1)
                                     ? (sw - (int)m_menus[k].length() - 2)
                                     : m_menu_positions[k];
                            if (mev.x >= xp && mev.x < xp + (int)m_menus[k].length()) {
                                if ((int)k + 1 != menu_id) {
                                    m_mouse_pending_menu_id = (int)k + 1;
                                    copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE);
                                    delwin(behind); nodelay(stdscr, TRUE); return CLOSE_MENU;
                                }
                                break;
                            }
                        }
                    } else if (mev.x >= x+1 && mev.x < x+w-1 &&
                               mev.y >= y+1 && mev.y < y+h-1) {
                        // Mouse hover / drag: update highlighted item
                        int hovered = mev.y - y;
                        if (hovered >= 1 && hovered <= (int)finalMenuItems.size() &&
                            finalMenuItems[hovered-1].find("---") == std::string::npos &&
                            !(hovered-1 < (int)item_disabled.size() && item_disabled[hovered-1]))
                            selection = hovered;
                    }
                }
            }
            break;
        }

        case KEY_ENTER: case 10: case 13:
            if (selection-1 < (int)item_disabled.size() && item_disabled[selection-1]) break;
        handle_selection:
            if (menu_id == 1 && selection == 7 && !m_config.recent_files.empty()) {
                int sub_x = x + w - 1;
                int sub_y = y + selection;
                if (sub_x + 34 > m_renderer->getWidth()) sub_x = x - 34;
                int rf_idx = showRecentFilesSubMenu(sub_x, sub_y);
                if (rf_idx == -2) {
                    // ESC+key pushed to unget queue; close parent menu so the main
                    // loop can replay the sequence in its own clean top-level context.
                    copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE);
                    delwin(behind);
                    nodelay(stdscr, TRUE);
                    return CLOSE_MENU;
                }
                if (rf_idx >= 0 && rf_idx < (int)m_config.recent_files.size()) {
                    copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE);
                    delwin(behind);
                    nodelay(stdscr, TRUE);
                    OpenRecentFile(m_config.recent_files[rf_idx]);
                    return ITEM_SELECTED;
                }
                break; // sub-menu dismissed: redraw parent and continue
            }
            if (menu_id == 6 && selection == 9 && run_submenu) {
                int item_w = 20;
                for (const auto& n : run_targets) item_w = std::max(item_w, (int)n.size() + 4);
                item_w = std::min(item_w, 50);
                int sub_x = x + w - 1;
                int sub_y = y + selection;
                if (sub_x + item_w + 4 > m_renderer->getWidth()) sub_x = x - (item_w + 4);
                int t_idx = showPopupSubMenu(sub_x, sub_y, run_targets, item_w);
                if (t_idx == -2) {
                    // ESC+key queued: close this menu too (see the recent files case)
                    copywin(behind, stdscr, 0, 0, y, x, y+h, x+w, FALSE);
                    delwin(behind);
                    nodelay(stdscr, TRUE);
                    return CLOSE_MENU;
                }
                if (t_idx >= 0 && t_idx < (int)run_targets.size()) {
                    delwin(behind); drawEditorState(-1); nodelay(stdscr, TRUE);
                    compileAndRun(run_targets[t_idx]);
                    return ITEM_SELECTED;
                }
                break; // sub-menu dismissed: redraw parent and continue
            }
            delwin(behind); drawEditorState(-1); nodelay(stdscr, TRUE);
            // Re-numbered cases for menu logic
            switch (menu_id) {
            case 1: // File
                if (selection == 1) DoNew();
                else if (selection == 2) selectfile();
                else if (selection == 4) { if (currentBufferIdx() != -1) { if (currentBuffer().is_new_file) SaveFileBrowser(); else write_file(currentBuffer()); } }
                else if (selection == 5) { if (currentBufferIdx() != -1) SaveFileBrowser(); }
                else if (selection == 9) TryExit();
                break;
            case 2: // Edit
                if (selection == 1) HandleUndo();
                else if (selection == 2) HandleRedo();
                else if (selection == 4) HandleCut();
                else if (selection == 5) HandleCopy();
                else if (selection == 6) HandlePaste();
                else if (selection == 7) DeleteSelection();
                else if (selection == 9) handleToggleComment();
                else if (selection == 10) handleToggleComment();
                else NotImplemented();
                break;
            case 3: // Search
                if (selection == 1) ActivateSearch();
                else if (selection == 4) ActivateReplace();
                else if (selection == 5) FindInFiles();
                else if (selection == 7) QuickOpen();
                else if (selection == 8) GoToSymbol();
                else if (selection == 9) GoToLineDialog();
                else if (selection == 10) GoToDefinition();
                else if (selection == 11) findAllReferences();
                break;
            case 4: // Build
                if (selection == 1) compileAndRun();
                else if (selection == 2) compileOnly();
                else if (selection == 3) CompileOptionsDialog();
                break;
            case 5: // Debug
                if (selection == 1) DebugStartOrContinue();
                else if (selection == 2) DebugStop();
                else if (selection == 4) DebugStepOver();
                else if (selection == 5) DebugStepInto();
                else if (selection == 6) DebugStepOut();
                else if (selection == 7) DebugRunToCursor();
                else if (selection == 9) ToggleBreakpoint();
                else if (selection == 10) AddWatch();
                else if (selection == 12) FocusDebugPanel();
                break;
            case 6: // Project
                if (selection == 1) CreateNewProject();
                else if (selection == 2) OpenProject();
                else if (selection == 3) ProjectProperties();
                else if (selection == 4) CloseProject();
                else if (selection == 6) AddFileToProject();
                else if (selection == 7) ShowFileInProjectPanel();
                else if (selection == 9) compileAndRun(run_targets.empty() ? std::string() : run_targets.front());
                break;
            case 7: { // Window
                // Full Screen only exists in the graphical build, so everything
                // after it shifts by one there.
#ifdef GEDI_GUI
                const int fs = 1;
#else
                const int fs = 0;
#endif
                if (selection == 1) {
                    m_output_screen_visible = !m_output_screen_visible;
                    if (!m_output_screen_visible) handleResize();
                }
#ifdef GEDI_GUI
                else if (selection == 2) {
                    gui_set_fullscreen(gui_is_fullscreen() ? 0 : 1);
                    handleResize();
                }
#endif
                else if (selection == 3 + fs) NextWindow();
                else if (selection == 4 + fs) PreviousWindow();
                else if (selection == 5 + fs) CloseWindow();
                else if (selection > 6 + fs) {
                    int buffer_idx = selection - (7 + fs);
                    if (buffer_idx < (int)m_bufferManager->bufferCount()) SwitchToBuffer(buffer_idx);
                }
                break;
            }
            case 8: // Options
                if (selection == 1) EditorSettingsDialog();
                else if (selection == 2) ChooseCompilerDialog();
                break;
            case 9: // Help
                if (selection == 1) showHelpDialog();
                else if (selection == 2) AboutBox();
                break;
            default: NotImplemented(); break;
            }
            return ITEM_SELECTED;

        default: {
            if (ch > 31) {
                wchar_t lower_ch = tolower(ch);
                for (size_t i = 0; i < finalMenuItems.size(); ++i) {
                    size_t amp_pos = finalMenuItems[i].find('&');
                    if (amp_pos != std::string::npos && amp_pos + 1 < finalMenuItems[i].length()) {
                        wchar_t hotkey = tolower(finalMenuItems[i][amp_pos + 1]);
                        if (lower_ch == hotkey) {
                            if(finalMenuItems[i].find("---") != std::string::npos) continue;
                            if(i < item_disabled.size() && item_disabled[i]) continue;
                            selection = i + 1;
                            goto handle_selection;
                        }
                    }
                }
            }
            break;
        }
        }
    }
}

int TextEditor::showRecentFilesSubMenu(int x, int y) {
    const int max_files = std::min((int)m_config.recent_files.size(), 9);
    if (max_files == 0) return -1;
    std::vector<std::string> names;
    for (int i = 0; i < max_files; ++i)
        names.push_back(get_filename_from_path(m_config.recent_files[i]));
    return showPopupSubMenu(x, y, names, 30);
}

int TextEditor::showPopupSubMenu(int x, int y, const std::vector<std::string>& names, int item_w) {
    const int count = (int)names.size();
    if (count == 0) return -1;

    // Entries: " &1 name" for the first nine (hotkeys 1-9), "    name" after.
    // Each one is item_w columns wide on screen ('&' takes none).
    std::vector<std::string> items;
    items.reserve(count);
    for (int i = 0; i < count; ++i) {
        const bool hot = i < 9;
        std::string prefix = hot ? " &" + std::to_string(i + 1) + " " : std::string(3, ' ');
        std::string name = names[i];
        const int available = item_w - 3 - 1;   // 3 = shown prefix, 1 = right margin
        if ((int)name.size() > available)
            name = "..." + name.substr(name.size() - (available - 3));
        std::string item = prefix + name;
        item.resize(item_w + (hot ? 1 : 0), ' ');
        items.push_back(item);
    }

    const int scr_h = m_renderer->getHeight();
    const int visible = std::max(1, std::min(count, scr_h - 3));   // below the menu bar
    const int w = item_w + 4;   // same "+4" pattern as CallSubMenu: items fit inside box with margin
    const int h = visible + 2;

    if (x + w > m_renderer->getWidth()) x = m_renderer->getWidth() - w;
    if (x < 0) x = 0;
    if (y + h > scr_h) y = scr_h - h;
    if (y < 1) y = 1;

    // Save what the pop-up and its shadow (one more row and column) cover, but
    // only the part on screen: a list as tall as the screen puts the shadow row
    // below the last line, and ncurses' newwin() refuses a window that leaves
    // the screen - copywin() on that NULL crashes the text build.
    const int save_h = std::min(h + 1, scr_h - y);
    const int save_w = std::min(w + 1, m_renderer->getWidth() - x);
    WINDOW* behind = newwin(save_h, save_w, y, x);
    if (behind) copywin(stdscr, behind, y, x, 0, 0, save_h - 1, save_w - 1, FALSE);
    m_renderer->drawShadow(x, y, w, h);
    auto close = [&](int result) {
        if (behind) {
            copywin(behind, stdscr, 0, 0, y, x, y + save_h - 1, x + save_w - 1, FALSE);
            delwin(behind);
        }
        return result;
    };

    int selection = 0;   // index into items
    int top = 0;         // first entry shown
    auto select = [&](int idx) {
        selection = std::clamp(idx, 0, count - 1);
        if (selection < top) top = selection;
        if (selection >= top + visible) top = selection - visible + 1;
    };
    while (true) {
        m_renderer->drawBox(x, y, w, h, Renderer::CP_MENU_ITEM, Renderer::SINGLE);
        for (int r = 0; r < visible; ++r) {
            const int i = top + r;
            m_renderer->drawText(x + 1, y + 1 + r, std::string(w - 2, ' '), Renderer::CP_MENU_ITEM);
            int color = (i == selection) ? Renderer::CP_MENU_SELECTED : Renderer::CP_MENU_ITEM;
            m_renderer->drawStyledText(x + 2, y + 1 + r, items[i], color);
        }
        // More entries above / below than fit: arrows on the right border.
        wattron(stdscr, COLOR_PAIR(Renderer::CP_MENU_ITEM));
        if (top > 0)                 mvaddch(y + 1, x + w - 1, ACS_UARROW);
        if (top + visible < count)   mvaddch(y + h - 2, x + w - 1, ACS_DARROW);
        wattroff(stdscr, COLOR_PAIR(Renderer::CP_MENU_ITEM));
        m_renderer->refresh();

        wint_t ch = m_renderer->getChar();
        switch (ch) {
        case KEY_UP:    select(selection > 0 ? selection - 1 : count - 1); break;
        case KEY_DOWN:  select(selection < count - 1 ? selection + 1 : 0); break;
        case KEY_PPAGE: select(selection - visible); break;
        case KEY_NPAGE: select(selection + visible); break;
        case KEY_HOME:  select(0); break;
        case KEY_END:   select(count - 1); break;
        case KEY_LEFT:  return close(-1);
        case 27: {
            timeout(50);
            wint_t next_ch = m_renderer->getChar();
            timeout(-1);
            if (next_ch != (wint_t)ERR) {
                // Push ESC+key back; return -2 so caller closes the parent menu too.
                // The main loop will then replay the sequence in its own clean context.
                unget_wch(next_ch);
                unget_wch(27);
                return close(-2);
            }
            return close(-1);
        }
        case KEY_ENTER: case 10: case 13:
            return close(selection);
        case KEY_MOUSE: {
            MEVENT mev;
            if (getmouse(&mev) == OK) {
                const bool inside = mev.x >= x+1 && mev.x < x+w-1 && mev.y >= y+1 && mev.y < y+h-1;
                const bool is_pos_rpt = (mev.bstate & REPORT_MOUSE_POSITION) != 0;
                if (mev.bstate & BUTTON4_PRESSED) {
                    select(selection - 1);
                } else if (mev.bstate & BUTTON5_PRESSED) {
                    select(selection + 1);
                } else if ((mev.bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED)) && !is_pos_rpt) {
                    if (!inside) return close(-1);
                    return close(top + (mev.y - y - 1));
                } else if (mev.bstate & (REPORT_MOUSE_POSITION | BUTTON1_MOTION)) {
                    if (inside) select(top + (mev.y - y - 1));
                }
            }
            break;
        }
        default:
            if (ch >= '1' && ch <= '9') {
                int idx = (int)(ch - '1');
                if (idx < count) return close(idx);
            }
            break;
        }
    }
}

void TextEditor::NextWindow() {
    if (m_bufferManager->bufferCount() > 1) {
        int next_idx = (currentBufferIdx() + 1) % m_bufferManager->bufferCount();
        m_bufferManager->setCurrentBufferIndex(next_idx);
    }
}

void TextEditor::PreviousWindow() {
    if (m_bufferManager->bufferCount() > 1) {
        int prev_idx = (currentBufferIdx() - 1 + m_bufferManager->bufferCount()) % m_bufferManager->bufferCount();
        m_bufferManager->setCurrentBufferIndex(prev_idx);
    }
}

void TextEditor::CloseWindow() {
    if (currentBufferIdx() == -1) return;

    if (currentBuffer().changed) {
        int result = msgwin_yesno("Save changes to file?", currentBuffer().filename);
        if (result == 1) {
            if (currentBuffer().is_new_file) SaveFileBrowser();
            else write_file(currentBuffer());
            if (currentBuffer().changed) return;
        } else if (result == -1) {
            return;
        }
    }

    m_bufferManager->removeBuffer(currentBufferIdx());

    // No window left: an open project panel is the only thing that can take keys
    if (currentBufferIdx() == -1 && m_project_panel_open) {
        m_project_panel_focused = true;
        m_renderer->hideCursor();
    }
}

void TextEditor::SwitchToBuffer(int index) {
    m_bufferManager->setCurrentBufferIndex(index);
}

void TextEditor::openFileAtLine(const std::string& abs_path, int line, int col) {
    bool found = false;
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        if (m_bufferManager->getBuffer(i).filename == abs_path) {
            SwitchToBuffer(static_cast<int>(i));
            found = true;
            break;
        }
    }
    if (!found) {
        m_bufferManager->addBuffer();
        currentBuffer().filename = abs_path;
        read_file(currentBuffer());
    }
    if (line > 0) {
        int target = std::min(line, currentBuffer().total_lines);
        currentBuffer().current_line_num = target;
        currentBuffer().cursor_col = std::max(1, col);
        currentBuffer().current_line = currentBuffer().document_head;
        for (int i = 1; i < target; ++i) {
            if (currentBuffer().current_line->next)
                currentBuffer().current_line = currentBuffer().current_line->next;
        }
        update_cursor_and_scroll();
    }
}

void TextEditor::ActivateSearch() {
    if (currentBufferIdx() == -1) return;

    ClearSelection();
    m_search_mode = true;
    m_search_term.clear();

    EditorBuffer& buffer = currentBuffer();
    m_search_origin.line_num = buffer.current_line_num;
    m_search_origin.col = buffer.cursor_col;

    int fv_linenum = 1;
    Line* p = buffer.document_head;
    while (p && p != buffer.first_visible_line) {
        p = p->next;
        fv_linenum++;
    }
    m_search_origin.first_visible_line_num = fv_linenum;
}

void TextEditor::DeactivateSearch() {
    if (!m_search_mode) return;
    m_search_match_total = m_search_match_current = 0;

    EditorBuffer& buffer = currentBuffer();

    if (buffer.selecting) {
        buffer.current_line = buffer.selection_anchor_line;
        buffer.current_line_num = buffer.selection_anchor_linenum;
        buffer.cursor_col = buffer.selection_anchor_col;
    }

    m_search_mode = false;
    m_search_term.clear();
    ClearSelection();

    update_cursor_and_scroll();
}

void TextEditor::PerformSearch(bool next) {
    if (m_search_term.empty() || currentBufferIdx() == -1) return;

    EditorBuffer& buffer = currentBuffer();
    SearchResult res = SearchEngine::search(buffer, m_search_term, buffer.current_line, buffer.current_line_num, next ? buffer.cursor_col : 0, true);

    if (res.found) {
        buffer.current_line = res.line;
        buffer.current_line_num = res.line_num;
        buffer.cursor_col = res.col;

        buffer.selecting = true;
        buffer.selection_anchor_line = res.line;
        buffer.selection_anchor_linenum = res.line_num;
        buffer.selection_anchor_col = res.col;
        buffer.cursor_col += m_search_term.length();
        UpdateSelection();

        update_cursor_and_scroll();

        MatchStats stats = SearchEngine::getMatchStats(buffer, m_search_term, res.line_num, res.col);
        m_search_match_total   = stats.total;
        m_search_match_current = stats.current;
    } else {
        m_search_match_total   = 0;
        m_search_match_current = 0;
    }
}

// Config management is now handled by ConfigManager

void TextEditor::EditorSettingsDialog() {
    SettingsDialog::show(*m_renderer, m_config, *m_configManager,
        [this]() { drawEditorState(); });
}

void TextEditor::ChooseCompilerDialog() {
    CompilerDialog::show(*m_renderer, *m_buildSystem, m_config);
}

// Build command generation is now handled by BuildSystem

void TextEditor::ShowOutputScreen() {
    def_prog_mode();
    endwin();

    std::cout << "\033[2J\033[H" << m_output_content << std::flush;

#ifdef _WIN32
    _getch();
#else
    struct termios old_tio, new_tio;
    tcgetattr(STDIN_FILENO, &old_tio);
    new_tio = old_tio;
    new_tio.c_lflag &= ~(ICANON | ECHO);
    tcsetattr(STDIN_FILENO, TCSANOW, &new_tio);

    getchar();

    tcsetattr(STDIN_FILENO, TCSANOW, &old_tio);
#endif

    reset_prog_mode();
    refresh();

    m_output_screen_visible = false;

    handleResize();
}

void TextEditor::showScrollableOutputDialog(const std::vector<std::string>& lines) {
    BuildOutputDialog::show(*m_renderer, lines);
}

// ── Graphical in-window run-output pane ─────────────────────────────────────────
// Captured program output is shown full-window (the editor is simply not drawn).
// Toggle with F5 / Alt+F5 / Esc, scroll with PgUp/PgDn/arrows, select with the
// mouse and copy with Ctrl+C (also auto-copies to the clipboard on mouse release).

void TextEditor::setRunOutput(const std::string& content) {
    m_run_output_lines.clear();
    std::string cur;
    for (char c : content) {
        if      (c == '\n') { m_run_output_lines.push_back(cur); cur.clear(); }
        else if (c == '\r') { /* drop CR */ }
        else if (c == '\t') { cur += "    "; }   // expand tabs so columns line up
        else                  cur += c;
    }
    if (!cur.empty()) m_run_output_lines.push_back(cur);
    m_run_output_scroll = 0;
    m_run_sel_active = m_run_selecting = false;
}

void TextEditor::drawRunOutputPane() {
    const int W = m_renderer->getWidth();
    const int H = m_renderer->getHeight();
    if (W <= 0 || H <= 0) return;

    const int total = (int)m_run_output_lines.size();
    int max_scroll = std::max(0, total - H);
    if (m_run_follow) m_run_output_scroll = max_scroll;     // keep newest output in view
    m_run_output_scroll = std::max(0, std::min(m_run_output_scroll, max_scroll));

    // Normalised selection range
    int sr = m_run_sel_anchor_row, sc = m_run_sel_anchor_col;
    int er = m_run_sel_row,        ec = m_run_sel_col;
    if (sr > er || (sr == er && sc > ec)) { std::swap(sr, er); std::swap(sc, ec); }

    // Plain full-window white-on-black: each row is padded to full width so the
    // whole screen is black, with white text. No title bar, status bar or colours.
    for (int i = 0; i < H; ++i) {
        int row = m_run_output_scroll + i;
        std::string line = (row < total) ? m_run_output_lines[row] : std::string();
        if ((int)line.size() < W) line += std::string(W - (int)line.size(), ' ');
        else                      line = line.substr(0, W);
        m_renderer->drawText(0, i, line, Renderer::CP_OUTPUT_BW);

        if (m_run_sel_active && row >= sr && row <= er && row < total) {
            const std::string& raw = m_run_output_lines[row];
            int a = (row == sr) ? sc : 0;
            int b = (row == er) ? ec : (int)raw.size();
            a = std::max(0, std::min(a, (int)raw.size()));
            b = std::max(0, std::min(b, (int)raw.size()));
            if (b > a && a < W) {
                std::string sub = raw.substr(a, b - a);
                if ((int)sub.size() > W - a) sub = sub.substr(0, W - a);
                m_renderer->drawText(a, i, sub, Renderer::CP_OUTPUT_BW_SEL);
            }
        }
    }

    // While a program is running, show a cursor at the live input position.
    if (m_run_running && total > 0) {
        int live_sy = (total - 1) - m_run_output_scroll;
        if (live_sy >= 0 && live_sy < H) {
            m_renderer->setCursor(std::min(m_run_cur_col, W - 1), live_sy);
            return;
        }
    }
    m_renderer->hideCursor();
}

void TextEditor::handleRunOutputKey(wint_t ch) {
    const int H = m_renderer->getHeight();
    const int visible_rows = std::max(1, H);
    const int total = (int)m_run_output_lines.size();
    const int max_scroll = std::max(0, total - visible_rows);

    auto exitPane = [&]() {
        m_output_screen_visible = false;
        m_run_selecting = false;
        handleResize();
    };

    // F5 always returns to the editor (a running program keeps going in the
    // background and continues to be pumped from the main loop).
    if (ch == KEY_F(5)) { exitPane(); return; }

    if (m_run_running) {
        // Interactive: only scrolling is handled locally; every other key is sent
        // to the program's stdin (the pty echoes and line-edits it).
        if (ch == KEY_PPAGE) { m_run_output_scroll = std::max(0, m_run_output_scroll - visible_rows); m_run_follow = false; return; }
        if (ch == KEY_NPAGE) { m_run_output_scroll = std::min(max_scroll, m_run_output_scroll + visible_rows); m_run_follow = (m_run_output_scroll >= max_scroll); return; }
        writeToRunProgram(ch);
        return;
    }

    // Program finished: the pane says "press any key to close this window", so
    // any key does exactly that. The two exceptions are a mouse-selected copy,
    // which would otherwise be unreachable, and Escape, which has a follow byte
    // to swallow first. Scrolling long output is left to the mouse wheel, which
    // is not a key and so keeps working (see handleRunOutputMouse).
    if (ch == 3 && m_run_sel_active) { copyRunOutputSelection(); return; }   // Ctrl+C

    if (ch == 27) {                       // Esc, or Alt+<key> (e.g. Alt+F5)
        nodelay(stdscr, FALSE);
        timeout(50);
        m_renderer->getChar();            // swallow an optional follow byte
        timeout(-1);
        nodelay(stdscr, TRUE);            // restore non-blocking for the main loop
        exitPane();
        return;
    }
    exitPane();
}

void TextEditor::handleRunOutputMouse() {
    MEVENT ev;
    if (getmouse(&ev) != OK) return;

    const int H = m_renderer->getHeight();
    const int visible_rows = std::max(1, H);
    const int total = (int)m_run_output_lines.size();
    const int max_scroll = std::max(0, total - visible_rows);

    if (ev.bstate & BUTTON4_PRESSED) { m_run_output_scroll = std::max(0, m_run_output_scroll - 3); return; }
    if (ev.bstate & BUTTON5_PRESSED) { m_run_output_scroll = std::min(max_scroll, m_run_output_scroll + 3); return; }

    bool press   = (ev.bstate & BUTTON1_PRESSED) != 0;
    bool release = (ev.bstate & BUTTON1_RELEASED) != 0;
    bool motion  = (ev.bstate & (BUTTON1_MOTION | REPORT_MOUSE_POSITION)) != 0;

    auto toRowCol = [&](int& row, int& col) {
        int ry = ev.y;                    // content fills the whole window
        if (ry < 0) ry = 0;
        row = m_run_output_scroll + ry;
        if (row < 0) row = 0;
        if (row > total) row = total;
        int len = (row >= 0 && row < total) ? (int)m_run_output_lines[row].size() : 0;
        col = ev.x;
        if (col < 0) col = 0;
        if (col > len) col = len;
    };

    if (press) {
        int r, c; toRowCol(r, c);
        m_run_sel_anchor_row = m_run_sel_row = r;
        m_run_sel_anchor_col = m_run_sel_col = c;
        m_run_selecting = true;
        m_run_sel_active = false;
        return;
    }
    if (m_run_selecting && (motion || release)) {
        int r, c; toRowCol(r, c);
        m_run_sel_row = r; m_run_sel_col = c;
        m_run_sel_active = (r != m_run_sel_anchor_row || c != m_run_sel_anchor_col);
        if (release) {
            m_run_selecting = false;
            if (m_run_sel_active) copyRunOutputSelection();   // copy-on-select
        }
    }
}

void TextEditor::copyRunOutputSelection() {
    if (!m_run_sel_active) return;
    int sr = m_run_sel_anchor_row, sc = m_run_sel_anchor_col;
    int er = m_run_sel_row,        ec = m_run_sel_col;
    if (sr > er || (sr == er && sc > ec)) { std::swap(sr, er); std::swap(sc, ec); }

    std::string out;
    for (int row = sr; row <= er && row < (int)m_run_output_lines.size(); ++row) {
        const std::string& line = m_run_output_lines[row];
        int a = (row == sr) ? sc : 0;
        int b = (row == er) ? ec : (int)line.size();
        a = std::max(0, std::min(a, (int)line.size()));
        b = std::max(0, std::min(b, (int)line.size()));
        if (b > a) out += line.substr(a, b - a);
        if (row != er) out += "\n";
    }
    FILE* pipe = popen("xclip -selection clipboard -i", "w");
    if (pipe) { fputs(out.c_str(), pipe); pclose(pipe); }
}

// ── Interactive (pty-backed) program execution ──────────────────────────────────
#if defined(GEDI_GUI) && !defined(_WIN32)
void TextEditor::startRunProgram(const std::string& exe, const std::string& temp_exe) {
    killRunProgram();
    m_run_output_lines.assign(1, std::string());   // single empty "live" line
    m_run_cur_col = 0; m_run_esc = 0;
    m_run_output_scroll = 0; m_run_follow = true;
    m_run_sel_active = m_run_selecting = false;
    m_run_temp_exe = temp_exe;

    struct winsize ws{};
    ws.ws_row = (unsigned short)std::max(1, m_renderer->getHeight());
    ws.ws_col = (unsigned short)std::max(1, m_renderer->getWidth());

    int master = -1;
    pid_t pid = forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) { m_run_output_lines.back() = "[failed to start program]"; return; }
    if (pid == 0) {
        // Child: run the program through the shell (handles quoting / relative path).
        std::string cmd = (exe[0] == '/') ? ("\"" + exe + "\"") : ("./" + exe);
        execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)nullptr);
        _exit(127);
    }
    m_run_pid    = pid;
    m_run_pty_fd = master;
    int fl = fcntl(master, F_GETFL, 0);
    fcntl(master, F_SETFL, fl | O_NONBLOCK);
    m_run_running = true;
}

// Incremental terminal-ish parser: handles \n \r \b \t, strips ANSI escapes, and
// places printable bytes (including UTF-8) at the live cursor.
void TextEditor::feedRunOutput(const char* data, int n) {
    if (m_run_output_lines.empty()) { m_run_output_lines.emplace_back(); m_run_cur_col = 0; }
    for (int i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)data[i];
        if (m_run_esc == 1) { m_run_esc = (c == '[') ? 2 : 0; continue; }          // after ESC
        if (m_run_esc == 2) { if (c >= 0x40 && c <= 0x7E) m_run_esc = 0; continue; } // CSI body
        std::string& cur = m_run_output_lines.back();
        switch (c) {
            case 0x1B: m_run_esc = 1; break;
            case '\r': m_run_cur_col = 0; break;
            case '\n': m_run_output_lines.emplace_back(); m_run_cur_col = 0; break;
            case '\b': case 0x7F: if (m_run_cur_col > 0) --m_run_cur_col; break;
            case '\t': {
                int next = (m_run_cur_col / 8 + 1) * 8;
                while (m_run_cur_col < next) {
                    if (m_run_cur_col < (int)cur.size()) cur[m_run_cur_col] = ' ';
                    else                                 cur.push_back(' ');
                    ++m_run_cur_col;
                }
                break;
            }
            case 0x07: break;                       // bell
            default:
                if (c < 0x20) break;                // drop other control bytes
                if (m_run_cur_col < (int)cur.size()) cur[m_run_cur_col] = (char)c;
                else                                 cur.push_back((char)c);
                ++m_run_cur_col;
                break;
        }
    }
}

void TextEditor::pumpRunProgram() {
    if (!m_run_running || m_run_pty_fd < 0) return;
    char buf[8192];
    bool gone = false;
    for (int i = 0; i < 64; ++i) {
        ssize_t r = ::read(m_run_pty_fd, buf, sizeof(buf));
        if (r > 0) { feedRunOutput(buf, (int)r); continue; }
        if (r == 0) { gone = true; break; }
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        gone = true; break;                          // EIO: child has exited
    }
    if (!gone) {
        int status; pid_t w = waitpid((pid_t)m_run_pid, &status, WNOHANG);
        if (w == (pid_t)m_run_pid) {
            char b[8192]; ssize_t r;
            while ((r = ::read(m_run_pty_fd, b, sizeof(b))) > 0) feedRunOutput(b, (int)r);
            gone = true;
        }
    }
    if (gone) { finishRunProgram(); return; }

    // Cap memory for runaway output.
    const int CAP = 20000;
    if ((int)m_run_output_lines.size() > CAP) {
        int drop = (int)m_run_output_lines.size() - 15000;
        m_run_output_lines.erase(m_run_output_lines.begin(), m_run_output_lines.begin() + drop);
        m_run_output_scroll = std::max(0, m_run_output_scroll - drop);
        m_run_sel_active = false;
    }
}

void TextEditor::finishRunProgram() {
    if (m_run_pty_fd >= 0) { ::close(m_run_pty_fd); m_run_pty_fd = -1; }
    if (m_run_pid > 0) { int s; waitpid((pid_t)m_run_pid, &s, WNOHANG); m_run_pid = -1; }
    m_run_running = false;
    if (!m_run_temp_exe.empty()) { std::remove(m_run_temp_exe.c_str()); m_run_temp_exe.clear(); }
    if (m_run_output_lines.empty() || !m_run_output_lines.back().empty())
        m_run_output_lines.emplace_back();
    m_run_output_lines.emplace_back("[program finished - press any key to close this window]");
    m_run_cur_col = 0;
}

void TextEditor::killRunProgram() {
    if (m_run_pid > 0) { ::kill((pid_t)m_run_pid, SIGKILL); int s; waitpid((pid_t)m_run_pid, &s, 0); m_run_pid = -1; }
    if (m_run_pty_fd >= 0) { ::close(m_run_pty_fd); m_run_pty_fd = -1; }
    m_run_running = false;
}

void TextEditor::writeToRunProgram(wint_t ch) {
    if (m_run_pty_fd < 0) return;
    std::string bytes;
    if      (ch == KEY_ENTER || ch == 10 || ch == 13)     bytes = "\r";   // ICRNL → \n
    else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) bytes = "\x7f"; // VERASE
    else if (ch == 9)                                     bytes = "\t";
    else if (ch == 27)                                    bytes = "\x1b";
    else if (ch < 0x80)                                   bytes = std::string(1, (char)ch);
    else if (ch < KEY_MIN)                                bytes = wchar_to_utf8(ch);
    else return;   // ignore arrow/function keys while typing
    ssize_t w = ::write(m_run_pty_fd, bytes.data(), bytes.size()); (void)w;
    m_run_follow = true;
}
#else
void TextEditor::startRunProgram(const std::string&, const std::string&) {}
void TextEditor::pumpRunProgram() {}
void TextEditor::feedRunOutput(const char*, int) {}
void TextEditor::writeToRunProgram(wint_t) {}
void TextEditor::finishRunProgram() {}
void TextEditor::killRunProgram() {}
#endif

CompilationResult TextEditor::runCompilationProcess(BuildView view, const std::string& run_target) {
    CompilationResult result;
    result.success = false;

    if (currentBufferIdx() == -1 && m_project.name.empty()) {
        msgwin("No file to compile.");
        return result;
    }

    // Save all open buffers that have unsaved changes
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        EditorBuffer& buf = m_bufferManager->getBuffer(i);
        if (buf.changed && !buf.is_new_file && !buf.filename.empty())
            write_file(buf);
    }

    // Record view state for ESC restore
    if (currentBufferIdx() != -1) {
        EditorBuffer& buffer = currentBuffer();
        m_pre_compile_view_state.line_num = buffer.current_line_num;
        m_pre_compile_view_state.col      = buffer.cursor_col;
        m_pre_compile_view_state.first_visible_line_num = 0;
    }

    // Runs the build in the build window, on a thread of its own: the window
    // shows the output as it comes and can cancel it. `build` returns what the
    // window shows once the build is done.
    auto runInWindow = [&](const std::function<CompilationResult(const BuildMonitor&)>& build) {
        BuildOutputDialog::runLive(*m_renderer,
            [&](const BuildMonitor& monitor) {
                result = build(monitor);
                return result.output_lines;
            },
            [&] { return view == BuildView::KeepOpen || !result.success; });
        m_renderer->hideCursor();
    };

    std::string base_dir;
    if (!m_project.name.empty()) {
        runInWindow([&](const BuildMonitor& monitor) {
            return m_buildSystem->runProjectBuild(m_project, &monitor, run_target);
        });
        base_dir = m_project.root;
    } else {
        EditorBuffer& buffer = currentBuffer();

        // For unsaved new files the source doesn't exist on disk yet.
        // Write the buffer content to a temp file so the compiler can read it.
        std::string temp_src;
        if (buffer.is_new_file) {
            auto dot = buffer.filename.rfind('.');
            std::string ext = (dot != std::string::npos) ? buffer.filename.substr(dot) : ".cpp";
#ifdef _WIN32
            char tmp_dir[MAX_PATH];
            GetTempPathA(sizeof(tmp_dir), tmp_dir);
            std::string tmpl = std::string(tmp_dir) + "gedi_XXXXXX";
#else
            std::string tmpl = "/tmp/gedi_XXXXXX";
#endif
            int fd = mkstemp(tmpl.data());
            if (fd != -1) {
#ifdef _WIN32
                _close(fd);
#else
                close(fd);
#endif
                temp_src = tmpl + ext;
                std::rename(tmpl.c_str(), temp_src.c_str());
                std::ofstream out(temp_src);
                for (Line* p = buffer.document_head; p; p = p->next)
                    out << p->text << "\n";
            }
        }

        std::string saved_name = buffer.filename;
        if (!temp_src.empty()) buffer.filename = temp_src;

        runInWindow([&](const BuildMonitor& monitor) {
            CompilationResult r = m_buildSystem->runCompilationProcess(buffer, &monitor);
            // Rewrite output lines so the user sees the virtual filename, not /tmp/…
            if (!temp_src.empty())
                for (auto& ln : r.output_lines) {
                    size_t pos;
                    while ((pos = ln.find(temp_src)) != std::string::npos)
                        ln.replace(pos, temp_src.size(), saved_name);
                }
            return r;
        });

        if (!temp_src.empty()) {
            buffer.filename = saved_name;
            std::remove(temp_src.c_str());
            // Record the compiled executable so compileAndRun can delete it after use.
            // Strip shell quotes that may wrap the path (e.g. ""/tmp/foo"" → /tmp/foo).
            std::string exe = result.executable_name;
            if (exe.size() >= 2 && exe.front() == '"' && exe.back() == '"')
                exe = exe.substr(1, exe.size() - 2);
            result.temp_exe = exe;
        }

        auto sep = buffer.filename.rfind('/');
        if (sep != std::string::npos) base_dir = buffer.filename.substr(0, sep);
    }

    // Parse raw output into navigable CompileMessage list
    m_compile_output_lines.clear();
    std::string full_output;
    for (const auto& ln : result.output_lines) full_output += ln + "\n";

    std::vector<std::string> dummy;
    m_compile_output_lines = m_buildSystem->parseCompilerOutput(full_output, dummy, base_dir);

    // Position cursor on the first error (or warning)
    m_compile_output_cursor_pos = 0;
    for (int i = 0; i < (int)m_compile_output_lines.size(); ++i) {
        auto t = m_compile_output_lines[i].type;
        if (t == CompileMessage::CMSG_ERROR || t == CompileMessage::CMSG_WARNING) {
            m_compile_output_cursor_pos = i;
            break;
        }
    }

    return result;
}

// --- Modified to show an immediate "Compiling..." message ---
void TextEditor::compileAndRun(const std::string& run_target) {
    if (refuseForProject(EditorAction::ACT_RUN)) return;
    // The build window shows the build as it runs. On failure (or a cancel) it
    // stays on the log so the user can see what went wrong; on success it
    // closes and the program runs - no intermediate dialogs to dismiss first.
    CompilationResult result = runCompilationProcess(BuildView::OpenOnFailure, run_target);
    if (!result.success) {
        m_compile_output_visible = true;
        m_renderer->hideCursor();
        return;
    }

    const std::string& exe = result.executable_name;
    if (exe.empty() || !std::filesystem::exists(exe)) {
        showScrollableOutputDialog(result.output_lines);
        msgwin("Build succeeded.\nExecutable not found at:\n" +
               (exe.empty() ? "(unknown)" : exe) +
               "\n\nRun the program manually from a terminal.");
        m_compile_output_visible = true;
        m_renderer->hideCursor();
        return;
    }

#if defined(GEDI_GUI) && !defined(_WIN32)
    // Graphical (SDL) build on POSIX: run the program on a pseudo-terminal so
    // it can read stdin and stream output live into the in-window pane.
    // Asynchronous - it does NOT block the GUI or touch the launching console,
    // and endwin() (which would tear down SDL) is never used.
    startRunProgram(exe, result.temp_exe);
    m_output_screen_visible = true;
    handleResize();
#elif defined(GEDI_GUI)
    // Graphical (SDL) build on Windows: there is no forkpty() here, so the
    // program runs to completion with its output captured to a file and is then
    // shown in the same in-window pane the POSIX path streams into.
    //
    // endwin() must NOT be used in this build: it calls the graphics engine's
    // shutdown(), which destroys the SDL window, and reset_prog_mode() is a
    // no-op that cannot bring it back - the editor would simply vanish while the
    // process kept running.
    const std::string temp_output_file = "tedit_run_output.tmp";
    const int exit_code = run_process_captured(exe, temp_output_file);

    std::string captured;
    {
        std::ifstream run_output_stream(temp_output_file);
        captured.assign(std::istreambuf_iterator<char>(run_output_stream),
                        std::istreambuf_iterator<char>());
    }
    std::remove(temp_output_file.c_str());
    if (!result.temp_exe.empty()) std::remove(result.temp_exe.c_str());

    if (exit_code < 0) {
        captured = "[failed to start " + exe + "]\n";
    } else {
        if (captured.empty()) captured = "(the program produced no output)\n";
        if (captured.back() != '\n') captured += '\n';
        captured += "\n[program finished";
        if (exit_code != 0) captured += " - exit code " + std::to_string(exit_code);
        captured += " - press any key to close this window]";
    }

    setRunOutput(captured);
    m_run_follow = false;          // the program is done; start at the top of its output
    m_output_screen_visible = true;
    handleResize();
#else
    def_prog_mode();
    endwin();

    std::string temp_output_file = "tedit_run_output.tmp";
#ifdef _WIN32
    // Runs the program directly (no shell), so no console window ever flashes
    // on screen - the program's output only ever appears in gedi's own output
    // screen below.
    run_process_captured(exe, temp_output_file);
#else
    bool is_absolute = exe[0] == '/';
    std::string run_cmd = is_absolute ? "\"" + exe + "\"" : ("./" + exe);
    run_cmd += " > " + temp_output_file + " 2>&1";
    auto t = system(run_cmd.c_str());
    (void)t;
#endif

    std::ifstream run_output_stream(temp_output_file);
    m_output_content = std::string((std::istreambuf_iterator<char>(run_output_stream)), std::istreambuf_iterator<char>());
    run_output_stream.close();
    remove(temp_output_file.c_str());
    if (!result.temp_exe.empty()) std::remove(result.temp_exe.c_str());
    if (m_output_content.empty())
        m_output_content = "(the program produced no output)\n";
    m_output_content += "\n\n--- Press any key to return to the editor. ---";

    reset_prog_mode();
    refresh();
    m_output_screen_visible = true;
#endif
}

void TextEditor::compileOnly() {
    // The build window shows the build as it runs, and then its result.
    runCompilationProcess(BuildView::KeepOpen);
    m_compile_output_visible = true;
    m_renderer->hideCursor();
}



void TextEditor::findAllReferences() {
    if (currentBufferIdx() == -1) return;

    // Extract identifier token under cursor
    EditorBuffer& buf = currentBuffer();
    const std::string& cur_text = buf.current_line->text;
    int c0 = buf.cursor_col - 1;
    std::string token;
    if (c0 >= 0 && c0 < (int)cur_text.size() &&
        (std::isalnum((unsigned char)cur_text[c0]) || cur_text[c0] == '_')) {
        int start = c0, end = c0;
        while (start > 0 && (std::isalnum((unsigned char)cur_text[start-1]) || cur_text[start-1] == '_')) --start;
        while (end < (int)cur_text.size() && (std::isalnum((unsigned char)cur_text[end]) || cur_text[end] == '_')) ++end;
        token = cur_text.substr(start, end - start);
    }
    if (token.empty()) { msgwin("No identifier under cursor."); return; }

    m_refs_token      = token;
    m_refs_lines.clear();
    m_refs_hl.clear();
    m_refs_scroll_pos = 0;
    m_refs_cursor_pos = 0;

    namespace fs = std::filesystem;

    // Shorten a path relative to project root for display
    auto rel_path = [&](const std::string& abs) -> std::string {
        if (!m_project.root.empty()) {
            std::error_code ec;
            auto r = fs::relative(abs, m_project.root, ec);
            if (!ec) return r.string();
        }
        return abs;
    };

    // Whole-word search through a vector of line strings; appends to m_refs_lines
    auto search_lines = [&](const std::string& filename, const std::vector<std::string>& lines) {
        std::string disp_name = rel_path(filename);
        for (int ln = 1; ln <= (int)lines.size(); ++ln) {
            const std::string& text = lines[ln - 1];
            size_t pos = 0;
            while ((pos = text.find(token, pos)) != std::string::npos) {
                bool before_ok = (pos == 0) ||
                    !(std::isalnum((unsigned char)text[pos - 1]) || text[pos - 1] == '_');
                size_t end_pos = pos + token.size();
                bool after_ok  = (end_pos >= text.size()) ||
                    !(std::isalnum((unsigned char)text[end_pos]) || text[end_pos] == '_');
                if (before_ok && after_ok) {
                    // Trim leading whitespace for readability
                    size_t first_nonspace = text.find_first_not_of(" \t");
                    std::string trimmed = (first_nonspace == std::string::npos) ? text : text.substr(first_nonspace);

                    CompileMessage msg;
                    msg.filename  = filename;
                    msg.line      = ln;
                    msg.col       = (int)pos + 1;
                    msg.type      = CompileMessage::CMSG_NOTE;
                    const std::string head = disp_name + ":" + std::to_string(ln) + ": ";
                    msg.full_text = head + trimmed;
                    m_refs_lines.push_back(std::move(msg));
                    const size_t lead = first_nonspace == std::string::npos ? 0 : first_nonspace;
                    m_refs_hl.push_back({(int)(head.size() + pos - lead), (int)token.size()});
                }
                pos = end_pos;
            }
        }
    };

    // Search all open buffers (includes unsaved edits)
    std::set<std::string> searched;
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        const EditorBuffer& b = m_bufferManager->getBuffer(i);
        if (b.filename.empty()) continue;
        searched.insert(b.filename);
        std::vector<std::string> lines;
        for (const Line* p = b.document_head; p; p = p->next)
            lines.push_back(p->text);
        search_lines(b.filename, lines);
    }

    // Search project source files not already in an open buffer
    if (!m_project.root.empty()) {
        auto add_file = [&](const std::string& rel) {
            std::string abs = (fs::path(m_project.root) / rel).string();
            if (searched.count(abs)) return;
            searched.insert(abs);
            std::ifstream f(abs);
            if (!f) return;
            std::vector<std::string> lines;
            std::string line;
            while (std::getline(f, line)) lines.push_back(line);
            search_lines(abs, lines);
        };

        for (const auto& tgt : m_project.targets)
            for (const auto& src : tgt.sources)
                add_file(src);
    }

    if (m_refs_lines.empty()) {
        msgwin("No references found for '" + token + "'.");
        return;
    }

    m_refs_title = " References: " + token + " (" + std::to_string(m_refs_lines.size()) + " found) ";
    m_refs_visible = true;
    m_project_panel_focused = false;   // the results take the keys
    m_renderer->hideCursor();
    handleResize();
}

void TextEditor::drawRefsWindow() {
    int h = std::max(5, m_renderer->getHeight() / 4);
    int w = m_text_area_end_x - m_text_area_start_x + 4;
    int starty = m_renderer->getHeight() - h - 1;
    int startx = m_text_area_start_x - 1;
    int text_height = h - 2;

    std::string title = m_refs_title;
    if ((int)title.size() > w - 4) title = title.substr(0, w - 7) + "... ";
    m_renderer->drawBoxWithTitle(startx, starty, w, h, Renderer::CP_DIALOG,
                                 Renderer::BoxStyle::DOUBLE, title,
                                 Renderer::CP_DIALOG_TITLE, A_BOLD);

    // Background fill
    wattron(stdscr, COLOR_PAIR(Renderer::CP_DIALOG));
    for (int i = 1; i < h - 1; ++i)
        mvwaddstr(stdscr, starty + i, startx + 1, std::string(w - 2, ' ').c_str());
    wattroff(stdscr, COLOR_PAIR(Renderer::CP_DIALOG));

    listPaneFollow(m_refs_pane, startx, starty, w, h, m_refs_scroll_pos,
                   m_refs_cursor_pos, (int)m_refs_lines.size());

    for (int i = 0; i < text_height; ++i) {
        int idx = m_refs_scroll_pos + i;
        if (idx >= (int)m_refs_lines.size()) break;
        const auto& msg = m_refs_lines[idx];
        bool selected = (idx == m_refs_cursor_pos);

        if (selected) {
            wattron(stdscr, COLOR_PAIR(Renderer::CP_HIGHLIGHT));
            mvwaddstr(stdscr, starty + 1 + i, startx + 1, std::string(w - 2, ' ').c_str());
            wattroff(stdscr, COLOR_PAIR(Renderer::CP_HIGHLIGHT));
        }

        std::string display = msg.full_text;
        if ((int)display.size() > w - 4) display = display.substr(0, w - 4);
        m_renderer->drawText(startx + 2, starty + 1 + i, display,
                             selected ? Renderer::CP_HIGHLIGHT : Renderer::CP_DIALOG);
        // The match itself, marked (byte offsets: columns while the text is ASCII).
        if (idx < (int)m_refs_hl.size()) {
            const auto [hs, hn] = m_refs_hl[idx];
            if (hs >= 0 && hn > 0 && hs < (int)display.size())
                m_renderer->drawText(startx + 2 + hs, starty + 1 + i,
                                     display.substr(hs, std::min<int>(hn, (int)display.size() - hs)),
                                     Renderer::CP_SELECTION);
        }
    }

    listPaneBar(m_refs_pane, m_refs_scroll_pos, (int)m_refs_lines.size());
    // (its keys are in the status bar - drawStatusBar)
}

// A file's name as Find in Files and Quick Open show it: relative to `root`
// when it is inside it, else the full path, with ~ for the home folder.
static std::string displayPath(const std::string& abs, const std::filesystem::path& root)
{
    namespace fs = std::filesystem;
    if (!root.empty()) {
        const std::string r = fs::path(abs).lexically_relative(root).generic_string();
        if (!r.empty() && r.rfind("..", 0) != 0) return r;
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        const std::string h = home;
        if (abs.size() > h.size() && abs.compare(0, h.size(), h) == 0 && abs[h.size()] == '/')
            return "~" + abs.substr(h.size());
    }
    return abs;
}

// The word under the cursor, or the selection when it is on one line - what
// Find in Files starts with.
std::string TextEditor::wordOrSelectionAtCursor() {
    if (currentBufferIdx() == -1) return {};
    EditorBuffer& buf = currentBuffer();
    if (!buf.current_line) return {};
    if (buf.selecting && buf.selection_anchor_line == buf.current_line &&
        buf.selection_anchor_col != buf.cursor_col) {
        const int a = std::min(buf.selection_anchor_col, buf.cursor_col);
        const int b = std::max(buf.selection_anchor_col, buf.cursor_col);
        return buf.current_line->text.substr(a - 1, b - a);
    }
    const std::string& t = buf.current_line->text;
    auto word = [&](int i) { return i >= 0 && i < (int)t.size() &&
                             (std::isalnum((unsigned char)t[i]) || t[i] == '_'); };
    int c = buf.cursor_col - 1;
    if (!word(c) && word(c - 1)) --c;   // just after a word
    if (!word(c)) return {};
    int s = c, e = c;
    while (word(s - 1)) --s;
    while (word(e)) ++e;
    return t.substr(s, e - s);
}

// Opens a result's file at its line, placed in the upper part of the window so
// the results pane (over the bottom quarter) does not cover it.
void TextEditor::showResultLine(const CompileMessage& msg) {
    if (msg.filename.empty()) return;
    openFileAtLine(msg.filename, msg.line, msg.col);
    if (currentBufferIdx() == -1 || msg.line <= 0) return;
    const int page = m_text_area_end_y - m_text_area_start_y + 1;
    scrollToLine(std::max(0, msg.line - 1 - page / 4));
    update_cursor_and_scroll();
}

void TextEditor::FindInFiles() {
    namespace fs = std::filesystem;

    // Where it can look. Without a project: the current file's folder.
    enum Scope { PROJECT_FILES, PROJECT_FOLDER, FILE_FOLDER, OPEN_WINDOWS };
    std::string cur_dir;
    if (currentBufferIdx() != -1 && !currentBuffer().is_new_file && !currentBuffer().filename.empty())
        cur_dir = fs::path(get_full_path(currentBuffer().filename)).parent_path().string();
    const bool has_project = !m_project.name.empty();

    std::vector<Scope> kinds;
    std::vector<std::pair<std::string, std::string>> scopes;
    if (has_project) {
        kinds.push_back(PROJECT_FILES);
        scopes.push_back({"Project files", "The project's sources, headers and build files."});
        kinds.push_back(PROJECT_FOLDER);
        scopes.push_back({"Project folder", "All files in the project folder, except build/ and hidden ones."});
    } else if (!cur_dir.empty()) {
        kinds.push_back(FILE_FOLDER);
        scopes.push_back({"Current folder", "All files in " + cur_dir + " and below."});
    }
    kinds.push_back(OPEN_WINDOWS);
    scopes.push_back({"Open windows", "The files open in windows, with their unsaved changes."});

    FindInFilesOptions opts = m_fif_opts;
    const std::string start = wordOrSelectionAtCursor();
    if (!start.empty()) opts.text = start;
    opts.scope = 0;
    for (int i = 0; i < (int)kinds.size(); ++i)
        if (kinds[i] == m_fif_scope_kind) opts.scope = i;

    if (!FindInFilesDialog::show(*m_renderer, opts, scopes)) { handleResize(); return; }
    m_fif_opts       = opts;
    m_fif_scope_kind = kinds[opts.scope];
    const Scope scope = kinds[opts.scope];

    filesearch::Matcher matcher({opts.text, opts.match_case, opts.whole_word, opts.regex});
    if (!matcher.ok()) { msgwin(matcher.error()); handleResize(); return; }

    // The files, as absolute paths, and the root their names are shown against.
    std::vector<std::string> files;
    fs::path shown_root = has_project ? fs::path(m_project.root) : fs::path(cur_dir);
    std::set<std::string> seen;
    auto add = [&](const fs::path& p) {
        const std::string abs = p.lexically_normal().string();
        if (seen.insert(abs).second) files.push_back(abs);
    };
    switch (scope) {
    case PROJECT_FILES: {
        const fs::path root(m_project.root);
        if (!m_project.buildFile().empty()) add(root / m_project.buildFile());
        for (const auto& a : m_project.aux_build_files) add(root / a);
        for (const auto& t : m_project.targets)
            for (const auto& s : t.sources) add(root / s);
        break;
    }
    case PROJECT_FOLDER:
    case FILE_FOLDER:
        for (const auto& rel : filesearch::listFiles(shown_root)) add(shown_root / rel);
        break;
    case OPEN_WINDOWS:
        for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
            const EditorBuffer& b = m_bufferManager->getBuffer(i);
            if (!b.filename.empty()) add(fs::path(get_full_path(b.filename)));
        }
        break;
    }

    // Files open in a window are searched as they are there, unsaved changes included.
    std::map<std::string, size_t> open_buf;
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        const EditorBuffer& b = m_bufferManager->getBuffer(i);
        if (!b.filename.empty())
            open_buf[fs::path(get_full_path(b.filename)).lexically_normal().string()] = i;
    }

    // Say so while it works: a big folder takes a moment.
    {
        const int h = m_renderer->getHeight(), w = m_renderer->getWidth();
        m_renderer->drawText(0, h - 1, std::string(w, ' '), Renderer::CP_STATUS_BAR);
        m_renderer->drawText(1, h - 1, "Searching " + std::to_string(files.size()) + " files...",
                             Renderer::CP_STATUS_BAR_HIGHLIGHT);
        m_renderer->refresh();
    }

    constexpr size_t kMaxResults = 10000;
    constexpr std::uintmax_t kMaxFileSize = 16u << 20;
    std::vector<CompileMessage> results;
    std::vector<std::pair<int, int>> hl;
    size_t total_hits = 0, files_hit = 0;
    bool capped = false;
    std::vector<std::pair<size_t, size_t>> hits;

    for (const std::string& abs : files) {
        std::vector<std::string> lines;
        if (auto it = open_buf.find(abs); it != open_buf.end()) {
            for (const Line* p = m_bufferManager->getBuffer(it->second).document_head; p; p = p->next)
                lines.push_back(p->text);
        } else {
            std::error_code ec;
            const auto size = fs::file_size(abs, ec);
            if (ec || size > kMaxFileSize) continue;
            std::ifstream f(abs, std::ios::binary);
            if (!f) continue;
            std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (filesearch::looksBinary(data)) continue;
            std::size_t s = 0;
            while (s <= data.size()) {
                std::size_t e = data.find('\n', s);
                if (e == std::string::npos) e = data.size();
                std::string ln = data.substr(s, e - s);
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                lines.push_back(std::move(ln));
                s = e + 1;
            }
            if (!data.empty() && data.back() == '\n') lines.pop_back();   // no line after the last newline
        }

        const std::string shown = displayPath(abs, shown_root);
        bool hit_here = false;
        for (int ln = 0; ln < (int)lines.size(); ++ln) {
            matcher.find(lines[ln], hits);
            if (hits.empty()) continue;
            total_hits += hits.size();
            hit_here = true;

            // One row per line, its first match marked. A match far along a
            // long line is brought into view by cutting the start.
            const std::string& text = lines[ln];
            const size_t lead = std::min(text.find_first_not_of(" \t"), text.size());
            size_t from = lead;
            std::string snippet_prefix;
            if (hits[0].first > lead + 50) { from = hits[0].first - 20; snippet_prefix = "..."; }
            const std::string head = shown + ":" + std::to_string(ln + 1) + ": " + snippet_prefix;

            CompileMessage msg;
            msg.filename  = abs;
            msg.line      = ln + 1;
            msg.col       = (int)hits[0].first + 1;
            msg.type      = CompileMessage::CMSG_NOTE;
            msg.full_text = head + text.substr(from);
            results.push_back(std::move(msg));
            hl.push_back({(int)(head.size() + hits[0].first - from), (int)hits[0].second});
            if (results.size() >= kMaxResults) { capped = true; break; }
        }
        if (hit_here) ++files_hit;
        if (capped) break;
    }

    if (results.empty()) {
        msgwin("No matches for \"" + opts.text + "\".");
        handleResize();
        return;
    }
    m_refs_lines      = std::move(results);
    m_refs_hl         = std::move(hl);
    m_refs_token      = opts.text;
    m_refs_title      = " Find in Files: \"" + opts.text + "\" - " + std::to_string(total_hits) +
                        (total_hits == 1 ? " match" : " matches") + " in " + std::to_string(files_hit) +
                        (files_hit == 1 ? " file" : " files") + (capped ? " (stopped at 10000 lines)" : "") + " ";
    m_refs_scroll_pos = 0;
    m_refs_cursor_pos = 0;
    m_refs_visible    = true;
    m_project_panel_focused = false;   // the results take the keys
    m_renderer->hideCursor();
    handleResize();
}

void TextEditor::GoToSymbol() {
    namespace fs = std::filesystem;
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buf = currentBuffer();

    std::vector<std::string> lines;
    for (const Line* p = buf.document_head; p; p = p->next) lines.push_back(p->text);

    std::vector<OutlineSymbol> syms;
    std::string typed;   // what was typed while waiting: the search starts with it
    if (buf.syntax_type == EditorBuffer::ST_C_CPP) {
        // The background parse's outline, while the file still reads as it did
        // then (every symbol's name on its line); else a quick parse of its own.
        bool fresh = false;
        if (buf.semantic_cache) {
            std::shared_ptr<std::vector<OutlineSymbol>> cached;
            {
                std::lock_guard<std::mutex> lk(buf.semantic_cache->mutex);
                cached = buf.semantic_cache->outline;
            }
            if (cached) {
                fresh = true;
                for (const auto& s : *cached)
                    if (s.line == 0 || s.line > lines.size() ||
                        lines[s.line - 1].find(s.name) == std::string::npos) { fresh = false; break; }
                if (fresh) syms = *cached;
            }
        }
        if (!fresh) {
            struct Job { std::atomic<bool> done{false}; bool ok = false;
                         std::vector<OutlineSymbol> syms; std::string error; };
            auto job = std::make_shared<Job>();
            const std::string abs = get_full_path(buf.filename);
            std::string content;
            for (const auto& l : lines) content += l + "\n";
            const CompilerSettings settings = buf.compiler_settings;
            BuildSystem* build = m_buildSystem.get();
            std::thread([job, abs, content, settings, build]() {
                // Not cguess.py's guess, unless known already: it can take many
                // seconds, and the file's own declarations need no include paths.
                const std::vector<std::string> args = build->getClangArguments(abs, settings, false);
                job->ok = outline::parse(abs, content, args, job->syms, job->error);
                job->done.store(true);
            }).detach();

            // Wait with a spinner; Esc gives up (the parse finishes on its own).
            const char spin[] = {'|', '/', '-', '\\'};
            int k = 0;
            while (!job->done.load()) {
                const int w = m_renderer->getWidth(), h = m_renderer->getHeight();
                m_renderer->drawText(0, h - 1, std::string(w, ' '), Renderer::CP_STATUS_BAR);
                m_renderer->drawText(1, h - 1, std::string("Reading the file's symbols ") + spin[k++ % 4] +
                                     "  (Esc to cancel)", Renderer::CP_STATUS_BAR);
                m_renderer->refresh();
                timeout(120);
                wint_t ch = ERR;
                wget_wch(stdscr, &ch);
                timeout(-1);
                if (ch == 27) { requeueAltKey(); handleResize(); return; }
                if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
                    if (!typed.empty()) typed.pop_back();
                } else if (ch != (wint_t)ERR && ch > 31 && ch < 127) {
                    typed += (char)ch;   // symbol names are ASCII
                }
            }
            drawStatusBar();   // the spinner's line, back to the usual one
            m_renderer->refresh();
            if (!job->ok) { msgwin(job->error); handleResize(); return; }
            syms = std::move(job->syms);
        }
        // With the macros, read from the text, in line order.
        for (auto& m : outline::fromText(lines, EditorBuffer::ST_C_CPP)) syms.push_back(std::move(m));
        std::stable_sort(syms.begin(), syms.end(), [](const OutlineSymbol& a, const OutlineSymbol& b) {
            return a.line != b.line ? a.line < b.line : a.col < b.col;
        });
    } else {
        syms = outline::fromText(lines, buf.syntax_type);
        if (syms.empty() && buf.syntax_type != EditorBuffer::ST_MAKEFILE &&
            buf.syntax_type != EditorBuffer::ST_ASSEMBLY && buf.syntax_type != EditorBuffer::ST_CMAKE) {
            msgwin("Go to Symbol works in C/C++ files, makefiles, CMake files and assembly.");
            handleResize();
            return;
        }
    }
    const std::string fname = get_filename_from_path(buf.filename);
    if (syms.empty()) { msgwin("No symbols in " + fname + "."); handleResize(); return; }

    std::vector<QuickOpenItem> items;
    items.reserve(syms.size());
    for (const auto& s : syms)
        items.push_back({s.name, std::string(), false,
                         s.kind + (s.scope.empty() ? std::string() : "  " + s.scope)});
    int unused_line = 0;
    std::string query = typed;
    const int idx = QuickOpenDialog::show(*m_renderer, items, query, unused_line,
                                          QuickOpenDialog::Mode::Symbols);
    if (idx < 0) { handleResize(); return; }

    // To it, in this window, with the line in the upper part of the view.
    EditorBuffer& b = currentBuffer();
    const int target = std::clamp((int)syms[idx].line, 1, std::max(1, b.total_lines));
    ClearSelection();
    b.current_line     = b.document_head;
    for (int i = 1; i < target && b.current_line->next; ++i) b.current_line = b.current_line->next;
    b.current_line_num = target;
    b.cursor_col       = std::max(1, (int)syms[idx].col);
    const int page = m_text_area_end_y - m_text_area_start_y + 1;
    scrollToLine(std::max(0, target - 1 - page / 4));
    update_cursor_and_scroll();
    m_renderer->showCursor();
    handleResize();
}

void TextEditor::QuickOpen() {
    namespace fs = std::filesystem;

    // Names are shown relative to the project root (or the current file's folder).
    fs::path base;
    if (!m_project.name.empty())
        base = m_project.root;
    else if (currentBufferIdx() != -1 && !currentBuffer().is_new_file && !currentBuffer().filename.empty())
        base = fs::path(get_full_path(currentBuffer().filename)).parent_path();

    std::vector<QuickOpenItem> items;
    std::set<std::string> seen;
    auto add = [&](const fs::path& p, bool open) {
        const std::string abs = p.lexically_normal().string();
        if (!seen.insert(abs).second) return;
        items.push_back({displayPath(abs, base), abs, open});
    };

    // Before anything is typed the list starts with the open windows, then the
    // recent files, then the project's files and everything else under it.
    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        const EditorBuffer& b = m_bufferManager->getBuffer(i);
        if (!b.filename.empty() && !b.is_new_file) add(fs::path(get_full_path(b.filename)), true);
    }
    for (const auto& r : m_config.recent_files) {
        std::error_code ec;
        if (fs::is_regular_file(r, ec)) add(fs::path(r), false);
    }
    if (!m_project.name.empty()) {
        const fs::path root(m_project.root);
        if (!m_project.buildFile().empty()) add(root / m_project.buildFile(), false);
        for (const auto& a : m_project.aux_build_files) add(root / a, false);
        for (const auto& t : m_project.targets)
            for (const auto& s : t.sources) add(root / s, false);
    }
    if (!base.empty())
        for (const auto& rel : filesearch::listFiles(base)) add(base / rel, false);

    if (items.empty()) { msgwin("No files to open: open a project or a file first."); return; }

    int line = 0;
    std::string query;   // starts empty: typing at once is what it is for
    const int idx = QuickOpenDialog::show(*m_renderer, items, query, line);
    if (idx < 0) { handleResize(); return; }

    const std::string& abs = items[idx].abs;
    addRecentFile(abs);
    openFileAtLine(abs, line, 1);
    m_project_panel_focused = false;
    m_renderer->showCursor();
    handleResize();
}

void TextEditor::drawCompileOutputWindow() {
    // --- New Layout Calculation ---
    int h = m_renderer->getHeight() / 4;
    if (h < 5) h = 5; // Ensure a minimum height
    int w = m_text_area_end_x - m_text_area_start_x + 4; // Extend width to the edge
    int starty = m_renderer->getHeight() - h - 1; // Move one row up
    int startx = m_text_area_start_x - 1;

    // --- Draw UI Elements ---
    std::string bld_title = m_project.name.empty()
        ? " Compiler Output "
        : " Build: " + m_project.name + " ";
    m_renderer->drawBoxWithTitle(startx, starty, w, h, Renderer::CP_DIALOG, Renderer::BoxStyle::DOUBLE,
                                 bld_title, Renderer::CP_DIALOG_TITLE, A_BOLD);

    // Draw the background
    wattron(stdscr, COLOR_PAIR(Renderer::CP_DIALOG));
    for (int i = 1; i < h - 1; ++i) {
        mvwaddstr(stdscr, starty + i, startx + 1, std::string(w - 2, ' ').c_str());
    }
    wattroff(stdscr, COLOR_PAIR(Renderer::CP_DIALOG));

    // --- Draw Content and Handle Scrolling ---
    int text_height = h - 2;
    const int avail = std::max(0, w - 4);   // columns available for one line of text

    listPaneFollow(m_out_pane, startx, starty, w, h, m_compile_output_scroll_pos,
                   m_compile_output_cursor_pos, (int)m_compile_output_lines.size());

    // Draw the scrollable text content
    for (int i = 0; i < text_height; ++i) {
        int line_idx = m_compile_output_scroll_pos + i;
        if (line_idx < (int)m_compile_output_lines.size()) {
            const auto& msg = m_compile_output_lines[line_idx];
            // The echoed build commands are several hundred characters of mostly
            // absolute paths; summarize them to the pane's width rather than
            // clipping off the source and output names at the end.
            std::string line_to_draw = BuildSystem::summarizeOutputLine(msg.full_text, (size_t)avail);

            int color = Renderer::CP_DIALOG;
            switch(msg.type) {
            case CompileMessage::CMSG_ERROR: color = Renderer::CP_COMPILE_ERROR; break;
            case CompileMessage::CMSG_WARNING: color = Renderer::CP_COMPILE_WARNING; break;
            default: break;
            }

            // Highlight the selected line
            if (line_idx == m_compile_output_cursor_pos) {
                // Draw a full-width highlight bar
                wattron(stdscr, COLOR_PAIR(Renderer::CP_HIGHLIGHT));
                mvwaddstr(stdscr, starty + 1 + i, startx + 1, std::string(w - 2, ' ').c_str());
                wattroff(stdscr, COLOR_PAIR(Renderer::CP_HIGHLIGHT));
            }

            if ((int)line_to_draw.length() > avail) {
                line_to_draw = line_to_draw.substr(0, avail);
            }

            // Use highlight color for text on the selected line
            int text_color = (line_idx == m_compile_output_cursor_pos) ? Renderer::CP_HIGHLIGHT : color;
            m_renderer->drawText(startx + 2, starty + 1 + i, line_to_draw, text_color);
        }
    }

    listPaneBar(m_out_pane, m_compile_output_scroll_pos, (int)m_compile_output_lines.size());
}

void TextEditor::listPaneFollow(ListPane& p, int x, int y, int w, int h,
                                int& scroll, int cursor, int count) {
    p.x = x; p.y = y; p.w = w; p.h = h;
    const int rows = h - 2;
    if (cursor != p.seen_cursor) {           // moved: bring it into view
        p.seen_cursor = cursor;
        if (cursor < scroll) scroll = cursor;
        if (cursor >= scroll + rows) scroll = cursor - rows + 1;
    }
    scroll = std::clamp(scroll, 0, std::max(0, count - rows));
}

void TextEditor::listPaneBar(ListPane& p, int scroll, int count) {
    const int rows = p.h - 2;
    p.bar.layout(p.x + p.w - 1, p.y + 1, rows, true, count, rows, scroll);
    if (p.bar.needed() && rows >= 3) p.bar.draw(*m_renderer, Renderer::CP_DIALOG_TITLE);
}

bool TextEditor::listPaneMouse(ListPane& p, bool visible, int& scroll, int& cursor, int count,
                               int mx, int my, bool press, bool motion, bool release,
                               bool scroll_up, bool scroll_dn) {
    const int rows = p.h - 2;
    int top;
    if (p.bar.dragging()) {
        if (p.bar.mouse(mx, my, press, motion, release, top)) scroll = top;
        return true;
    }
    if (!visible || p.w <= 0) return false;
    if (mx < p.x || mx >= p.x + p.w || my < p.y || my >= p.y + p.h) return false;
    if (scroll_up || scroll_dn) {
        scroll = std::clamp(scroll + (scroll_up ? -3 : 3), 0, std::max(0, count - rows));
        return true;
    }
    if (!press) return true;            // moves and releases over it: nothing to do
    if (p.bar.needed() && rows >= 3 && p.bar.mouse(mx, my, true, false, false, top)) {
        scroll = top;
        return true;
    }
    const int line = scroll + (my - (p.y + 1));
    if (my > p.y && my < p.y + p.h - 1 && line < count) {
        cursor = line;                  // a click selects the line (Enter goes to it)
        p.seen_cursor = line;           // already in view
    }
    return true;
}




bool TextEditor::isAtSearchMatch() {
    if (m_search_term.empty() || currentBufferIdx() == -1) return false;
    const auto& buf = currentBuffer();
    if (!buf.selecting || buf.selection_anchor_line != buf.current_line) return false;

    int start = buf.selection_anchor_col;
    int end   = buf.cursor_col;
    if (start > end) std::swap(start, end);

    int len = static_cast<int>(m_search_term.length());
    if (end - start != len) return false;

    const std::string& text = buf.current_line->text;
    if (start - 1 + len > static_cast<int>(text.size())) return false;

    std::string selected  = text.substr(start - 1, len);
    std::string lower_sel = selected,    lower_term = m_search_term;
    std::transform(lower_sel.begin(),  lower_sel.end(),  lower_sel.begin(),  ::tolower);
    std::transform(lower_term.begin(), lower_term.end(), lower_term.begin(), ::tolower);
    return lower_sel == lower_term;
}

void TextEditor::ActivateReplace() {
    if (currentBufferIdx() == -1) return;
    if (currentBuffer().read_only) { msgwin("Buffer is Read-Only."); return; }

    auto find_next_cb = [this](const std::string& find,
                               const std::string& /*replace*/,
                               std::string& status) {
        if (find.empty()) { status = ""; return; }
        m_search_term = find;
        PerformSearch(true);
        if (m_search_match_total > 0)
            status = std::to_string(m_search_match_current) + " of " +
                     std::to_string(m_search_match_total) + " matches";
        else
            status = "No matches found";
    };

    auto replace_cb = [this](const std::string& find,
                             const std::string& replace,
                             std::string& status) {
        if (find.empty()) { status = ""; return; }
        m_search_term  = find;
        m_replace_term = replace;
        PerformReplace();
        if (m_search_match_total > 0)
            status = std::to_string(m_search_match_current) + " of " +
                     std::to_string(m_search_match_total) + " matches";
        else
            status = "No more matches";
    };

    auto replace_all_cb = [this](const std::string& find,
                                 const std::string& replace,
                                 std::string& status) {
        if (find.empty()) { status = ""; return; }
        m_search_term  = find;
        m_replace_term = replace;
        CreateUndoPoint(currentBuffer());
        int n = SearchEngine::replaceAll(currentBuffer(), m_search_term, m_replace_term);
        if (n > 0) currentBuffer().changed = true;
        ClearSelection();
        update_cursor_and_scroll();
        m_search_match_total = m_search_match_current = 0;
        status = "Replaced " + std::to_string(n) + " occurrence(s)";
    };

    auto bg_refresh = [this]() {
        drawEditorState(0);
    };

    ReplaceDialog::show(*m_renderer, m_search_term, m_replace_term,
                        find_next_cb, replace_cb, replace_all_cb, bg_refresh);
}

void TextEditor::PerformReplace() {
    if (m_search_term.empty()) return;

    if (isAtSearchMatch()) {
        DeleteSelection();
        currentBuffer().current_line->text.insert(currentBuffer().cursor_col - 1, m_replace_term);
        currentBuffer().cursor_col += m_replace_term.length();
        currentBuffer().changed = true;
    }

    PerformSearch(true);
}

void TextEditor::handleToggleComment() {
    if (currentBufferIdx() == -1) return;
    EditorBuffer& buffer = currentBuffer();
    CreateUndoPoint(buffer);

    if (!buffer.selecting) {
        // --- SINGLE LINE COMMENT/UNCOMMENT ---
        std::string& line_text = buffer.current_line->text;
        size_t first_char_pos = line_text.find_first_not_of(" \t");

        if (first_char_pos != std::string::npos && line_text.substr(first_char_pos, 2) == "//") {
            // UNCOMMENT: Remove the // and an optional space after it
            line_text.erase(first_char_pos, 2);
            if (line_text.length() > first_char_pos && line_text[first_char_pos] == ' ') {
                line_text.erase(first_char_pos, 1);
            }
        } else {
            // COMMENT: Add // before the first non-whitespace character
            if (first_char_pos != std::string::npos) {
                line_text.insert(first_char_pos, "// ");
            } else {
                line_text.insert(0, "// ");
            }
        }
    } else {
        // --- MULTI-LINE (BLOCK) COMMENT/UNCOMMENT ---
        Line* p_start = buffer.selection_anchor_line;
        int p_start_linenum = buffer.selection_anchor_linenum;
        Line* p_end = buffer.current_line;
        int p_end_linenum = buffer.current_line_num;

        if (p_start_linenum > p_end_linenum) {
            std::swap(p_start, p_end);
        }

        // Check if ALL selected lines are already commented
        bool all_are_commented = true;
        Line* p_check = p_start;
        while (true) {
            size_t first_char_pos = p_check->text.find_first_not_of(" \t");
            // A line is considered "not commented" if it's not empty and doesn't start with //
            if (first_char_pos != std::string::npos && p_check->text.substr(first_char_pos, 2) != "//") {
                all_are_commented = false;
                break;
            }
            // Empty lines in the selection don't disqualify an uncomment operation
            if (p_check == p_end) break;
            p_check = p_check->next;
        }

        // Apply the operation to all lines in the selection range
        Line* p_apply = p_start;
        while (true) {
            if (all_are_commented) {
                // UNCOMMENT
                size_t first_char_pos = p_apply->text.find_first_not_of(" \t");
                if (first_char_pos != std::string::npos && p_apply->text.substr(first_char_pos, 2) == "//") {
                    p_apply->text.erase(first_char_pos, 2);
                    if (p_apply->text.length() > first_char_pos && p_apply->text[first_char_pos] == ' ') {
                        p_apply->text.erase(first_char_pos, 1);
                    }
                }
            } else {
                // COMMENT: Skip empty lines
                if (!p_apply->text.empty()) {
                    size_t first_char_pos = p_apply->text.find_first_not_of(" \t");
                    if (first_char_pos != std::string::npos) {
                        p_apply->text.insert(first_char_pos, "// ");
                    }
                }
            }

            if (p_apply == p_end) break;
            p_apply = p_apply->next;
        }
    }

    buffer.changed = true;
    update_cursor_and_scroll();
}

void TextEditor::msgwin(const std::string& s) {
    MessageDialog::show(*m_renderer, s);
}

void TextEditor::GoToLineDialog() {
    if (currentBufferIdx() == -1) return;
    int line = GoToLineDialog::show(*m_renderer, currentBuffer().current_line_num, currentBuffer().total_lines);
    if (line != -1) {
        currentBuffer().current_line_num = line;
        update_cursor_and_scroll();
    }
}

void TextEditor::CompileOptionsDialog() {
    if (refuseForProject(EditorAction::ACT_COMPILE_OPTIONS)) return;
    if (!m_project.name.empty()) {
        // Project mode: settings belong to the project, preview shows cmake/make/meson command
        CompileOptionsDialog::show(*m_renderer, *m_buildSystem,
                                   m_project.compiler_settings, &m_project, "");
        m_project.cpp_standard = m_project.compiler_settings.cpp_standard;  // keep legacy field in sync
        m_project.save();
    } else {
        if (currentBufferIdx() == -1) return;
        // Per-file mode: settings belong to the current buffer
        CompileOptionsDialog::show(*m_renderer, *m_buildSystem,
                                   currentBuffer().compiler_settings, nullptr,
                                   currentBuffer().filename);
    }
}

void TextEditor::AboutBox() {
    std::string iconPath;
#ifdef GEDI_GUI
    // Locate the product logo the same way the help file is located: next to the
    // binary first, then the installed data dir. Only the SDL build shows it.
    const std::string rel = "icons/gedi_1.0-icon.png";
    std::vector<std::filesystem::path> candidates;
    if (!m_exe_dir.empty()) {
        candidates.push_back(m_exe_dir / rel);
        candidates.push_back(m_exe_dir.parent_path() / "share/gedi" / rel);
    }
    candidates.push_back(rel);
    candidates.push_back(std::filesystem::path("/usr/share/gedi") / rel);
    for (const auto& c : candidates) {
        if (std::filesystem::exists(c)) { iconPath = c.string(); break; }
    }
#endif
    AboutDialog::show(*m_renderer, iconPath);
}

#include <filesystem>
#include <vector>

void TextEditor::loadHelpFile() {
    static constexpr std::string_view kHelpFileName = "help.hlp";
    static constexpr std::string_view kAppName      = "gedi";
    std::vector<std::filesystem::path> candidatePaths;
    candidatePaths.reserve(4);
    candidatePaths.emplace_back(kHelpFileName);
    if (!m_exe_dir.empty()) {
        candidatePaths.emplace_back(m_exe_dir / kHelpFileName);
        candidatePaths.emplace_back(m_exe_dir.parent_path() / "share" / kAppName / kHelpFileName);
    }
    candidatePaths.emplace_back(std::filesystem::path("/usr/share") / kAppName / kHelpFileName);
    for (const auto& path : candidatePaths) {
        if (std::filesystem::exists(path)) {
            m_helpProvider->loadHelpFile(path.string());
            return;
        }
    }
    m_helpProvider->loadHelpFile(candidatePaths.back().string());
}

void TextEditor::showHelpDialog() {
    HelpDialog::show(*m_renderer, *m_helpProvider, m_help_history);
}

void TextEditor::ToggleProjectPanel() {
    if (!m_project_panel_open && m_project.name.empty()) {
        msgwin("No project loaded.");
        return;
    }
    // Open but the editor has the keys: go to the panel, at the current file.
    if (m_project_panel_open && !m_project_panel_focused && currentBufferIdx() != -1) {
        m_project_panel_focused = true;
        revealFileInPanel(false);
        m_renderer->hideCursor();
        handleResize();
        return;
    }
    m_project_panel_open = !m_project_panel_open;
    if (m_project_panel_open) {
        initPanelFolding();
        m_project_panel_focused = true;
        // It opens at the current file (or at the top when the project does not list it).
        if (!revealFileInPanel(false)) {
            m_project_panel_cursor = 0;
            m_project_panel_scroll = 0;
        }
    } else {
        m_project_panel_focused = false;
        m_renderer->showCursor();
    }
    handleResize();
}

bool TextEditor::revealFileInPanel(bool next) {
    namespace fs = std::filesystem;
    if (m_project.name.empty() || currentBufferIdx() == -1) return false;
    const EditorBuffer& buf = currentBuffer();
    if (buf.is_new_file || buf.filename.empty()) return false;
    const std::string abs = fs::path(get_full_path(buf.filename)).lexically_normal().string();
    const fs::path root(m_project.root);
    auto same = [&](const std::string& rel) { return (root / rel).lexically_normal().string() == abs; };

    // Every place the panel lists it: a build file (no target), or a target's source.
    struct Place { int ti, si; std::string rel; };
    std::vector<Place> places;
    if (!m_project.buildFile().empty() && same(m_project.buildFile()))
        places.push_back({-1, -1, m_project.buildFile()});
    for (const auto& a : m_project.aux_build_files)
        if (same(a)) places.push_back({-1, -1, a});
    for (int ti = 0; ti < (int)m_project.targets.size(); ++ti)
        for (int si = 0; si < (int)m_project.targets[ti].sources.size(); ++si)
            if (same(m_project.targets[ti].sources[si])) places.push_back({ti, si, m_project.targets[ti].sources[si]});
    if (places.empty()) return false;

    auto at = [](const PanelEntry& e, const Place& p) {
        return p.ti < 0 ? (e.kind == PanelEntry::BUILD_FILE && e.display == p.rel)
                        : (e.kind == PanelEntry::SOURCE_FILE && e.target_idx == p.ti && e.source_idx == p.si);
    };
    size_t pick = 0;
    if (next) {   // the place after the one the cursor is on
        const auto entries = buildPanelEntries();
        if (m_project_panel_cursor >= 0 && m_project_panel_cursor < (int)entries.size())
            for (size_t k = 0; k < places.size(); ++k)
                if (at(entries[m_project_panel_cursor], places[k])) { pick = (k + 1) % places.size(); break; }
    }
    const Place& p = places[pick];
    if (p.ti >= 0) m_panel_collapsed.erase(m_project.targets[p.ti].name);

    const auto entries = buildPanelEntries();
    for (int i = 0; i < (int)entries.size(); ++i)
        if (at(entries[i], p)) { m_project_panel_cursor = i; break; }
    // A third of the way down, so what is around it shows too.
    m_project_panel_scroll = m_project_panel_cursor - projectPanelVisibleRows() / 3;
    projectPanelKeepCursorVisible();
    return true;
}

void TextEditor::ShowFileInProjectPanel() {
    if (m_project.name.empty()) { msgwin("No project loaded."); return; }
    if (currentBufferIdx() == -1 || currentBuffer().is_new_file) { msgwin("No file to show."); return; }
    const bool was_open = m_project_panel_open;
    if (!m_project_panel_open) { m_project_panel_open = true; initPanelFolding(); }
    // Again, with the panel already on it: the next target that lists it.
    if (!revealFileInPanel(was_open && m_project_panel_focused)) {
        msgwin(get_filename_from_path(currentBuffer().filename) + " is not part of the project.");
        if (!was_open) m_project_panel_open = false;
        handleResize();
        return;
    }
    m_project_panel_focused = true;
    m_renderer->hideCursor();
    handleResize();
}

int TextEditor::panelWidth() const {
    const int want = m_project.panel_width > 0 ? m_project.panel_width : DEFAULT_PANEL_W;
    const int most = std::max(MIN_PANEL_W, m_renderer->getWidth() - MIN_EDITOR_W);
    return std::clamp(want, MIN_PANEL_W, most);
}

void TextEditor::StartPanelResize() {
    if (m_project.name.empty()) { msgwin("No project loaded."); return; }
    if (!m_project_panel_open) ToggleProjectPanel();
    if (!m_project_panel_open) return;
    m_panel_resizing        = true;
    m_panel_resize_orig     = m_project.panel_width;
    m_project_panel_focused = true;
    m_renderer->hideCursor();
}

void TextEditor::handlePanelResizeKey(wint_t ch) {
    if (ch == KEY_RESIZE) { handleResize(); return; }
    int step = 0;
    switch (ch) {
    case KEY_LEFT:   step = -1; break;
    case KEY_RIGHT:  step = +1; break;
    case KEY_SLEFT:  step = -5; break;   // Shift+arrows: bigger steps
    case KEY_SRIGHT: step = +5; break;
    case KEY_HOME:   m_project.panel_width = MIN_PANEL_W;     handleResize(); return;
    case KEY_END:    m_project.panel_width = 1 << 16;         // as wide as the screen allows
                     m_project.panel_width = panelWidth();    handleResize(); return;
    case KEY_ENTER: case 10: case 13:
        finishPanelResize(true);
        return;
    case 27: {
        const wint_t next = readAltFollower();
        if (next == (wint_t)ERR) { finishPanelResize(false); return; }   // lone Esc: undo
        // A key the terminal description lacks (Shift+Right under TERM=screen):
        // decode it and resize with it.
        if (next == '[' || next == 'O') {
            const wint_t decoded = readEscSequence(next);
            if (decoded == 0) return;                                    // nothing to do with it
            if (decoded != (wint_t)ERR) { handlePanelResizeKey(decoded); return; }
        }
        // Alt+key: keep the new width, then let the main loop run the key.
        finishPanelResize(true);
        unget_wch(next);
        unget_wch(27);
        return;
    }
    default:
        // The resize key again ends it too; anything else is ignored meanwhile.
        if (m_keyBindings->getAction(ch) == EditorAction::ACT_RESIZE_PROJECT_PANEL)
            finishPanelResize(true);
        return;
    }
    // Clamped through panelWidth(), so the stored width is always one that fits.
    m_project.panel_width = panelWidth() + step;
    m_project.panel_width = panelWidth();
    handleResize();   // the editor takes the rest of the screen
}

void TextEditor::finishPanelResize(bool keep) {
    if (!m_panel_resizing) return;
    m_panel_resizing = false;
    if (!keep) m_project.panel_width = m_panel_resize_orig;
    else       savePanelWidth();
    handleResize();
}

void TextEditor::savePanelWidth() {
    // Into the project's settings. An imported makefile that was not saved
    // as a .gproj has none - the width lasts for this session then.
    if (m_project.panel_width != m_panel_resize_orig &&
        std::filesystem::exists(m_project.projectFilePath()))
        m_project.save();
}

std::vector<PanelEntry> TextEditor::buildPanelEntries() const
{
    std::vector<PanelEntry> entries;

    // Build file at the top
    std::string build_name = m_project.buildFile();

    if (!build_name.empty()) {
        PanelEntry e;
        e.kind    = PanelEntry::BUILD_FILE;
        e.display = build_name;
        entries.push_back(std::move(e));
    }
    // Included / sub-directory makefiles of an imported project
    for (const auto& aux : m_project.aux_build_files) {
        PanelEntry e;
        e.kind    = PanelEntry::BUILD_FILE;
        e.display = aux;
        entries.push_back(std::move(e));
    }

    // One TARGET_HEADER + SOURCE_FILE entries per target
    for (int ti = 0; ti < (int)m_project.targets.size(); ++ti) {
        const auto& tgt = m_project.targets[ti];
        const bool folded = m_panel_collapsed.count(tgt.name) > 0;
        entries.push_back( PanelEntry{PanelEntry::TARGET_HEADER, tgt.name + " [" + tgt.abbr() + "]", ti, -1, folded} );
        if (folded) continue;

        for (int si = 0; si < (int)tgt.sources.size(); ++si) {
            entries.push_back( PanelEntry{PanelEntry::SOURCE_FILE, tgt.sources[si], ti, si} );
        }
    }
    return entries;
}

void TextEditor::initPanelFolding() {
    const std::string key = m_project.projectFilePath();
    if (key == m_panel_fold_project) return;
    m_panel_fold_project = key;
    m_panel_collapsed.clear();
    // A list that fits is shown whole; a longer one starts with every target folded.
    int rows = projectPanelVisibleRows();
    if (rows <= 0) rows = m_renderer->getHeight() - 6;
    if ((int)buildPanelEntries().size() > rows)
        for (const auto& t : m_project.targets) m_panel_collapsed.insert(t.name);
}

void TextEditor::projectPanelKeepCursorVisible() {
    const int count   = (int)buildPanelEntries().size();
    const int visible = std::max(1, projectPanelVisibleRows());
    m_project_panel_cursor = std::clamp(m_project_panel_cursor, 0, std::max(0, count - 1));
    if (m_project_panel_cursor < m_project_panel_scroll) m_project_panel_scroll = m_project_panel_cursor;
    if (m_project_panel_cursor >= m_project_panel_scroll + visible)
        m_project_panel_scroll = m_project_panel_cursor - visible + 1;
    m_project_panel_scroll = std::clamp(m_project_panel_scroll, 0, std::max(0, count - visible));
}

void TextEditor::setPanelFolded(int ti, bool folded) {
    // The target the cursor is in (on its header or one of its sources) keeps the cursor.
    auto before = buildPanelEntries();
    int cur_ti = -1, cur_si = -1;
    PanelEntry::Kind cur_kind = PanelEntry::BUILD_FILE;
    if (m_project_panel_cursor >= 0 && m_project_panel_cursor < (int)before.size()) {
        cur_kind = before[m_project_panel_cursor].kind;
        cur_ti   = before[m_project_panel_cursor].target_idx;
        cur_si   = before[m_project_panel_cursor].source_idx;
    }
    const int cur_row = m_project_panel_cursor - m_project_panel_scroll;   // keep its screen row

    for (int t = 0; t < (int)m_project.targets.size(); ++t) {
        if (ti >= 0 && t != ti) continue;
        if (folded) m_panel_collapsed.insert(m_project.targets[t].name);
        else        m_panel_collapsed.erase(m_project.targets[t].name);
    }

    auto after = buildPanelEntries();
    int idx = -1;
    for (int i = 0; i < (int)after.size() && idx < 0; ++i) {
        const PanelEntry& e = after[i];
        if (cur_kind == PanelEntry::BUILD_FILE) {
            if (e.kind == PanelEntry::BUILD_FILE && i == m_project_panel_cursor) idx = i;
        } else if (cur_kind == PanelEntry::SOURCE_FILE && e.kind == PanelEntry::SOURCE_FILE &&
                   e.target_idx == cur_ti && e.source_idx == cur_si) {
            idx = i;
        } else if (e.kind == PanelEntry::TARGET_HEADER && e.target_idx == cur_ti) {
            idx = i;   // its source is folded away (or it was the header): the header
            if (cur_kind == PanelEntry::SOURCE_FILE && !e.collapsed) idx = -1;   // look on for the source
        }
    }
    if (idx >= 0) m_project_panel_cursor = idx;
    m_project_panel_scroll = m_project_panel_cursor - std::max(0, cur_row);
    projectPanelKeepCursorVisible();
}

// Shows the project panel's entries from `top` on; the cursor stays in view.
void TextEditor::projectPanelScrollTo(int top) {
    const int count   = (int)buildPanelEntries().size();
    const int visible = m_text_area_end_y - m_text_area_start_y + 1;
    m_project_panel_scroll = std::clamp(top, 0, std::max(0, count - visible));
    m_project_panel_cursor = std::clamp(m_project_panel_cursor, m_project_panel_scroll,
                                        std::max(m_project_panel_scroll, m_project_panel_scroll + visible - 1));
}

void TextEditor::drawProjectPanel() {
    namespace fs = std::filesystem;

    int panel_y      = m_text_area_start_y - 1;
    int panel_h      = m_text_area_end_y - m_text_area_start_y + 3;
    int inner_w      = panelWidth() - 2;
    int visible_count = panel_h - 2;

    int title_flags = m_project_panel_focused ? A_BOLD : A_NORMAL;
    // While it is being resized: a single-line frame, as Turbo's windows do.
    m_renderer->drawBoxWithTitle(0, panel_y, panelWidth(), panel_h,
                                 Renderer::CP_DIALOG_TITLE,
                                 (m_panel_resizing || m_panel_dragging) ? Renderer::BoxStyle::SINGLE
                                                  : Renderer::BoxStyle::DOUBLE,
                                 m_project.name,
                                 Renderer::CP_DIALOG_TITLE,
                                 title_flags);

    initPanelFolding();   // first time this project's panel is shown
    auto entries = buildPanelEntries();

    if (entries.empty()) {
        std::string msg = "No files";
        int mx = (panelWidth() - (int)msg.length()) / 2;
        m_renderer->drawText(mx, panel_y + 1, msg, Renderer::CP_DEFAULT_TEXT);
        return;
    }

    // A list longer than the panel: the scrollbar in its last column.
    m_panel_bar.layout(panelWidth() - 2, panel_y + 1, visible_count, true,
                       (int)entries.size(), visible_count, m_project_panel_scroll);
    const bool has_bar = m_panel_bar.needed() && visible_count >= 3;
    const int  text_w  = has_bar ? inner_w - 1 : inner_w;

    for (int i = 0; i < visible_count; ++i) {
        int idx = m_project_panel_scroll + i;
        if (idx >= (int)entries.size()) break;

        int  row_y     = panel_y + 1 + i;
        bool is_cursor = m_project_panel_focused && (idx == m_project_panel_cursor);
        const PanelEntry& e = entries[idx];

        std::string display;
        int pair = is_cursor ? Renderer::CP_HIGHLIGHT : Renderer::CP_DEFAULT_TEXT;
        int attr = A_NORMAL;

        if (e.kind == PanelEntry::TARGET_HEADER) {
            display = (e.collapsed ? "+ " : "- ") + e.display;
            if (!is_cursor) {
                pair = Renderer::CP_DIALOG_TITLE;
                attr = A_BOLD;
            } else {
                attr = A_BOLD;
            }
        } else if (e.kind == PanelEntry::SOURCE_FILE) {
            display = "  " + fs::path(e.display).filename().string();
            if (is_cursor) attr = A_BOLD;
        } else {
            display = e.display;
            if (is_cursor) attr = A_BOLD;
        }

        if ((int)display.length() > text_w)
            display = display.substr(0, text_w);
        display += std::string(text_w - (int)display.length(), ' ');

        m_renderer->drawText(1, row_y, display, pair, attr);
    }
    if (has_bar) m_panel_bar.draw(*m_renderer, Renderer::CP_DIALOG_TITLE);
    // (the panel's keys are in the status bar while it has the focus - drawStatusBar)

    // Junction connectors where panel's right border meets editor box's left border
    // (with no window open there is no editor box: keep the panel's own corners;
    // a single-line frame while resizing keeps them too)
    if (currentBufferIdx() == -1 || m_panel_resizing || m_panel_dragging) return;
    cchar_t top_conn, bot_conn;
    setcchar(&top_conn, L"╦", WA_NORMAL, Renderer::CP_DIALOG_TITLE, NULL);
    setcchar(&bot_conn, L"╩", WA_NORMAL, Renderer::CP_DIALOG_TITLE, NULL);
    mvwadd_wch(stdscr, panel_y,                 panelWidth() - 1, &top_conn);
    mvwadd_wch(stdscr, panel_y + panel_h - 1,   panelWidth() - 1, &bot_conn);
}

void TextEditor::handleProjectPanelKey(wint_t ch) {
    if (ch == KEY_RESIZE) { handleResize(); return; }

    EditorAction action = m_keyBindings->getAction(normalizeFunctionKey(ch));   // Alt+Fn may arrive as F(n+48)
    if (action == EditorAction::ACT_TOGGLE_PROJECT_PANEL) {
        ToggleProjectPanel();
        return;
    }
    if (action == EditorAction::ACT_RESIZE_PROJECT_PANEL) {
        StartPanelResize();
        return;
    }
    if (action == EditorAction::ACT_QUICK_OPEN)    { QuickOpen();   return; }
    if (ch == KEY_IC) { addFileFromProjectPanel(); return; }   // Insert: add a file here
    if (action == EditorAction::ACT_FIND_IN_FILES) { FindInFiles(); return; }
    if (action == EditorAction::ACT_SHOW_IN_PROJECT_PANEL) { ShowFileInProjectPanel(); return; }

    auto entries = buildPanelEntries();
    int count         = (int)entries.size();
    int panel_h       = m_text_area_end_y - m_text_area_start_y + 3;
    int visible_count = panel_h - 2;

    switch (ch) {
    case KEY_UP:
        if (m_project_panel_cursor > 0) {
            m_project_panel_cursor--;
            if (m_project_panel_cursor < m_project_panel_scroll)
                m_project_panel_scroll = m_project_panel_cursor;
        }
        break;
    case KEY_DOWN:
        if (m_project_panel_cursor < count - 1) {
            m_project_panel_cursor++;
            if (m_project_panel_cursor >= m_project_panel_scroll + visible_count)
                m_project_panel_scroll = m_project_panel_cursor - visible_count + 1;
        }
        break;
    case KEY_PPAGE: case KEY_NPAGE: case KEY_HOME: case KEY_END: {
        // A page up/down moves the cursor and the list together, like the editor.
        if (count == 0) break;
        const int page = std::max(1, visible_count - 1);
        int cur = m_project_panel_cursor, top = m_project_panel_scroll;
        if (ch == KEY_PPAGE)      { cur -= page; top -= page; }
        else if (ch == KEY_NPAGE) { cur += page; top += page; }
        else if (ch == KEY_HOME)  { cur = 0; }
        else                      { cur = count - 1; }
        cur = std::clamp(cur, 0, count - 1);
        top = std::clamp(top, 0, std::max(0, count - visible_count));
        if (cur < top) top = cur;
        if (cur >= top + visible_count) top = cur - visible_count + 1;
        m_project_panel_cursor = cur;
        m_project_panel_scroll = top;
        break;
    }
    case KEY_ENTER:
    case 10:
    case 13:
    case ' ':
        if (m_project_panel_cursor >= count) break;
        if (entries[m_project_panel_cursor].kind == PanelEntry::TARGET_HEADER) {   // fold / unfold
            const PanelEntry& e = entries[m_project_panel_cursor];
            setPanelFolded(e.target_idx, !e.collapsed);
        } else if (ch != ' ') {
            openProjectPanelFile(m_project_panel_cursor);
        }
        break;
    case KEY_LEFT: {
        // On a target: fold it. On a source: go to its target.
        if (m_project_panel_cursor >= count) break;
        const PanelEntry& e = entries[m_project_panel_cursor];
        if (e.kind == PanelEntry::TARGET_HEADER) {
            if (!e.collapsed) setPanelFolded(e.target_idx, true);
        } else if (e.kind == PanelEntry::SOURCE_FILE) {
            for (int i = m_project_panel_cursor; i >= 0; --i)
                if (entries[i].kind == PanelEntry::TARGET_HEADER) { m_project_panel_cursor = i; break; }
            projectPanelKeepCursorVisible();
        }
        break;
    }
    case KEY_RIGHT: {
        // On a folded target: unfold it. On an open one: go to its first source.
        if (m_project_panel_cursor >= count) break;
        const PanelEntry& e = entries[m_project_panel_cursor];
        if (e.kind != PanelEntry::TARGET_HEADER) break;
        if (e.collapsed) {
            setPanelFolded(e.target_idx, false);
        } else if (m_project_panel_cursor + 1 < count &&
                   entries[m_project_panel_cursor + 1].kind == PanelEntry::SOURCE_FILE) {
            ++m_project_panel_cursor;
            projectPanelKeepCursorVisible();
        }
        break;
    }
    case '+': setPanelFolded(-1, false); break;   // unfold all
    case '-': setPanelFolded(-1, true);  break;   // fold all
    case KEY_DC: {
        if (m_project_panel_cursor >= count) break;
        const PanelEntry& e = entries[m_project_panel_cursor];

        if (e.kind == PanelEntry::BUILD_FILE) {
            msgwin("The build file cannot be removed from the project.");
            break;
        }

        if (e.kind == PanelEntry::TARGET_HEADER) {
            const auto& tgt = m_project.targets[e.target_idx];
            if (msgwin_yesno("Remove target '" + tgt.name + "' and all its sources?",
                             "Sources will not be deleted from disk.") != 1)
                break;
            m_project.targets.erase(m_project.targets.begin() + e.target_idx);
            m_project.save();
            regenerateBuildFile();
            // Reload build file buffer if open
            std::string build_file_name = m_project.buildFile();
            std::string bfp = (std::filesystem::path(m_project.root) / build_file_name).string();
            for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
                if (m_bufferManager->getBuffer(i).filename == bfp) {
                    read_file(m_bufferManager->getBuffer(i)); break;
                }
            }
            int new_count = (int)buildPanelEntries().size();
            if (m_project_panel_cursor >= new_count && m_project_panel_cursor > 0)
                m_project_panel_cursor--;
            if (m_project_panel_scroll > m_project_panel_cursor)
                m_project_panel_scroll = m_project_panel_cursor;
            break;
        }

        // SOURCE_FILE
        {
            int ti  = e.target_idx;
            int si  = e.source_idx;
            if (ti < 0 || ti >= (int)m_project.targets.size()) break;
            if (si < 0 || si >= (int)m_project.targets[ti].sources.size()) break;

            const std::string& rel = m_project.targets[ti].sources[si];
            if (msgwin_yesno("Remove '" + std::filesystem::path(rel).filename().string() + "' from project?",
                             "The file will not be deleted from disk.") != 1)
                break;

            std::string build_file_path = m_project.buildFilePath();
            m_project.removeFileFromBuildSystem(build_file_path, rel);

            // Reload the build file in any open buffer
            if (!build_file_path.empty()) {
                for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
                    EditorBuffer& buf = m_bufferManager->getBuffer(i);
                    if (buf.filename == build_file_path) { read_file(buf); break; }
                }
            }

            m_project.targets[ti].sources.erase(m_project.targets[ti].sources.begin() + si);
            m_project.save();
            if (m_project.build_system == "watcom") {     // template-generated: re-render
                regenerateBuildFile();
                for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
                    EditorBuffer& buf = m_bufferManager->getBuffer(i);
                    if (buf.filename == build_file_path) { read_file(buf); break; }
                }
            }

            // Clamp cursor
            int new_count = (int)buildPanelEntries().size();
            if (m_project_panel_cursor >= new_count && m_project_panel_cursor > 0)
                m_project_panel_cursor--;
            if (m_project_panel_scroll > m_project_panel_cursor)
                m_project_panel_scroll = m_project_panel_cursor;
        }
        break;
    }
    case 'm': case 'M': {
        if (m_project_panel_cursor >= count) break;
        const PanelEntry& e = entries[m_project_panel_cursor];
        if (e.kind != PanelEntry::SOURCE_FILE) break;
        int from_ti = e.target_idx;
        int from_si = e.source_idx;
        if (from_ti < 0 || from_si < 0) break;
        if (from_ti >= (int)m_project.targets.size()) break;
        if (from_si >= (int)m_project.targets[from_ti].sources.size()) break;

        int to_ti = PickTargetDialog::show(*m_renderer, m_project.targets, "Select Target", from_ti);

        if (to_ti < 0) break;

        const std::string rel = m_project.targets[from_ti].sources[from_si];
        m_project.targets[from_ti].sources.erase(
            m_project.targets[from_ti].sources.begin() + from_si);
        m_project.targets[to_ti].sources.push_back(rel);
        m_project.save();
        regenerateBuildFile();

        // Reload build file buffer if open
        std::string build_file_name = m_project.buildFile();
        std::string bfp = (std::filesystem::path(m_project.root) / build_file_name).string();
        for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
            if (m_bufferManager->getBuffer(i).filename == bfp) {
                read_file(m_bufferManager->getBuffer(i)); break;
            }
        }

        int new_count = (int)buildPanelEntries().size();
        if (m_project_panel_cursor >= new_count && m_project_panel_cursor > 0)
            m_project_panel_cursor--;
        if (m_project_panel_scroll > m_project_panel_cursor)
            m_project_panel_scroll = m_project_panel_cursor;
        break;
    }
    case '\t':
        if (currentBufferIdx() == -1) break;   // no window to move the focus to
        m_project_panel_focused = false;
        m_renderer->showCursor();
        break;
    case 27:
        if (handleEscOrAlt()) break;
        ToggleProjectPanel();
        break;
    default:
        break;
    }
}

void TextEditor::openProjectPanelFile(int index) {
    namespace fs = std::filesystem;

    auto entries = buildPanelEntries();
    if (index < 0 || index >= (int)entries.size()) return;
    const PanelEntry& e = entries[index];

    // TARGET_HEADER entries don't open a file - just ignore
    if (e.kind == PanelEntry::TARGET_HEADER) return;

    std::string rel;
    if (e.kind == PanelEntry::BUILD_FILE) {
        rel = e.display;
    } else {
        // SOURCE_FILE: use the relative path stored in the entry
        rel = e.display;
    }

    std::string full = (fs::path(m_project.root) / rel).lexically_normal().string();

    for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
        if (m_bufferManager->getBuffer(i).filename == full) {
            SwitchToBuffer((int)i);
            m_project_panel_open    = false;
            m_project_panel_focused = false;
            m_renderer->showCursor();
            handleResize();
            return;
        }
    }

    if (fs::exists(full)) {
        DoNew();
        currentBuffer().filename = full;
        read_file(currentBuffer());
    }
    m_project_panel_open    = false;
    m_project_panel_focused = false;
    m_renderer->showCursor();
    handleResize();
}

std::string TextEditor::locateTemplate(const std::string& name) const
{
    namespace fs = std::filesystem;
    // Search order mirrors config.json/colors.json resolution: alongside the
    // executable, its parent dirs, the system share dir, then the cwd.
    std::vector<fs::path> candidates;
    if (!m_exe_dir.empty()) {
        candidates.push_back(m_exe_dir / "templates" / name);
        candidates.push_back(m_exe_dir.parent_path() / "templates" / name);
        candidates.push_back(m_exe_dir.parent_path() / "share/gedi/templates" / name);
    }
    candidates.push_back(fs::path("/usr/share/gedi/templates") / name);
    candidates.push_back(fs::path("/usr/local/share/gedi/templates") / name);
    candidates.push_back(fs::path("templates") / name);

    std::error_code ec;
    for (const auto& c : candidates)
        if (fs::exists(c, ec)) return c.string();
    return "";
}

void TextEditor::regenerateBuildFile()
{
    namespace fs = std::filesystem;
    if (m_project.root.empty()) return;
    if (m_project.hasExternalBuildFile()) return;   // imported makefile: the user owns it

    using json = nlohmann::json;

    // ── Build the data model the templates render against ────────────────────
    std::string cpp_standard = m_project.compiler_settings.cpp_standard; // e.g. "c++17"
    std::string std_num = cpp_standard;
    if (std_num.rfind("c++", 0) == 0) std_num = std_num.substr(3);       // "17"

    json data;
    data["project"] = {
        {"name",         m_project.name},
        {"cpp_standard", cpp_standard},
        {"std_num",      std_num}
    };
    data["has_libraries"] = !m_project.libraries.empty();

    // Libraries (with a lowercased dependency name for Meson / pkg-config).
    json libs = json::array();
    for (const auto& lib : m_project.libraries) {
        std::string dep = lib.short_name;
        std::transform(dep.begin(), dep.end(), dep.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        libs.push_back({
            {"short_name",              lib.short_name},
            {"dep_name",                dep},
            {"cmake_find_package_hint", lib.cmake_find_package_hint},
            {"include_directories",     lib.include_directories},
            {"link_libraries",          lib.link_libraries},
            {"link_directories",        lib.link_directories},
            {"compiler_flags",          lib.compiler_flags}
        });
    }
    data["libraries"] = libs;

    // Targets, with the derived fields the templates expect.
    json targets = json::array();
    for (const auto& tgt : m_project.targets) {
        std::string cmake_open = tgt.isExecutable() ? "add_executable" : "add_library";
        std::string cmake_kind = tgt.isExecutable() ? ""
                                : tgt.isStaticLibrary() ? " STATIC" : " SHARED";
        std::string meson_func = tgt.isExecutable() ? "executable"
                                : tgt.isStaticLibrary() ? "static_library" : "shared_library";

        json objects  = json::array();
        json compiles = json::array();
        for (const auto& s : tgt.sources) {
            std::string obj = fs::path(s).stem().string() + ".o";
            objects.push_back(obj);
            compiles.push_back({{"obj", obj}, {"src", s}});
        }

        // Consolidated link line: project-target deps first, then system libs.
        std::vector<std::string> all_links(tgt.link_targets);
        for (const auto& lib : m_project.libraries)
            for (const auto& l : lib.link_libraries)
                all_links.push_back(l);

        // Open Watcom: .obj objects, .exe / .lib / .dll outputs, other targets' .lib files
        json wat_objects  = json::array();
        json wat_compiles = json::array();
        for (const auto& src : tgt.sources) {
            // C → wcc, C++ → wpp, assembly → wasm; headers are tracked by .AUTODEPEND
            std::string ext = fs::path(src).extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            std::string cmd;
            if (ext == ".c")                                        cmd = "$(CC) $(CFLAGS)";
            else if (ext == ".cpp" || ext == ".cc" || ext == ".cxx") cmd = "$(CXX) $(CXXFLAGS)";
            else if (ext == ".asm")                                 cmd = "$(AS) $(ASFLAGS)";
            else continue;
            std::string obj = fs::path(src).stem().string() + ".obj";
            wat_objects.push_back(obj);
            wat_compiles.push_back({{"obj", obj}, {"src", fs::path(src).generic_string()}, {"cmd", cmd}});
        }
        json wat_libs = json::array();          // static libraries of other targets
        for (const auto& lt : tgt.link_targets)
            for (const auto& other : m_project.targets)
                if (other.name == lt && other.isStaticLibrary())
                    wat_libs.push_back(other.name + ".lib");
        const std::string wat_file = tgt.name + (tgt.isExecutable() ? m_project.watcomPlatform().exe_ext
                                               : tgt.isStaticLibrary() ? ".lib" : ".dll");

        targets.push_back({
            {"wat_file",     wat_file},
            {"wat_objects",  wat_objects},
            {"wat_compiles", wat_compiles},
            {"wat_libs",     wat_libs},
            {"wat_is_lib",   tgt.isStaticLibrary()},
            {"wat_is_dll",   tgt.isSharedLibrary()},
            {"name",         tgt.name},
            {"type",         tgt.type},
            {"cmake_open",   cmake_open},
            {"cmake_kind",   cmake_kind},
            {"meson_func",   meson_func},
            {"sources",      tgt.sources},
            {"objects",      objects},
            {"compiles",     compiles},
            {"link_targets", tgt.link_targets},
            {"all_links",    all_links}
        });
    }
    data["targets"] = targets;

    // Makefile flag lines: standard + warnings + include dirs / lib flags.
    {
        std::string cxxflags = "-std=" + cpp_standard + " -Wall -Wextra";
        std::string ldflags;
        for (const auto& lib : m_project.libraries) {
            for (const auto& d : lib.include_directories) cxxflags += " -I" + d;
            for (const auto& f : lib.compiler_flags)      cxxflags += " " + f;
            for (const auto& d : lib.link_directories)    ldflags  += " -L" + d;
            for (const auto& l : lib.link_libraries)      ldflags  += " -l" + l;
        }
        data["make"] = {{"cxxflags", cxxflags}, {"ldflags", ldflags}};
    }

    // Open Watcom: every source directory is an include directory, so headers
    // next to sources in sub-directories are found (" -i=src -i=src/net").
    {
        std::set<std::string> dirs;
        for (const auto& tgt : m_project.targets)
            for (const auto& src : tgt.sources) {
                std::string d = fs::path(src).parent_path().generic_string();
                if (!d.empty()) dirs.insert(d);
            }
        std::string includes;
        for (const auto& d : dirs) includes += " -i=" + d;

        // The platform's own headers, named here rather than left to the
        // INCLUDE variable: that holds one platform's headers (the host's),
        // and a DOS build picking up Linux's sys/types.h does not compile.
        const WatcomPlatform& plat = m_project.watcomPlatform();
        std::istringstream hdrs(plat.includes);
        for (std::string h; hdrs >> h; ) includes += " -i=$(%WATCOM)/" + h;

        const std::string extra = *plat.extra_flags ? std::string(" ") + plat.extra_flags : "";
        data["watcom"] = {
            {"includes",    includes},
            {"platform",    plat.label},
            {"system",      plat.system},
            {"dll_system",  *plat.dll_system ? plat.dll_system : "$(SYSTEM)  # no DLLs on this platform"},
            {"model",       plat.model},
            {"cc",          plat.cc},
            {"cxx",         plat.cxx},
            {"target",      plat.target},
            {"extra_flags", extra},
            // DWARF where gdb is to debug the result, Watcom's format elsewhere
            {"debug",       plat.dwarf ? "-d2 -hd" : "-d2"},
            {"link_debug",  plat.dwarf ? "debug dwarf all" : "debug all"},
        };
    }

    // ── Pick the template, render, and write the build file ──────────────────
    std::string tmpl_name;
    if      (m_project.build_system == "cmake") tmpl_name = "cmake.tmpl";
    else if (m_project.build_system == "make")  tmpl_name = "make.tmpl";
    else if (m_project.build_system == "meson") tmpl_name = "meson.tmpl";
    else if (m_project.build_system == "watcom") tmpl_name = "watcom.tmpl";
    else return;

    std::string tmpl_path = locateTemplate(tmpl_name);
    if (tmpl_path.empty()) return;

    bool ok = false;
    std::string rendered = tmpl::renderFile(tmpl_path, data, ok);
    if (!ok) return;

    // Leave an unchanged file alone: its timestamp is what make tools rebuild
    // by, and the Watcom makefile's objects depend on it.
    const std::string out_path = m_project.root + "/" + m_project.buildFile();
    {
        std::ifstream in(out_path, std::ios::binary);
        if (in) {
            std::string current((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (current == rendered) return;
        }
    }
    std::ofstream f(out_path);
    if (!f) return;
    f << rendered;
}

void TextEditor::ProjectProperties()
{
    if (m_project.name.empty()) return;
    if (refuseForProject(EditorAction::ACT_PROJECT_PROPERTIES)) return;

    // Ensure library cache is populated (same wait logic as CreateNewProject)
    if (!m_libs_cached) {
        if (m_lib_future.valid()) {
            int w = m_renderer->getWidth(), h = m_renderer->getHeight();
            const std::string wait_msg = " Waiting for library scan... ";
            m_renderer->drawText((w - (int)wait_msg.size()) / 2, h - 1,
                                 wait_msg, Renderer::CP_STATUS_BAR_HIGHLIGHT);
            m_renderer->refresh();
            m_cached_libs = m_lib_future.get();
        }
        m_libs_cached = true;
    }

    GediProject proj_copy = m_project;
    std::vector<LibraryInfo> all_libs = m_cached_libs;

    if (ProjectPropertiesDialog::show(*m_renderer, proj_copy, all_libs)) {
        m_project = proj_copy;
        m_project.save();
        regenerateBuildFile();

        // Reload build file buffer if open
        std::string build_file_name = m_project.buildFile();
        std::string bfp = (std::filesystem::path(m_project.root) / build_file_name).string();
        for (size_t i = 0; i < m_bufferManager->bufferCount(); ++i) {
            if (m_bufferManager->getBuffer(i).filename == bfp) {
                read_file(m_bufferManager->getBuffer(i)); break;
            }
        }
    }
}
