#pragma once
#include "CompilerDefs.h"
#include "Config.h"
#include "DialogBase.h"
#include "Renderer.h"
#include "ToolchainDetect.h"
#include "ScrollBar.h"
#include "Widgets.h"
#include <map>
#include <string>
#include <vector>

class BuildSystem;

// A one-line text field with a cursor and horizontal scrolling, for the
// manually drawn dialogs below.
struct LineField {
    std::string text;
    int cursor = 0;
    int scroll = 0;

    void set(const std::string& t) { text = t; cursor = (int)t.size(); scroll = 0; }
    bool key(wint_t ch);                        // true when the text changed
    void draw(Renderer& r, int x, int y, int w);
    int  cursorX(int x, int w);                 // screen column of the cursor
};

// ═══════════════════════════════════════════════════════════════════════════════
// CompilerDialog - Options > Compiler Options...
//
// Names the compiler in use and lets it be changed: any compiler gedi has a
// definition for (CompilerDefs.h) - the shipped ones and the user's own - with
// the path to its executable, which Browse can pick and gedi then identifies.
// A compiler gedi has no definition for is introduced with New..., which
// writes a definition for it based on one of the known kinds.
//
// The choice is global - it lives in toolchain.json, not in the per-file or
// per-project options - so Ok writes it there, applies its environment to the
// running editor and tells BuildSystem to forget what it derived from the old
// one. Build > Compile Options then shows the new compiler's options.
// ═══════════════════════════════════════════════════════════════════════════════

class CompilerDialog : private DialogBase {
public:
    // `config` is the editor's live configuration; its toolchain is updated in
    // place when the user picks a different compiler.
    static void show(Renderer& renderer, BuildSystem& buildSystem, Config& config);

private:
    CompilerDialog(Renderer& renderer, BuildSystem& buildSystem, Config& config);

    void onInit() override;
    void onDraw(Renderer& renderer, int startx, int starty) override;
    HandleResult onKey(wint_t ch) override;
    bool onTab(bool forward) override;
    bool onAltKey(char lower) override;
    bool onMouseClick(const MEVENT& ev, int startx, int starty) override;
    bool onMouseAny  (const MEVENT& ev, int startx, int starty) override;
    bool onPlaceCursor(Renderer& renderer, int sx, int sy) override;
    void onTabPageChanged(int active) override;

    //  Pages of the tab control.
    static constexpr int PAGE_USE  = 0;    // the compiler builds are run with
    static constexpr int PAGE_NEW  = 1;    // introduce one gedi has no definition for
    static constexpr int PAGE_LIST = 2;    // every definition, with its own setup

    //  Layout: the tab bar, the page, the buttons. There used to be an "in
    //  use" header above the tabs, but the In Use page is that header - it
    //  names the compiler, its path and its directories - so the two said the
    //  same thing and the dialog was three rows taller for it.
    static constexpr int W         = 76;
    static constexpr int INNER_W   = W - 4;
    static constexpr int TAB_Y     = 1;    // the control draws its rule on TAB_Y+1
    static constexpr int CONTENT_Y = 3;
    // 13, not 12: the New Compiler page puts Create one row below the last
    // "Based on" entry, and with all five kinds present that row was the one
    // the note line is drawn on - which blanked the button every frame.
    static constexpr int CONTENT_H = 13;
    static constexpr int BTN_Y     = CONTENT_Y + CONTENT_H + 1;
    static constexpr int H         = BTN_Y + 3;

    static constexpr int FIELD_X   = 15;
    static constexpr int BROWSE_X  = W - 14;
    static constexpr int BROWSE_W  = 9;                      // " &Browse "
    static constexpr int FIELD_W   = BROWSE_X - FIELD_X - 2;
    static constexpr int DESC_W    = W - 3 - FIELD_X;
    static constexpr int DESC_MAX  = 3;                      // rows the page gives it

    //  Page 3: the list on the left, one compiler's setup on the right.
    static constexpr int LIST_X    = 3;
    static constexpr int LIST_W    = 26;
    static constexpr int LIST_ROWS = 9;
    static constexpr int RIGHT_X   = LIST_X + LIST_W + 2;
    static constexpr int RIGHT_W   = W - RIGHT_X - 3;
    // The highlighted compiler's name heads the right-hand column. It wraps:
    // the shipped names reach 37 characters and one a user writes can be any
    // length, where a single row would just cut it off.
    static constexpr int NAME_ROWS = 2;
    static constexpr int PATH_ROW  = NAME_ROWS;          // "Path:" label
    static constexpr int INC_ROW   = PATH_ROW + 2;       // include label
    static constexpr int LIB_ROW   = INC_ROW + 2;        // library label
    static constexpr int BTNS_ROW  = LIB_ROW + 3;        // Locate / Test / Use

