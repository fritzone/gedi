#include "CompilerDialog.h"
#include "BuildSystem.h"
#include "DependencyChecker.h"
#include "FileBrowser.h"
#include "MessageDialog.h"
#include "curses_compat.h"
#include "platform_compat.h"
#include "utils.h"
#include <algorithm>
#include <cctype>
#include <filesystem>

namespace fs = std::filesystem;

// ─────────────────────────────────────────────────────────────────────────────
//  LineField
// ─────────────────────────────────────────────────────────────────────────────

bool LineField::key(wint_t ch)
{
    if (ch == KEY_LEFT)       { if (cursor > 0) --cursor; return false; }
    if (ch == KEY_RIGHT)      { if (cursor < (int)text.size()) ++cursor; return false; }
    if (ch == KEY_HOME)       { cursor = 0; return false; }
    if (ch == KEY_END)        { cursor = (int)text.size(); return false; }
    if (ch == KEY_BACKSPACE || ch == 8 || ch == 127) {
        if (cursor == 0) return false;
        text.erase(--cursor, 1);
        return true;
    }
    if (ch == KEY_DC) {
        if (cursor >= (int)text.size()) return false;
        text.erase(cursor, 1);
        return true;
    }
    if (ch > 31 && ch < KEY_MIN) {
        text.insert(text.begin() + cursor, (char)ch);
        ++cursor;
        return true;
    }
    return false;
}

void LineField::draw(Renderer& r, int x, int y, int w)
{
    if (cursor - scroll >= w) scroll = cursor - w + 1;
    if (cursor < scroll)      scroll = cursor;
    r.drawText(x, y, std::string(w, ' '), Renderer::CP_LIST_BOX);
    if ((int)text.size() > scroll)
        r.drawText(x, y, text.substr(scroll, w), Renderer::CP_LIST_BOX);
}

int LineField::cursorX(int x, int w)
{
    if (cursor - scroll >= w) scroll = cursor - w + 1;
    if (cursor < scroll)      scroll = cursor;
    return x + (cursor - scroll);
}

// ─────────────────────────────────────────────────────────────────────────────
//  Shared helpers
// ─────────────────────────────────────────────────────────────────────────────

// Which of the installer's environment set-ups a definition asks for.
static toolchain::Kind setupKind(const std::string& setup)
{
    if (setup == "gcc")    return toolchain::Kind::Gcc;
    if (setup == "clang")  return toolchain::Kind::Clang;
    if (setup == "msvc")   return toolchain::Kind::Msvc;
    if (setup == "watcom") return toolchain::Kind::Watcom;
    return toolchain::Kind::None;
}

// File-dialog patterns for a definition's executables ("g++;g++-*;...").
static std::string browsePatternFor(const compilers::Definition& d)
{
    std::string p;
    for (const auto& e : d.executables) {
        if (!p.empty()) p += ';';
#ifdef _WIN32
        p += e + ".exe";
#else
        p += e;
#endif
    }
    return p.empty() ? std::string("*") : p;
}

// Open a file dialog for a compiler executable. FileBrowser navigates by chdir
// and leaves us wherever the user stopped; the editor resolves relative paths
// against its own working directory, so it has to come back.
static std::string pickExecutable(Renderer& renderer, const std::string& title,
                                  const std::vector<FilterEntry>& filters,
                                  const std::string& start)
{
    char saved[1024];
    const bool have_saved = getcwd(saved, sizeof saved) != nullptr;
    const std::string picked = FileBrowser::open(renderer, title, filters, start);
    if (have_saved) { const int rc = chdir(saved); (void)rc; }
    return picked;
}

static std::string startDirFor(const std::string& current)
{
    std::error_code ec;
    if (!current.empty()) {
        const fs::path p(current);
        if (fs::is_directory(p, ec))               return p.string();
        if (fs::is_directory(p.parent_path(), ec)) return p.parent_path().string();
    }
#ifdef _WIN32
    return "C:\\";
#else
    return "/usr/bin";
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
//  CompilerDialog
// ─────────────────────────────────────────────────────────────────────────────

// The kinds a new compiler definition can inherit from - one list, used by the
// New Compiler page of CompilerDialog.
static std::vector<std::pair<std::string, std::string>> compilerBases()
{
    static const std::pair<const char*, const char*> kBases[] = {
        { "gcc",     "GCC-compatible: GCC's options, -o, -std=" },
        { "clang",   "Clang-compatible: GCC's options, Clang's set-up" },
        { "msvc",    "MSVC-compatible: cl.exe's options" },
        { "watcom",  "Open Watcom-compatible: owcc's options" },
        { "generic", "Generic: no options of its own, just -o" },
    };
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& [id, label] : kBases)
        if (compilers::Registry::instance().find(id)) out.emplace_back(id, label);
    return out;
}

CompilerDialog::CompilerDialog(Renderer& renderer, BuildSystem& buildSystem, Config& config)
    : DialogBase("Compiler Options", W, H)
    , renderer_   (renderer)
    , buildSystem_(buildSystem)
    , config_     (config)
{
    const Toolchain& tc = config_.toolchain;
    const compilers::Definition& cur =
        compilers::Registry::instance().forToolchain(tc.compiler, tc.kind, tc.cxx);
    current_name_ = cur.name;
    paths_[cur.id] = tc.cxx;
    refreshDefinitions(cur.id);

    // What the compiler in use was given keeps showing up on the third page.
    list_dirs_[cur.id] = Dirs{ joinDirs(tc.include_dirs), joinDirs(tc.lib_dirs) };
    list_paths_[cur.id] = tc.cxx;

    for (const auto& [id, label] : compilerBases())
        bases_.push_back(Base{ id, label });
}

// A description broken into lines of the description column's width: at
// spaces, or inside a word too long for a line.
std::vector<std::string> CompilerDialog::wrapDescription(const std::string& text)
{
    std::vector<std::string> out;
    for (std::string l : wrap_text(text, DESC_W)) {
        while ((int)l.size() > DESC_W) { out.push_back(l.substr(0, DESC_W)); l.erase(0, DESC_W); }
        out.push_back(l);
    }
    if (out.size() > (size_t)DESC_MAX) out.resize(DESC_MAX);
    return out;
}

void CompilerDialog::show(Renderer& renderer, BuildSystem& buildSystem, Config& config)
{
    CompilerDialog dlg(renderer, buildSystem, config);
    dlg.run(renderer);
}

std::vector<std::string> CompilerDialog::splitDirs(const std::string& text)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == ';') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else          cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    for (auto& d : out) {
        while (!d.empty() && (d.front() == ' ' || d.front() == '\t')) d.erase(d.begin());
        while (!d.empty() && (d.back()  == ' ' || d.back()  == '\t')) d.pop_back();
    }
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](const std::string& d) { return d.empty(); }), out.end());
    return out;
}

