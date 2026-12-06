#include "nlohmann/json.hpp"
#include "Renderer.h"

#include "curses_compat.h"
#ifndef GEDI_GUI
#include <termios.h>
#include <unistd.h>
#endif
#include <csignal>

#include <fstream>

Renderer::Renderer() {
    setlocale(LC_ALL, ""); initscr();
    set_escdelay(25);
    cbreak(); noecho();
    signal(SIGINT, SIG_IGN);
    keypad(stdscr, TRUE); nodelay(stdscr, TRUE); curs_set(1);
    mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, nullptr);
    mouseinterval(0);   // no click-delay synthesis; every press → PRESSED, every release → RELEASED
#ifndef GEDI_GUI
    // ncurses only enables basic mouse mode (1000); explicitly request button-event tracking (1002)
    // so we receive motion events while a button is held (needed for drag selection).
    // NOTE: we deliberately do NOT enable any-motion tracking (1003) here: ncurses 6.3
    // cannot decode bare pointer-motion (getmouse() returns ERR), and the legacy
    // encoding makes it mis-report hover as spurious clicks. Hover is handled in the
    // SDL build instead (see curses_compat.cpp); enabling it for the terminal would
    // require parsing SGR mouse sequences ourselves.
    auto t = write(STDOUT_FILENO, "\033[?1002h", 8);
    (void)t;

    fflush(stdout);
#endif
    // Pin Ctrl+Down (terminfo kDN5) to a stable key code used by ComboBox
    const char* kdn5 = tigetstr("kDN5");
    if (kdn5 && kdn5 != (char*)-1) define_key(kdn5, 525);
    start_color(); use_default_colors();
    getmaxyx(stdscr, m_height, m_width);
#ifndef GEDI_GUI
    struct termios term;
    if (tcgetattr(STDIN_FILENO, &term) == 0) {
        term.c_iflag &= ~(IXON | IXOFF);
        tcsetattr(STDIN_FILENO, TCSANOW, &term);
    }
#endif
    m_color_map = {
        {"black", COLOR_BLACK}, {"red", COLOR_RED}, {"green", COLOR_GREEN},
        {"yellow", COLOR_YELLOW}, {"blue", COLOR_BLUE}, {"magenta", COLOR_MAGENTA},
        {"cyan", COLOR_CYAN}, {"white", COLOR_WHITE},
        {"brightblack", COLOR_BLACK + 8}, {"brightred", COLOR_RED + 8},
        {"brightgreen", COLOR_GREEN + 8}, {"brightyellow", COLOR_YELLOW + 8},
        {"brightblue", COLOR_BLUE + 8}, {"brightmagenta", COLOR_MAGENTA + 8},
        {"brightcyan", COLOR_CYAN + 8}, {"brightwhite", COLOR_WHITE + 8}
    };

    m_color_pair_map = {
        {"default", CP_DEFAULT_TEXT}, {"highlight", CP_HIGHLIGHT}, {"menu_bar", CP_MENU_BAR},
        {"menu_item", CP_MENU_ITEM}, {"menu_selected", CP_MENU_SELECTED}, {"dialog", CP_DIALOG},
        {"dialog_button", CP_DIALOG_BUTTON}, {"selection", CP_SELECTION}, {"status_bar", CP_STATUS_BAR},
        {"status_bar_highlight", CP_STATUS_BAR_HIGHLIGHT}, {"shadow", CP_SHADOW}, {"dialog_title", CP_DIALOG_TITLE},
        {"changed_indicator", CP_CHANGED_INDICATOR}, {"list_box", CP_LIST_BOX},
        {"list_selected", CP_LIST_SELECTED},
        {"keyword", CP_SYNTAX_KEYWORD}, {"comment", CP_SYNTAX_COMMENT},
        {"string", CP_SYNTAX_STRING}, {"number", CP_SYNTAX_NUMBER}, {"preprocessor", CP_SYNTAX_PREPROCESSOR},
        {"register_variable", CP_SYNTAX_REGISTER_VAR},
        // Add new mappings for gutter and buttons
        {"gutter_bg", CP_GUTTER_BG}, {"gutter_fg", CP_GUTTER_FG},
        {"button_bg", CP_BUTTON_BG}, {"button_text", CP_BUTTON_TEXT},
        {"button_hotkey", CP_BUTTON_HOTKEY}, {"button_selected_bg", CP_BUTTON_SELECTED_BG},
        {"button_selected_text", CP_BUTTON_SELECTED_TEXT}, {"button_selected_hotkey", CP_BUTTON_SELECTED_HOTKEY},
        {"button_shadow", CP_BUTTON_SHADOW},
        // Semantic syntax
        {"type", CP_SYNTAX_TYPE}, {"function", CP_SYNTAX_FUNCTION},
        {"parameter", CP_SYNTAX_PARAMETER}, {"field", CP_SYNTAX_FIELD},
        {"namespace", CP_SYNTAX_NAMESPACE}, {"enum_constant", CP_SYNTAX_ENUM_CONSTANT},
        {"macro", CP_SYNTAX_MACRO},
        {"whitespace", CP_WHITESPACE},
        {"menu_disabled", CP_MENU_DISABLED}
    };
}

