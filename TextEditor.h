#ifndef TEXTEDITOR_H
#define TEXTEDITOR_H

#include "EditorBuffer.h"
#include "Renderer.h"
#include "ScrollBar.h"

#include <chrono>
#include <string>
#include <vector>
#include <memory>
#include <future>

#include "SyntaxHighlighter.h"
#include "FileBrowser.h"
#include "ConfigManager.h"
#include "BuildSystem.h"
#include "SearchEngine.h"
#include "HelpProvider.h"
#include "BufferManager.h"
#include "CompletionEngine.h"
#include "debugger/Debugger.h"
#include "MessageDialog.h"
#include "FindInFilesDialog.h"
#include <map>
#include <set>
#include "AboutDialog.h"
#include "QuestionDialog.h"
#include "SettingsDialog.h"
#include "ReplaceDialog.h"
#include "GoToLineDialog.h"
#include "CompileOptionsDialog.h"
#include "CompilerDialog.h"
#include "BuildOutputDialog.h"
#include "HelpDialog.h"
#include "KeyBindings.h"
#include "NewProjectDialog.h"
#include "AddFileDialog.h"
#include "GediProject.h"
#include "ProjectPropertiesDialog.h"

enum MenuAction { CLOSE_MENU, ITEM_SELECTED, NAVIGATE_LEFT, NAVIGATE_RIGHT, RESIZE_OCCURRED };

// Flat entry in the project panel list
struct PanelEntry {
    enum Kind { BUILD_FILE, TARGET_HEADER, SOURCE_FILE } kind;
    std::string display;
    int target_idx = -1;  // index into GediProject::targets
    int source_idx = -1;  // index into ProjectTarget::sources
    bool collapsed = false; // TARGET_HEADER: its sources are folded away
};

struct ViewState {
    int line_num;
    int col;
    int first_visible_line_num;
};

class TextEditor final {
private:
    // Project panel width including borders: the project's own (resized with
    // Ctrl+F5) or the default, always leaving the editor MIN_EDITOR_W columns.
    static constexpr int DEFAULT_PANEL_W = 30;
    static constexpr int MIN_PANEL_W     = 16;
    static constexpr int MIN_EDITOR_W    = 20;
    int panelWidth() const;

    bool main_loop_running = true;

    // --- Multi-buffer state ---
    std::unique_ptr<BufferManager> m_bufferManager;

    // --- Global state ---
    std::unique_ptr<Renderer> m_renderer;
    Config m_config;
    std::unique_ptr<ConfigManager> m_configManager;
    std::unique_ptr<BuildSystem> m_buildSystem;
    std::unique_ptr<HelpProvider> m_helpProvider;
    std::unique_ptr<KeyBindings> m_keyBindings;
    std::unique_ptr<CompletionEngine> m_completion;   // libclang code completion
    bool m_batch_input = false;   // true while replaying a paste/escape-seq burst

    // --- Debugger (GDB / future MSVC via dbg::IDebugger) ---
    std::unique_ptr<dbg::IDebugger> m_debugger;
    std::map<std::string, std::set<int>> m_breakpoints;   // abs file path -> line set
    bool        m_debugging      = false;   // a session is loaded
    bool        m_debug_running  = false;   // inferior currently executing
    std::string m_debug_cur_file;           // current stop location (abs path)
    int         m_debug_cur_line = 0;
    std::string m_debug_status;             // shown on the status bar while debugging
    std::vector<dbg::Variable> m_debug_locals;   // refreshed on each stop
    std::vector<dbg::Frame>    m_debug_stack;    // call stack on each stop
    std::vector<std::pair<std::string, std::string>> m_debug_watches;  // expr -> value

    void ToggleBreakpoint();
    void AddWatch();                 // toggle a watch on the identifier under the cursor
    bool startDebugSession();        // build + load + apply breakpoints (no run yet)
    void DebugRunToCursor();         // "Go to Cursor" (F4)

