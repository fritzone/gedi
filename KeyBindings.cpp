#include "KeyBindings.h"
#include <algorithm>
#include <cctype>
#include <vector>

#define CTRL(c) ((c) & 0x1f)
// Ctrl+/ is sent as 0x1F (Unit Separator) by terminals and by the graphical
// build. CTRL('/') would be 0x0F - Ctrl+O, which is Open.
#define KEY_CTRL_SLASH 0x1f
// Ctrl+Fn / Shift+Fn use the ncurses F-key numbering (see curses_compat.cpp),
// which avoids the Ctrl+letter collisions that (KEY_F(n) & 0x1f) produced.
#define CTRLF(n)  KEY_F((n) + 24)
#define SHIFTF(n) KEY_F((n) + 12)

KeyBindings::KeyBindings() {
    loadDefaults();
}

void KeyBindings::addBinding(EditorAction action, int key, const std::string& label) {
    m_actionToKeys[action].push_back({key, label});
    if (key != -1) {
        m_keyToAction[key] = action;
    }
}

void KeyBindings::loadDefaults() {
    m_actionToKeys.clear();
    m_keyToAction.clear();

    addBinding(EditorAction::ACT_NEW, CTRL('N'), "Ctrl+N");
    addBinding(EditorAction::ACT_NEW_PROJECT,  -1, "");
    addBinding(EditorAction::ACT_OPEN_PROJECT, -1, "");

    // Multiple bindings for Open
    addBinding(EditorAction::ACT_OPEN, CTRL('O'), "Ctrl+O");
    addBinding(EditorAction::ACT_OPEN, KEY_F(3), "F3");
    
    // Multiple bindings for Save
    addBinding(EditorAction::ACT_SAVE, CTRL('S'), "Ctrl+S");
    addBinding(EditorAction::ACT_SAVE, KEY_F(2), "F2");
    
    addBinding(EditorAction::ACT_SAVE_AS, -1, "");
    addBinding(EditorAction::ACT_EXIT, KEY_ALT('X'), "Alt+X"); 
    addBinding(EditorAction::ACT_UNDO, KEY_ALT(127), "Alt+BS"); 
    addBinding(EditorAction::ACT_REDO, KEY_ALT('Y'), "Alt+Y");
    addBinding(EditorAction::ACT_CUT, CTRL('X'), "Ctrl+X");
    addBinding(EditorAction::ACT_COPY, CTRL('C'), "Ctrl+C");
    addBinding(EditorAction::ACT_PASTE, CTRL('V'), "Ctrl+V");
    addBinding(EditorAction::ACT_DELETE, -1, "");
    addBinding(EditorAction::ACT_FIND, CTRL('F'), "Ctrl+F");
    addBinding(EditorAction::ACT_REPLACE, CTRL('R'), "Ctrl+R");
    addBinding(EditorAction::ACT_GOTO_LINE, -1, "");
    addBinding(EditorAction::ACT_GO_TO_DEFINITION, KEY_F(12), "F12");
    addBinding(EditorAction::ACT_FIND_REFERENCES,  KEY_F(24), "Shift+F12");
    addBinding(EditorAction::ACT_FIND_IN_FILES,    KEY_ALT(KEY_F(7)), "Alt+F7");
    addBinding(EditorAction::ACT_QUICK_OPEN,       CTRL('P'), "Ctrl+P");
    addBinding(EditorAction::ACT_GO_TO_SYMBOL,     CTRL('T'), "Ctrl+T");
    addBinding(EditorAction::ACT_COMPILE, KEY_ALT(KEY_F(9)), "Alt+F9"); 
    addBinding(EditorAction::ACT_RUN, -1, "");   // run/go is the debugger's Ctrl+F9 (Turbo-style)
    addBinding(EditorAction::ACT_COMPILE_OPTIONS, -1, "");
    addBinding(EditorAction::ACT_TOGGLE_OUTPUT, KEY_F(5), "F5");
    addBinding(EditorAction::ACT_TOGGLE_FULLSCREEN, -1, "Alt+Enter");
    addBinding(EditorAction::ACT_NEXT_BUFFER, KEY_F(6), "F6");
    addBinding(EditorAction::ACT_PREV_BUFFER, KEY_F(18), "Shift+F6"); 
    addBinding(EditorAction::ACT_CLOSE_BUFFER, CTRL('W'), "Ctrl+W");
    addBinding(EditorAction::ACT_SETTINGS, -1, "");
    addBinding(EditorAction::ACT_COMPILER, -1, "");
    addBinding(EditorAction::ACT_HELP, KEY_F(1), "F1");
    addBinding(EditorAction::ACT_ABOUT, -1, "");
    addBinding(EditorAction::ACT_TOGGLE_COMMENT, KEY_CTRL_SLASH, "Ctrl+/");
    addBinding(EditorAction::ACT_TOGGLE_PROJECT_PANEL, KEY_ALT('0'), "Alt+0");
    addBinding(EditorAction::ACT_RESIZE_PROJECT_PANEL, CTRLF(5), "Ctrl+F5");
    addBinding(EditorAction::ACT_SHOW_IN_PROJECT_PANEL, -1, "");   // menu (and Alt+0)
    addBinding(EditorAction::ACT_CLOSE_PROJECT, -1, "");
    addBinding(EditorAction::ACT_PROJECT_PROPERTIES, -1, "");
    addBinding(EditorAction::ACT_AUTOCOMPLETE, KEY_CTRL_SPACE, "Ctrl+Space");
    // Diagnostics nav (moved off F8 to make room for the Turbo debugger keys).
    addBinding(EditorAction::ACT_NEXT_DIAGNOSTIC, KEY_ALT(KEY_F(8)), "Alt+F8");
    addBinding(EditorAction::ACT_PREV_DIAGNOSTIC, SHIFTF(8), "Shift+F8");

    // Debugger - Borland Turbo C++ layout.
    addBinding(EditorAction::ACT_DEBUG_START, KEY_F(9), "F9");           // Run / Go
    addBinding(EditorAction::ACT_DEBUG_START, CTRLF(9), "Ctrl+F9");      //   (also Ctrl+F9)
    addBinding(EditorAction::ACT_DEBUG_STEP_INTO, KEY_F(7), "F7");       // Step Into (Trace)
    addBinding(EditorAction::ACT_DEBUG_STEP_OVER, KEY_F(8), "F8");       // Step Over
    addBinding(EditorAction::ACT_DEBUG_TOGGLE_BREAKPOINT, CTRLF(8), "Ctrl+F8"); // Toggle BP
    addBinding(EditorAction::ACT_DEBUG_RUN_TO_CURSOR, KEY_F(4), "F4");   // Go to Cursor
    addBinding(EditorAction::ACT_DEBUG_STOP, CTRLF(2), "Ctrl+F2");       // Program Reset
    addBinding(EditorAction::ACT_DEBUG_ADD_WATCH, CTRLF(7), "Ctrl+F7");  // Add Watch
    addBinding(EditorAction::ACT_DEBUG_STEP_OUT, -1, "");                // (menu only)
    addBinding(EditorAction::ACT_DEBUG_FOCUS_PANEL, KEY_F(11), "F11");   // Variables window
}