Renderer::~Renderer() {
#ifndef GEDI_GUI
    auto t = write(STDOUT_FILENO, "\033[?1002l", 8);  // disable button-event tracking
    (void)t;

    fflush(stdout);
#endif
    curs_set(1);
    endwin();
}

void Renderer::clear() { werase(stdscr); }

void Renderer::refresh() { wrefresh(stdscr); }

void Renderer::updateDimensions() { getmaxyx(stdscr, m_height, m_width); }

void Renderer::drawText(int x, int y, const std::string &text, int colorId, int flags) {
    wattron(stdscr, COLOR_PAIR(colorId));
    if (flags & A_BOLD) wattron(stdscr, A_BOLD);
    if (flags & A_UNDERLINE) wattron(stdscr, A_UNDERLINE);
    int fontbits = flags & A_FONT_MASK;          // per-cell font selection
    if (fontbits) wattron(stdscr, fontbits);
    mvwaddstr(stdscr, y, x, text.c_str());
    if (fontbits) wattroff(stdscr, fontbits);
    if (flags & A_UNDERLINE) wattroff(stdscr, A_UNDERLINE);
    if (flags & A_BOLD) wattroff(stdscr, A_BOLD);
    wattroff(stdscr, COLOR_PAIR(colorId));
}

void Renderer::drawStyledText(int x, int y, const std::string &text, int colorId) {
    wattron(stdscr, COLOR_PAIR(colorId));
    wmove(stdscr, y, x);
    for (size_t i = 0; i < text.length(); ++i) {
        if (text[i] == '&' && i + 1 < text.length()) {
            i++;
            wattron(stdscr, A_UNDERLINE | A_BOLD);
            waddch(stdscr, text[i]);
            wattroff(stdscr, A_UNDERLINE | A_BOLD);
        } else { waddch(stdscr, text[i]); }
    }
    wattroff(stdscr, COLOR_PAIR(colorId));
}