    // Debug panel: docked on the right for the whole debug session (the editor
    // shrinks to make room), with a status line and three focusable, scrollable
    // sections - Locals / Watch / Call Stack.
    bool m_debug_panel_focused = false;
    // Watch expression being typed in the panel itself: index of the watch being
    // edited, or -1 for a new one (the "+ Add watch" row).
    bool        m_dbg_editing     = false;
    int         m_dbg_edit_index  = -1;
    std::string m_dbg_edit_text;
    int         m_dbg_edit_cursor = 0;
    std::chrono::steady_clock::time_point m_dbg_last_click_time{};
    int         m_dbg_last_click_x = -1, m_dbg_last_click_y = -1;
    int  debugPanelWidth() const;                // columns the panel takes; 0 = none
    void startWatchEdit(int index);              // -1 = new watch
    void finishWatchEdit(bool commit);
    void watchLocal(int index);                  // add a local as a watch
    bool handleDebugPanelMouse(int mx, int my, bool is_press, bool is_dbl,
                               bool scroll_up, bool scroll_dn);   // true = consumed
    int  m_dbg_section   = 0;         // 0 = Locals, 1 = Watch, 2 = Call Stack
    int  m_dbg_cursor[3] = {0, 0, 0};
    int  m_dbg_scroll[3] = {0, 0, 0};
    ScrollBar m_dbg_bar[3];          // each section's, on the panel's right frame edge
    void debugPanelScrollTo(int sec, int top);
    void FocusDebugPanel();          // give / take keyboard focus to the Variables window
    void handleDebugPanelKey(wint_t ch);
    int  debugSectionCount(int section) const;
    bool promptLine(const std::string& label, std::string& out);  // one-line input
    // Geometry of the debug panel; false when it isn't shown. Fills the outer
    // box (x0,y0,Wp,Hp) and, per section, the title row / first content row /
    // content row count. The status line is the first row inside the box.
    bool debugPanelLayout(int& x0, int& y0, int& Wp, int& Hp,
                          int titleRow[3], int contentY[3], int contentH[3]) const;
    void refreshDebugData();         // pull locals / stack / watch values from backend
    void drawDebugPanel();           // the docked debug panel (status, locals, watch, stack)
    void DebugStartOrContinue();
    void DebugStepOver();
    void DebugStepInto();
    void DebugStepOut();
    void DebugStop();
    void pollDebugEvents();          // drain backend events into the UI (main thread)
    bool lineHasBreakpoint(const std::string& absfile, int line) const;

    // Help
    std::vector<std::string> m_help_history;

    std::vector<std::string> m_clipboard;
    json m_themes_data;
    bool m_search_mode = false;
    std::string m_search_term;
    std::string m_replace_term;
    ViewState m_search_origin;
    int m_search_match_current = 0;
    int m_search_match_total   = 0;

    // Output Screens
    bool m_output_screen_visible = false;
    std::string m_output_content;

    // Graphical run-output pane (captured program output shown in-window).
    std::vector<std::string> m_run_output_lines;
    int  m_run_output_scroll = 0;
    bool m_run_sel_active = false;          // a selection has been made
    bool m_run_selecting  = false;          // mouse button currently held / dragging
    int  m_run_sel_anchor_row = 0, m_run_sel_anchor_col = 0;
    int  m_run_sel_row = 0,        m_run_sel_col = 0;

