#include "FileBrowser.h"
#include "utils.h"
#include "Widgets.h"

#include "curses_compat.h"
#include "platform_compat.h"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <system_error>
#include <chrono>
#include <string>

// ═══════════════════════════════════════════════════════════════════════════════
// FileBrowser.cpp
//
// All three public methods (open / save / selectDirectory) delegate to run().
// run() is parameterised by Mode, which controls:
//   - The dialog title and button labels
//   - Whether the filename input row is shown (hidden for SELECT_DIR)
//   - What counts as a valid selection on Enter/Ok
//   - Which entries are highlighted as selectable
// ═══════════════════════════════════════════════════════════════════════════════

//  Public entry points 

std::string FileBrowser::open(Renderer& renderer,
                              const std::string& title,
                              const std::vector<FilterEntry>& filters,
                              const std::string& initial_dir)
{
    return run(renderer, Mode::OPEN, "", title, filters, initial_dir);
}

std::string FileBrowser::save(Renderer& renderer,
                              const std::string& current_filename,
                              const std::vector<FilterEntry>& filters)
{
    std::string initial;
    auto slash = current_filename.find_last_of('/');
    initial = (slash != std::string::npos)
                  ? current_filename.substr(slash + 1)
                  : current_filename;
    return run(renderer, Mode::SAVE, initial, "Save File As", filters);
}

std::string FileBrowser::selectDirectory(Renderer& renderer)
{
    return run(renderer, Mode::SELECT_DIR, "", "Select Directory", {});
}

//  Directory helpers 

std::vector<FileEntry> FileBrowser::readDirectory(const std::string& path)
{
    std::vector<FileEntry> entries;
    DIR* dir = opendir(path.c_str());
    if (!dir) return entries;

    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        std::string name      = ent->d_name;
        if (name == ".") continue;
        std::string full_path = path + "/" + name;
        struct stat st{};
        if (stat(full_path.c_str(), &st) != 0) continue;

#ifdef _WIN32
        // No owner, group or mode bits here: the CRT makes all three up. The
        // real attributes are what Windows has to say about a file.
        entries.push_back({
            .name        = name,
            .is_directory= S_ISDIR(st.st_mode),
            .size        = st.st_size,
            .mod_time    = st.st_mtime,
            .permissions = st.st_mode,
            .owner       = {},
            .group       = {},
            .attrs       = win_file_attributes(full_path),
        });
#else
        struct passwd* pw = getpwuid(st.st_uid);
        struct group*  gr = getgrgid(st.st_gid);
        entries.push_back({
            .name        = name,
            .is_directory= S_ISDIR(st.st_mode),
            .size        = st.st_size,
            .mod_time    = st.st_mtime,
            .permissions = st.st_mode,
            .owner       = pw ? pw->pw_name : std::to_string(st.st_uid),
            .group       = gr ? gr->gr_name : std::to_string(st.st_gid),
            .attrs       = {},
        });
#endif
    }
    closedir(dir);
    return entries;
}

void FileBrowser::sortEntries(std::vector<FileEntry>& entries)
{
    // Assign a sort-key tier so the comparator is a clean strict weak ordering:
    //   tier 0 = ".." (parent dir, always first)
    //   tier 1 = subdirectories, alphabetical
    //   tier 2 = files, alphabetical
    auto tier = [](const FileEntry& e) -> int {
        if (e.name == "..") return 0;
        return e.is_directory ? 1 : 2;
    };
    std::sort(entries.begin(), entries.end(),
              [&](const FileEntry& a, const FileEntry& b) {
                  int ta = tier(a), tb = tier(b);
                  if (ta != tb) return ta < tb;
                  return a.name < b.name;
              });
}

//  Drawing helpers 

void FileBrowser::drawFrame(Renderer& renderer,
                            int x, int y, int w, int h,
                            const std::string& title)
{
    renderer.drawShadow(x, y, w, h);
    renderer.drawBoxWithTitle(x, y, w, h,
                              Renderer::CP_DIALOG, Renderer::DOUBLE,
                              " " + title + " ", Renderer::CP_DIALOG_TITLE, A_BOLD);

    wattron(stdscr, COLOR_PAIR(Renderer::CP_DIALOG));
    for (int i = 1; i < h - 1; ++i)
        mvwaddstr(stdscr, y + i, x + 1, std::string(w - 2, ' ').c_str());
    wattroff(stdscr, COLOR_PAIR(Renderer::CP_DIALOG));
}