void Renderer::drawBox(int x, int y, int w, int h, int colorId, BoxStyle style) {
    if (w < 2 || h < 2) return;
    if (style == SINGLE) {
        wattron(stdscr, COLOR_PAIR(colorId));
        mvaddch(y, x, ACS_ULCORNER); mvaddch(y, x + w - 1, ACS_URCORNER);
        mvaddch(y + h - 1, x, ACS_LLCORNER); mvaddch(y + h - 1, x + w - 1, ACS_LRCORNER);
        mvhline(y, x + 1, ACS_HLINE, w - 2); mvhline(y + h - 1, x + 1, ACS_HLINE, w - 2);
        mvvline(y + 1, x, ACS_VLINE, h - 2); mvvline(y + 1, x + w - 1, ACS_VLINE, h - 2);
        wattroff(stdscr, COLOR_PAIR(colorId));
    } else {
        cchar_t tl, tr, bl, br, hline, vline;
        setcchar(&tl, L"╔", WA_NORMAL, colorId, NULL); setcchar(&tr, L"╗", WA_NORMAL, colorId, NULL);
        setcchar(&bl, L"╚", WA_NORMAL, colorId, NULL); setcchar(&br, L"╝", WA_NORMAL, colorId, NULL);
        setcchar(&hline, L"═", WA_NORMAL, colorId, NULL); setcchar(&vline, L"║", WA_NORMAL, colorId, NULL);
        mvwadd_wch(stdscr, y, x, &tl); mvwadd_wch(stdscr, y, x + w - 1, &tr);
        mvwadd_wch(stdscr, y + h - 1, x, &bl); mvwadd_wch(stdscr, y + h - 1, x + w - 1, &br);
        mvwhline_set(stdscr, y, x + 1, &hline, w - 2); mvwhline_set(stdscr, y + h - 1, x + 1, &hline, w - 2);
        mvwvline_set(stdscr, y + 1, x, &vline, h - 2); mvwvline_set(stdscr, y + 1, x + w - 1, &vline, h - 2);
    }
}

void Renderer::drawBoxWithTitle(int x, int y, int w, int h, int colorId, BoxStyle style, const std::string &title, int title_color, int title_flags) {
    drawBox(x, y, w, h, colorId, style);
    if (!title.empty()) {
        std::string spaced_title = " " + title + " ";

        // Calculate the visible length of the title (ignoring '&') to center it correctly
        size_t visible_len = 0;
        for (size_t i = 0; i < spaced_title.length(); ++i) {
            if (spaced_title[i] == '&' && i + 1 < spaced_title.length()) {
                i++; // Skip the ampersand itself, the next char is the hotkey
            }
            visible_len++;
        }

        if (visible_len < (size_t)w - 2) {
            int start_x = x + (w - visible_len) / 2;

            // Draw the title with hotkey processing
            wattron(stdscr, COLOR_PAIR(title_color));
            if (title_flags & A_BOLD) wattron(stdscr, A_BOLD);

            wmove(stdscr, y, start_x);
            for (size_t i = 0; i < spaced_title.length(); ++i) {
                if (spaced_title[i] == '&' && i + 1 < spaced_title.length()) {
                    i++;
                    wattron(stdscr, A_UNDERLINE);
                    waddch(stdscr, spaced_title[i]);
                    wattroff(stdscr, A_UNDERLINE);
                } else {
                    waddch(stdscr, spaced_title[i]);
                }
            }

            if (title_flags & A_BOLD) wattroff(stdscr, A_BOLD);
            wattroff(stdscr, COLOR_PAIR(title_color));
        }
    }
}

void Renderer::drawShadow(int x, int y, int w, int h) {
    cchar_t underlying_char, shadow_char;
    wchar_t char_buffer[2] = {0};
    for (int row = y + 1; row < y + h + 1; ++row) {
        if (row < m_height && (x + w) < m_width) {
            mvin_wch(row, x + w, &underlying_char);
            char_buffer[0] = underlying_char.chars[0]; if (char_buffer[0] == 0) { char_buffer[0] = L' '; }
            setcchar(&shadow_char, char_buffer, A_NORMAL, CP_SHADOW, NULL); mvadd_wch(row, x + w, &shadow_char);
        }
    }

    for (int col = x + 1; col < x + w + 1; ++col) {
        if ((y + h) < m_height && col < m_width) {
            mvin_wch(y + h, col, &underlying_char);
            char_buffer[0] = underlying_char.chars[0]; if (char_buffer[0] == 0) { char_buffer[0] = L' '; }
            setcchar(&shadow_char, char_buffer, A_NORMAL, CP_SHADOW, NULL); mvadd_wch(y + h, col, &shadow_char);
        }
    }
}