    // Interactive program execution: the program runs on a pseudo-terminal so it
    // can read stdin and stream stdout/stderr live into the output pane.
    int   m_run_pty_fd  = -1;               // pty master fd (-1 = nothing running)
    long  m_run_pid     = -1;               // child pid
    bool  m_run_running = false;
    bool  m_run_follow  = true;             // auto-scroll to the newest output
    int   m_run_cur_col = 0;                // byte cursor within the live (last) line
    int   m_run_esc     = 0;                // ANSI escape-sequence parse state
    std::string m_run_temp_exe;             // temp executable to delete on exit
    bool m_compile_output_visible = false;
    std::vector<CompileMessage> m_compile_output_lines;
    int m_compile_output_scroll_pos = 0;
    // The framed line lists docked at the bottom (the output window, the
    // references): where they are on screen (set when drawn), their scrollbar
    // on the right frame edge, and the cursor the view last followed -
    // scrolling with the mouse leaves the view alone until the cursor moves.
    struct ListPane {
        ScrollBar bar;
        int x = 0, y = 0, w = 0, h = 0;
        int seen_cursor = -1;
    };
    ListPane m_out_pane, m_refs_pane;
    // Drawing: keeps scroll valid (following a moved cursor) and lays out the bar.
    void listPaneFollow(ListPane& p, int x, int y, int w, int h, int& scroll, int cursor, int count);
    void listPaneBar(ListPane& p, int scroll, int count);
    // The mouse: the bar, the wheel, a click selecting a line. True when the
    // event was the pane's.
    bool listPaneMouse(ListPane& p, bool visible, int& scroll, int& cursor, int count,
                       int mx, int my, bool press, bool motion, bool release,
                       bool scroll_up, bool scroll_dn);
    int m_compile_output_cursor_pos = 0;
    ViewState m_pre_compile_view_state;

    // Results pane: Find All References and Find in Files
    bool m_refs_visible = false;
    std::vector<CompileMessage> m_refs_lines;
    std::vector<std::pair<int, int>> m_refs_hl;   // per line: the match in full_text (start, length)
    int  m_refs_scroll_pos = 0;
    int  m_refs_cursor_pos = 0;
    std::string m_refs_token;
    std::string m_refs_title;                     // the pane's title
    void showResultLine(const CompileMessage& msg);   // open msg's file there, line in view

    // Find in Files (Alt+F7) and Quick Open (Ctrl+P); the last choices are kept
    FindInFilesOptions m_fif_opts;
    void FindInFiles();
    void QuickOpen();
    void GoToSymbol();                            // Ctrl+T: the current file's outline
    int                m_fif_scope_kind = 0;      // the place last searched (FindInFiles' Scope)
    std::string wordOrSelectionAtCursor();        // to start a search with

    // Empty-desktop maze (generated once, stable between redraws)
    std::vector<uint8_t> m_desktop_maze;
    int m_desktop_maze_w = 0;
    int m_desktop_maze_h = 0;

    // UI Coordinates
    int m_text_area_start_x = 1, m_text_area_start_y = 2, m_text_area_end_x = 0, m_text_area_end_y = 0;
    int m_gutter_width = 0;

    // Menus
    std::vector<std::string> m_menus;
    std::vector<int> m_menu_positions;

    std::vector<std::string> m_submenu_file;
    std::vector<std::string> m_submenu_edit;
    std::vector<std::string> m_submenu_search;
    std::vector<std::string> m_submenu_build;
    std::vector<std::string> m_submenu_debug;
    std::vector<std::string> m_submenu_project;
    std::vector<std::string> m_submenu_window;
    std::vector<std::string> m_submenu_options;
    std::vector<std::string> m_submenu_help;