int KeyBindings::getKey(EditorAction action) const {
    if (m_actionToKeys.count(action) && !m_actionToKeys.at(action).empty()) {
        return m_actionToKeys.at(action)[0].key;
    }
    return -1;
}

std::string KeyBindings::getLabel(EditorAction action) const {
    if (m_actionToKeys.count(action) && !m_actionToKeys.at(action).empty()) {
        return m_actionToKeys.at(action)[0].label;
    }
    return "";
}

EditorAction KeyBindings::getAction(int key) const {
    if (m_keyToAction.count(key)) return m_keyToAction.at(key);
    return EditorAction::ACT_UNKNOWN;
}

void KeyBindings::loadFromConfig(const std::map<std::string, std::string>& config_map) {
    for (auto const& [action_str, key_str] : config_map) {
        EditorAction act = stringToAction(action_str);
        if (act == EditorAction::ACT_UNKNOWN) continue;
        
        int key = stringToKey(key_str);
        if (key != -1) {
            // In config-driven mode, we'll put the user's key first
            // First, remove standard mappings for this action if we want complete override,
            // or just insert at front. Let's insert at front so user preference is shown in menu.
            m_actionToKeys[act].insert(m_actionToKeys[act].begin(), {key, key_str});
            m_keyToAction[key] = act;
        }
    }
}
std::string_view KeyBindings::actionToString(EditorAction action) {
    auto it = std::find_if(action_map.begin(), action_map.end(),
                           [action](const auto& m) { return m.action == action; });

    return (it != action_map.end()) ? it->name : "unknown";
}

EditorAction KeyBindings::stringToAction(std::string_view str) {
    auto it = std::find_if(action_map.begin(), action_map.end(),
                           [str](const auto& m) { return m.name == str; });

    return (it != action_map.end()) ? it->action : EditorAction::ACT_UNKNOWN;
}

int KeyBindings::stringToKey(const std::string& str) {
    std::string s = str;
    std::transform(s.begin(), s.end(), s.begin(), ::toupper);

    if (s.empty()) return -1;

    // Handle Modifiers
    if (s.find("CTRL+") == 0 && s.length() >= 6) {
        std::string base = s.substr(5);
        if (base == "INS") return KEY_CTRL_INSERT;   // not 331: that is plain Insert
        if (base == "/")   return KEY_CTRL_SLASH;    // not CTRL('/'): that is Ctrl+O
        if (base == "SPACE") return KEY_CTRL_SPACE;
        if (base.length() == 1) return CTRL(base[0]);
    }
    
    if (s.find("ALT+") == 0 && s.length() >= 5) {
        std::string base = s.substr(4);
        if (base == "X") return KEY_ALT('X');
        if (base == "BS") return KEY_ALT(127);
        if (base == "F9") return KEY_ALT(KEY_F(9));
        if (base == "F5") return KEY_ALT(KEY_F(5));
        if (base == "F3") return KEY_ALT(KEY_F(3));
        if (base.length() == 1) return KEY_ALT(base[0]);
    }

    if (s.find("SHIFT+") == 0 && s.length() >= 7) {
        std::string base = s.substr(6);
        if (base == "DEL") return KEY_SDC;   // shifted delete-character key
        if (base == "INS") return KEY_SIC;   // shifted insert-character key
        if (base.find("F") == 0) {
            try { return KEY_F(std::stoi(base.substr(1)) + 12); } catch(...) {}
        }
    }

    // Direct Keys
    if (s.find("F") == 0 && s.length() > 1) {
        try { return KEY_F(std::stoi(s.substr(1))); } catch(...) {}
    }
    
    if (s == "DEL") return KEY_DC;
    if (s == "BS") return KEY_BACKSPACE;
    if (s == "INS") return KEY_IC;
    
    return -1;
}