    static std::vector<std::string> wrapDescription(const std::string& text);

    //  Focus groups: the tab bar, then the page's own controls.
    static constexpr int GRP_TABS     = 0;
    static constexpr int GRP_PAGE     = 1;

    //  Inner focus stops, per page.
    static constexpr int USE_KIND     = 0;   // the compiler combo
    static constexpr int USE_PATH     = 1;
    static constexpr int USE_BROWSE   = 2;

    static constexpr int NEW_NAME     = 0;
    static constexpr int NEW_EXE      = 1;
    static constexpr int NEW_BROWSE   = 2;
    static constexpr int NEW_BASE     = 3;
    static constexpr int NEW_CROSS    = 4;
    static constexpr int NEW_CREATE   = 5;

    static constexpr int LST_LIST     = 0;
    static constexpr int LST_PATH     = 1;
    static constexpr int LST_INC      = 2;
    static constexpr int LST_LIB      = 3;
    static constexpr int LST_LOCATE   = 4;
    static constexpr int LST_TEST     = 5;
    static constexpr int LST_USE      = 6;

    int  page() const;
    const std::vector<int>& pageStops() const;   // inner stops of the active page

    //  Page 1
    void refreshDefinitions(const std::string& select_id);
    const compilers::Definition& selected() const { return *defs_[sel_]; }
    void select(int i);
    bool pathUsable() const;
    void probe();
    bool apply();                       // record the pick and make the editor use it
    void browse();
    void pressBrowse();
    void drawUsePage(Renderer& r, int sx, int sy);
    HandleResult keyUsePage(wint_t ch);

    //  Page 2 - what the separate New Compiler dialog used to ask.
    struct Base { std::string id, label; };
    void suggestNew();                  // name, base and cross from the executable
    void browseNew();
    bool createNew();                   // writes the definition; true on success
    void drawNewPage(Renderer& r, int sx, int sy);
    HandleResult keyNewPage(wint_t ch);

    //  Page 3
    void syncListSelection();           // the right-hand side follows the list
    void locateInList();
    void testInList();
    bool useFromList();                 // make the highlighted compiler the current one
    void drawListPage(Renderer& r, int sx, int sy);
    HandleResult keyListPage(wint_t ch);
    // Semicolon-separated text <-> a directory list, which is how the two
    // directory fields are edited and how the toolchain stores them.
    static std::vector<std::string> splitDirs(const std::string& text);
    static std::string joinDirs(const std::vector<std::string>& dirs);

    Renderer&    renderer_;
    BuildSystem& buildSystem_;
    Config&      config_;

    std::vector<const compilers::Definition*> defs_;   // the selectable compilers
    std::vector<std::string> names_;                    // their names, for the combo
    ComboBox combo_;
    int  sel_ = 0;                                      // index into defs_
    std::map<std::string, std::string> paths_;          // path last left for each definition
    LineField path_;

    bool dirty_   = true;               // the pick changed; re-probe before drawing
    bool changed_ = false;              // the user touched it; Ok applies
    toolchain::Setup pending_;          // what the current pick resolves to
    std::string error_;
    std::string warning_;
    std::string info_;
    std::string current_desc_;          // version banner of the compiler in use
    std::string current_name_;

    //  Page 2 state
    LineField new_name_;
    LineField new_exe_;
    bool      new_name_edited_ = false;
    std::vector<Base> bases_;
    int       new_base_  = 0;
    int       new_base_cursor_ = 0;
    bool      new_cross_ = false;
    std::string new_note_;

    //  Page 3 state
    int       list_cursor_ = 0;
    int       list_top_    = 0;
    LineField list_path_;
    LineField list_inc_;
    LineField list_lib_;
    std::string list_note_;
    int       list_note_color_ = 0;     // 0 = plain, 1 = error
    // What each compiler was given, kept while the dialog is open so switching
    // between them in the list loses nothing.
    struct Dirs { std::string include, lib; };
    std::map<std::string, Dirs>        list_dirs_;
    std::map<std::string, std::string> list_paths_;
    ScrollBar list_bar_;

    static constexpr int BTN_COUNT = 2;     // Ok / Cancel
};