    std::filesystem::path m_exe_dir;

public:
    void run(int argc, char* argv[]);

private:
    void updateMenuLabels();
    std::string formatMenuItem(const std::string& label, EditorAction action, int width = 30);
    // Screen columns a menu item string takes; '&' marks an accelerator and
    // takes none. Used for every menu layout decision, padding and box width.
    static int menuVisibleWidth(const std::string& s);
    static constexpr int kMenuItemWidth = 30;   // visible columns, every submenu item
    EditorBuffer& currentBuffer() { return m_bufferManager->currentBuffer(); }
    int currentBufferIdx() const { return m_bufferManager->currentBufferIndex(); }
    void drawEditorState(int active_menu_id = -1);
    void drawEmptyDesktop();
    void drawMainUI();
    void drawTextArea();
    // Map between document character columns and on-screen visual columns,
    // expanding tabs to the configured Tab Size (tab stops). Keeps Show
    // Whitespace, the cursor, mouse hit-testing and scrolling all in agreement.
    int visualColAt(const std::string& text, int char_idx) const;     // char index -> 0-based visual col
    int charColAtVisual(const std::string& text, int target_vcol) const; // visual col -> 1-based char col
    void drawMenuBar(int active_menu_id = -1);
    void drawStatusBar();
    void drawScrollbars();
    // The editor window's scrollbars (right of and below its frame), laid out
    // by drawScrollbars(); clicks and thumb drags go through scrollbarMouse().
    ScrollBar m_vbar, m_hbar;
    // Scrolled with the mouse (wheel, scrollbar): the view stays where it was
    // put instead of following the cursor, until the cursor moves or a key is
    // pressed. The cursor it was detached at:
    bool        m_view_detached = false;
    const Line* m_detach_line   = nullptr;
    int         m_detach_col    = 0;
    int         m_detach_buf    = -1;
    void detachView();
    bool scrollbarMouse(int mx, int my, bool press, bool motion, bool release);
    void scrollToLine(int first_line);   // 0-based line shown at the top
    int  longestLineLength();
    void drawCompileOutputWindow();
    void findAllReferences();
    void drawRefsWindow();
    int msgwin_yesno(const std::string& question, const std::string& info);
    void msgwin(const std::string& s);
    void read_file(EditorBuffer& buffer);
    void write_file(EditorBuffer& buffer);
    void main_loop();
    void TryExit();
    void insert_line_after(EditorBuffer& buffer, Line* current_p, const std::string& s);
    void process_key(wint_t ch);
    void HandleAltKey(wint_t key);
    // ESC handling that keeps Alt+<key> (sent as ESC, <key>) working everywhere
    wint_t readAltFollower();   // key following an ESC within 50 ms, or ERR
    wint_t readEscSequence(wint_t intro);   // rest of an ESC [ / ESC O sequence, decoded
    bool   handleEscOrAlt();    // panels: runs Alt+<key> and returns true; lone ESC → false
    void   requeueAltKey();     // popups: pushes Alt+<key> back for the main loop
    void handleSmartBlockClose(wint_t closing_char);
    void update_cursor_and_scroll();
    void handleResize();
    void ClearSelection();
    // Anchors the selection at the cursor if nothing is selected yet, so a
    // shifted movement key can simply move and then call UpdateSelection().
    void StartSelectionIfNeeded();
    void UpdateSelection();
    void DeleteSelection();
    void HandleCopy();
    void HandleCut();
    void HandlePaste();
    void CreateUndoPoint(EditorBuffer& buffer);
    void HandleUndo();
    void HandleRedo();
    void RestoreStateFromRecord(EditorBuffer& buffer, const UndoRecord& record);
    void ActivateSearch();
    void DeactivateSearch();
    void PerformSearch(bool next);
    void addRecentFile(const std::string& path);
    void OpenRecentFile(const std::string& path);
    int  showRecentFilesSubMenu(int x, int y);
    // A cascading pop-up list beside a menu item; the first nine entries get
    // the hotkeys 1-9 and a long list scrolls. Returns the chosen index, -1
    // when dismissed, -2 when an Alt+key was queued for the main loop (the
    // parent menu should close too). `item_w` is the width of an entry.
    int  showPopupSubMenu(int x, int y, const std::vector<std::string>& names, int item_w);
    void clearSemanticColors(EditorBuffer& buffer);
    void clearSemanticColorsFrom(EditorBuffer& buffer, int from_line_0based);
    void insertSemanticLine(EditorBuffer& buffer, int split_line_0based);
    void removeSemanticLines(EditorBuffer& buffer, int merge_target_0based, int lines_removed);

