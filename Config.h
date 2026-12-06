#ifndef CONFIG_H
#define CONFIG_H

#include <map>
#include <string>
#include <vector>

struct Toolchain {
    std::string cc;
    std::string cxx;
    std::string clang;
    std::string clang_cxx;
    std::string pkg_config;
    std::string python3;

    // How this toolchain was set up: "msvc", "clang", "gcc", "watcom", or empty
    // for one that was simply probed off PATH.
    std::string kind;

    // The compiler definition (CompilerDefs.h) for cxx, chosen in Options >
    // Compiler Options. Empty in files from before definitions existed: the
    // compiler is then identified from cxx and kind.
    std::string compiler;

    // The environment the compiler needs, recorded by the installer when the
    // user pointed gedi at a toolchain already on the machine. A compiler path
    // alone is not enough on Windows: cl.exe needs INCLUDE and LIB and a
    // link.exe on PATH, and the Open Watcom tools will not run without WATCOM.
    // Empty for the bundled toolchain, which is self-contained.
    std::vector<std::string>           bin_dirs;   // prepended to PATH
    std::map<std::string, std::string> env;        // set verbatim

    // Extra directories recorded for this compiler in Options > Compiler
    // Options. BuildSystem turns them into the definition's own include and
    // library switches, so a compiler whose headers live somewhere unusual
    // works without every project repeating the paths.
    std::vector<std::string> include_dirs;
    std::vector<std::string> lib_dirs;
};

struct Config {
    bool smart_indentation = true;
    int indentation_width = 4;
    bool use_tab_character = false;   // Tab inserts a real '\t' instead of spaces
    int  text_render_mode = 1;        // graphical build only: 0=Pixelated 1=Smooth 2=Sharp
    bool rounded_corners = false;     // graphical build only: rounded box-drawing glyphs
    std::string editor_font = "Default";  // graphical build only: editor-text font name
    bool show_line_numbers = true;
    int syntax_highlight = 2;    // 0=none  1=basic  2=advanced (clang)
    bool show_whitespace = false;
    bool show_inline_diagnostics = true;   // print each error's message at line's right
    std::string color_scheme_name = "Obsidian";
    int compile_mode = -1;
    int optimization_level = -1;
    std::vector<bool> security_flags = {true, true, true, true, true};
    std::string extra_compile_flags = "-Wall";
    std::map<std::string, std::string> keybindings;
    std::vector<std::string> recent_files;  // MRU list, newest first, max 10
    Toolchain toolchain;
};


#endif // CONFIG_H