std::string CompilerDialog::joinDirs(const std::vector<std::string>& dirs)
{
    std::string out;
    for (const auto& d : dirs) { if (!out.empty()) out += ';'; out += d; }
    return out;
}

int CompilerDialog::page() const
{
    return groups()[GRP_TABS].tabcontrols[0].activeTab();
}

void CompilerDialog::refreshDefinitions(const std::string& select_id)
{
    if (!path_.text.empty() && sel_ < (int)defs_.size())
        paths_[defs_[sel_]->id] = path_.text;

    defs_  = compilers::Registry::instance().selectable();
    names_.clear();
    sel_ = 0;
    for (int i = 0; i < (int)defs_.size(); ++i) {
        names_.push_back(defs_[i]->name);
        if (defs_[i]->id == select_id) sel_ = i;
    }
    combo_ = ComboBox{ names_, sel_, FIELD_X, CONTENT_Y, FIELD_W };
    auto it = paths_.find(select_id);
    path_.set(it != paths_.end() ? it->second : toolchain::findOnPath(setupKind(selected().setup)));
    list_cursor_ = std::min(list_cursor_, std::max(0, (int)defs_.size() - 1));
}

bool CompilerDialog::pathUsable() const
{
    return setupKind(selected().setup) != toolchain::Kind::Msvc;
}

void CompilerDialog::select(int i)
{
    if (i == sel_ || i < 0 || i >= (int)defs_.size()) return;
    const std::string id = defs_[i]->id;
    refreshDefinitions(id);
    info_.clear();
    dirty_ = changed_ = true;
}

void CompilerDialog::probe()
{
    pending_ = {};
    error_.clear();
    warning_.clear();
    const compilers::Definition& d = selected();
    const toolchain::Kind k = setupKind(d.setup);

    if (k == toolchain::Kind::Msvc)       pending_ = toolchain::detectMsvc(error_);
    else if (path_.text.empty())          return;
    else if (k == toolchain::Kind::None)  pending_ = toolchain::fromPathPlain(path_.text, error_);
    else                                  pending_ = toolchain::fromPath(k, path_.text, error_);
    if (!pending_.ok()) return;

    pending_.definition = d.id;
    const compilers::Definition* ident = compilers::Registry::instance().identify(pending_.cxx);
    if (ident && ident->id != d.id)
        warning_ = "This looks like " + ident->name + " rather than " + d.name + ".";
}

bool CompilerDialog::apply()
{
    std::string err;
    if (!toolchain::write(pending_, config_.toolchain.python3, err)) {
        MessageDialog::show(renderer_, "The compiler could not be saved:\n" + err);
        return false;
    }

    const compilers::Definition& d = selected();
    const bool is_clang = (d.setup == "clang");
    Toolchain& tc = config_.toolchain;
    tc.compiler   = d.id;
    tc.kind       = pending_.kind == toolchain::Kind::None ? std::string() : toolchain::id(pending_.kind);
    tc.cc         = pending_.cc;
    tc.cxx        = pending_.cxx;
    tc.clang      = is_clang ? pending_.cc  : std::string();
    tc.clang_cxx  = is_clang ? pending_.cxx : std::string();
    tc.bin_dirs   = pending_.bin_dirs;
    tc.env        = pending_.env;

    // The directories recorded for this compiler travel with it: BuildSystem
    // turns them into the definition's own include and library switches.
    auto it = list_dirs_.find(d.id);
    tc.include_dirs = it != list_dirs_.end() ? splitDirs(it->second.include)
                                             : std::vector<std::string>{};
    tc.lib_dirs     = it != list_dirs_.end() ? splitDirs(it->second.lib)
                                             : std::vector<std::string>{};
    if (!toolchain::writeDirs(tc.include_dirs, tc.lib_dirs, err))
        MessageDialog::show(renderer_, "The directories could not be saved:\n" + err);

    DependencyChecker::applyToolchainEnv(tc);
    buildSystem_.setConfig(config_);
    buildSystem_.toolchainChanged();

    current_desc_ = toolchain::versionOf(tc.cxx);
    current_name_ = d.name;
    changed_      = false;
    return true;
}

// ---------------------------------------------------------------------------
//  Page 1: the compiler in use
// ---------------------------------------------------------------------------

void CompilerDialog::browse()
{
    if (!pathUsable()) return;          // MSVC finds itself; nothing to browse for

    const compilers::Definition& d = selected();
    std::vector<FilterEntry> filters = {
        { d.name + " executables", browsePatternFor(d) },
#ifdef _WIN32
        { "Programs (*.exe)", "*.exe" },
#endif
        { "All files (*)", "*" },
    };
    const std::string picked = pickExecutable(renderer_, "Locate the compiler", filters,
                                              startDirFor(path_.text));
    if (picked.empty()) return;

    const compilers::Definition* ident = compilers::Registry::instance().identify(picked);
    if (ident && ident->id != d.id) {
        paths_[ident->id] = picked;
        refreshDefinitions(ident->id);
        info_ = "Recognised as " + ident->name + ".";
    } else {
        path_.set(picked);
        info_ = ident ? "" : "gedi does not recognise this compiler - the New Compiler page introduces it.";
    }
    dirty_ = changed_ = true;
}

void CompilerDialog::pressBrowse()
{
    setGroupFocus(GRP_PAGE);
    groups()[GRP_PAGE].inner_focus = USE_BROWSE;
    armCustomPress([this]() { browse(); return HandleResult::CONTINUE; });
}