    // Breakpoints are remembered as line numbers, so an edit that adds or
    // removes lines above one has to move it with its line. Called from the
    // same places as the semantic-colour shifts: after_line is 1-based and the
    // last line that keeps its number; delta is how many lines appeared (+) or
    // vanished (-) directly after it.
    void shiftBreakpoints(const EditorBuffer& buffer, int after_line, int delta);
    void removeSemanticLine(EditorBuffer& buffer, int removed_line_0based);
    void saveSession();
    void restoreSession();
    void ActivateReplace();
    void PerformReplace();
    bool isAtSearchMatch();
    void GoToLineDialog();
    void GoToDefinition();
    void TriggerCompletion();   // libclang code-completion popup (C/C++ buffers)
    void GoToDiagnostic(bool forward);   // jump to next/previous inline diagnostic
    void GoToNextWord();
    void GoToPreviousWord();
    void GoToNextParagraph();
    void GoToPreviousParagraph();
    void ActivateMenuBar(int initial_menu_id);
    MenuAction CallSubMenu(const std::vector<std::string>& menuItems, int x, int y, int menu_id);
    void CreateNewProject();
    void OpenProject();
    // Import a Makefile as a project (Project > Open Project on a makefile).
    // Open Project on a CMakeLists.txt: asks for a build directory, lets CMake
    // configure it and builds the project model from what CMake reports.
    void ImportCMakeProject(const std::string& cmakelists, bool parent_settled = false);
    void ImportMakefileProject(const std::string& makefile);
    // Open the files of a freshly loaded m_project in the editor.
    void activateLoadedProject();
    // Give a buffer the project's include dirs/defines/standard for libclang.
    void applyProjectCodeModel(EditorBuffer& buffer);
    // Why an action can't be used with the loaded project ("" = it can).
    // Imported makefiles own their compiler flags; Open Watcom projects build
    // programs gedi can't run or debug, and their makefile defines the build.
    std::string unavailableReason(EditorAction action) const;
    // Shows the reason and returns true when `action` is unavailable.
    bool refuseForProject(EditorAction action);
    // Adds a new or existing file to a target: `target_idx` < 0 asks which one;
    // the file name offered starts in `start_dir` (default: the project root).
    // Returns the target and the path relative to the root it was added as.
    bool AddFileToProject(int target_idx = -1, const std::string& start_dir = {},
                          int* added_target = nullptr, std::string* added_rel = nullptr);
    void addFileFromProjectPanel();   // Insert in the project panel
    // The current file in the project panel: its target unfolded, the cursor on
    // it. `next`: the next place it is listed (a file in several targets).
    // False when the project does not list it.
    bool revealFileInPanel(bool next);
    void ShowFileInProjectPanel();    // Project > Show File in Panel
    void DoNew();
    void selectfile();
    void OpenFileBrowser();
    void SaveFileBrowser();
    void EditorSettingsDialog();
    void ChooseCompilerDialog();
    void NextWindow();
    void PreviousWindow();
    void CloseWindow();
    void SwitchToBuffer(int index);
    // Builds, then runs the program. For a project, `run_target` picks which
    // executable target's program; empty = GediProject::defaultRunTarget().
    void compileAndRun(const std::string& run_target = {});
    void compileOnly();
    void ShowOutputScreen();
    // Graphical in-window run-output pane.
    void setRunOutput(const std::string& content);
    void drawRunOutputPane();
    void handleRunOutputKey(wint_t ch);
    void handleRunOutputMouse();
    void copyRunOutputSelection();
    // Interactive (pty-backed) program execution.
    void startRunProgram(const std::string& exe, const std::string& temp_exe);
    void pumpRunProgram();
    void feedRunOutput(const char* data, int n);
    void writeToRunProgram(wint_t ch);
    void finishRunProgram();
    void killRunProgram();
    void CompileOptionsDialog();
    void AboutBox();
    void handleToggleComment();
    void showScrollableOutputDialog(const std::vector<std::string>& lines);
    // Builds the project, or the current file, in the build window, which shows
    // the output as it comes and can cancel. Afterwards the window stays on the
    // result (KeepOpen), or only when the build failed (OpenOnFailure: the
    // caller goes on with what it built).
    enum class BuildView { KeepOpen, OpenOnFailure };
    CompilationResult runCompilationProcess(BuildView view, const std::string& run_target = {});
    void loadHelpFile();
    void showHelpDialog();
    void NotImplemented() { msgwin("Not Implemented yet."); }
    void ToggleProjectPanel();
    void drawProjectPanel();
    void handleProjectPanelKey(wint_t ch);
    void openProjectPanelFile(int index);
    void CloseProject();
    void openFileAtLine(const std::string& abs_path, int line, int col);
    void ProjectProperties();
    void regenerateBuildFile();
    // Resolve a bundled template file (templates/<name>) against the exe dir,
    // its parents, and the system share dir; returns "" if none is found.
    std::string locateTemplate(const std::string& name) const;
    std::vector<PanelEntry> buildPanelEntries() const;
    void handleMouseEvent();