void FileBrowser::drawPathHeader(Renderer& renderer,
                                 int x, int y, int w,
                                 const std::string& path,
                                 const std::string& type_search)
{
    renderer.drawText(x + 1, y + 1, std::string(w - 2, ' '), Renderer::CP_HIGHLIGHT);

    // When a type-ahead search is active, reserve space on the right for it.
    // "  /foo_" - 2 leading spaces + '/' + text + '_' cursor indicator
    std::string search_indicator;
    int search_cols = 0;
    if (!type_search.empty()) {
        search_indicator = "  /" + type_search + "\xe2\x96\x8c"; // "▌" block cursor
        search_cols = 3 + (int)type_search.size() + 1;           // display cols (ASCII-only names)
    }

    int path_max = (w - 4) - search_cols;
    std::string label = " Path: " + path;
    if ((int)label.size() > path_max)
        label = " Path: ..." + path.substr(path.size() - (path_max - 10));

    renderer.drawText(x + 2, y + 1, label, Renderer::CP_HIGHLIGHT, A_BOLD);

    if (!search_indicator.empty()) {
        int sx = x + w - 1 - search_cols;
        renderer.drawText(sx, y + 1, search_indicator, Renderer::CP_MENU_SELECTED, A_BOLD);
    }
}

void FileBrowser::drawFileList(Renderer& renderer,
                               int x, int y, int w, int h,
                               const std::vector<FileEntry>& entries,
                               int selection, int top,
                               bool focused, bool dirs_only)
{
    // Background
    wattron(stdscr, COLOR_PAIR(Renderer::CP_LIST_BOX));
    for (int i = 0; i < h; ++i)
        mvwaddstr(stdscr, y + i, x, std::string(w, ' ').c_str());
    wattroff(stdscr, COLOR_PAIR(Renderer::CP_LIST_BOX));

    for (int i = 0; i < h; ++i) {
        int idx = top + i;
        if (idx >= (int)entries.size()) break;
        const auto& e = entries[idx];

        // Directories: "/name", files: " name" (leading space for alignment)
        std::string text = (e.is_directory ? "/" : " ") + e.name;

        int max_text = w - 2;
        if ((int)text.size() > max_text)
            text = text.substr(0, max_text - 3) + "...";
        else
            text += std::string(max_text - (int)text.size(), ' ');

        bool is_sel = focused && (idx == selection);
        int color, style;
        if (is_sel) {
            color = Renderer::CP_LIST_SELECTED;
            style = e.is_directory ? A_BOLD : A_NORMAL;
        } else if (e.is_directory) {
            color = Renderer::CP_DIALOG_TITLE;
            style = A_BOLD;
        } else if (dirs_only) {
            color = Renderer::CP_LIST_BOX;
            style = A_DIM;
        } else {
            color = Renderer::CP_LIST_BOX;
            style = A_NORMAL;
        }

        renderer.drawText(x + 1, y + i, text, color, style);
    }
}

void FileBrowser::drawFileDetails(Renderer& renderer,
                                  int x, int y,
                                  const FileEntry* e)
{
    if (!e) return;
    int fy = y;
    auto field = [&](const std::string& label, const std::string& val) {
        renderer.drawText(x, fy,     label, Renderer::CP_DIALOG);
        renderer.drawText(x + 2, fy + 1, val, Renderer::CP_DIALOG, A_BOLD);
        fy += 2;
    };
    field("Type:",  e->is_directory ? "Dir" : "File");
#ifdef _WIN32
    // Owner would be the fabricated uid 0 and Perms a constant rwxrwxrwx; the
    // attributes are the thing that differs from file to file here.
    field("Attrs:", e->attrs.empty() ? "-" : e->attrs);
#else
    field("Owner:", e->owner);
    field("Perms:", formatPermissions(e->permissions));
#endif
    if (!e->is_directory)
        field("Size:", formatSize(e->size));
    field("Mod:",   formatTime(e->mod_time).substr(0, 10));
}

void FileBrowser::drawInputField(Renderer& renderer,
                                 int x, int y, int w,
                                 const std::string& label,
                                 const std::string& value,
                                 bool /*focused*/)
{
    std::string full_label = " " + label + " ";
    int field_w = w - 2;
    std::string val = value;
    if ((int)(full_label.size() + val.size()) > field_w)
        val = val.substr(val.size() - (field_w - full_label.size()));

    renderer.drawText(x + 1, y, std::string(field_w, ' '), Renderer::CP_LIST_BOX);
    renderer.drawText(x + 1, y, full_label + val,         Renderer::CP_LIST_BOX);
}

void FileBrowser::drawButtons(Renderer& renderer,
                              int x, int y, int w,
                              const std::string& ok_text,  bool ok_sel,
                              const std::string& can_text, bool can_sel,
                              bool pressed,
                              const std::string& extra_text, bool extra_sel)
{
    if (!extra_text.empty())
        renderer.drawButton(x + buttonX(w, 2, true), y, extra_text, extra_sel,
                            pressed && extra_sel);
    const bool has_extra = !extra_text.empty();
    renderer.drawButton(x + buttonX(w, 0, has_extra), y, ok_text,  ok_sel,  pressed && ok_sel);
    renderer.drawButton(x + buttonX(w, 1, has_extra), y, can_text, can_sel, pressed && can_sel);
}