void CompilerDialog::drawUsePage(Renderer& renderer, int sx, int sy)
{
    if (combo_.selected_idx != sel_) select(combo_.selected_idx);
    if (dirty_) { probe(); dirty_ = false; }

    const bool grp = (getFocusedGroup() == GRP_PAGE);
    const int  inner = groups()[GRP_PAGE].inner_focus;
    const int  textw = W - 6;

    auto line = [&](int row, const std::string& t_in, int color, int style = 0) {
        std::string t = t_in;
        if ((int)t.size() > textw) t = t.substr(0, textw - 3) + "...";
        t.resize(textw, ' ');
        renderer.drawText(sx + 3, sy + row, t, color, style);
    };

    renderer.drawText(sx + 3, sy + CONTENT_Y, "Compiler:", Renderer::CP_DIALOG);
    combo_.draw(renderer, sx, sy, grp && inner == USE_KIND);

    const std::vector<std::string> desc = wrapDescription(selected().description);
    for (int i = 0; i < DESC_MAX; ++i) {
        std::string t = i < (int)desc.size() ? desc[i] : std::string();
        t.resize(DESC_W, ' ');
        renderer.drawText(sx + FIELD_X, sy + CONTENT_Y + 1 + i, t, Renderer::CP_DIALOG, A_DIM);
    }

    const int path_row = CONTENT_Y + 5;
    if (pathUsable()) {
        renderer.drawText(sx + 3, sy + path_row, "Path:", Renderer::CP_DIALOG);
        path_.draw(renderer, sx + FIELD_X, sy + path_row, FIELD_W);
        const bool browse_sel = grp && inner == USE_BROWSE;
        renderer.drawButton(sx + BROWSE_X, sy + path_row, " &Browse ",
                            browse_sel, customPressed() && browse_sel);
    } else {
        line(path_row, "Located automatically.", Renderer::CP_DIALOG);
    }

    // What the compiler in use says it is. Only while the selection still is
    // that compiler: after switching the combo the banner would belong to a
    // different one, and the note at the bottom speaks for the new pick.
    if (!changed_ && !current_desc_.empty())
        line(CONTENT_Y + 6, "In use - " + current_desc_, Renderer::CP_DIALOG, A_DIM);

    const auto& tc = config_.toolchain;
    if (!tc.include_dirs.empty() || !tc.lib_dirs.empty()) {
        line(CONTENT_Y + 7, "Include: " + joinDirs(tc.include_dirs), Renderer::CP_DIALOG, A_DIM);
        line(CONTENT_Y + 8, "Library: " + joinDirs(tc.lib_dirs),     Renderer::CP_DIALOG, A_DIM);
    }

    std::string note;
    int color = Renderer::CP_DIALOG;
    if (!error_.empty())        { note = error_;   color = Renderer::CP_COMPILE_ERROR; }
    else if (!warning_.empty()) { note = warning_; color = Renderer::CP_COMPILE_ERROR; }
    else if (!info_.empty())    { note = info_; }
    else if (changed_ && pending_.ok() && !pending_.notes.empty()) note = pending_.notes.front();
    line(CONTENT_Y + 10, note, color);
}

HandleResult CompilerDialog::keyUsePage(wint_t ch)
{
    auto& g = groups()[GRP_PAGE];

    if (g.inner_focus == USE_KIND) {
        if (combo_.handleKey(ch) && combo_.selected_idx != sel_) select(combo_.selected_idx);
        return HandleResult::CONTINUE;
    }
    if (ch == KEY_UP || ch == KEY_DOWN) {
        const int last = pathUsable() ? USE_BROWSE : USE_KIND;
        if (ch == KEY_DOWN && g.inner_focus < last) ++g.inner_focus;
        if (ch == KEY_UP   && g.inner_focus > USE_KIND) --g.inner_focus;
        return HandleResult::CONTINUE;
    }
    if (g.inner_focus == USE_BROWSE) {
        if (ch == ' ' || ch == KEY_ENTER || ch == 10 || ch == 13) pressBrowse();
        return HandleResult::CONTINUE;
    }
    if (g.inner_focus == USE_PATH && pathUsable()) {
        if (ch == KEY_ENTER || ch == 10 || ch == 13) { activateButtonByIndex(0); return HandleResult::CONTINUE; }
        if (path_.key(ch)) { dirty_ = changed_ = true; info_.clear(); }
    }
    return HandleResult::CONTINUE;
}

// ---------------------------------------------------------------------------
//  Page 2: introduce a compiler gedi has no definition for
// ---------------------------------------------------------------------------

void CompilerDialog::suggestNew()
{
    if (new_exe_.text.empty()) return;
    std::error_code ec;
    if (!fs::is_regular_file(new_exe_.text, ec)) return;

    if (!new_name_edited_) {
        std::string stem = fs::path(new_exe_.text).stem().string();
        if (!stem.empty()) new_name_.set(stem);
    }
    const std::string banner = toolchain::versionOf(new_exe_.text);
    new_note_ = banner.empty() ? "The executable did not report a version."
                               : banner;
    // Base it on whatever the banner looks like, when it says something.
    std::string low = banner;
    std::transform(low.begin(), low.end(), low.begin(), ::tolower);
    const char* want = nullptr;
    if      (low.find("clang") != std::string::npos)    want = "clang";
    else if (low.find("gcc")   != std::string::npos ||
             low.find("g++")   != std::string::npos)    want = "gnu";
    else if (low.find("microsoft") != std::string::npos) want = "msvc";
    else if (low.find("watcom") != std::string::npos)   want = "watcom";
    if (want) {
        for (int i = 0; i < (int)bases_.size(); ++i)
            if (bases_[i].id == want) { new_base_ = new_base_cursor_ = i; break; }
    }
}

void CompilerDialog::browseNew()
{
    std::vector<FilterEntry> filters = {
#ifdef _WIN32
        { "Programs (*.exe)", "*.exe" },
#endif
        { "All files (*)", "*" },
    };
    const std::string picked = pickExecutable(renderer_, "Locate the compiler", filters,
                                              startDirFor(new_exe_.text));
    if (picked.empty()) return;
    new_exe_.set(picked);
    suggestNew();
}

bool CompilerDialog::createNew()
{
    std::error_code ec;
    if (new_exe_.text.empty() || !fs::is_regular_file(new_exe_.text, ec)) {
        MessageDialog::show(renderer_, "Give the compiler's executable - Browse can find it.");
        return false;
    }
    if (bases_.empty()) {
        MessageDialog::show(renderer_, "No compiler kind is available to base this on.");
        return false;
    }
    std::string err;
    const std::string id = compilers::Registry::instance().addUser(
        new_name_.text, bases_[new_base_].id, new_exe_.text, new_cross_, err);
    if (id.empty()) {
        MessageDialog::show(renderer_, err);
        return false;
    }
    // It exists now: show it on the first page, ready to be made current.
    paths_[id]      = new_exe_.text;
    list_paths_[id] = new_exe_.text;
    refreshDefinitions(id);
    for (int i = 0; i < (int)defs_.size(); ++i) if (defs_[i]->id == id) list_cursor_ = i;
    dirty_ = changed_ = true;
    info_  = "Introduced " + selected().name + ". Its definition: " +
             selected().source.string();
    groups()[GRP_TABS].tabcontrols[0].active_tab = PAGE_USE;
    onTabPageChanged(PAGE_USE);
    new_note_.clear();
    return true;
}