    // Gutter diagnostic hover: when the mouse rests over a diagnostic line's gutter,
    // a popup lists all its errors/warnings. -1 = no popup.
    void updateDiagnosticHover(int mx, int my);
    void drawDiagnosticHover();
    int  m_diag_hover_line = -1;   // 1-based buffer line whose diagnostics to show
    int  m_diag_hover_mx = 0;      // mouse screen column (popup anchor)
    int  m_diag_hover_my = 0;      // mouse screen row

    // Project panel state
    bool m_project_panel_open    = false;
    bool m_project_panel_focused = false;
    int  m_project_panel_cursor  = 0;
    int  m_project_panel_scroll  = 0;
    ScrollBar m_panel_bar;           // in the project panel's last column, when it is longer
    void projectPanelScrollTo(int top);
    // Folded targets, by name: their sources are hidden in the panel. Set up
    // once per project (initPanelFolding): all folded when the full list is
    // longer than the panel.
    std::set<std::string> m_panel_collapsed;
    std::string           m_panel_fold_project;   // project file the folding belongs to
    void initPanelFolding();
    // Fold / unfold one target (ti) or all of them (ti = -1); the cursor stays
    // on the target it was in.
    void setPanelFolded(int ti, bool folded);
    int  projectPanelVisibleRows() const { return m_text_area_end_y - m_text_area_start_y + 1; }
    void projectPanelKeepCursorVisible();
    // Resizing the panel (Ctrl+F5): Left/Right change the width, the editor
    // follows; Enter keeps it (saved in the .gproj), Esc puts the old one back.
    bool m_panel_resizing    = false;
    int  m_panel_resize_orig = 0;     // the project's panel_width before resizing
    void StartPanelResize();
    void handlePanelResizeKey(wint_t ch);
    void finishPanelResize(bool keep);
    // Dragging the panel's right border with the mouse does the same: the
    // width follows the pointer, the release keeps it.
    bool m_panel_dragging = false;
    void savePanelWidth();            // into the .gproj, when it changed (m_panel_resize_orig)

    // Bracket-match flash: set by handleSmartBlockClose, consumed by drawTextArea
    Line* m_flash_match_line = nullptr;
    int   m_flash_match_col  = -1;
    std::chrono::steady_clock::time_point m_flash_start{};
    static constexpr int FLASH_DURATION_MS = 500;

    // Debounced semantic re-highlight: reset on every keypress, fire after idle
    std::chrono::steady_clock::time_point m_last_keystroke_time{};

    // Mouse state
    bool m_mouse_btn_down        = false;
    int  m_mouse_press_line      = 0;
    int  m_mouse_press_col       = 0;
    int  m_mouse_pending_menu_id = 0;  // set by CallSubMenu when user clicks the menu bar

    // Project-panel double-click detection
    std::chrono::steady_clock::time_point m_panel_last_click_time{};
    int  m_panel_last_click_x = -1;
    int  m_panel_last_click_y = -1;

    // Text-area double-click detection
    std::chrono::steady_clock::time_point m_text_last_click_time{};
    int  m_text_last_click_x = -1;
    int  m_text_last_click_y = -1;

    // Background library scan state
    std::future<std::vector<LibraryInfo>> m_lib_future;
    std::vector<LibraryInfo>              m_cached_libs;
    bool                                  m_libs_cached = false;

    // Currently open project (name.empty() means no project is loaded)
    GediProject m_project;
};


#endif // TEXTEDITOR_H