wint_t Renderer::getChar() {
    wint_t ch;
    int result = wget_wch(stdscr, &ch);
    if (result == ERR) return ERR;
    if (result == OK && ch == 0) return KEY_CTRL_SPACE;   // terminals send Ctrl+Space as NUL
    return ch;
}

void Renderer::hideCursor() { curs_set(0); }

void Renderer::showCursor() { curs_set(1); }

int Renderer::getWidth() const { return m_width; }

int Renderer::getHeight() const { return m_height; }

void Renderer::setCursor(int x, int y) { curs_set(1); move(y, x); }

int Renderer::getStyleFlags(ColorPairID id) const {
    if (m_style_attributes.count(id)) {
        return m_style_attributes.at(id);
    }
    return 0;
}

// One colour of a theme's "palette" block, as RGB. Accepted spellings:
//   "#rrggbb"  "#rgb"  "rrggbb"      - hex, the usual way to write a colour
//   [r, g, b]                        - three numbers, 0-255
// Returns false for anything else, which leaves that colour at its default
// rather than painting the screen with a parse accident.
static bool parseThemeColor(const nlohmann::json& v, int& r, int& g, int& b)
{
    if (v.is_array() && v.size() == 3 && v[0].is_number() &&
        v[1].is_number() && v[2].is_number()) {
        r = v[0].get<int>(); g = v[1].get<int>(); b = v[2].get<int>();
        return true;
    }
    if (!v.is_string()) return false;

    std::string h = v.get<std::string>();
    if (!h.empty() && h[0] == '#') h.erase(0, 1);
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (char c : h) if (hex(c) < 0) return false;

    if (h.size() == 3) {        // "#abc" is "#aabbcc", as in CSS
        r = hex(h[0]) * 17; g = hex(h[1]) * 17; b = hex(h[2]) * 17;
        return true;
    }
    if (h.size() == 6) {
        r = hex(h[0]) * 16 + hex(h[1]);
        g = hex(h[2]) * 16 + hex(h[3]);
        b = hex(h[4]) * 16 + hex(h[5]);
        return true;
    }
    return false;
}