void CompilerDialog::drawNewPage(Renderer& renderer, int sx, int sy)
{
    const bool grp   = (getFocusedGroup() == GRP_PAGE);
    const int  inner = groups()[GRP_PAGE].inner_focus;
    const int  y0    = CONTENT_Y;

    renderer.drawText(sx + 3, sy + y0, "Name:", Renderer::CP_DIALOG);
    new_name_.draw(renderer, sx + FIELD_X, sy + y0, W - FIELD_X - 4);

    renderer.drawText(sx + 3, sy + y0 + 2, "Executable:", Renderer::CP_DIALOG);
    new_exe_.draw(renderer, sx + FIELD_X, sy + y0 + 2, FIELD_W);
    // Only the focused button may draw itself pressed; see page 3 below.
    auto pageButton = [&](int x, int y, const char* label, int stop) {
        const bool sel = grp && inner == stop;
        renderer.drawButton(x, y, label, sel, customPressed() && sel);
    };

    pageButton(sx + BROWSE_X, sy + y0 + 2, " &Browse ", NEW_BROWSE);

    renderer.drawText(sx + 3, sy + y0 + 4, "Based on:", Renderer::CP_DIALOG);
    for (int i = 0; i < (int)bases_.size(); ++i) {
        const bool cur = grp && inner == NEW_BASE && i == new_base_cursor_;
        renderer.drawText(sx + FIELD_X, sy + y0 + 4 + i,
                          i == new_base_ ? "(\u2022)" : "( )",
                          cur ? Renderer::CP_MENU_SELECTED : Renderer::CP_DIALOG);
        renderer.drawText(sx + FIELD_X + 4, sy + y0 + 4 + i, bases_[i].label,
                          Renderer::CP_DIALOG);
    }

    const int cross_y = y0 + 4 + (int)bases_.size() + 1;
    renderer.drawText(sx + 3, sy + cross_y, new_cross_ ? "[X]" : "[ ]",
                      grp && inner == NEW_CROSS ? Renderer::CP_MENU_SELECTED
                                                : Renderer::CP_DIALOG);
    renderer.drawStyledText(sx + 7, sy + cross_y, "C&ross compiler (its programs do not run here)",
                            Renderer::CP_DIALOG);

    pageButton(sx + 3, sy + cross_y + 1, " C&reate ", NEW_CREATE);

    std::string note = new_note_;
    if ((int)note.size() > W - 6) note = note.substr(0, W - 9) + "...";
    note.resize(W - 6, ' ');
    renderer.drawText(sx + 3, sy + CONTENT_Y + CONTENT_H - 1, note, Renderer::CP_DIALOG, A_DIM);
}

HandleResult CompilerDialog::keyNewPage(wint_t ch)
{
    auto& g = groups()[GRP_PAGE];

    if (ch == KEY_UP || ch == KEY_DOWN) {
        // Inside the base list Up/Down pick a kind; elsewhere they walk the page.
        if (g.inner_focus == NEW_BASE && !bases_.empty()) {
            if (ch == KEY_UP && new_base_cursor_ > 0) { --new_base_cursor_; new_base_ = new_base_cursor_; return HandleResult::CONTINUE; }
            if (ch == KEY_DOWN && new_base_cursor_ < (int)bases_.size() - 1) { ++new_base_cursor_; new_base_ = new_base_cursor_; return HandleResult::CONTINUE; }
        }
        if (ch == KEY_DOWN && g.inner_focus < NEW_CREATE) ++g.inner_focus;
        if (ch == KEY_UP   && g.inner_focus > NEW_NAME)   --g.inner_focus;
        return HandleResult::CONTINUE;
    }

    const bool activate = (ch == ' ' || ch == KEY_ENTER || ch == 10 || ch == 13);
    switch (g.inner_focus) {
    case NEW_NAME:
        if (ch > 31 && ch < KEY_MIN) new_name_edited_ = true;
        if (new_name_.key(ch)) new_name_edited_ = true;
        return HandleResult::CONTINUE;
    case NEW_EXE:
        if (activate) { suggestNew(); return HandleResult::CONTINUE; }
        if (new_exe_.key(ch)) new_note_.clear();
        return HandleResult::CONTINUE;
    case NEW_BROWSE:
        if (activate) {
            setGroupFocus(GRP_PAGE);
            groups()[GRP_PAGE].inner_focus = NEW_BROWSE;
            armCustomPress([this]() { browseNew(); return HandleResult::CONTINUE; });
        }
        return HandleResult::CONTINUE;
    case NEW_CROSS:
        if (activate) new_cross_ = !new_cross_;
        return HandleResult::CONTINUE;
    case NEW_CREATE:
        if (activate) {
            setGroupFocus(GRP_PAGE);
            groups()[GRP_PAGE].inner_focus = NEW_CREATE;
            armCustomPress([this]() { createNew(); return HandleResult::CONTINUE; });
        }
        return HandleResult::CONTINUE;
    default:
        return HandleResult::CONTINUE;
    }
}

// ---------------------------------------------------------------------------
//  Page 3: every compiler gedi knows, and how each one is set up
// ---------------------------------------------------------------------------

void CompilerDialog::syncListSelection()
{
    if (list_cursor_ < 0 || list_cursor_ >= (int)defs_.size()) return;
    const std::string& id = defs_[list_cursor_]->id;

    auto pit = list_paths_.find(id);
    if (pit == list_paths_.end()) {
        // What is on PATH under this kind's usual names - kept only when it
        // identifies as this compiler. The bundled toolchain ships a g++.exe
        // that is really Clang: it matches GCC by name and Clang by banner, so
        // it identifies as neither, and the GCC row would otherwise claim to
        // have located GCC while everything it reported came from Clang.
        //
        // A positive match is required because this is a guess made on the
        // user's behalf. Anything else leaves the row empty, and Locate is
        // there to point at the real thing.
        std::string found = toolchain::findOnPath(setupKind(defs_[list_cursor_]->setup));
        if (!found.empty()) {
            const compilers::Definition* ident =
                compilers::Registry::instance().identify(found);
            if (!ident || ident->id != id) found.clear();
        }
        list_paths_[id] = found;
    }
    list_path_.set(list_paths_[id]);

    const Dirs& d = list_dirs_[id];
    list_inc_.set(d.include);
    list_lib_.set(d.lib);
}

void CompilerDialog::locateInList()
{
    if (list_cursor_ < 0 || list_cursor_ >= (int)defs_.size()) return;
    const compilers::Definition& d = *defs_[list_cursor_];
    std::vector<FilterEntry> filters = {
        { d.name + " executables", browsePatternFor(d) },
#ifdef _WIN32
        { "Programs (*.exe)", "*.exe" },
#endif
        { "All files (*)", "*" },
    };
    const std::string picked = pickExecutable(renderer_, "Locate " + d.name, filters,
                                              startDirFor(list_path_.text));
    if (picked.empty()) return;
    list_path_.set(picked);
    list_paths_[d.id] = picked;
    list_note_ = "Located. Test checks that it runs.";
    list_note_color_ = 0;
}