// which: 0 = Ok, 1 = Cancel, 2 = the extra button. With three buttons the row
// shifts left to make room for the third one on the right.
int FileBrowser::buttonX(int w, int which, bool has_extra)
{
    if (!has_extra) return which == 0 ? w/2 - 12 : w/2 + 2;
    switch (which) {
    case 2:  return w/2 - 22;      // " C&reate "
    case 0:  return w/2 - 11;      // " &Select "
    default: return w/2 + 1;       // " &Cancel "
    }
}

// A one-line question in a box of its own, drawn over whatever is behind it.
// Enter accepts, Esc cancels, and the result is trimmed.
std::string FileBrowser::askName(Renderer& renderer, const std::string& title,
                                 const std::string& label)
{
    const int w = std::min(50, std::max(34, renderer.getWidth() - 20));
    const int h = 7;
    const int x = (renderer.getWidth()  - w) / 2;
    const int y = (renderer.getHeight() - h) / 2;

    WINDOW* behind = newwin(h + 1, w + 1, y, x);
    if (behind) copywin(stdscr, behind, y, x, 0, 0, h, w, FALSE);

    std::string buf;
    bool accepted = false;
    int  focus    = 0;            // 0 = field, 1 = Ok, 2 = Cancel
    bool pressed  = false;

    while (true) {
        renderer.drawShadow(x, y, w, h);
        drawFrame(renderer, x, y, w, h, title);
        drawInputField(renderer, x + 1, y + 2, w - 2, label, buf, focus == 0);
        drawButtons(renderer, x, y + h - 3, w, " &Ok ", focus == 1,
                    " &Cancel ", focus == 2, pressed);
        if (focus == 0) {
            const std::string full_label = " " + label + " ";
            renderer.showCursor();
            renderer.setCursor(x + 2 + (int)full_label.size() + (int)buf.size(), y + 2);
        } else {
            renderer.hideCursor();
        }
        renderer.refresh();
        if (pressed) { napms(100); break; }

        wint_t ch = renderer.getChar();
        if (ch == 27) {                       // Esc, or Alt+<key>
            timeout(50);
            wint_t next = renderer.getChar();
            timeout(-1);
            if (next == (wint_t)ERR) break;   // bare Esc: cancelled
            const char lower = (char)std::tolower((int)next);
            if (lower == 'o') { accepted = true; pressed = true; }
            else if (lower == 'c') pressed = true;
            continue;
        }
        if (ch == 9 || ch == KEY_BTAB) { focus = (focus + (ch == 9 ? 1 : 2)) % 3; continue; }
        if (ch == KEY_LEFT  && focus == 2) { focus = 1; continue; }
        if (ch == KEY_RIGHT && focus == 1) { focus = 2; continue; }
        if (ch == KEY_ENTER || ch == 10 || ch == 13) {
            if (focus != 2) { accepted = true; pressed = true; }
            else            pressed = true;
            continue;
        }
        if (ch == ' ' && focus != 0) {
            if (focus == 1) accepted = true;
            pressed = true;
            continue;
        }
        if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
            // UTF-8 aware: drop the continuation bytes with their lead byte.
            while (!buf.empty() && ((unsigned char)buf.back() & 0xC0) == 0x80) buf.pop_back();
            if (!buf.empty()) buf.pop_back();
            continue;
        }
        if (focus == 0 && ch > 31 && ch < KEY_MIN) buf += wchar_to_utf8(ch);
    }

    if (behind) {
        copywin(behind, stdscr, 0, 0, y, x, y + h, x + w, FALSE);
        delwin(behind);
    }
    renderer.hideCursor();
    if (!accepted) return "";

    while (!buf.empty() && (buf.front() == ' ' || buf.front() == '\t')) buf.erase(buf.begin());
    while (!buf.empty() && (buf.back()  == ' ' || buf.back()  == '\t')) buf.pop_back();
    return buf;
}

//  Focus constants 
// FB_FILTER is skipped when there is no filter combo (!has_filter_combo).
// FB_INPUT  is skipped in SELECT_DIR mode.
namespace {
constexpr int FB_LIST   = 0;
constexpr int FB_INPUT  = 1;
constexpr int FB_FILTER = 2;
constexpr int FB_OK     = 3;
constexpr int FB_CANCEL = 4;
constexpr int FB_CREATE = 5;   // directory picker only
constexpr int FB_COUNT  = 6;
constexpr int FILTER_COMBO_X = 8;   // the "Type:" combo, after its label
}

//  Core implementation 