void Renderer::loadColors(const json &theme_data) {
    m_style_attributes.clear();

    // A theme may redefine what the 16 colour names mean, in RGB:
    //
    //   "palette": { "blue": "#25407e", "brightwhite": [228, 230, 234] }
    //
    // Names it leaves out keep the built-in (softened) default, so a theme can
    // adjust one colour without restating the other fifteen. The reset first is
    // what stops the previous theme's palette from leaking into this one.
    {
#ifdef GEDI_GUI
        gui_reset_palette();
#endif
        if (theme_data.contains("palette") && theme_data["palette"].is_object()) {
            for (auto const& [name, val] : theme_data["palette"].items()) {
                auto it = m_color_map.find(name);
                if (it == m_color_map.end()) continue;      // not one of the 16
                int r = 0, g = 0, b = 0;
                if (!parseThemeColor(val, r, g, b)) continue;
#ifdef GEDI_GUI
                gui_set_palette_color(it->second, r, g, b);
#else
                // A terminal that can redefine its colours takes the same
                // values, scaled to the 0-1000 curses uses. One that cannot
                // keeps its own 16, which is the user's terminal theme and not
                // ours to fake.
                if (can_change_color())
                    init_color((short)it->second,
                               (short)(r * 1000 / 255),
                               (short)(g * 1000 / 255),
                               (short)(b * 1000 / 255));
#endif
            }
        }
    }

    auto init_colors_from_json = [&](const json& j) {
        for (auto const& [key, val] : j.items()) {
            if (m_color_pair_map.count(key)) {
                int pair_id = m_color_pair_map[key];
                init_pair(pair_id, m_color_map[val["fg"]], m_color_map[val["bg"]]);
                if (val.contains("bold") && val["bold"].get<bool>()) {
                    m_style_attributes[static_cast<ColorPairID>(pair_id)] = A_BOLD;
                }
            }
        }
    };

    if (theme_data.contains("ui")) init_colors_from_json(theme_data["ui"]);
    if (theme_data.contains("syntax")) init_colors_from_json(theme_data["syntax"]);

    short dialog_fg, dialog_bg;
    pair_content(CP_DIALOG, &dialog_fg, &dialog_bg);
    short default_fg, default_bg;
    pair_content(CP_DEFAULT_TEXT, &default_fg, &default_bg);
    short sel_fg, sel_bg;
    pair_content(CP_SELECTION, &sel_fg, &sel_bg);

    init_pair(CP_COMPILE_ERROR, COLOR_RED, dialog_bg);
    init_pair(CP_COMPILE_WARNING, COLOR_YELLOW, dialog_bg);
    init_pair(CP_DEFAULT_ON_SELECTION, default_fg, sel_bg);
    // Current execution line while debugging - classic black-on-yellow, readable
    // in every scheme and unmistakable.
    init_pair(CP_DEBUG_LINE, COLOR_BLACK, COLOR_YELLOW);

    // button_shadow uses half-block chars (▀/▄) that must blend with the dialog background
    short shadow_fg, shadow_bg;
    if (m_color_pair_map.count("button_shadow")) {
        pair_content(CP_BUTTON_SHADOW, &shadow_fg, &shadow_bg);
        init_pair(CP_BUTTON_SHADOW, shadow_fg, dialog_bg);
    }

    // Fix gutter colors to match editor background
    short g_fg, g_bg;
    if (m_color_pair_map.count("gutter_bg")) {
        pair_content(CP_GUTTER_BG, &g_fg, &g_bg);
        init_pair(CP_GUTTER_BG, g_fg, default_bg);
    }
    if (m_color_pair_map.count("gutter_fg")) {
        pair_content(CP_GUTTER_FG, &g_fg, &g_bg);
        // Toned down foreground: if it's bright (>= 8), use the non-bright version
        if (g_fg >= 8) g_fg -= 8;
        init_pair(CP_GUTTER_FG, g_fg, default_bg);
    }

    // Whitespace marker fallback: dark gray on editor background
    if (!m_color_pair_map.count("whitespace") ||
        !theme_data.contains("ui") || !theme_data["ui"].contains("whitespace")) {
        init_pair(CP_WHITESPACE, COLOR_BLACK + 8, default_bg);  // brightblack = dark gray
    }

    // Disabled menu item fallback: dark gray on the menu background (black when
    // the menu itself is dark gray, as in Obsidian)
    if (!theme_data.contains("ui") || !theme_data["ui"].contains("menu_disabled")) {
        short m_fg, m_bg;
        pair_content(CP_MENU_ITEM, &m_fg, &m_bg);
        init_pair(CP_MENU_DISABLED, m_bg == COLOR_BLACK + 8 ? COLOR_BLACK : COLOR_BLACK + 8, m_bg);
    }

    init_pair(CP_DESKTOP, COLOR_BLUE, COLOR_WHITE);

    // Program-output screen: always plain white-on-black, independent of theme.
    init_pair(CP_OUTPUT_BW,     COLOR_WHITE, COLOR_BLACK);
    init_pair(CP_OUTPUT_BW_SEL, COLOR_BLACK, COLOR_WHITE);
}