void CompilerDialog::testInList()
{
    if (list_cursor_ < 0 || list_cursor_ >= (int)defs_.size()) return;
    const compilers::Definition& d = *defs_[list_cursor_];
    const toolchain::Kind k = setupKind(d.setup);

    std::string err;
    toolchain::Setup s;
    if (k == toolchain::Kind::Msvc)      s = toolchain::detectMsvc(err);
    else if (list_path_.text.empty())    { list_note_ = "Give its path first - Locate can find it."; list_note_color_ = 1; return; }
    else if (k == toolchain::Kind::None) s = toolchain::fromPathPlain(list_path_.text, err);
    else                                 s = toolchain::fromPath(k, list_path_.text, err);

    if (!s.ok()) {
        list_note_ = err.empty() ? "It did not work." : err;
        list_note_color_ = 1;
        return;
    }
    list_paths_[d.id] = s.cxx;
    const std::string banner = toolchain::versionOf(s.cxx);

    // A banner that belongs to another compiler is the useful thing to say:
    // printing it on its own under this row reads as if this row's compiler
    // said it.
    const compilers::Definition* ident = compilers::Registry::instance().identify(s.cxx);
    if (ident && ident->id != d.id) {
        list_note_ = "This is " + ident->name + ", not " + d.name +
                     (banner.empty() ? "." : ": " + banner);
        list_note_color_ = 1;
        return;
    }

    // Named after the executable, not after the row: a banner printed under
    // "GCC" reads as GCC's own words, and the thing that ran may not be it.
    const std::string who = std::filesystem::path(s.cxx).filename().string();
    list_note_ = banner.empty() ? (who + " runs, but reported no version.")
                                : (who + ": " + banner);
    list_note_color_ = 0;
}

bool CompilerDialog::useFromList()
{
    if (list_cursor_ < 0 || list_cursor_ >= (int)defs_.size()) return false;
    const std::string id = defs_[list_cursor_]->id;

    // Remember what was typed for it, then go through the same path the first
    // page uses, so there is exactly one way a compiler becomes the current one.
    list_dirs_[id]  = Dirs{ list_inc_.text, list_lib_.text };
    list_paths_[id] = list_path_.text;
    paths_[id]      = list_path_.text;
    refreshDefinitions(id);
    dirty_ = true; changed_ = true;
    probe();
    dirty_ = false;
    if (!pending_.ok()) {
        list_note_ = error_.empty() ? "That compiler could not be set up." : error_;
        list_note_color_ = 1;
        return false;
    }
    if (!apply()) return false;
    list_note_ = selected().name + " is now the compiler builds use.";
    list_note_color_ = 0;
    return true;
}

void CompilerDialog::drawListPage(Renderer& renderer, int sx, int sy)
{
    const bool grp   = (getFocusedGroup() == GRP_PAGE);
    const int  inner = groups()[GRP_PAGE].inner_focus;
    const int  y0    = CONTENT_Y;

    renderer.drawText(sx + LIST_X, sy + y0, "Compilers:", Renderer::CP_DIALOG);

    // The list, with the compiler in use marked.
    const int total = (int)defs_.size();
    if (list_cursor_ < list_top_) list_top_ = list_cursor_;
    if (list_cursor_ >= list_top_ + LIST_ROWS) list_top_ = list_cursor_ - LIST_ROWS + 1;
    list_top_ = std::max(0, std::min(list_top_, std::max(0, total - LIST_ROWS)));

    list_bar_.layout(sx + LIST_X + LIST_W - 1, sy + y0 + 1, LIST_ROWS, true,
                     total, LIST_ROWS, list_top_);
    const bool bar_shown = list_bar_.needed();
    // Up to the bar, with nothing between: only the bar's own column is taken.
    const int  name_w    = LIST_W - (bar_shown ? 1 : 0);

    for (int i = 0; i < LIST_ROWS; ++i) {
        const int idx = list_top_ + i;
        const int row = sy + y0 + 1 + i;
        const bool cur = grp && inner == LST_LIST && idx == list_cursor_;
        const int color = cur ? Renderer::CP_LIST_SELECTED : Renderer::CP_LIST_BOX;
        renderer.drawText(sx + LIST_X, row, std::string(name_w, ' '), color);
        if (idx >= total) continue;
        std::string name = defs_[idx]->name;
        const bool in_use = defs_[idx]->id == config_.toolchain.compiler;
        const std::string mark = in_use ? " *" : "";
        if ((int)name.size() > name_w - 1 - (int)mark.size())
            name = name.substr(0, name_w - 2 - (int)mark.size()) + ".";
        renderer.drawText(sx + LIST_X, row, " " + name + mark, color);
    }
    if (bar_shown) list_bar_.draw(renderer, Renderer::CP_DIALOG_TITLE);

    // The highlighted compiler's own set-up, under its name. The list cuts a
    // long name to the column it has; this says the whole of it.
    const int fx = sx + RIGHT_X;
    {
        const std::string full = (list_cursor_ >= 0 && list_cursor_ < total)
                                     ? defs_[list_cursor_]->name : std::string();
        std::vector<std::string> rows = wrap_message(full, RIGHT_W);
        if ((int)rows.size() > NAME_ROWS) {
            rows.resize(NAME_ROWS);
            std::string& last = rows.back();
            if ((int)last.size() > RIGHT_W - 3) last = last.substr(0, RIGHT_W - 3);
            last += "...";
        }
        for (int i = 0; i < NAME_ROWS; ++i) {
            std::string row = i < (int)rows.size() ? rows[i] : std::string();
            row.resize(RIGHT_W, ' ');
            renderer.drawText(fx, sy + y0 + i, row, Renderer::CP_DIALOG, A_BOLD);
        }
    }

    renderer.drawText(fx, sy + y0 + PATH_ROW, "Path:", Renderer::CP_DIALOG);
    list_path_.draw(renderer, fx, sy + y0 + PATH_ROW + 1, RIGHT_W);
    renderer.drawText(fx, sy + y0 + INC_ROW, "Include directories (; separated):", Renderer::CP_DIALOG);
    list_inc_.draw(renderer, fx, sy + y0 + INC_ROW + 1, RIGHT_W);
    renderer.drawText(fx, sy + y0 + LIB_ROW, "Library directories (; separated):", Renderer::CP_DIALOG);
    list_lib_.draw(renderer, fx, sy + y0 + LIB_ROW + 1, RIGHT_W);

    // customPressed() says "a press animation is running", not which button it
    // is for: passing it to all three drew Locate, Test and Use pushed in
    // together whichever one was activated.
    auto pageButton = [&](int x, const char* label, int stop) {
        const bool sel = grp && inner == stop;
        renderer.drawButton(x, sy + y0 + BTNS_ROW, label, sel, customPressed() && sel);
    };
    pageButton(fx,      " &Locate ", LST_LOCATE);
    pageButton(fx + 11, " &Test ",   LST_TEST);
    pageButton(fx + 20, " &Use ",    LST_USE);

    std::string note = list_note_;
    if ((int)note.size() > W - 6) note = note.substr(0, W - 9) + "...";
    note.resize(W - 6, ' ');
    renderer.drawText(sx + 3, sy + CONTENT_Y + CONTENT_H - 1, note,
                      list_note_color_ ? Renderer::CP_COMPILE_ERROR : Renderer::CP_DIALOG);
}