std::string FileBrowser::run(Renderer& renderer, Mode mode,
                             const std::string& initial_filename,
                             const std::string& title,
                             const std::vector<FilterEntry>& filters,
                             const std::string& initial_dir)
{
    //  Mode flags
    const bool dirs_only        = (mode == Mode::SELECT_DIR);
    const bool has_input        = (mode != Mode::SELECT_DIR);
    const bool has_filter_combo = !filters.empty() && has_input;

    //  Window size 
    // Base size; add 2 rows when filter combo is shown so the list keeps its depth.
    int h = std::min(20, std::max(16, renderer.getHeight() - 10));
    if (has_filter_combo)
        h = std::min(h + 2, renderer.getHeight() - 2);
    int w = std::min(66, std::max(58, renderer.getWidth() - 20));
    int starty = (renderer.getHeight() - h) / 2;
    int startx = (renderer.getWidth()  - w) / 2;

    WINDOW* behind = newwin(h + 1, w + 1, starty, startx);
    copywin(stdscr, behind, starty, startx, 0, 0, h, w, FALSE);
    nodelay(stdscr, FALSE);

    //  Mode-specific strings 
    const std::string ok_text     = (mode == Mode::OPEN) ? " &Open "
                                  : (mode == Mode::SAVE) ? " &Save " : " &Select ";
    const std::string can_text    = " &Cancel ";
    // Alt+R, not Alt+C: Cancel owns that one.
    const std::string new_text    = dirs_only ? " C&reate " : "";
    const std::string input_label = (mode == Mode::SAVE) ? "Save:" : "File:";

    //  State
    char cwd_buf[1024];
    // The browser navigates by chdir, so "start here" is simply a chdir before
    // the first listing. A directory that isn't there leaves us where we were.
    if (!initial_dir.empty()) {
        const int rc = chdir(initial_dir.c_str());
        (void)rc;
    }
    auto c = getcwd(cwd_buf, sizeof(cwd_buf));
    (void)c;

    std::string current_path = cwd_buf;

    std::string filename_buf = initial_filename;
    std::string result;
    int selection   = 0;
    int top_of_list = 0;
    int filter_idx  = 0;   // active filter in the combo
    ScrollBar list_bar;    // in the file list's last column, when it is longer

    int focus = (mode == Mode::OPEN) ? FB_LIST
              : (mode == Mode::SAVE) ? FB_INPUT
                                     : FB_LIST;
    bool pressed = false;

    // Double-click detection (mouseinterval(0) disables ncurses synthesis)
    auto last_click_time = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    int  last_click_x    = -1;
    int  last_click_y    = -1;

    // Button capture state: press shows button as pressed; action fires only on release
    // over the same button.  0 = OK, 1 = Cancel, -1 = none.
    int  btn_capture      = -1;
    bool btn_hover_pressed = false;

    //  Layout 
    // Fixed overhead per row-group:
    //   borders(2) + path(1) + gap(1) + gap-after-list(1) + btn(1) + gap(1) = 7
    //   + input(1) + gap(1)  = 2 if has_input
    //   + filter(1) + gap(1) = 2 if has_filter_combo
    const int overhead     = 7 + (has_input ? 2 : 0) + (has_filter_combo ? 2 : 0);
    const int visible_rows = h - overhead;
    const int list_w       = (w * 3) / 5;
    const int details_x    = startx + list_w + 2;
    const int list_end_y   = starty + 3 + visible_rows;      // first row after list
    const int input_y      = list_end_y + 1;                  // only when has_input
    const int filter_y     = has_filter_combo ? input_y + 2 : -1;
    const int btn_y        = starty + h - 3;

    // The "Type:" filter: the program's shared combo box, opening upward so its
    // list stays inside the browser window (redrawn whole every frame).
    ComboBox filter_combo;
    if (has_filter_combo) {
        std::vector<std::string> labels;
        for (const auto& fe : filters) labels.push_back(fe.label);
        filter_combo = ComboBox(labels, 0, FILTER_COMBO_X, filter_y - starty, w - FILTER_COMBO_X - 2);
        filter_combo.open_up = true;
        filter_combo.on_change = [&](int i) { filter_idx = i; filename_buf.clear(); };
    }

    //  Helpers 
    auto next_focus = [&](int f, int step) -> int {
        do {
            f = (f + step + FB_COUNT) % FB_COUNT;
        } while ((!has_input        && f == FB_INPUT)  ||
                 (!has_filter_combo && f == FB_FILTER) ||
                 (!dirs_only        && f == FB_CREATE));
        return f;
    };

    auto sync_filename = [&](const std::vector<FileEntry>& ents) {
        if (has_input && selection < (int)ents.size() && !ents[selection].is_directory)
            filename_buf = ents[selection].name;
    };

    //  Type-ahead search state 
    std::string type_search;
    // The Create button's state: what went wrong, and the directory to put the
    // cursor on once it shows up in the listing.
    std::string create_error;
    std::string select_name;
    auto type_search_clock = std::chrono::steady_clock::now();

    auto enter_dir = [&](const std::string& name) {
        if (chdir(name.c_str()) == 0) {
            auto c = getcwd(cwd_buf, sizeof(cwd_buf));
            (void)c;

            current_path = cwd_buf;
            selection    = 0;
            top_of_list  = 0;
            filename_buf.clear();
            type_search.clear();
            create_error.clear();
        }
    };

    // Find and select the first entry whose name starts with type_search (case-insensitive).
    // Clamps top_of_list so the selected entry is visible.
    auto applyTypeSearch = [&](const std::vector<FileEntry>& ents) {
        if (type_search.empty()) return;
        std::string lower_needle;
        lower_needle.reserve(type_search.size());
        for (unsigned char c : type_search) lower_needle += (char)std::tolower(c);
        for (int i = 0; i < (int)ents.size(); ++i) {
            std::string lower_name;
            lower_name.reserve(ents[i].name.size());
            for (unsigned char c : ents[i].name) lower_name += (char)std::tolower(c);
            if (lower_name.rfind(lower_needle, 0) == 0) {
                selection = i;
                if (selection < top_of_list) top_of_list = selection;
                if (selection >= top_of_list + visible_rows)
                    top_of_list = selection - visible_rows + 1;
                sync_filename(ents);
                return;
            }
        }
    };

    // Active glob pattern from current filter (empty = all files).
    auto activePattern = [&]() -> const std::string& {
        static const std::string empty;
        if (!has_filter_combo || filter_idx >= (int)filters.size()) return empty;
        return filters[filter_idx].pattern;
    };

    // Create a directory in the one being listed and leave the cursor on it, so
    // Select takes it straight away. Errors are reported in the path header's
    // place - the browser has no message line, and a modal box over a modal box
    // is worse than a line of red.
    auto createDirectory = [&]() {
        create_error.clear();
        const std::string name = askName(renderer, "New Directory", "Name:");
        if (name.empty()) return;
        if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
            create_error = "Give a name, not a path.";
            return;
        }
        std::error_code ec;
        const std::filesystem::path target =
            std::filesystem::path(current_path) / name;
        if (std::filesystem::exists(target, ec)) {
            create_error = "\"" + name + "\" is already there.";
            return;
        }
        if (!std::filesystem::create_directory(target, ec)) {
            create_error = "Could not create \"" + name + "\": " + ec.message();
            return;
        }
        // The listing is rebuilt at the top of the loop; the new directory is
        // picked out there, once it is in it.
        select_name = name;
    };

    auto tryAccept = [&]() -> bool {
        if (dirs_only) {
            std::vector<FileEntry> tmp = readDirectory(current_path);
            sortEntries(tmp);
            if (selection < (int)tmp.size()) {
                const auto& sel = tmp[selection];
                if (sel.is_directory && sel.name != "." && sel.name != "..") {
                    result = current_path + "/" + sel.name;
                    return true;
                }
            }
            result = current_path;
            return true;
        }
        if (filename_buf.empty()) return false;
        std::string full = current_path + "/" + filename_buf;
        struct stat st{};
        if (mode == Mode::OPEN) {
            return (stat(full.c_str(), &st) == 0 && !S_ISDIR(st.st_mode))
                   && (result = full, true);
        } else {
            bool is_dir = (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
            return !is_dir && (result = full, true);
        }
    };

    //  Main loop 
    while (true) {
        // Auto-clear type-ahead search after 1.5 s of inactivity
        if (!type_search.empty()) {
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - type_search_clock).count();
            if (elapsed > 1500) type_search.clear();
        }

        auto entries = readDirectory(current_path);
        sortEntries(entries);

        // Apply active filter (dirs always shown; supports semicolon-separated globs)
        const std::string& pat = activePattern();
        if (!pat.empty() && pat != "*") {
            entries.erase(
                std::remove_if(entries.begin(), entries.end(),
                    [&](const FileEntry& e) {
                        if (e.is_directory) return false;
                        // Keep file if it matches any semicolon-delimited pattern
                        const char* p   = pat.c_str();
                        const char* end = p + pat.size();
                        while (p < end) {
                            const char* semi = std::find(p, end, ';');
                            std::string single(p, semi);
                            if (!single.empty() &&
                                fnmatch(single.c_str(), e.name.c_str(), 0) == 0)
                                return false;
                            p = (semi < end) ? semi + 1 : end;
                        }
                        return true;
                    }),
                entries.end());
        }

        if (!select_name.empty()) {
            for (int i = 0; i < (int)entries.size(); ++i) {
                if (entries[i].name != select_name) continue;
                selection = i;
                if (selection < top_of_list) top_of_list = selection;
                if (selection >= top_of_list + visible_rows)
                    top_of_list = selection - visible_rows + 1;
                break;
            }
            select_name.clear();
        }

        if (selection >= (int)entries.size()) selection = (int)entries.size() - 1;
        if (selection < 0) selection = 0;

        //  Draw 
        drawFrame     (renderer, startx, starty, w, h, title);
        drawPathHeader(renderer, startx, starty, w, current_path, type_search);
        drawFileList  (renderer, startx + 1, starty + 3, list_w, visible_rows,
                       entries, selection, top_of_list, focus == FB_LIST, dirs_only);
        list_bar.layout(startx + list_w, starty + 3, visible_rows, true,
                        (int)entries.size(), visible_rows, top_of_list);
        if (list_bar.needed() && visible_rows >= 3) list_bar.draw(renderer, Renderer::CP_LIST_BOX);

        if (!entries.empty() && selection < (int)entries.size())
            drawFileDetails(renderer, details_x, starty + 3, &entries[selection]);

        if (has_input)
            drawInputField(renderer, startx + 1, input_y, w - 2,
                           input_label, filename_buf, focus == FB_INPUT);

        if (has_filter_combo) {
            renderer.drawText(startx + 2, filter_y, "Type:", Renderer::CP_DIALOG);
            filter_combo.draw(renderer, startx, starty, focus == FB_FILTER);
        }

        drawButtons(renderer, startx, btn_y, w,
                    ok_text,  focus == FB_OK,
                    can_text, focus == FB_CANCEL,
                    pressed || btn_hover_pressed,
                    new_text, focus == FB_CREATE);
        if (!create_error.empty())
            renderer.drawText(startx + 2, btn_y - 1,
                              create_error.substr(0, w - 4), Renderer::CP_COMPILE_ERROR);
        if (filter_combo.dropdown_open)                  // over everything else
            filter_combo.drawDropdown(renderer, startx, starty);

        if (focus == FB_INPUT && has_input) {
            std::string full_label = " " + input_label + " ";
            int field_w = (w - 2) - 2;
            std::string val = filename_buf;
            if ((int)(full_label.size() + val.size()) > field_w)
                val = val.substr(val.size() - (field_w - full_label.size()));
            renderer.showCursor();
            renderer.setCursor(startx + 2 + (int)full_label.size() + (int)val.size(), input_y);
        } else {
            renderer.hideCursor();
        }
        renderer.refresh();

        if (pressed) { napms(100); break; }

        //  Input 
        wint_t ch = renderer.getChar();

        // The filter combo: an open list gets every key (a lone Esc closes only
        // the list); a focused, closed one takes Up/Down and Ctrl+Space.
        if (has_filter_combo && ch != KEY_MOUSE) {
            if (filter_combo.dropdown_open && ch == 27) {
                timeout(50);
                wint_t next = renderer.getChar();
                timeout(-1);
                filter_combo.close();
                if (next == (wint_t)ERR) continue;
                unget_wch(next);
                ch = 27;                                     // handled as Alt+<next> below
            } else if ((filter_combo.dropdown_open || focus == FB_FILTER) &&
                       filter_combo.handleKey(ch)) {
                continue;
            }
        }

        // ESC / Alt-hotkey
        if (ch == 27) {
            timeout(50);
            wint_t next = renderer.getChar();
            timeout(-1);
            if (next == (wint_t)ERR) break;   // bare ESC → cancel
            char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(next)));
            if ((mode == Mode::OPEN       && lower == 'o') ||
                (mode == Mode::SAVE       && lower == 's') ||
                (mode == Mode::SELECT_DIR && lower == 's')) {
                focus = FB_OK;
                if (tryAccept()) pressed = true;
            } else if (lower == 'c') {
                focus = FB_CANCEL; pressed = true;
            } else if (dirs_only && lower == 'r') {
                focus = FB_CREATE;
                createDirectory();
            }
            continue;
        }

        switch (ch) {
        //  Tab / Shift-Tab 
        case 9:
            type_search.clear();
            focus = next_focus(focus, +1);
            break;
        case KEY_BTAB:
            type_search.clear();
            focus = next_focus(focus, -1);
            break;

        //  Arrow keys 
        case KEY_UP:
            if (focus == FB_LIST) {
                type_search.clear();
                if (selection > 0) {
                    --selection;
                    if (selection < top_of_list) top_of_list = selection;
                    sync_filename(entries);
                }
            } else if (focus == FB_INPUT) {
                focus = FB_LIST;
            } else if (focus == FB_OK || focus == FB_CANCEL) {
                focus = next_focus(FB_OK, -1);
            }
            break;

        case KEY_DOWN:
            if (focus == FB_LIST) {
                type_search.clear();
                // Stops at the last entry rather than stepping out of the list:
                // walking the files with Down should not land the focus on a
                // button two keystrokes before you notice. Tab leaves the list.
                if (selection < (int)entries.size() - 1) {
                    ++selection;
                    if (selection >= top_of_list + visible_rows) ++top_of_list;
                    sync_filename(entries);
                }
            } else if (focus == FB_INPUT) {
                focus = next_focus(FB_INPUT, +1);
            }
            break;

        case KEY_LEFT:
            if (focus == FB_CANCEL) {
                focus = FB_OK;
            }
            break;

        case KEY_RIGHT:
            if (focus == FB_OK) {
                focus = FB_CANCEL;
            }
            break;

        //  Page / Home / End 
        case KEY_PPAGE:
            if (focus == FB_LIST && !entries.empty()) {
                type_search.clear();
                selection   = std::max(0, selection - visible_rows);
                top_of_list = std::max(0, top_of_list - visible_rows);
                if (selection < top_of_list) top_of_list = selection;
                sync_filename(entries);
            }
            break;

        case KEY_NPAGE:
            if (focus == FB_LIST && !entries.empty()) {
                type_search.clear();
                selection = std::min((int)entries.size() - 1, selection + visible_rows);
                if (selection >= top_of_list + visible_rows)
                    top_of_list = selection - visible_rows + 1;
                sync_filename(entries);
            }
            break;

        case KEY_HOME:
            if (focus == FB_LIST && !entries.empty()) {
                type_search.clear();
                selection = 0; top_of_list = 0;
                sync_filename(entries);
            }
            break;

        case KEY_END:
            if (focus == FB_LIST && !entries.empty()) {
                type_search.clear();
                selection = (int)entries.size() - 1;
                if (selection >= top_of_list + visible_rows)
                    top_of_list = selection - visible_rows + 1;
                sync_filename(entries);
            }
            break;

        //  Mouse 
        case KEY_MOUSE: {
            MEVENT ev;
            if (getmouse(&ev) != OK) break;

            bool is_press     = (ev.bstate & BUTTON1_PRESSED)        != 0;
            bool is_release   = (ev.bstate & BUTTON1_RELEASED)       != 0;
            bool is_clicked   = (ev.bstate & BUTTON1_CLICKED)        != 0; // rare with mouseinterval=0
            bool is_scroll_up = (ev.bstate & BUTTON4_PRESSED)        != 0;
            bool is_scroll_dn = (ev.bstate & BUTTON5_PRESSED)        != 0;
            int mx = ev.x, my = ev.y;

            // The filter combo: an open list takes the press (or closes); a
            // press on the closed combo focuses it, on its arrow opens it.
            if (has_filter_combo && (is_press || is_clicked) &&
                filter_combo.handleMouse(startx, starty, mx, my)) {
                focus = FB_FILTER;
                break;
            }
            // The wheel scrolls the filter list while it is open.
            if (has_filter_combo && (is_scroll_up || is_scroll_dn) &&
                filter_combo.handleWheel(is_scroll_up))
                break;

            // Lambdas for button hit-testing (same coordinates as drawButtons)
            auto overOK  = [&]{ return my == btn_y
                                     && mx >= startx + buttonX(w, 0, dirs_only)
                                     && mx <  startx + buttonX(w, 0, dirs_only) + (int)ok_text.size(); };
            auto overCan = [&]{ return my == btn_y
                                     && mx >= startx + buttonX(w, 1, dirs_only)
                                     && mx <  startx + buttonX(w, 1, dirs_only) + (int)can_text.size(); };
            auto overNew = [&]{ return dirs_only && my == btn_y
                                     && mx >= startx + buttonX(w, 2, true)
                                     && mx <  startx + buttonX(w, 2, true) + (int)new_text.size(); };

            // A drag of the open filter list's thumb.
            if (has_filter_combo && filter_combo.scrollDragging()) {
                const bool motion = (ev.bstate & (BUTTON1_MOTION | REPORT_MOUSE_POSITION)) != 0;
                filter_combo.scrollMouse(startx, starty, mx, my, false, motion, is_release);
                break;
            }

            // The file list's scrollbar: a click, or a thumb drag's moves and
            // release. The selection stays in view, as with the wheel.
            {
                const bool pos_rpt = (ev.bstate & REPORT_MOUSE_POSITION) != 0;
                const bool motion  = (ev.bstate & (BUTTON1_MOTION | REPORT_MOUSE_POSITION)) != 0;
                const bool press   = is_press && !pos_rpt;
                int t;
                if ((press || list_bar.dragging()) && list_bar.needed() && visible_rows >= 3 &&
                    list_bar.mouse(mx, my, press, motion, is_release, t)) {
                    top_of_list = t;
                    if (!entries.empty()) {
                        selection = std::clamp(selection, top_of_list,
                                               std::min((int)entries.size(), top_of_list + visible_rows) - 1);
                        sync_filename(entries);
                    }
                    focus = FB_LIST;
                    break;
                }
            }

            // Scroll wheel over the file list
            if (is_scroll_up || is_scroll_dn) {
                int delta = is_scroll_up ? -3 : 3;
                top_of_list = std::max(0, top_of_list + delta);
                if (!entries.empty() && top_of_list + visible_rows > (int)entries.size())
                    top_of_list = std::max(0, (int)entries.size() - visible_rows);
                if (selection < top_of_list) selection = top_of_list;
                else if (selection >= top_of_list + visible_rows)
                    selection = top_of_list + visible_rows - 1;
                sync_filename(entries);
                break;
            }

            //  Button capture: release and drag-motion 
            if (btn_capture >= 0) {
                if (is_release || is_clicked) {
                    // Fire only if released over the same button that was pressed.
                    if (btn_capture == 2 && overNew()) {
                        btn_capture = -1; btn_hover_pressed = false;
                        createDirectory();
                        break;
                    }
                    if (btn_capture == 0 && overOK()) {
                        focus = FB_OK;
                        if (tryAccept()) pressed = true;
                    } else if (btn_capture == 1 && overCan()) {
                        focus = FB_CANCEL;
                        pressed = true;
                    }
                    btn_capture       = -1;
                    btn_hover_pressed = false;
                } else {
                    // Motion: update the visual pressed state.
                    if      (btn_capture == 0) btn_hover_pressed = overOK();
                    else if (btn_capture == 1) btn_hover_pressed = overCan();
                    else if (btn_capture == 2) btn_hover_pressed = overNew();
                }
                break;
            }

            // BUTTON1_CLICKED with no capture: synthesised click, fire immediately.
            if (is_clicked && !is_press) {
                if (overOK())  { focus = FB_OK;     if (tryAccept()) pressed = true; }
                else if (overCan()) { focus = FB_CANCEL; pressed = true; }
                break;
            }

            if (!is_press) break;  // release or position-report with no capture - ignore

            // Double-click detection
            auto now = std::chrono::steady_clock::now();
            bool is_dbl = (ev.bstate & BUTTON1_DOUBLE_CLICKED) != 0 ||
                          (std::chrono::duration_cast<std::chrono::milliseconds>(
                               now - last_click_time).count() < 400 &&
                           mx == last_click_x && my == last_click_y);
            last_click_time = now;
            last_click_x    = mx;
            last_click_y    = my;

            // File list
            if (my >= starty + 3 && my < list_end_y &&
                mx >= startx + 1 && mx < startx + 1 + list_w)
            {
                int clicked_idx = top_of_list + (my - (starty + 3));
                if (clicked_idx >= 0 && clicked_idx < (int)entries.size()) {
                    focus = FB_LIST;
                    type_search.clear();
                    selection = clicked_idx;
                    if (selection < top_of_list) top_of_list = selection;
                    if (selection >= top_of_list + visible_rows)
                        top_of_list = selection - visible_rows + 1;
                    sync_filename(entries);
                    if (is_dbl) {
                        auto& sel = entries[clicked_idx];
                        if (sel.is_directory) {
                            enter_dir(sel.name);
                        } else if (!dirs_only) {
                            filename_buf = sel.name;
                            if (tryAccept()) pressed = true;
                        }
                    }
                }
                break;
            }

            // Filename input field
            if (has_input && my == input_y &&
                mx >= startx + 1 && mx < startx + w - 1) {
                focus = FB_INPUT;
                break;
            }

            // Button press: capture - show pressed, don't fire yet.
            if (overOK())        { btn_capture = 0; btn_hover_pressed = true; focus = FB_OK;     }
            else if (overCan())  { btn_capture = 1; btn_hover_pressed = true; focus = FB_CANCEL; }
            else if (overNew())  { btn_capture = 2; btn_hover_pressed = true; focus = FB_CREATE; }
            break;
        }

        //  Backspace 
        case KEY_BACKSPACE: case 127: case 8:
            if (focus == FB_LIST && !type_search.empty()) {
                type_search.pop_back();
                type_search_clock = std::chrono::steady_clock::now();
                applyTypeSearch(entries);
            } else if (focus == FB_INPUT && !filename_buf.empty()) {
                filename_buf.pop_back();
            } else if (focus == FB_LIST) {
                enter_dir("..");
            }
            break;

        //  Enter 
        case KEY_ENTER: case 10: case 13:
            if (focus == FB_CREATE) {
                createDirectory();
            } else if (focus == FB_CANCEL) {
                pressed = true;
            } else if (focus == FB_OK || focus == FB_INPUT) {
                if (tryAccept()) pressed = true;
            } else if (focus == FB_LIST && selection < (int)entries.size()) {
                auto& sel = entries[selection];
                if (sel.is_directory) {
                    enter_dir(sel.name);
                } else if (!dirs_only) {
                    filename_buf = sel.name;
                    if (tryAccept()) pressed = true;
                }
            }
            break;

        //  Printable: type-ahead in list; type into filename field otherwise 
        default:
            if (focus == FB_CREATE && ch == ' ') { createDirectory(); break; }
            if (focus == FB_LIST && ch > 31 && ch < KEY_MIN) {
                type_search += wchar_to_utf8(ch);
                type_search_clock = std::chrono::steady_clock::now();
                applyTypeSearch(entries);
            } else if (has_input && focus == FB_INPUT && ch > 31 && ch < KEY_MIN) {
                filename_buf += wchar_to_utf8(ch);
            }
            break;
        }
    }

    //  Restore 
    copywin(behind, stdscr, 0, 0, starty, startx, starty + h, startx + w, FALSE);
    delwin(behind);
    nodelay(stdscr, TRUE);
    renderer.showCursor();
    return result;
}