void Renderer::drawButton(int x, int y, const std::string& text, bool selected, bool pressed) {
    if (pressed) {
        // Shift down and no shadow for pressed effect
        y += 1;
    } else {
        cchar_t upper_shadow, lower_shadow;
        setcchar(&upper_shadow, L"▀", WA_NORMAL, CP_BUTTON_SHADOW, NULL);
        setcchar(&lower_shadow, L"▄", WA_NORMAL, CP_BUTTON_SHADOW, NULL);

        for (size_t i = 0; i < text.length(); ++i) {
            mvwadd_wch(stdscr, y + 1, x + 1 + i, &upper_shadow);
        }
        mvwadd_wch(stdscr, y, x + text.length(), &lower_shadow);
    }

    int bg_color = selected ? CP_BUTTON_SELECTED_BG : CP_BUTTON_BG;
    int text_color = selected ? CP_BUTTON_SELECTED_TEXT : CP_BUTTON_TEXT;
    int hotkey_color = selected ? CP_BUTTON_SELECTED_HOTKEY : CP_BUTTON_HOTKEY;

    wattron(stdscr, COLOR_PAIR(bg_color));
    mvwaddstr(stdscr, y, x, std::string(text.length(), ' ').c_str());
    wattroff(stdscr, COLOR_PAIR(bg_color));

    wmove(stdscr, y, x);
    for (size_t i = 0; i < text.length(); ++i) {
        if (text[i] == '&' && i + 1 < text.length()) {
            i++;
            wattron(stdscr, COLOR_PAIR(hotkey_color) | A_BOLD);
            waddch(stdscr, text[i]);
            wattroff(stdscr, COLOR_PAIR(hotkey_color) | A_BOLD);
        } else {
            wattron(stdscr, COLOR_PAIR(text_color));
            waddch(stdscr, text[i]);
            wattroff(stdscr, COLOR_PAIR(text_color));
        }
    }
}

void Renderer::createDefaultColorsFile() {
    json j;
    j["ui"] = {
        {"default", {{"fg", "white"}, {"bg", "blue"}}},
        {"highlight", {{"fg", "black"}, {"bg", "cyan"}}},
        {"menu_bar", {{"fg", "black"}, {"bg", "white"}}},
        {"menu_item", {{"fg", "black"}, {"bg", "white"}}},
        {"menu_selected", {{"fg", "white"}, {"bg", "cyan"}}},
        {"dialog", {{"fg", "black"}, {"bg", "white"}}},
        {"dialog_button", {{"fg", "white"}, {"bg", "blue"}}},
        {"dialog_title", {{"fg", "red"}, {"bg", "white"}, {"bold", true}}},
        {"selection", {{"fg", "black"}, {"bg", "yellow"}}},
        {"status_bar", {{"fg", "black"}, {"bg", "white"}}},
        {"status_bar_highlight", {{"fg", "red"}, {"bg", "white"}}},
        {"shadow", {{"fg", "white"}, {"bg", "black"}}},
        {"changed_indicator", {{"fg", "green"}, {"bg", "blue"}, {"bold", true}}},
        {"list_selected", {{"fg", "black"}, {"bg", "cyan"}}}
    };
    j["syntax"] = {
        {"keyword", {{"fg", "white"}, {"bg", "blue"}, {"bold", true}}},
        {"comment", {{"fg", "green"}, {"bg", "blue"}}},
        {"string", {{"fg", "red"}, {"bg", "blue"}}},
        {"number", {{"fg", "red"}, {"bg", "blue"}}},
        {"preprocessor", {{"fg", "cyan"}, {"bg", "blue"}}},
        {"register_variable", {{"fg", "yellow"}, {"bg", "blue"}}},
        {"type", {{"fg", "white"}, {"bg", "blue"}, {"bold", true}}},
        {"function", {{"fg", "brightyellow"}, {"bg", "blue"}}},
        {"parameter", {{"fg", "brightcyan"}, {"bg", "blue"}}},
        {"field", {{"fg", "brightmagenta"}, {"bg", "blue"}}},
        {"namespace", {{"fg", "brightblue"}, {"bg", "blue"}}},
        {"enum_constant", {{"fg", "brightred"}, {"bg", "blue"}}},
        {"macro", {{"fg", "brightgreen"}, {"bg", "blue"}, {"bold", true}}}
    };
    std::ofstream o("/usr/share/gedi/colors.json");
    o << std::setw(4) << j << std::endl;
}