HandleResult CompilerDialog::keyListPage(wint_t ch)
{
    auto& g = groups()[GRP_PAGE];
    const bool activate = (ch == ' ' || ch == KEY_ENTER || ch == 10 || ch == 13);

    if (g.inner_focus == LST_LIST) {
        if (ch == KEY_UP && list_cursor_ > 0)                    { --list_cursor_; syncListSelection(); return HandleResult::CONTINUE; }
        if (ch == KEY_DOWN && list_cursor_ < (int)defs_.size()-1) { ++list_cursor_; syncListSelection(); return HandleResult::CONTINUE; }
        if (ch == KEY_PPAGE) { list_cursor_ = std::max(0, list_cursor_ - LIST_ROWS); syncListSelection(); return HandleResult::CONTINUE; }
        if (ch == KEY_NPAGE) { list_cursor_ = std::min((int)defs_.size()-1, list_cursor_ + LIST_ROWS); syncListSelection(); return HandleResult::CONTINUE; }
        if (activate) { setGroupFocus(GRP_PAGE); g.inner_focus = LST_USE; armCustomPress([this]() { useFromList(); return HandleResult::CONTINUE; }); }
        return HandleResult::CONTINUE;
    }

    if (ch == KEY_UP || ch == KEY_DOWN) {
        if (ch == KEY_DOWN && g.inner_focus < LST_USE) ++g.inner_focus;
        if (ch == KEY_UP   && g.inner_focus > LST_LIST) --g.inner_focus;
        return HandleResult::CONTINUE;
    }

    switch (g.inner_focus) {
    case LST_PATH:
        if (list_path_.key(ch) && list_cursor_ < (int)defs_.size())
            list_paths_[defs_[list_cursor_]->id] = list_path_.text;
        return HandleResult::CONTINUE;
    case LST_INC:
        if (list_inc_.key(ch) && list_cursor_ < (int)defs_.size())
            list_dirs_[defs_[list_cursor_]->id].include = list_inc_.text;
        return HandleResult::CONTINUE;
    case LST_LIB:
        if (list_lib_.key(ch) && list_cursor_ < (int)defs_.size())
            list_dirs_[defs_[list_cursor_]->id].lib = list_lib_.text;
        return HandleResult::CONTINUE;
    case LST_LOCATE:
        if (activate) armCustomPress([this]() { locateInList(); return HandleResult::CONTINUE; });
        return HandleResult::CONTINUE;
    case LST_TEST:
        if (activate) armCustomPress([this]() { testInList(); return HandleResult::CONTINUE; });
        return HandleResult::CONTINUE;
    case LST_USE:
        if (activate) armCustomPress([this]() { useFromList(); return HandleResult::CONTINUE; });
        return HandleResult::CONTINUE;
    default:
        return HandleResult::CONTINUE;
    }
}

// ---------------------------------------------------------------------------
//  The dialog itself
// ---------------------------------------------------------------------------

void CompilerDialog::onInit()
{
    {   // the tab bar
        FocusGroup g;
        g.title = ""; g.hotkey = '\0';
        g.box_w = 0; g.box_h = 0; g.box_x = 0; g.box_y = 0;
        g.tabcontrols.push_back(TabControl({ "In &Use", "&New Compiler", "&Available" },
                                           2, TAB_Y, INNER_W));
        addGroup(std::move(g));
    }
    {   // the page, drawn by hand
        FocusGroup g;
        g.title = ""; g.hotkey = '\0';
        g.box_w = 0; g.box_h = 0; g.box_x = 0; g.box_y = 0;
        g.draw_widgets_manually = true;
        addGroup(std::move(g));
    }

    current_desc_ = toolchain::versionOf(config_.toolchain.cxx);
    syncListSelection();

    addButtons(ButtonRow{
        .buttons = {
            Button{
                .label = " &Ok ",
                .x = W/2 - 11, .y = BTN_Y,
                .on_activate = [this]() -> HandleResult {
                    if (changed_) {
                        if (dirty_) { probe(); dirty_ = false; }
                        if (!pending_.ok()) {
                            MessageDialog::show(renderer_,
                                error_.empty() ? std::string("No compiler was selected.") : error_);
                            return HandleResult::CONTINUE;
                        }
                        if (!apply()) return HandleResult::CONTINUE;
                    }
                    result().accept();
                    return HandleResult::CLOSE;
                }
            },
            Button{
                .label = " &Cancel ",
                .x = W/2 + 2, .y = BTN_Y,
                .on_activate = [this]() -> HandleResult {
                    result().cancel();
                    return HandleResult::CLOSE;
                }
            },
        }
    });

    setGroupFocus(GRP_PAGE);
    groups()[GRP_PAGE].inner_focus = USE_KIND;
}

void CompilerDialog::onTabPageChanged(int active)
{
    auto& g = groups()[GRP_PAGE];
    g.inner_focus = 0;
    if (active == PAGE_NEW && new_exe_.text.empty() && !path_.text.empty()) {
        new_exe_.set(path_.text);       // start from whatever the first page has
        suggestNew();
    }
    if (active == PAGE_LIST) syncListSelection();
}

void CompilerDialog::onDraw(Renderer& renderer, int sx, int sy)
{
    const int textw = W - 6;
    auto line = [&](int row, const std::string& t_in, int color, int style = 0) {
        std::string t = t_in;
        if ((int)t.size() > textw) t = t.substr(0, textw - 3) + "...";
        t.resize(textw, ' ');
        renderer.drawText(sx + 3, sy + row, t, color, style);
    };

    // Blank the page area, so switching pages leaves nothing behind.
    for (int i = 0; i < CONTENT_H; ++i)
        line(CONTENT_Y + i, "", Renderer::CP_DIALOG);

    switch (page()) {
    case PAGE_NEW:  drawNewPage(renderer, sx, sy);  break;
    case PAGE_LIST: drawListPage(renderer, sx, sy); break;
    default:        drawUsePage(renderer, sx, sy);  break;
    }
}

