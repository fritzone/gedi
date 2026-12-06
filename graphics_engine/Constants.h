#pragma once
#include <SDL2/SDL.h>
#include <cstdint>

// Font Settings
// We use 'inline' here to allow this header to be included in multiple files safely
inline const char* const FONT_FILENAME = "VGA9.F16";
inline const int FONT_CHAR_WIDTH = 8;
inline const int FONT_CHAR_HEIGHT = 16;
inline const int FONT_NUM_CHARS = 256;
inline const int FONT_BYTES_PER_CHAR = 16;
// Transparent gutter around each glyph in the texture atlas, filled by
// duplicating the glyph's edge pixels. Prevents linear-filtered scaling from
// sampling neighbouring glyphs (which showed up as vertical "zombie" lines).
inline const int FONT_ATLAS_PAD = 1;

// Borland Color Constants
#define BLACK         0
#define BLUE          1
#define GREEN         2
#define CYAN          3
#define RED           4
#define MAGENTA       5
#define BROWN         6
#define LIGHTGRAY     7
#define DARKGRAY      8
#define LIGHTBLUE     9
#define LIGHTGREEN    10
#define LIGHTCYAN     11
#define LIGHTRED      12
#define LIGHTMAGENTA  13
#define YELLOW        14
#define WHITE         15

// Menu Constants
enum TopMenu { 
    M_SYSTEM = 0, M_FILE, M_EDIT, M_SEARCH, M_RUN, M_COMPILE, 
    M_DEBUG, M_PROJECT, M_OPTIONS, M_WINDOW, M_HELP, M_COUNT 
};

struct VGAChar {
    unsigned char character_code;
    uint8_t fg_index;
    uint8_t bg_index;
    uint8_t font_index = 0;   // 0 = default UI/border font, 1 = selected editor font
};

// The 16 colours every cell's fg_index / bg_index refer to - the emulator's
// equivalent of the VGA DAC registers. Not const: a colour scheme may redefine
// any of them (see Renderer::loadColors and the "palette" block a theme can
// carry in colors.json), which is how a scheme gets colours the fixed 16 of a
// 1980s text mode never had.
extern SDL_Color PALETTE[16];

// What PALETTE holds before a theme changes anything, so loading a scheme can
// start from a known state instead of inheriting the previous scheme's idea of
// "red".
extern const SDL_Color PALETTE_DEFAULT[16];