bool CompilerDialog::onPlaceCursor(Renderer& renderer, int sx, int sy)
{
    if (getFocusedGroup() == GRP_PAGE && !combo_.dropdown_open) {
        const int inner = groups()[GRP_PAGE].inner_focus;
        if (page() == PAGE_USE && inner == USE_PATH && pathUsable()) {
            renderer.showCursor();
            move(sy + CONTENT_Y + 5, path_.cursorX(sx + FIELD_X, FIELD_W));
            return true;
        }
        if (page() == PAGE_NEW && inner == NEW_NAME) {
            renderer.showCursor();
            move(sy + CONTENT_Y, new_name_.cursorX(sx + FIELD_X, W - FIELD_X - 4));
            return true;
        }
        if (page() == PAGE_NEW && inner == NEW_EXE) {
            renderer.showCursor();
            move(sy + CONTENT_Y + 2, new_exe_.cursorX(sx + FIELD_X, FIELD_W));
            return true;
        }
        if (page() == PAGE_LIST && (inner == LST_PATH || inner == LST_INC || inner == LST_LIB)) {
            LineField& f = inner == LST_PATH ? list_path_
                         : inner == LST_INC  ? list_inc_ : list_lib_;
            const int row = inner == LST_PATH ? PATH_ROW + 1
                          : inner == LST_INC  ? INC_ROW  + 1 : LIB_ROW + 1;
            renderer.showCursor();
            move(sy + CONTENT_Y + row, f.cursorX(sx + RIGHT_X, RIGHT_W));
            return true;
        }
    }
    renderer.hideCursor();
    return true;
}

HandleResult CompilerDialog::onKey(wint_t ch)
{
    if (getFocusedGroup() != GRP_PAGE) return HandleResult::CONTINUE;
    switch (page()) {
    case PAGE_NEW:  return keyNewPage(ch);
    case PAGE_LIST: return keyListPage(ch);
    default:        return keyUsePage(ch);
    }
}

const std::vector<int>& CompilerDialog::pageStops() const
{
    static const std::vector<int> use_all   { USE_KIND, USE_PATH, USE_BROWSE };
    static const std::vector<int> use_msvc  { USE_KIND };
    static const std::vector<int> new_page  { NEW_NAME, NEW_EXE, NEW_BROWSE, NEW_BASE,
                                              NEW_CROSS, NEW_CREATE };
    static const std::vector<int> list_page { LST_LIST, LST_PATH, LST_INC, LST_LIB,
                                              LST_LOCATE, LST_TEST, LST_USE };
    switch (page()) {
    case PAGE_NEW:  return new_page;
    case PAGE_LIST: return list_page;
    default:        return pathUsable() ? use_all : use_msvc;
    }
}

//  Tab order: the tab bar, the page's controls in order, then the buttons.
bool CompilerDialog::onTab(bool forward)
{
    if (combo_.dropdown_open) combo_.close();

    std::vector<std::pair<int, int>> stops;
    stops.push_back({ GRP_TABS, 0 });
    for (int inner : pageStops()) stops.push_back({ GRP_PAGE, inner });
    for (int b = 0; b < BTN_COUNT; ++b) stops.push_back({ groupCount(), b });

    const std::pair<int, int> cur = inButtonRow()
        ? std::make_pair(groupCount(), getBtnInnerFocus())
        : std::make_pair(getFocusedGroup(), groups()[getFocusedGroup()].inner_focus);

    int idx = 0;
    for (int i = 0; i < (int)stops.size(); ++i)
        if (stops[i] == cur) { idx = i; break; }
    const int n = (int)stops.size();
    idx = forward ? (idx + 1) % n : (idx + n - 1) % n;

    setGroupFocus(stops[idx].first);
    if (stops[idx].first == groupCount()) setGroupBtnFocus(stops[idx].second);
    else groups()[stops[idx].first].inner_focus = stops[idx].second;
    return true;
}

bool CompilerDialog::onAltKey(char lower)
{
    // The page accelerators (Alt+U / Alt+N / Alt+A) are the tab control's own
    // and DialogBase has already tried them by the time this runs.
    if (page() == PAGE_USE && lower == 'b' && pathUsable()) { pressBrowse(); return true; }
    if (page() == PAGE_NEW) {
        if (lower == 'b') { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = NEW_BROWSE;
                            armCustomPress([this]() { browseNew(); return HandleResult::CONTINUE; }); return true; }
        if (lower == 'r') { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = NEW_CREATE;
                            armCustomPress([this]() { createNew(); return HandleResult::CONTINUE; }); return true; }
        if (lower == 'o') { new_cross_ = !new_cross_; return true; }
    }
    if (page() == PAGE_LIST) {
        if (lower == 'l') { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = LST_LOCATE;
                            armCustomPress([this]() { locateInList(); return HandleResult::CONTINUE; }); return true; }
        if (lower == 't') { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = LST_TEST;
                            armCustomPress([this]() { testInList(); return HandleResult::CONTINUE; }); return true; }
        if (lower == 'u') { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = LST_USE;
                            armCustomPress([this]() { useFromList(); return HandleResult::CONTINUE; }); return true; }
    }
    return false;
}

// The compiler list's scrollbar, and the wheel over the list. Both need the
// events onMouseClick never gets: a drag is motion plus a release, and the
// wheel is neither a press nor a click.
bool CompilerDialog::onMouseAny(const MEVENT& ev, int startx, int starty)
{
    if (page() != PAGE_LIST) { list_bar_.cancelDrag(); return false; }

    const bool press   = (ev.bstate & (BUTTON1_PRESSED | BUTTON1_CLICKED)) != 0;
    const bool release = (ev.bstate & BUTTON1_RELEASED) != 0;
    const bool motion  = (ev.bstate & (BUTTON1_MOTION | REPORT_MOUSE_POSITION)) != 0;
    const bool up      = (ev.bstate & BUTTON4_PRESSED) != 0;
    const bool down    = (ev.bstate & BUTTON5_PRESSED) != 0;

    const int total = (int)defs_.size();
    const int max_top = std::max(0, total - LIST_ROWS);

    // Keep the highlight on a row that is actually shown, as every other
    // scrolling view here does.
    auto followScroll = [&]() {
        list_top_ = std::clamp(list_top_, 0, max_top);
        const int first = list_top_, last = list_top_ + LIST_ROWS - 1;
        if (list_cursor_ < first || list_cursor_ > last) {
            list_cursor_ = std::clamp(list_cursor_, first, std::min(last, total - 1));
            syncListSelection();
        }
    };

    if (up || down) {
        const int first = starty + CONTENT_Y + 1;
        if (ev.y >= first && ev.y < first + LIST_ROWS &&
            ev.x >= startx + LIST_X && ev.x < startx + LIST_X + LIST_W) {
            list_top_ += up ? -3 : 3;
            followScroll();
            return true;
        }
        return false;
    }

    int new_top = list_top_;
    if (list_bar_.mouse(ev.x, ev.y, press, motion, release, new_top)) {
        setGroupFocus(GRP_PAGE);
        groups()[GRP_PAGE].inner_focus = LST_LIST;
        list_top_ = new_top;
        followScroll();
        return true;
    }
    return false;
}

bool CompilerDialog::onMouseClick(const MEVENT& ev, int startx, int starty)
{
    if (page() == PAGE_USE) {
        if (combo_.handleMouse(startx, starty, ev.x, ev.y)) {
            setGroupFocus(GRP_PAGE);
            groups()[GRP_PAGE].inner_focus = USE_KIND;
            if (combo_.selected_idx != sel_) select(combo_.selected_idx);
            return true;
        }
        const int path_row = starty + CONTENT_Y + 5;
        if (pathUsable() && ev.y == path_row) {
            if (ev.x >= startx + FIELD_X && ev.x < startx + FIELD_X + FIELD_W) {
                setGroupFocus(GRP_PAGE);
                groups()[GRP_PAGE].inner_focus = USE_PATH;
                path_.cursor = std::min((int)path_.text.size(), path_.scroll + (ev.x - startx - FIELD_X));
                return true;
            }
            if (ev.x >= startx + BROWSE_X && ev.x < startx + BROWSE_X + BROWSE_W) {
                pressBrowse();
                return true;
            }
        }
        return false;
    }

    if (page() == PAGE_LIST) {
        // The list rows - but not the last column when the scrollbar is in it,
        // or a click on the bar would pick a row instead of scrolling.
        const int first = starty + CONTENT_Y + 1;
        const int rows_w = LIST_W - (list_bar_.needed() ? 1 : 0);
        if (ev.y >= first && ev.y < first + LIST_ROWS &&
            ev.x >= startx + LIST_X && ev.x < startx + LIST_X + rows_w) {
            const int idx = list_top_ + (ev.y - first);
            if (idx >= 0 && idx < (int)defs_.size()) {
                setGroupFocus(GRP_PAGE);
                groups()[GRP_PAGE].inner_focus = LST_LIST;
                list_cursor_ = idx;
                syncListSelection();
            }
            return true;
        }
        // The three buttons.
        if (ev.y == starty + CONTENT_Y + BTNS_ROW) {
            const int fx = startx + RIGHT_X;
            if (ev.x >= fx && ev.x < fx + 9)            { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = LST_LOCATE; armCustomPress([this]() { locateInList(); return HandleResult::CONTINUE; }); return true; }
            if (ev.x >= fx + 11 && ev.x < fx + 18)      { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = LST_TEST;   armCustomPress([this]() { testInList();   return HandleResult::CONTINUE; }); return true; }
            if (ev.x >= fx + 20 && ev.x < fx + 26)      { setGroupFocus(GRP_PAGE); groups()[GRP_PAGE].inner_focus = LST_USE;    armCustomPress([this]() { useFromList();  return HandleResult::CONTINUE; }); return true; }
        }
        // The three fields.
        for (int i = 0; i < 3; ++i) {
            const int row = starty + CONTENT_Y + PATH_ROW + 1 + i * 2;
            if (ev.y != row) continue;
            if (ev.x < startx + RIGHT_X || ev.x >= startx + RIGHT_X + RIGHT_W) continue;
            setGroupFocus(GRP_PAGE);
            groups()[GRP_PAGE].inner_focus = i == 0 ? LST_PATH : i == 1 ? LST_INC : LST_LIB;
            LineField& f = i == 0 ? list_path_ : i == 1 ? list_inc_ : list_lib_;
            f.cursor = std::min((int)f.text.size(), f.scroll + (ev.x - startx - RIGHT_X));
            return true;
        }
        return false;
    }

    // PAGE_NEW. Only Browse was hit-tested here, so clicking Create - the one
    // thing the page is for - did nothing at all.
    {
        const int y0 = starty + CONTENT_Y;
        auto focusPage = [&](int stop) {
            setGroupFocus(GRP_PAGE);
            groups()[GRP_PAGE].inner_focus = stop;
        };

        if (ev.y == y0 + 2 &&
            ev.x >= startx + BROWSE_X && ev.x < startx + BROWSE_X + BROWSE_W) {
            focusPage(NEW_BROWSE);
            armCustomPress([this]() { browseNew(); return HandleResult::CONTINUE; });
            return true;
        }

        // Name and Executable: focus the field and put the caret where clicked.
        for (int i = 0; i < 2; ++i) {
            const int row = y0 + i * 2;
            if (ev.y != row) continue;
            const int fw = (i == 0) ? (W - FIELD_X - 4) : FIELD_W;
            if (ev.x < startx + FIELD_X || ev.x >= startx + FIELD_X + fw) continue;
            LineField& f = (i == 0) ? new_name_ : new_exe_;
            focusPage(i == 0 ? NEW_NAME : NEW_EXE);
            f.cursor = std::min((int)f.text.size(), f.scroll + (ev.x - startx - FIELD_X));
            if (i == 0) new_name_edited_ = true;
            return true;
        }

        // The "Based on" rows.
        for (int i = 0; i < (int)bases_.size(); ++i) {
            if (ev.y != y0 + 4 + i) continue;
            if (ev.x < startx + FIELD_X) continue;
            focusPage(NEW_BASE);
            new_base_ = new_base_cursor_ = i;
            return true;
        }

        const int cross_y = y0 + 4 + (int)bases_.size() + 1;
        if (ev.y == cross_y && ev.x >= startx + 3 && ev.x < startx + 3 + 48) {
            focusPage(NEW_CROSS);
            new_cross_ = !new_cross_;
            return true;
        }
        if (ev.y == cross_y + 1 && ev.x >= startx + 3 && ev.x < startx + 3 + 9) {
            focusPage(NEW_CREATE);
            armCustomPress([this]() { createNew(); return HandleResult::CONTINUE; });
            return true;
        }
    }
    return false;
}
